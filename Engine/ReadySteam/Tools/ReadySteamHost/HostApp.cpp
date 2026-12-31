// SPDX-License-Identifier: GPL-3.0-only
#include "HostApp.hpp"
#include "HostPlatform.hpp"

#include "Core/StringUtils.hpp"
#include "GameIntegration/AbiAdmission.hpp"
#include "GameIntegration/GameSessionLease.hpp"
#include "GameIntegration/HostCoordinator.hpp"
#include "GameIntegration/LifelineMonitor.hpp"
#include "GameIntegration/RdyAuth1.hpp"
#include "GameIntegration/ResidentControl.hpp"
#include "GameIntegration/SteamWorkerContract.hpp"

#include <openssl/crypto.h>

#include <nlohmann/json.hpp>

#include <array>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#if !defined(_WIN32)
#  include <fcntl.h>
#  include <sys/stat.h>
#  include <unistd.h>
#endif

namespace readysteam::host {

namespace {

constexpr uint64_t kResidentSelfCheckSteamId = 76561197960265729ULL;
constexpr uint64_t kResidentRejectSelfCheckSteamId = 76561197960265730ULL;

uint64_t read_u64_be(const uint8_t p[8]) noexcept {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) {
        v = (v << 8) | static_cast<uint64_t>(p[i]);
    }
    return v;
}

bool is_provider_mode(std::string_view arg) noexcept {
    return arg == "--factory-probe" ||
           arg == "--wine-abi-probe" ||
           arg == "--wine-empty-cache-probe" ||
           arg == "--wine-instance-policy-probe" ||
           arg == "--ipc-host" ||
           arg == "--ipc-consumer" ||
           arg == "--authenticate-bounded" ||
           arg == "--authenticate-online-bounded" ||
           arg == "--native-online-host" ||
           arg == "--native-user-diagnostic";
}

bool mode_requires_auth(std::string_view arg) noexcept {
    return arg == "--authenticate-bounded" ||
           arg == "--authenticate-online-bounded" ||
           arg == "--native-online-host" ||
           arg == "--native-user-diagnostic";
}

bool validate_wine_boundary_env(const HostEnvironment& env) noexcept {
    if (!env.wine_selected || !env.private_registry_selector.empty()) {
        return false;
    }
    if (!HostPlatform::is_wine_runtime()) {
        return false;
    }
    return game_integration::ResidentControlCodec::is_valid_ipc_namespace(env.ipc_namespace) &&
           game_integration::ResidentControlCodec::is_valid_hex_uuid32(env.wine_prefix_nonce);
}

std::string resolve_resident_endpoint(const HostEnvironment& env, bool allow_fallback_temp) {
    std::string endpoint;
    if (game_integration::ResidentControlCodec::build_platform_endpoint(
            env.ipc_namespace, env.wine_prefix_nonce, env.resident_runtime_dir, endpoint)) {
        return endpoint;
    }
    if (!allow_fallback_temp) {
        return {};
    }
    const std::string fallback_ns = "ReadyNative-0123456789abcdef0123456789abcdef";
    const std::string fallback_nonce = "fedcba9876543210fedcba9876543210";
    (void)game_integration::ResidentControlCodec::build_platform_endpoint(
        fallback_ns, fallback_nonce, env.resident_runtime_dir, endpoint);
    return endpoint;
}

int run_self_test(StatusWriter& status) {
    bool auth_ok = false;
    bool resident_ok = false;
    bool resident_started = false;
    int resident_accept = -1;
    int resident_reject = -1;
    bool lifeline_ok = false;
    bool coordinator_ok = false;

    // 1. RDYAUTH1 encode/decode/OPENSSL_cleanse self-test.
    {
        std::vector<uint8_t> wire;
        game_integration::RdyAuth1Credential cred;
        if (game_integration::RdyAuth1Frame::encode(
                "ready_self_test",
                "tok.self.test.secret",
                kResidentSelfCheckSteamId,
                480u,
                wire) &&
            game_integration::RdyAuth1Frame::decode(wire, cred) == game_integration::RdyAuth1Status::Ok &&
            cred.has_secrets() &&
            cred.steam_id() == kResidentSelfCheckSteamId &&
            cred.app_id() == 480u) {
            cred.clear_secrets();
            auth_ok = cred.owned_buffers_cleared() && !cred.has_secrets();
        }
        if (!wire.empty()) {
            game_integration::RdyAuth1Frame::cleanse_memory(wire.data(), wire.size());
        }
    }

    // 2. ResidentControl RDYR/RDYP framing + loopback server/client roundtrip.
    {
        std::array<uint8_t, 12> rdyr{};
        std::array<uint8_t, 12> rdyp{};
        game_integration::ResidentControlFrame decoded{};
        const bool codec_ok =
            game_integration::ResidentControlCodec::encode_control_frame(
                game_integration::ResidentCommand::Reconnect, kResidentSelfCheckSteamId, rdyr) &&
            game_integration::ResidentControlCodec::decode_control_frame(
                rdyr, kResidentSelfCheckSteamId, decoded) &&
            decoded.command == game_integration::ResidentCommand::Reconnect &&
            game_integration::ResidentControlCodec::encode_control_frame(
                game_integration::ResidentCommand::Park, kResidentSelfCheckSteamId, rdyp) &&
            game_integration::ResidentControlCodec::decode_control_frame(
                rdyp, kResidentSelfCheckSteamId, decoded) &&
            decoded.command == game_integration::ResidentCommand::Park &&
            !game_integration::ResidentControlCodec::decode_control_frame(
                rdyr, kResidentRejectSelfCheckSteamId, decoded);

        const HostEnvironment env = HostPlatform::read_environment();
        const std::string ep = resolve_resident_endpoint(env, true);
        if (codec_ok && !ep.empty()) {
            game_integration::ResidentControlServer srv;
            game_integration::ResidentControlConfig cfg;
            cfg.expected_steam_id = kResidentSelfCheckSteamId;
            cfg.initial_epoch = 1;
            cfg.io_timeout_ms = 2000;
            resident_started = srv.start(ep, cfg);
            if (resident_started) {
                const auto st_accept = game_integration::ResidentControlClient::send_command(
                    ep, game_integration::ResidentCommand::Reconnect, kResidentSelfCheckSteamId, 2000);
                const auto cmd1 = srv.take_command(1);
                const auto st_reject = game_integration::ResidentControlClient::send_command(
                    ep, game_integration::ResidentCommand::Reconnect, kResidentRejectSelfCheckSteamId, 2000);
                const auto cmd2 = srv.take_command(1);
                resident_accept = static_cast<int>(st_accept);
                resident_reject = static_cast<int>(st_reject);
                srv.stop();
                resident_ok =
                    (st_accept == game_integration::ResidentClientStatus::Accepted) &&
                    (cmd1 == game_integration::ResidentCommand::Reconnect) &&
                    (st_reject == game_integration::ResidentClientStatus::Rejected) &&
                    (cmd2 == game_integration::ResidentCommand::None);
            }
        }
    }

    // 3. LifelineMonitor EOF check on anonymous pipe (POSIX) / frame check (Windows).
    {
        std::array<uint8_t, 12> rdya{};
        game_integration::LifelineCommand cmd{};
        const bool frame_ok =
            game_integration::LifelineMonitor::encode_rdya_frame(480u, 7u, rdya) &&
            game_integration::LifelineMonitor::decode_command_frame(rdya, cmd) &&
            cmd.kind == game_integration::LifelineCommandKind::ActivateApp &&
            cmd.app_id == 480u &&
            cmd.request_id == 7u;

#if !defined(_WIN32)
        int fds[2]{-1, -1};
        if (frame_ok && ::pipe(fds) == 0) {
            game_integration::LifelineMonitor mon;
            game_integration::LifelineConfig lcfg;
            lcfg.require_pipe = true;
            lcfg.take_ownership = true;
            lcfg.poll_interval_ms = 10;
            if (mon.start_from_fd(fds[0], lcfg)) {
                ::close(fds[1]);
                fds[1] = -1;
                lifeline_ok = mon.wait_for_eof(2000) && mon.eof_observed();
                mon.stop();
            } else {
                ::close(fds[0]);
                ::close(fds[1]);
            }
        }
#else
        lifeline_ok = frame_ok;
#endif
    }

    // 4. HostCoordinator fallback + architecture + private boundary checks.
    {
        game_integration::PreLaunchRequest req;
        req.app_id = 480u;
        req.expected_steam_id = kResidentSelfCheckSteamId;
        req.platform = content_provider::LaunchPlatform::Windows;
        req.host_arch = game_integration::HostRuntimeArch::X86;
        req.target_arch = content_provider::LaunchArchitecture::X86_64;
        req.verify_provider_abi = false;
        req.require_credential = false;
        game_integration::AbiProviderAdmission adm;
        const auto arch_rej = game_integration::HostCoordinator::prepare_launch(req, nullptr, adm);

        req.host_arch = game_integration::HostRuntimeArch::X86_64;
        req.official_client_check.publisher_requires_official_client = true;
        const auto fallback_res = game_integration::HostCoordinator::prepare_launch(req, nullptr, adm);

        const bool ip_ok =
            game_integration::HostCoordinator::is_valid_private_ip_override("10.253.12.34", true) &&
            !game_integration::HostCoordinator::is_valid_private_ip_override("10.253.0.34", true) &&
            game_integration::HostCoordinator::is_disjoint_login_id(100u, 101u) &&
            !game_integration::HostCoordinator::is_disjoint_login_id(100u, 100u);

        coordinator_ok =
            (arch_rej.decision == game_integration::HostLaunchDecision::Rejected) &&
            (fallback_res.decision == game_integration::HostLaunchDecision::FallbackOfficialSteamClient) &&
            ip_ok;
    }

    const bool passed = auth_ok && resident_ok && lifeline_ok && coordinator_ok;
    status.emit({
        {"stage", "self_test"},
        {"passed", passed},
        {"rdyauth1", auth_ok},
        {"residentControl", resident_ok},
        {"residentControlStarted", resident_started},
        {"residentAcceptStatus", resident_accept},
        {"residentRejectStatus", resident_reject},
        {"lifelineMonitor", lifeline_ok},
        {"hostCoordinator", coordinator_ok},
        {"valveLoaded", false},
        {"credentialsCleared", true},
    });
    return passed ? 0 : 4;
}

int run_parse_credential(StatusWriter& status) {
    game_integration::RdyAuth1Credential cred;
    const auto st = game_integration::RdyAuth1Frame::read_from_stdin(cred);
    const bool accepted = (st == game_integration::RdyAuth1Status::Ok);
    // Immediate zeroization via OPENSSL_cleanse.
    cred.clear_secrets();
    const bool cleared = cred.owned_buffers_cleared();

    std::string code = "parsed";
    if (st == game_integration::RdyAuth1Status::PipeRequired) code = "pipe_required";
    else if (st == game_integration::RdyAuth1Status::InvalidFrame) code = "invalid_frame";
    else if (st == game_integration::RdyAuth1Status::Timeout) code = "timeout";
    else if (st == game_integration::RdyAuth1Status::IoError) code = "io_error";

    status.emit({
        {"stage", "credential"},
        {"accepted", accepted},
        {"code", code},
        {"buffersCleared", cleared},
        {"valveLoaded", false},
        {"authenticationAttempted", false},
    });
    return (accepted && cleared) ? 0 : 2;
}

int run_resident_command_mode(bool park, const HostEnvironment& env, StatusWriter& status) {
    if (env.wine_selected && !validate_wine_boundary_env(env)) {
        status.emit({
            {"stage", "resident_activation_requested"},
            {"accepted", false},
            {"credentialsRead", false},
        });
        return 4;
    }
    const std::string endpoint = resolve_resident_endpoint(env, !env.wine_selected);
    if (endpoint.empty()) {
        status.emit({
            {"stage", "resident_activation_requested"},
            {"accepted", false},
            {"credentialsRead", false},
        });
        return 4;
    }

    uint8_t raw_id[8]{};
    if (!HostPlatform::read_stdin_8_bytes(raw_id, game_integration::ResidentControlCodec::kDefaultClientTimeoutMs)) {
        status.emit({
            {"stage", "resident_activation_requested"},
            {"accepted", false},
            {"credentialsRead", false},
        });
        return 4;
    }
    const uint64_t steam_id = read_u64_be(raw_id);
    const auto cmd = park
        ? game_integration::ResidentCommand::Park
        : game_integration::ResidentCommand::Reconnect;
    const auto st = game_integration::ResidentControlClient::send_command(
        endpoint,
        cmd,
        steam_id,
        game_integration::ResidentControlCodec::kDefaultClientTimeoutMs);
    const bool accepted = (st == game_integration::ResidentClientStatus::Accepted);
    status.emit({
        {"stage", "resident_activation_requested"},
        {"accepted", accepted},
        {"credentialsRead", false},
    });
    return accepted ? 0 : 4;
}

int run_resident_control_check(bool reject_mode, const HostEnvironment& env, StatusWriter& status) {
    if (env.wine_selected && !validate_wine_boundary_env(env)) {
        status.emit({
            {"stage", "resident_control_check"},
            {"passed", false},
            {"requested", false},
            {"credentialsRead", false},
            {"valveLoaded", false},
            {"gameLaunchAttempted", false},
        });
        return 4;
    }
    const std::string endpoint = resolve_resident_endpoint(env, !env.wine_selected);
    if (endpoint.empty()) {
        status.emit({
            {"stage", "resident_control_check"},
            {"passed", false},
            {"requested", false},
            {"credentialsRead", false},
            {"valveLoaded", false},
            {"gameLaunchAttempted", false},
        });
        return 4;
    }

    game_integration::ResidentControlServer server;
    game_integration::ResidentControlConfig cfg;
    cfg.expected_steam_id = kResidentSelfCheckSteamId;
    cfg.initial_epoch = 1;
    cfg.io_timeout_ms = 5000;
    if (!server.start(endpoint, cfg)) {
        status.emit({
            {"stage", "resident_control_check"},
            {"passed", false},
            {"requested", false},
            {"credentialsRead", false},
            {"valveLoaded", false},
            {"gameLaunchAttempted", false},
        });
        return 4;
    }

    uint64_t probe_steam_id = reject_mode ? kResidentRejectSelfCheckSteamId : kResidentSelfCheckSteamId;
    uint8_t stdin_id[8]{};
    if (HostPlatform::read_stdin_8_bytes(stdin_id, 50)) {
        probe_steam_id = read_u64_be(stdin_id);
    }

    const auto st = game_integration::ResidentControlClient::send_command(
        endpoint,
        game_integration::ResidentCommand::Reconnect,
        probe_steam_id,
        game_integration::ResidentControlCodec::kDefaultClientTimeoutMs);
    const int code = (st == game_integration::ResidentClientStatus::Accepted) ? 0 : 4;
    const bool requested = server.take_request();
    server.stop();

    const bool passed = reject_mode ? (code == 4 && !requested) : (code == 0 && requested);
    status.emit({
        {"stage", "resident_control_check"},
        {"passed", passed},
        {"requested", requested},
        {"credentialsRead", false},
        {"valveLoaded", false},
        {"gameLaunchAttempted", false},
    });
    return passed ? 0 : 4;
}

void print_usage(StatusWriter& status) {
    status.emit({
        {"usage", {
            "ReadySteamHost --self-test",
            "ReadySteamHost --parse-credential",
            "ReadySteamHost --wine-lifeline-check",
            "ReadySteamHost --wine-resident-control-check | --wine-resident-control-reject-check",
            "ReadySteamHost --wine-resident-reconnect | --wine-resident-park",
            "ReadySteamHost --ipc-worker <endpoint_path> [--profile <uuid> --secret-stdin]",
            "ReadySteamHost --native-sdk-peer <provider_root> <sdk_path>",
            "ReadySteamHost --sdk-peer-context-check",
            "ReadySteamHost <provider-mode> <provider_root> [-private_ip_override <ip>]",
        }},
    });
}

} // namespace

int HostApp::run(int argc, char** argv) {
    (void)HostPlatform::prepare_worker_process();

    std::vector<std::string_view> args;
    args.reserve(static_cast<size_t>(argc));
    for (int i = 0; i < argc; ++i) {
        if (argv[i] != nullptr) {
            args.emplace_back(argv[i]);
        }
    }

    // Preserve real OS argv for SteamStdLib while parsing host flags cleanly.
    if (args.size() > 1 && args.back() == "-nofriendsui") {
        args.pop_back();
    }

    HostEnvironment env = HostPlatform::read_environment();

    if (args.size() == 4 &&
        (args[1] == "--native-online-host" || args[1] == "--wine-instance-policy-probe") &&
        args[2] == "-private_ip_override") {
        // Not valid without provider root; handled below for 5-arg form.
    }

    // Handle trailing "-private_ip_override <ip>" (e.g. 5 total args including argv[0]).
    if (args.size() == 5 &&
        (args[1] == "--native-online-host" || args[1] == "--wine-instance-policy-probe") &&
        args[3] == "-private_ip_override") {
        if (!env.wine_selected ||
            !game_integration::HostCoordinator::is_valid_private_ip_override(args[4], true)) {
            return 2;
        }
        env.private_ip_override = std::string(args[4]);
        args.resize(3);
    }

#if defined(_WIN32)
    const bool needs_wine_lifeline = env.wine_selected && args.size() >= 2 &&
        (args[1] == "--native-online-host" || args[1] == "--wine-lifeline-check");
    const bool missing_wine_lifeline = needs_wine_lifeline &&
        (!validate_wine_boundary_env(env) ||
         !game_integration::LifelineMonitor::capture_wine_stderr_handle(env.wine_lifeline));
#endif
    const bool redirect_stdio = (args.size() >= 2 && (is_provider_mode(args[1]) || args[1] == "--native-sdk-peer")) ||
                                (args.size() == 2 && args[1] == "--wine-lifeline-check");

    StatusWriter status;
    if (!status.init(redirect_stdio)) {
        return 3;
    }

#if defined(_WIN32)
    if (missing_wine_lifeline) {
        status.emit({{"stage", "worker_setup_failure"}, {"phase", "lifeline"},
                     {"errorKind", "io"}, {"credentialsRead", false}, {"valveLoaded", false}});
        return 4;
    }
#endif

    if (args.size() <= 1 || args[1] == "--help" || args[1] == "-h") {
        print_usage(status);
        return (args.size() <= 1) ? 2 : 0;
    }

    if (args.size() == 2 && args[1] == "--self-test") {
        return run_self_test(status);
    }
    if (args.size() == 2 && args[1] == "--parse-credential") {
        return run_parse_credential(status);
    }
    if (args.size() == 2 && args[1] == "--wine-lifeline-check") {
        return HostPlatform::run_wine_lifeline_check(status, env.wine_lifeline);
    }
    if (args.size() == 2 &&
        (args[1] == "--wine-resident-control-check" || args[1] == "--wine-resident-control-reject-check")) {
        return run_resident_control_check(
            args[1] == "--wine-resident-control-reject-check", env, status);
    }
    if (args.size() == 2 &&
        (args[1] == "--wine-resident-reconnect" || args[1] == "--wine-resident-park")) {
        return run_resident_command_mode(args[1] == "--wine-resident-park", env, status);
    }
    if (args.size() == 2 && args[1] == "--sdk-peer-context-check") {
        std::array<uint8_t, 16> frame{};
        const bool valid = HostPlatform::read_private_stdin(frame, 3000) &&
            game_integration::SdkPeerContext::decode(frame).has_value();
        OPENSSL_cleanse(frame.data(), frame.size());
        status.emit({{"stage", "sdk_peer_context_check"}, {"passed", valid},
                     {"credentialsRead", false}, {"valveLoaded", false}});
        return valid ? 0 : 4;
    }
    if (args.size() == 4 && args[1] == "--native-sdk-peer") {
#if defined(_WIN32)
        if (!validate_wine_boundary_env(env)) return 2;
        return HostPlatform::run_wine_sdk_peer(args[2], args[3], env, status);
#else
        return 2;
#endif
    }
    if (args[1] == "--ipc-worker") {
        if (args.size() == 3) return HostPlatform::run_rdsm_ipc_worker(args[2], status);
        if (args.size() == 6 && args[3] == "--profile" && args[5] == "--secret-stdin") {
            if (args[4].empty()) return 2;
            return HostPlatform::run_rdsm_ipc_worker(args[2], status, args[4]);
        }
        return 2;
    }

    if (args.size() != 3 || !is_provider_mode(args[1])) {
        return 2;
    }

    const std::string_view mode = args[1];
    const std::string_view provider_root = args[2];

    if (env.wine_selected) {
        if (!validate_wine_boundary_env(env) ||
            (mode != "--factory-probe" &&
             mode != "--wine-abi-probe" &&
             mode != "--wine-empty-cache-probe" &&
             mode != "--wine-instance-policy-probe" &&
             mode != "--ipc-consumer" &&
             mode != "--native-online-host")) {
            return 2;
        }
    } else {
        const bool research_ok =
            !env.private_registry_selector.empty() &&
            (mode == "--native-user-diagnostic" || mode == "--ipc-consumer");
#if defined(_WIN32)
        if (!HostPlatform::is_appcontainer_process() && !research_ok) {
            return 2;
        }
#else
        (void)research_ok;
#endif
    }

    status.emit({
        {"stage", "worker_starting"},
        {"candidate", env.cached_first_candidate},
        {"credentialsRead", false},
    });

    game_integration::RdyAuth1Credential credential;
    game_integration::RdyAuth1Credential* cred_ptr = nullptr;
    if (mode_requires_auth(mode)) {
        const auto st = game_integration::RdyAuth1Frame::read_from_stdin(credential);
        const bool accepted = (st == game_integration::RdyAuth1Status::Ok);
        status.emit({
            {"stage", "credential"},
            {"accepted", accepted},
            {"code", accepted ? "parsed" : "invalid_frame"},
            {"valveLoaded", false},
            {"authenticationAttempted", false},
        });
        if (!accepted) {
            credential.clear();
            return 2;
        }
        cred_ptr = &credential;
    }

    std::error_code ec;
    const auto abs_root = std::filesystem::weakly_canonical(std::filesystem::path(provider_root), ec);
    const std::string resolved_root = ec ? std::string(provider_root) : abs_root.string();

    const int rc = HostPlatform::run_native_provider_mode(
        mode, resolved_root, env, status, cred_ptr);
    credential.clear();
    return rc;
}

} // namespace readysteam::host

// SPDX-License-Identifier: GPL-3.0-only
#include <doctest/doctest.h>

#include "ContentProvider/AntiCheatScanner.hpp"
#include "ContentProvider/LaunchResolver.hpp"
#include "Core/Crypto.hpp"
#include "Core/ErrorMapping.hpp"
#include "Core/StringUtils.hpp"
#include "GameIntegration/AbiAdmission.hpp"
#include "GameIntegration/GameSessionLease.hpp"
#include "GameIntegration/SteamWorkerContract.hpp"
#include "GameIntegration/HostCoordinator.hpp"
#include "GameIntegration/LifelineMonitor.hpp"
#include "GameIntegration/RdyAuth1.hpp"
#include "GameIntegration/ResidentControl.hpp"

#include <openssl/crypto.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#if !defined(_WIN32)
#  include <unistd.h>
#endif

namespace {

using namespace readysteam;
using namespace readysteam::game_integration;

constexpr uint64_t kValidSteamId = 76561197960265729ULL;
constexpr uint64_t kOtherSteamId = 76561197960265730ULL;

struct ScopedTempDir {
    std::filesystem::path path;

    explicit ScopedTempDir(std::string_view prefix) {
        std::array<uint8_t, 8> rnd{};
        (void)core::random_bytes(rnd);
        std::error_code ec;
        auto base = std::filesystem::temp_directory_path(ec);
        path = base / (std::string(prefix) + "-" + core::hex_encode(rnd, false));
        std::filesystem::create_directories(path, ec);
    }

    ~ScopedTempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

std::string write_file_and_hash(const std::filesystem::path& file_path, std::string_view contents) {
    std::ofstream ofs(file_path, std::ios::binary | std::ios::trunc);
    REQUIRE(ofs.good());
    ofs.write(contents.data(), static_cast<std::streamsize>(contents.size()));
    ofs.close();
    REQUIRE(ofs.good());

    std::array<uint8_t, 32> digest{};
    REQUIRE(core::sha256(
        std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(contents.data()), contents.size()),
        digest));
    return core::hex_encode(digest, false);
}

AbiMap make_synthetic_map_for_files(
    const std::string& h_client,
    const std::string& h_tier0,
    const std::string& h_vstdlib) {
    AbiMap map;
    map.schema = 1;
    map.scope = "synthetic-unit-test";
    map.files.emplace("steamclient64.dll", h_client);
    map.files.emplace("tier0_s64.dll", h_tier0);
    map.files.emplace("vstdlib_s64.dll", h_vstdlib);

    AbiImageSpec img;
    img.name = "steamclient64.dll";
    img.sha256 = h_client;
    img.bits = 64;

    AbiTableSpec tbl;
    tbl.class_name = "CSteamClient";
    tbl.vtable_rva = 0x100;
    tbl.count = 20;
    tbl.methods.push_back(AbiMethodSpec{8, "GetIClientUser", 0x400, 32, h_client});
    img.tables.push_back(std::move(tbl));
    map.images.push_back(std::move(img));
    return map;
}

std::filesystem::path find_fixtures_dir() {
    std::filesystem::path cur = std::filesystem::current_path();
    for (int i = 0; i < 6; ++i) {
        auto candidate = cur / "Engine" / "ReadySteam" / "Tests" / "Fixtures" / "manifests";
        if (std::filesystem::is_directory(candidate)) {
            return candidate;
        }
        auto direct = cur / "Tests" / "Fixtures" / "manifests";
        if (std::filesystem::is_directory(direct)) {
            return direct;
        }
        if (!cur.has_parent_path()) break;
        cur = cur.parent_path();
    }
    return {};
}

} // namespace

TEST_CASE("AbiAdmission built-in maps, SHA-256 pinning, symlink/path-escape rejection, and vtable checks") {
    const auto& maps = AbiMap::built_in_maps();
    REQUIRE(maps.size() == 2);
    CHECK(maps[0].images.size() == 2);
    CHECK(maps[1].images.size() == 2);

    ScopedTempDir tmp("rs-abi-test");
    const auto root = tmp.path / "provider";
    const auto outside = tmp.path / "outside";
    std::filesystem::create_directories(root);
    std::filesystem::create_directories(outside);

    const std::string h_client = write_file_and_hash(root / "steamclient64.dll", "synthetic-client-bytes");
    const std::string h_tier0 = write_file_and_hash(root / "tier0_s64.dll", "synthetic-tier0-bytes");
    const std::string h_vstdlib = write_file_and_hash(root / "vstdlib_s64.dll", "synthetic-vstdlib-bytes");
    const std::string h_outside = write_file_and_hash(outside / "rogue.dll", "rogue-bytes");

    CHECK(AbiAdmission::verify_pinned_file((root / "steamclient64.dll").string(), h_client, root.string()) ==
          AbiAdmissionError::Ok);
    CHECK(AbiAdmission::verify_pinned_file(
              (root / "steamclient64.dll").string(),
              std::string(64, '0'),
              root.string()) == AbiAdmissionError::NotPinned);
    CHECK(AbiAdmission::verify_pinned_file(
              (root / "steamclient64.dll").string(),
              "not-valid-hex",
              root.string()) == AbiAdmissionError::InvalidArgument);

    // Path outside allowed_root rejected.
    CHECK(AbiAdmission::verify_pinned_file((outside / "rogue.dll").string(), h_outside, root.string()) ==
          AbiAdmissionError::PathEscapeRejected);
    CHECK(AbiAdmission::verify_pinned_file(
              (root / ".." / "outside" / "rogue.dll").string(),
              h_outside,
              root.string()) == AbiAdmissionError::PathEscapeRejected);

#if !defined(_WIN32)
    // Symlink inside root rejected.
    const auto symlink_path = root / "link_client.dll";
    std::error_code ec;
    std::filesystem::create_symlink(root / "steamclient64.dll", symlink_path, ec);
    REQUIRE(!ec);
    CHECK(AbiAdmission::verify_pinned_file(symlink_path.string(), h_client, root.string()) ==
          AbiAdmissionError::SymlinkOrReparseRejected);
#endif

    // AbiProviderAdmission open, stability check, and file-change detection.
    const std::vector<AbiMap> custom_maps = {make_synthetic_map_for_files(h_client, h_tier0, h_vstdlib)};
    AbiProviderAdmission admission;
    REQUIRE(AbiProviderAdmission::open(root.string(), 64, custom_maps, admission) == AbiAdmissionError::Ok);
    CHECK(admission.is_open());
    CHECK(admission.files_hashed() == 3);
    CHECK(admission.validate_stable_files() == AbiAdmissionError::Ok);

    // Modify one pinned file after admission -> validate_stable_files detects FileChanged.
    (void)write_file_and_hash(root / "tier0_s64.dll", "tampered-tier0-bytes-longer");
    CHECK(admission.validate_stable_files() == AbiAdmissionError::FileChanged);
    admission.close();
    CHECK(!admission.is_open());

    // Synthetic vtable + slot verification.
    alignas(16) std::array<uintptr_t, 20> fake_vtable{};
    const uintptr_t base = reinterpret_cast<uintptr_t>(fake_vtable.data()) - 0x100u;
    fake_vtable[8] = base + 0x400u;

    struct SyntheticObject {
        const uintptr_t* vptr{nullptr};
    } obj{fake_vtable.data()};

    const AbiImageSpec& img = custom_maps[0].images[0];
    const auto ok_bind = AbiAdmission::verify_vtable_method_in_image(img, base, &obj, "CSteamClient", 8);
    CHECK(ok_bind.error == AbiAdmissionError::Ok);
    CHECK(ok_bind.table_matches);
    CHECK(ok_bind.method_matches);
    CHECK(ok_bind.target_address == base + 0x400u);

    // Tamper slot 8 -> MethodMismatch.
    fake_vtable[8] = base + 0x999u;
    const auto bad_method = AbiAdmission::verify_vtable_method_in_image(img, base, &obj, "CSteamClient", 8);
    CHECK(bad_method.error == AbiAdmissionError::MethodMismatch);
    CHECK(bad_method.table_matches);
    CHECK(!bad_method.method_matches);
    CHECK(bad_method.setup_hresult == 0xA0520208u);

    // Tamper vptr -> TableMismatch.
    alignas(16) std::array<uintptr_t, 20> wrong_vtable{};
    obj.vptr = wrong_vtable.data();
    const auto bad_table = AbiAdmission::verify_vtable_method_in_image(img, base, &obj, "CSteamClient", 8);
    CHECK(bad_table.error == AbiAdmissionError::TableMismatch);
    CHECK(!bad_table.table_matches);
    CHECK(!bad_table.method_matches);
    CHECK(bad_table.setup_hresult == 0xA0520108u);

    // Unknown class or slot.
    CHECK(AbiAdmission::verify_vtable_method_in_image(img, base, &obj, "UnknownClass", 8).error ==
          AbiAdmissionError::UnknownClassOrSlot);
    CHECK(AbiAdmission::verify_vtable_method_in_image(img, base, &obj, "CSteamClient", 99).error ==
          AbiAdmissionError::UnknownClassOrSlot);
}

TEST_CASE("RdyAuth1 frame parsing, validation, and OPENSSL_cleanse zeroization") {
    std::vector<uint8_t> wire;
    REQUIRE(RdyAuth1Frame::encode("test_account_1", "tok.refresh.secret.value", kValidSteamId, 730u, wire));
    REQUIRE(wire.size() == RdyAuth1Frame::kHeaderBytes + 14u + 24u);

    RdyAuth1Credential cred;
    REQUIRE(RdyAuth1Frame::decode(wire, cred) == RdyAuth1Status::Ok);
    CHECK(cred.has_secrets());
    CHECK(!cred.owned_buffers_cleared());
    CHECK(cred.steam_id() == kValidSteamId);
    CHECK(cred.app_id() == 730u);
    CHECK(cred.account_view() == "test_account_1");
    CHECK(cred.token_view() == "tok.refresh.secret.value");
    CHECK(std::strcmp(cred.account_c_str(), "test_account_1") == 0);
    CHECK(std::strcmp(cred.token_c_str(), "tok.refresh.secret.value") == 0);

    // Zeroize secrets via OPENSSL_cleanse while preserving steam_id / app_id.
    const uint8_t* acct_ptr = cred.account_data();
    const uint8_t* tok_ptr = cred.token_data();
    REQUIRE(acct_ptr != nullptr);
    REQUIRE(tok_ptr != nullptr);
    cred.clear_secrets();
    CHECK(!cred.has_secrets());
    CHECK(cred.owned_buffers_cleared());
    CHECK(cred.account_view().empty());
    CHECK(cred.token_view().empty());
    CHECK(cred.steam_id() == kValidSteamId);
    CHECK(cred.app_id() == 730u);

    cred.clear();
    CHECK(cred.steam_id() == 0);
    CHECK(cred.app_id() == 0);

    // Malformed frames must be rejected.
    {
        auto bad_magic = wire;
        bad_magic[0] = 'X';
        CHECK(RdyAuth1Frame::decode(bad_magic, cred) == RdyAuth1Status::InvalidFrame);

        auto trailing = wire;
        trailing.push_back('!');
        CHECK(RdyAuth1Frame::decode(trailing, cred) == RdyAuth1Status::InvalidFrame);

        auto truncated = wire;
        truncated.pop_back();
        CHECK(RdyAuth1Frame::decode(truncated, cred) == RdyAuth1Status::InvalidFrame);
    }

    CHECK(!RdyAuth1Frame::encode("bad-account", "tok", kValidSteamId, 480u, wire));
    CHECK(!RdyAuth1Frame::encode("valid_acct", "tok with space", kValidSteamId, 480u, wire));
    CHECK(!RdyAuth1Frame::encode("valid_acct", "tok", 12345ULL, 480u, wire));
    CHECK(!RdyAuth1Frame::encode("valid_acct", "tok", kValidSteamId, 0u, wire));

#if !defined(_WIN32)
    // Pipe reading with trailing EOF requirement.
    int fds[2]{-1, -1};
    REQUIRE(::pipe(fds) == 0);
    REQUIRE(RdyAuth1Frame::encode("pipe_user", "pipe_secret_token", kValidSteamId, 480u, wire));
    const ssize_t wn = ::write(fds[1], wire.data(), wire.size());
    REQUIRE(wn == static_cast<ssize_t>(wire.size()));
    ::close(fds[1]);

    RdyAuth1Credential pipe_cred;
    CHECK(RdyAuth1Frame::read_from_fd(fds[0], pipe_cred, 1000, true) == RdyAuth1Status::Ok);
    ::close(fds[0]);
    CHECK(pipe_cred.account_view() == "pipe_user");
    CHECK(pipe_cred.token_view() == "pipe_secret_token");
    pipe_cred.clear();
#endif

    if (!wire.empty()) {
        RdyAuth1Frame::cleanse_memory(wire.data(), wire.size());
    }
}

TEST_CASE("ResidentControl RDYR/RDYP framing, malformed rejection, and epoch-fenced loopback") {
    const std::string ns = "ReadyNative-0123456789abcdef0123456789abcdef";
    const std::string nonce = "abcdef0123456789abcdef0123456789";
    std::string endpoint_name;
    REQUIRE(ResidentControlCodec::build_endpoint_name(ns, nonce, endpoint_name));
    CHECK(endpoint_name == "ReadyResident-" + ns + "-" + nonce);

    std::string bad_ep;
    CHECK(!ResidentControlCodec::build_endpoint_name("SteamGlobalIPC", nonce, bad_ep));
    CHECK(!ResidentControlCodec::build_endpoint_name(ns, "short-nonce", bad_ep));

    std::array<uint8_t, 12> rdyr{};
    std::array<uint8_t, 12> rdyp{};
    REQUIRE(ResidentControlCodec::encode_control_frame(ResidentCommand::Reconnect, kValidSteamId, rdyr));
    REQUIRE(ResidentControlCodec::encode_control_frame(ResidentCommand::Park, kValidSteamId, rdyp));

    ResidentControlFrame frame{};
    REQUIRE(ResidentControlCodec::decode_control_frame(rdyr, kValidSteamId, frame));
    CHECK(frame.command == ResidentCommand::Reconnect);
    CHECK(frame.steam_id == kValidSteamId);

    REQUIRE(ResidentControlCodec::decode_control_frame(rdyp, kValidSteamId, frame));
    CHECK(frame.command == ResidentCommand::Park);

    // Malformed / mismatched SteamID rejection.
    CHECK(!ResidentControlCodec::decode_control_frame(rdyr, kOtherSteamId, frame));
    auto bad_magic = rdyr;
    bad_magic[3] = 'X';
    CHECK(!ResidentControlCodec::decode_control_frame(bad_magic, kValidSteamId, frame));
    std::vector<uint8_t> short_buf(rdyr.begin(), rdyr.begin() + 11);
    CHECK(!ResidentControlCodec::decode_control_frame(short_buf, kValidSteamId, frame));

    // Epoch-tagged framing.
    std::array<uint8_t, 20> epoch_frame{};
    REQUIRE(ResidentControlCodec::encode_epoch_frame(ResidentCommand::Reconnect, kValidSteamId, 7, epoch_frame));
    REQUIRE(ResidentControlCodec::decode_epoch_frame(epoch_frame, kValidSteamId, 7, frame));
    CHECK(frame.has_epoch);
    CHECK(frame.epoch == 7);
    CHECK(!ResidentControlCodec::decode_epoch_frame(epoch_frame, kValidSteamId, 8, frame));

    // Full server/client loopback over UDS (POSIX) or NamedPipe (Windows).
#if !defined(_WIN32)
    struct ScopedShortUdsDir {
        std::filesystem::path path;
        explicit ScopedShortUdsDir(std::string_view tag) {
            std::array<uint8_t, 4> rnd{};
            (void)core::random_bytes(rnd);
            path = std::filesystem::path("/tmp") / (std::string(tag) + "_" + core::hex_encode(rnd, false));
            std::error_code ec;
            std::filesystem::create_directories(path, ec);
        }
        ~ScopedShortUdsDir() {
            std::error_code ec;
            std::filesystem::remove_all(path, ec);
        }
    } uds_dir("rs_rc");
    const std::string runtime_dir = uds_dir.path.string();
#else
    const std::string runtime_dir;
#endif
    std::string ep;
    REQUIRE(ResidentControlCodec::build_platform_endpoint(ns, nonce, runtime_dir, ep));

    ResidentControlServer server;
    ResidentControlConfig cfg;
    cfg.expected_steam_id = kValidSteamId;
    cfg.initial_epoch = 1;
    cfg.io_timeout_ms = 2000;
    REQUIRE(server.start(ep, cfg));

    CHECK(ResidentControlClient::send_command(ep, ResidentCommand::Reconnect, kValidSteamId, 2000) ==
          ResidentClientStatus::Accepted);
    CHECK(server.take_command(1) == ResidentCommand::Reconnect);

    CHECK(ResidentControlClient::send_command(ep, ResidentCommand::Park, kValidSteamId, 2000) ==
          ResidentClientStatus::Accepted);
    // Epoch mismatch when taking command discards stale epoch-1 command.
    CHECK(server.take_command(2) == ResidentCommand::None);

    server.set_epoch(2);
    CHECK(ResidentControlClient::send_command(ep, ResidentCommand::Park, kValidSteamId, 2000) ==
          ResidentClientStatus::Accepted);
    CHECK(server.take_command(2) == ResidentCommand::Park);

    // Mismatched SteamID rejected by server.
    CHECK(ResidentControlClient::send_command(ep, ResidentCommand::Reconnect, kOtherSteamId, 2000) ==
          ResidentClientStatus::Rejected);
    CHECK(server.take_command(2) == ResidentCommand::None);
    CHECK(server.rejected_count() >= 1);

    server.stop();
}

TEST_CASE("LifelineMonitor RDYA/RDYP commands and EOF detection on anonymous pipes") {
    std::array<uint8_t, 12> rdya{};
    std::array<uint8_t, 12> rdyp{};
    REQUIRE(LifelineMonitor::encode_rdya_frame(480u, 42u, rdya));
    REQUIRE(LifelineMonitor::encode_rdyp_frame(3u, rdyp));

    LifelineCommand cmd{};
    REQUIRE(LifelineMonitor::decode_command_frame(rdya, cmd));
    CHECK(cmd.kind == LifelineCommandKind::ActivateApp);
    CHECK(cmd.app_id == 480u);
    CHECK(cmd.request_id == 42u);

    REQUIRE(LifelineMonitor::decode_command_frame(rdyp, cmd));
    CHECK(cmd.kind == LifelineCommandKind::SetPersona);
    CHECK(cmd.persona_state == 3u);

    std::array<uint8_t, 12> bad{};
    CHECK(!LifelineMonitor::encode_rdya_frame(0u, 1u, bad));
    CHECK(!LifelineMonitor::encode_rdya_frame(480u, 0u, bad));
    CHECK(!LifelineMonitor::encode_rdyp_frame(0u, bad));
    CHECK(!LifelineMonitor::encode_rdyp_frame(8u, bad));

#if !defined(_WIN32)
    // 1. Plain lifeline EOF detection.
    {
        int fds[2]{-1, -1};
        REQUIRE(::pipe(fds) == 0);

        std::atomic<int> teardown_reason{0};
        LifelineMonitor monitor;
        LifelineConfig cfg;
        cfg.require_pipe = true;
        cfg.allow_resident_commands = false;
        cfg.take_ownership = true;
        cfg.poll_interval_ms = 10;

        REQUIRE(monitor.start_from_fd(fds[0], cfg, {
            .on_teardown = [&](int reason) { teardown_reason.store(reason); },
        }));

        CHECK(!monitor.wait_for_eof(60));
        CHECK(!monitor.eof_observed());

        ::close(fds[1]);
        REQUIRE(monitor.wait_for_eof(2000));
        CHECK(monitor.eof_observed());
        CHECK(monitor.stop_reason() == LifelineMonitor::kReasonParentEof);
        monitor.stop();
        CHECK(teardown_reason.load() == LifelineMonitor::kReasonParentEof);
    }

    // 2. Resident RDYA/RDYP dispatch followed by EOF.
    {
        int fds[2]{-1, -1};
        REQUIRE(::pipe(fds) == 0);

        std::atomic<uint32_t> got_app{0};
        std::atomic<uint32_t> got_req{0};
        std::atomic<uint32_t> got_persona{0};

        LifelineMonitor monitor;
        LifelineConfig cfg;
        cfg.require_pipe = true;
        cfg.allow_resident_commands = true;
        cfg.take_ownership = true;
        cfg.poll_interval_ms = 10;

        REQUIRE(monitor.start_from_fd(fds[0], cfg, {
            .on_activate_app = [&](uint32_t app, uint32_t req) {
                got_app.store(app);
                got_req.store(req);
            },
            .on_persona_state = [&](uint32_t persona) { got_persona.store(persona); },
        }));

        REQUIRE(::write(fds[1], rdya.data(), rdya.size()) == static_cast<ssize_t>(rdya.size()));
        REQUIRE(::write(fds[1], rdyp.data(), rdyp.size()) == static_cast<ssize_t>(rdyp.size()));

        for (int i = 0; i < 100 && (got_app.load() == 0 || got_persona.load() == 0); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        CHECK(got_app.load() == 480u);
        CHECK(got_req.load() == 42u);
        CHECK(got_persona.load() == 3u);

        ::close(fds[1]);
        REQUIRE(monitor.wait_for_eof(2000));
        monitor.stop();
    }
#endif
}

TEST_CASE("GameSessionLease connection lifetime state machine and ServiceLeaseLock") {
    ConnectionLifetimeStateMachine sm(/*allow_park=*/true);
    CHECK(sm.authenticated());
    CHECK(!sm.parked());

    // Transient disconnect enters reconnecting and honors 90s budget.
    sm.on_disconnected(static_cast<uint32_t>(core::EResult::NoConnection));
    sm.sample(1000, false, true, true);
    CHECK(sm.reconnecting());
    CHECK(sm.stop_reason_code() == ConnectionLifetimeStateMachine::kStopNone);

    sm.sample(90999, false, true, true);
    CHECK(sm.stop_reason_code() == ConnectionLifetimeStateMachine::kStopNone);
    sm.sample(91000, false, true, true);
    CHECK(sm.stop_reason_code() == ConnectionLifetimeStateMachine::kStopReconnectBudgetExhausted);

    // LoggedInElsewhere parks cleanly without reconnect fight.
    ConnectionLifetimeStateMachine park_sm(/*allow_park=*/true);
    park_sm.on_disconnected(static_cast<uint32_t>(core::EResult::LoggedInElsewhere));
    CHECK(park_sm.parked());
    CHECK(!park_sm.authenticated());
    CHECK(park_sm.stop_reason_code() == ConnectionLifetimeStateMachine::kStopNone);
    CHECK(park_sm.request_activation(5000));
    CHECK(!park_sm.parked());
    park_sm.sample(5100, true, true, true);
    CHECK(park_sm.authenticated());

    // Fatal EResult fails closed immediately.
    ConnectionLifetimeStateMachine fatal_sm(/*allow_park=*/false);
    fatal_sm.on_disconnected(static_cast<uint32_t>(core::EResult::InvalidPassword));
    CHECK(fatal_sm.stop_reason_code() == ConnectionLifetimeStateMachine::kStopServerRejected);

    // Exclusive file lease lock.
    ScopedTempDir tmp("rs-lease-test");
    const auto lease_file = (tmp.path / "session.lease").string();
    ServiceLeaseLock lock1;
    ServiceLeaseLock lock2;
    REQUIRE(lock1.acquire_path(lease_file));
    CHECK(lock1.is_held());
    CHECK(!lock2.acquire_path(lease_file));
    lock1.release();
    REQUIRE(lock2.acquire_path(lease_file));
    lock2.release();
}

TEST_CASE("HostCoordinator architecture matching, official client fallback, isolation, and secret zeroization") {
    using LP = content_provider::LaunchPlatform;
    using LA = content_provider::LaunchArchitecture;

    // 1. Architecture compatibility rules matching LaunchResolver.
    CHECK(HostCoordinator::check_architecture_compatibility(LP::Windows, HostRuntimeArch::X86_64, LA::X86_64).compatible);
    CHECK(HostCoordinator::check_architecture_compatibility(LP::Windows, HostRuntimeArch::X86_64, LA::X86).required_provider_bits == 32);
    CHECK(!HostCoordinator::check_architecture_compatibility(LP::Windows, HostRuntimeArch::X86, LA::X86_64).compatible);
    CHECK(!HostCoordinator::check_architecture_compatibility(LP::Windows, HostRuntimeArch::X86_64, LA::Arm64).compatible);
    CHECK(HostCoordinator::check_architecture_compatibility(LP::Windows, HostRuntimeArch::Arm64, LA::X86_64, true, true).compatible);
    CHECK(!HostCoordinator::check_architecture_compatibility(LP::Windows, HostRuntimeArch::Arm64, LA::X86_64, true, false).compatible);

    CHECK(HostCoordinator::check_architecture_compatibility(LP::MacOS, HostRuntimeArch::Arm64, LA::Universal).compatible);
    CHECK(HostCoordinator::check_architecture_compatibility(LP::MacOS, HostRuntimeArch::Arm64, LA::X86_64, true).compatible);
    CHECK(!HostCoordinator::check_architecture_compatibility(LP::MacOS, HostRuntimeArch::Arm64, LA::X86_64, false).compatible);
    CHECK(!HostCoordinator::check_architecture_compatibility(LP::MacOS, HostRuntimeArch::Arm64, LA::X86).compatible);

    const auto fixtures = find_fixtures_dir();
    if (!fixtures.empty()) {
        const auto x64_pe = HostCoordinator::inspect_and_check_executable(
            fixtures, "mock_pe_x64.exe", LP::Windows, HostRuntimeArch::X86_64);
        CHECK(x64_pe.compatible);
        CHECK(x64_pe.binary_arch == LA::X86_64);

        const auto mismatch_pe = HostCoordinator::inspect_and_check_executable(
            fixtures, "mock_pe_x64.exe", LP::Windows, HostRuntimeArch::X86);
        CHECK(!mismatch_pe.compatible);
        CHECK(mismatch_pe.reason_code == "64bit_game_on_32bit_host");

        const auto arm64ec_pe = HostCoordinator::inspect_and_check_executable(
            fixtures, "mock_pe_arm64ec.exe", LP::Windows, HostRuntimeArch::Arm64EC);
        CHECK(arm64ec_pe.compatible);
        CHECK(arm64ec_pe.binary_arch == LA::Arm64EC);

        const auto macho_x64 = HostCoordinator::inspect_and_check_executable(
            fixtures, "mock_macho_x86_64", LP::MacOS, HostRuntimeArch::Arm64, false);
        CHECK(!macho_x64.compatible);
        CHECK(macho_x64.reason_code == "rosetta_disabled");
    }

    // 2. Private boundary & disjoint login_id / -private_ip_override validation.
    CHECK(HostCoordinator::is_valid_private_ip_override("10.253.1.254", true));
    CHECK(!HostCoordinator::is_valid_private_ip_override("10.253.0.1", true));
    CHECK(!HostCoordinator::is_valid_private_ip_override("10.253.1.255", true));
    CHECK(!HostCoordinator::is_valid_private_ip_override("10.254.1.1", true));
    CHECK(HostCoordinator::is_valid_private_ip_override("10.254.42.99", false));

    const std::string derived_ip =
        HostCoordinator::derive_private_ip_override("0123456789abcdef0123456789abcdef", true);
    CHECK(HostCoordinator::is_valid_private_ip_override(derived_ip, true));

    const uint32_t host_login = HostCoordinator::derive_disjoint_login_id(12345u, "seed-hex");
    CHECK(HostCoordinator::is_disjoint_login_id(12345u, host_login));
    CHECK(!HostCoordinator::is_disjoint_login_id(12345u, 12345u));

    // 3. Full prepare_launch: official-client fallback, architecture mismatch, and secret cleansing.
    ScopedTempDir tmp("rs-coord-test");
    const std::string h_client = write_file_and_hash(tmp.path / "steamclient64.dll", "client");
    const std::string h_tier0 = write_file_and_hash(tmp.path / "tier0_s64.dll", "tier0");
    const std::string h_vstdlib = write_file_and_hash(tmp.path / "vstdlib_s64.dll", "vstdlib");
    const auto custom_maps = std::vector<AbiMap>{make_synthetic_map_for_files(h_client, h_tier0, h_vstdlib)};

    auto make_cred = [&]() {
        std::vector<uint8_t> wire;
        REQUIRE(RdyAuth1Frame::encode("coord_user", "coord.secret.token", kValidSteamId, 480u, wire));
        RdyAuth1Credential cred;
        REQUIRE(RdyAuth1Frame::decode(wire, cred) == RdyAuth1Status::Ok);
        RdyAuth1Frame::cleanse_memory(wire.data(), wire.size());
        return cred;
    };

    PreLaunchRequest req;
    req.app_id = 480u;
    req.expected_steam_id = kValidSteamId;
    req.platform = LP::Windows;
    req.host_arch = HostRuntimeArch::X86_64;
    req.target_arch = LA::X86_64;
    req.provider_root_dir = tmp.path.string();
    req.abi_maps = custom_maps;
    req.verify_provider_abi = true;
    req.require_credential = true;
    req.boundary.wine_boundary_selected = true;
    req.boundary.ipc_namespace = "ReadyNative-0123456789abcdef0123456789abcdef";
    req.boundary.wine_prefix_nonce = "abcdef0123456789abcdef0123456789";
    req.boundary.private_ip_override = "10.253.12.34";
    req.boundary.desktop_login_id = 55u;
    req.boundary.host_login_id = host_login;

    // 3a. Official Steam client fallback (EasyAntiCheat / publisher requirement) rejects isolated launch & cleanses secrets.
    {
        auto fallback_req = req;
        fallback_req.official_client_check.anti_cheat_report.providers.push_back("EasyAntiCheat");
        RdyAuth1Credential cred = make_cred();
        AbiProviderAdmission adm;
        bool seeded = false;
        const auto rep = HostCoordinator::prepare_launch(
            fallback_req, &cred, adm, [&](const RdyAuth1Credential&) { seeded = true; return true; });
        CHECK(rep.decision == HostLaunchDecision::FallbackOfficialSteamClient);
        CHECK(rep.reason_code == "protected_anti_cheat");
        CHECK(!seeded);
        CHECK(cred.owned_buffers_cleared());
        CHECK(!adm.is_open());
    }

    // 3b. Publisher explicit requirement fallback.
    {
        auto pub_req = req;
        pub_req.official_client_check.publisher_requires_official_client = true;
        RdyAuth1Credential cred = make_cred();
        AbiProviderAdmission adm;
        const auto rep = HostCoordinator::prepare_launch(pub_req, &cred, adm);
        CHECK(rep.decision == HostLaunchDecision::FallbackOfficialSteamClient);
        CHECK(rep.reason_code == "publisher_requires_official_client");
        CHECK(cred.owned_buffers_cleared());
    }

    // 3c. Architecture mismatch rejection cleanses secrets.
    {
        auto arch_req = req;
        arch_req.host_arch = HostRuntimeArch::X86;
        RdyAuth1Credential cred = make_cred();
        AbiProviderAdmission adm;
        const auto rep = HostCoordinator::prepare_launch(arch_req, &cred, adm);
        CHECK(rep.decision == HostLaunchDecision::Rejected);
        CHECK(rep.reason_code == "64bit_game_on_32bit_host");
        CHECK(cred.owned_buffers_cleared());
    }

    // 3d. Authorized launch admits ABI, hands off credential once, and cleanses secrets before returning.
    {
        RdyAuth1Credential cred = make_cred();
        AbiProviderAdmission adm;
        bool seeded_with_secrets = false;
        const auto rep = HostCoordinator::prepare_launch(
            req,
            &cred,
            adm,
            [&](const RdyAuth1Credential& live) {
                seeded_with_secrets = live.has_secrets() && (live.account_view() == "coord_user");
                return true;
            });
        CHECK(rep.decision == HostLaunchDecision::AuthorizedIsolatedHost);
        CHECK(rep.admitted_provider_bits == 64);
        CHECK(rep.secrets_zeroized_before_load);
        CHECK(seeded_with_secrets);
        CHECK(cred.owned_buffers_cleared());
        CHECK(adm.is_open());
        adm.close();
    }
}

TEST_CASE("Steam SDK peer context accepts only exact app and account framing") {
    std::array<uint8_t, 16> frame{};
    constexpr uint64_t fixture_account = 76561197960265729ULL;
    for (unsigned index = 0; index < 8; ++index) {
        frame[index] = static_cast<uint8_t>(fixture_account >> ((7u - index) * 8u));
    }
    frame[10] = 1;
    frame[11] = 224;
    frame[15] = 17;
    const auto context = game_integration::SdkPeerContext::decode(frame);
    REQUIRE(context);
    CHECK(context->steam_id == fixture_account);
    CHECK(context->app_id == 480);
    CHECK(context->host_pid == 17);
    CHECK_FALSE(game_integration::SdkPeerContext::decode(std::span<const uint8_t>(frame).first(15)));
    frame[15] = 0;
    CHECK_FALSE(game_integration::SdkPeerContext::decode(frame));
    frame[15] = 17;
    frame[0] = 0xff;
    CHECK_FALSE(game_integration::SdkPeerContext::decode(frame));
}

TEST_CASE("Steam worker publishes readiness only from fresh matching provider facts") {
    using namespace game_integration;
    WorkerLicenseAdmission gate(480);
    CHECK(gate.sample(true, true, true, true, true) == WorkerAdmission::Waiting);
    gate.ownership_result(480, 1);
    CHECK(gate.sample(true, true, true, true, true) == WorkerAdmission::Waiting);
    gate.ownership_requested();
    gate.ownership_result(481, 1);
    CHECK(gate.sample(true, true, true, true, true) == WorkerAdmission::Waiting);
    gate.ownership_result(480, 1);
    CHECK(gate.sample(true, true, true, true, true) == WorkerAdmission::Authorized);
    CHECK(gate.sample(true, true, true, true, false) == WorkerAdmission::Rejected);
    CHECK(gate.sample(true, true, true, true, true) == WorkerAdmission::Rejected);

    gate.begin_activation();
    CHECK(gate.sample(true, true, true, true, true) == WorkerAdmission::Waiting);
    gate.ownership_requested();
    gate.ownership_result(480, 15);
    gate.ownership_result(480, 1);
    CHECK(gate.sample(true, true, true, true, true) == WorkerAdmission::Rejected);

    gate.begin_activation();
    gate.ownership_requested();
    gate.ownership_result(480, 1);
    CHECK(gate.sample(true, false, true, true, true) == WorkerAdmission::Rejected);
    gate.begin_activation();
    CHECK(gate.sample(true, true, false, true, true) == WorkerAdmission::Rejected);
}

TEST_CASE("Steam cached credential selection preserves authorization and rejects malformed facts") {
    using namespace game_integration;
    CHECK(choose_cached_credential_path(true, false, 0, 0) == CachedCredentialPath::Fresh);
    CHECK(choose_cached_credential_path(false, true, 1, 1) == CachedCredentialPath::SelectedCache);
    CHECK(choose_cached_credential_path(false, true, 1, 0) == CachedCredentialPath::PreviouslyAdmittedCache);
    CHECK(choose_cached_credential_path(false, true, 0, 0) == CachedCredentialPath::Unavailable);
    CHECK(choose_cached_credential_path(false, false, 1, 1) == CachedCredentialPath::Invalid);
    CHECK(choose_cached_credential_path(false, true, 1, 2) == CachedCredentialPath::Invalid);
}

// SPDX-License-Identifier: GPL-3.0-only
#if defined(__linux__)

#include "HostPlatform.hpp"

#include "GameIntegration/GameSessionLease.hpp"
#include "GameIntegration/HostCoordinator.hpp"
#include "GameIntegration/LifelineMonitor.hpp"
#include "GameIntegration/ResidentControl.hpp"
#include "Linux/LinuxProcess.hpp"

#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdlib>

namespace readysteam::host {

bool HostPlatform::is_wine_runtime() noexcept {
    return false;
}

bool HostPlatform::is_appcontainer_process() noexcept {
    return false;
}

bool HostPlatform::prepare_worker_process() noexcept {
    ::signal(SIGPIPE, SIG_IGN);
    const pid_t ppid = ::getppid();
    (void)platform::linux_os::LinuxProcess::enable_parent_death_signal(SIGTERM, ppid);
    return true;
}

int HostPlatform::run_wine_lifeline_check(StatusWriter& status, void*) {
    int fd = -1;
    if (!game_integration::LifelineMonitor::resolve_env_fd(fd)) {
        const int stdin_fd = STDIN_FILENO;
        struct stat st{};
        if (::fstat(stdin_fd, &st) != 0 || !S_ISFIFO(st.st_mode)) {
            status.emit({
                {"stage", "wine_lifeline_observing"},
                {"readableAndInitiallyAlive", false},
                {"credentialsRead", false},
                {"valveLoaded", false},
            });
            return 4;
        }
        fd = stdin_fd;
    }

    game_integration::LifelineMonitor monitor;
    game_integration::LifelineConfig cfg;
    cfg.require_pipe = true;
    cfg.require_read_only = true;
    cfg.allow_resident_commands = false;
    cfg.take_ownership = false;
    cfg.poll_interval_ms = 10;

    if (!monitor.start_from_fd(fd, cfg)) {
        status.emit({
            {"stage", "wine_lifeline_observing"},
            {"readableAndInitiallyAlive", false},
            {"credentialsRead", false},
            {"valveLoaded", false},
        });
        return 4;
    }

    const bool early_eof = monitor.wait_for_eof(200);
    status.emit({
        {"stage", "wine_lifeline_observing"},
        {"readableAndInitiallyAlive", !early_eof},
        {"credentialsRead", false},
        {"valveLoaded", false},
    });
    if (early_eof) {
        monitor.stop();
        return 4;
    }

    const bool eof = monitor.wait_for_eof(8000);
    monitor.stop();
    status.emit({
        {"stage", "wine_lifeline_end"},
        {"parentEOFObserved", eof},
        {"credentialsRead", false},
        {"valveLoaded", false},
    });
    return eof ? 0 : 4;
}

int HostPlatform::run_native_provider_mode(
    std::string_view mode,
    std::string_view provider_root,
    const HostEnvironment& env,
    StatusWriter& status,
    game_integration::RdyAuth1Credential* credential) {
    // On Linux, ReadySteamHost serves the RDSM UDS worker contract (ReadyLinuxSteam).
    if (!env.ipc_socket_path.empty()) {
        if (credential != nullptr) {
            credential->clear_secrets();
        }
        return run_rdsm_ipc_worker(env.ipc_socket_path, status);
    }

    game_integration::PreLaunchRequest req;
    req.platform = content_provider::LaunchPlatform::Windows;
    req.host_arch = current_runtime_arch();
    req.target_arch = (req.host_arch == game_integration::HostRuntimeArch::Arm64)
        ? content_provider::LaunchArchitecture::Arm64
        : content_provider::LaunchArchitecture::X86_64;
    req.app_id = credential != nullptr ? credential->app_id() : 480u;
    req.expected_steam_id = credential != nullptr ? credential->steam_id() : 76561197960265729ULL;
    req.boundary.ipc_namespace = env.ipc_namespace;
    req.boundary.private_ip_override = env.private_ip_override;
    req.provider_root_dir = std::string(provider_root);
    req.verify_provider_abi = false;
    req.require_credential = (credential != nullptr);

    game_integration::AbiProviderAdmission admission;
    const auto report = game_integration::HostCoordinator::prepare_launch(req, credential, admission);
    if (report.decision != game_integration::HostLaunchDecision::AuthorizedIsolatedHost) {
        status.emit({
            {"stage", "worker_setup_failure"},
            {"phase", "coordinator"},
            {"errorKind", "abi"},
            {"reason", report.reason_code},
            {"credentialsCleared", report.secrets_zeroized_before_load},
        });
        return 4;
    }

    status.emit({
        {"stage", "linux_host_ready"},
        {"mode", std::string(mode)},
        {"lkdOrFex", platform::linux_os::LinuxProcess::is_lkd_or_fex_environment()},
        {"credentialsCleared", report.secrets_zeroized_before_load},
    });
    return 0;
}

} // namespace readysteam::host

#endif // __linux__

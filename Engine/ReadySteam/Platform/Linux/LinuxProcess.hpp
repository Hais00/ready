// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <csignal>
#include <span>
#include <string_view>
#include <sys/types.h>

namespace readysteam::platform::linux_os {

// LKD / Voile process-family compatibility notes:
// - ReadySteamHost and Linux child workers MUST NOT assume systemd, D-Bus, or a
//   desktop session manager inside Lima / Debian LKD / Voile / FEX containers.
// - All socket/pipe FDs must carry FD_CLOEXEC / O_CLOEXEC so unrelated FDs (including
//   inherited Vulkan/KMS/LKD sync FDs) are never leaked into unintended children.
// - Child processes must call enable_parent_death_signal(SIGTERM, expected_ppid)
//   immediately after fork() (before exec()) to avoid orphan workers if the host dies.
// - Wine + FEX process trees may re-parent sub-processes under wineserver; keep
//   IPC endpoints scoped per-profile under a private 0700 directory and verify SO_PEERCRED.
class LinuxProcess final {
public:
    // Configures prctl(PR_SET_PDEATHSIG, sig) and verifies getppid() == expected_ppid
    // (when expected_ppid > 0) to prevent the fork()-to-prctl() orphan race.
    static bool enable_parent_death_signal(int sig = SIGTERM, pid_t expected_ppid = -1) noexcept;

    // Sets or clears FD_CLOEXEC on a file descriptor.
    static bool set_cloexec(int fd, bool enabled) noexcept;

    // Closes all file descriptors >= min_fd except those listed in keep_fds.
    // Safe to call in a child process after fork() before exec().
    static void close_fds_except(int min_fd, std::span<const int> keep_fds) noexcept;

    // Detects whether the current process is executing under LKD / Voile / FEX markers.
    static bool is_lkd_or_fex_environment() noexcept;

    // Returns concise compatibility notes for diagnostics/logging.
    static std::string_view lkd_voile_compatibility_notes() noexcept;
};

} // namespace readysteam::platform::linux_os

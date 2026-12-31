// SPDX-License-Identifier: GPL-3.0-only
#include "Linux/LinuxProcess.hpp"

#include <algorithm>
#include <cstdlib>

#if defined(__linux__)
#  include <dirent.h>
#  include <fcntl.h>
#  include <sys/prctl.h>
#  include <unistd.h>
#endif

namespace readysteam::platform::linux_os {

bool LinuxProcess::enable_parent_death_signal(int sig, pid_t expected_ppid) noexcept {
#if defined(__linux__)
    if (::prctl(PR_SET_PDEATHSIG, sig) != 0) {
        return false;
    }
    if (expected_ppid > 0 && ::getppid() != expected_ppid) {
        return false;
    }
    return true;
#else
    (void)sig;
    (void)expected_ppid;
    return false;
#endif
}

bool LinuxProcess::set_cloexec(int fd, bool enabled) noexcept {
#if defined(__linux__)
    if (fd < 0) {
        return false;
    }
    const int flags = ::fcntl(fd, F_GETFD);
    if (flags < 0) {
        return false;
    }
    const int next_flags = enabled ? (flags | FD_CLOEXEC) : (flags & ~FD_CLOEXEC);
    return ::fcntl(fd, F_SETFD, next_flags) == 0;
#else
    (void)fd;
    (void)enabled;
    return false;
#endif
}

void LinuxProcess::close_fds_except(int min_fd, std::span<const int> keep_fds) noexcept {
#if defined(__linux__)
    const int floor_fd = std::max(0, min_fd);
    auto should_keep = [&](int fd) noexcept {
        for (int k : keep_fds) {
            if (k == fd) {
                return true;
            }
        }
        return false;
    };

    DIR* dir = ::opendir("/proc/self/fd");
    if (dir) {
        const int dir_fd = ::dirfd(dir);
        struct dirent* ent = nullptr;
        while ((ent = ::readdir(dir)) != nullptr) {
            if (ent->d_name[0] == '.') {
                continue;
            }
            char* endptr = nullptr;
            const long parsed = std::strtol(ent->d_name, &endptr, 10);
            if (!endptr || *endptr != '\0' || parsed < floor_fd) {
                continue;
            }
            const int fd = static_cast<int>(parsed);
            if (fd == dir_fd || should_keep(fd)) {
                continue;
            }
            ::close(fd);
        }
        ::closedir(dir);
        return;
    }

    long max_fd = ::sysconf(_SC_OPEN_MAX);
    if (max_fd <= 0 || max_fd > 65536) {
        max_fd = 4096;
    }
    for (int fd = floor_fd; fd < static_cast<int>(max_fd); ++fd) {
        if (!should_keep(fd)) {
            ::close(fd);
        }
    }
#else
    (void)min_fd;
    (void)keep_fds;
#endif
}

bool LinuxProcess::is_lkd_or_fex_environment() noexcept {
#if defined(__linux__)
    const char* lkd = std::getenv("READY_LKD");
    if (lkd && lkd[0] != '\0' && lkd[0] != '0') {
        return true;
    }
    const char* voile = std::getenv("VOILE_SOCKET");
    if (voile && voile[0] != '\0') {
        return true;
    }
    const char* fex = std::getenv("FEX_APP_CONFIG");
    if (fex && fex[0] != '\0') {
        return true;
    }
    const char* fex_root = std::getenv("FEX_ROOTFS");
    if (fex_root && fex_root[0] != '\0') {
        return true;
    }
#endif
    return false;
}

std::string_view LinuxProcess::lkd_voile_compatibility_notes() noexcept {
    return "LKD/Voile/FEX Linux worker rules: no systemd/D-Bus dependency; "
           "PR_SET_PDEATHSIG(SIGTERM) with ppid check; FD_CLOEXEC on all IPC/transport FDs; "
           "SO_PEERCRED uid==geteuid() enforcement on AF_UNIX sockets.";
}

} // namespace readysteam::platform::linux_os

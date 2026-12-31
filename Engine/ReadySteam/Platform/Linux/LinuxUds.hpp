// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <sys/types.h>

namespace readysteam::platform::linux_os {

struct UdsPeerCredentials {
    pid_t pid{-1};
    uid_t uid{static_cast<uid_t>(-1)};
    gid_t gid{static_cast<gid_t>(-1)};
};

class LinuxUds final {
public:
    static constexpr size_t kMaxSocketPathBytes = 107;

    static bool set_cloexec(int fd) noexcept;
    static bool set_nonblocking(int fd, bool nonblocking) noexcept;

    static bool create_socketpair(int out_fds[2]) noexcept;

    static bool get_peer_credentials(int fd, UdsPeerCredentials& out_creds) noexcept;
    static bool verify_peer_same_uid(int fd) noexcept;

    // Creates, binds (unlinking any pre-existing socket inode), chmods, and listens on AF_UNIX
    // using SOCK_CLOEXEC.
    static int listen_socket(const std::string& path, int backlog = 16, mode_t mode = 0600) noexcept;

    // Accepts a client connection with SOCK_CLOEXEC via accept4.
    // If require_same_uid is true, verifies SO_PEERCRED uid == geteuid().
    static int accept_client(
        int listen_fd,
        bool require_same_uid = true,
        UdsPeerCredentials* out_creds = nullptr) noexcept;

    // Connects to an AF_UNIX server socket with SOCK_CLOEXEC.
    static int connect_socket(const std::string& path, bool require_same_uid = true) noexcept;

    // Passes an open file descriptor across an AF_UNIX socket using SCM_RIGHTS.
    static bool send_fd(int sock_fd, int fd_to_send, uint8_t tag_byte = 0x52) noexcept;

    // Receives an open file descriptor across an AF_UNIX socket using SCM_RIGHTS + MSG_CMSG_CLOEXEC.
    static bool recv_fd(int sock_fd, int& out_fd, uint8_t* out_tag_byte = nullptr) noexcept;

    static void close_fd(int& fd) noexcept;
};

} // namespace readysteam::platform::linux_os

// SPDX-License-Identifier: GPL-3.0-only
#include "Linux/LinuxUds.hpp"

#include <cerrno>
#include <cstring>

#if defined(__linux__)
#  include <fcntl.h>
#  include <sys/socket.h>
#  include <sys/stat.h>
#  include <sys/un.h>
#  include <unistd.h>
#endif

namespace readysteam::platform::linux_os {

bool LinuxUds::set_cloexec(int fd) noexcept {
#if defined(__linux__)
    if (fd < 0) {
        return false;
    }
    const int flags = ::fcntl(fd, F_GETFD);
    if (flags < 0) {
        return false;
    }
    return ::fcntl(fd, F_SETFD, flags | FD_CLOEXEC) == 0;
#else
    (void)fd;
    return false;
#endif
}

bool LinuxUds::set_nonblocking(int fd, bool nonblocking) noexcept {
#if defined(__linux__)
    if (fd < 0) {
        return false;
    }
    const int flags = ::fcntl(fd, F_GETFL);
    if (flags < 0) {
        return false;
    }
    const int next_flags = nonblocking ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK);
    return ::fcntl(fd, F_SETFL, next_flags) == 0;
#else
    (void)fd;
    (void)nonblocking;
    return false;
#endif
}

bool LinuxUds::create_socketpair(int out_fds[2]) noexcept {
    if (!out_fds) {
        return false;
    }
    out_fds[0] = -1;
    out_fds[1] = -1;
#if defined(__linux__)
    int fds[2]{-1, -1};
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds) != 0) {
        return false;
    }
    out_fds[0] = fds[0];
    out_fds[1] = fds[1];
    return true;
#else
    return false;
#endif
}

bool LinuxUds::get_peer_credentials(int fd, UdsPeerCredentials& out_creds) noexcept {
#if defined(__linux__)
    if (fd < 0) {
        return false;
    }
    struct ucred cred{};
    socklen_t len = sizeof(cred);
    if (::getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0 || len != sizeof(cred)) {
        return false;
    }
    out_creds.pid = cred.pid;
    out_creds.uid = cred.uid;
    out_creds.gid = cred.gid;
    return true;
#else
    (void)fd;
    (void)out_creds;
    return false;
#endif
}

bool LinuxUds::verify_peer_same_uid(int fd) noexcept {
#if defined(__linux__)
    UdsPeerCredentials creds;
    if (!get_peer_credentials(fd, creds)) {
        return false;
    }
    return creds.uid == ::geteuid();
#else
    (void)fd;
    return false;
#endif
}

int LinuxUds::listen_socket(const std::string& path, int backlog, mode_t mode) noexcept {
#if defined(__linux__)
    if (path.empty() || path.size() >= sizeof(sockaddr_un::sun_path)) {
        return -1;
    }

    struct stat st{};
    if (::lstat(path.c_str(), &st) == 0) {
        if (!S_ISSOCK(st.st_mode)) {
            return -1;
        }
        if (::unlink(path.c_str()) != 0) {
            return -1;
        }
    } else if (errno != ENOENT) {
        return -1;
    }

    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return -1;
    }

    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, path.data(), path.size());
    addr.sun_path[path.size()] = '\0';

    if (::bind(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return -1;
    }

    if (::chmod(path.c_str(), mode) != 0) {
        ::close(fd);
        ::unlink(path.c_str());
        return -1;
    }

    if (::listen(fd, backlog > 0 ? backlog : 16) != 0) {
        ::close(fd);
        ::unlink(path.c_str());
        return -1;
    }

    return fd;
#else
    (void)path;
    (void)backlog;
    (void)mode;
    return -1;
#endif
}

int LinuxUds::accept_client(int listen_fd, bool require_same_uid, UdsPeerCredentials* out_creds) noexcept {
#if defined(__linux__)
    if (listen_fd < 0) {
        return -1;
    }

    int client_fd = -1;
    while (true) {
        client_fd = ::accept4(listen_fd, nullptr, nullptr, SOCK_CLOEXEC);
        if (client_fd >= 0) {
            break;
        }
        if (errno == EINTR) {
            continue;
        }
        return -1;
    }

    UdsPeerCredentials creds;
    if (!get_peer_credentials(client_fd, creds)) {
        if (require_same_uid) {
            ::close(client_fd);
            return -1;
        }
    } else {
        if (out_creds) {
            *out_creds = creds;
        }
        if (require_same_uid && creds.uid != ::geteuid()) {
            ::close(client_fd);
            return -1;
        }
    }

    return client_fd;
#else
    (void)listen_fd;
    (void)require_same_uid;
    (void)out_creds;
    return -1;
#endif
}

int LinuxUds::connect_socket(const std::string& path, bool require_same_uid) noexcept {
#if defined(__linux__)
    if (path.empty() || path.size() >= sizeof(sockaddr_un::sun_path)) {
        return -1;
    }

    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return -1;
    }

    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, path.data(), path.size());
    addr.sun_path[path.size()] = '\0';

    while (::connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
        if (errno == EINTR) {
            continue;
        }
        ::close(fd);
        return -1;
    }

    if (require_same_uid && !verify_peer_same_uid(fd)) {
        ::close(fd);
        return -1;
    }

    return fd;
#else
    (void)path;
    (void)require_same_uid;
    return -1;
#endif
}

bool LinuxUds::send_fd(int sock_fd, int fd_to_send, uint8_t tag_byte) noexcept {
#if defined(__linux__)
    if (sock_fd < 0 || fd_to_send < 0) {
        return false;
    }

    uint8_t byte = tag_byte;
    struct iovec iov{};
    iov.iov_base = &byte;
    iov.iov_len = sizeof(byte);

    alignas(struct cmsghdr) char cmsg_buf[CMSG_SPACE(sizeof(int))]{};
    struct msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cmsg_buf;
    msg.msg_controllen = sizeof(cmsg_buf);

    struct cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(sizeof(int));
    std::memcpy(CMSG_DATA(cmsg), &fd_to_send, sizeof(int));

    while (true) {
        const ssize_t sent = ::sendmsg(sock_fd, &msg, MSG_NOSIGNAL);
        if (sent == static_cast<ssize_t>(sizeof(byte))) {
            return true;
        }
        if (sent < 0 && errno == EINTR) {
            continue;
        }
        return false;
    }
#else
    (void)sock_fd;
    (void)fd_to_send;
    (void)tag_byte;
    return false;
#endif
}

bool LinuxUds::recv_fd(int sock_fd, int& out_fd, uint8_t* out_tag_byte) noexcept {
    out_fd = -1;
#if defined(__linux__)
    if (sock_fd < 0) {
        return false;
    }

    uint8_t byte = 0;
    struct iovec iov{};
    iov.iov_base = &byte;
    iov.iov_len = sizeof(byte);

    alignas(struct cmsghdr) char cmsg_buf[CMSG_SPACE(sizeof(int))]{};
    struct msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cmsg_buf;
    msg.msg_controllen = sizeof(cmsg_buf);

    ssize_t recvd = -1;
    while (true) {
        recvd = ::recvmsg(sock_fd, &msg, MSG_CMSG_CLOEXEC);
        if (recvd >= 0) {
            break;
        }
        if (errno == EINTR) {
            continue;
        }
        return false;
    }
    if (recvd != static_cast<ssize_t>(sizeof(byte))) {
        return false;
    }
    if ((msg.msg_flags & MSG_CTRUNC) != 0) {
        return false;
    }

    int received_fd = -1;
    for (struct cmsghdr* cmsg = CMSG_FIRSTHDR(&msg); cmsg != nullptr; cmsg = CMSG_NXTHDR(&msg, cmsg)) {
        if (cmsg->cmsg_level == SOL_SOCKET &&
            cmsg->cmsg_type == SCM_RIGHTS &&
            cmsg->cmsg_len >= CMSG_LEN(sizeof(int))) {
            std::memcpy(&received_fd, CMSG_DATA(cmsg), sizeof(int));
            break;
        }
    }
    if (received_fd < 0) {
        return false;
    }
    if (!set_cloexec(received_fd)) {
        ::close(received_fd);
        return false;
    }

    if (out_tag_byte) {
        *out_tag_byte = byte;
    }
    out_fd = received_fd;
    return true;
#else
    (void)sock_fd;
    (void)out_tag_byte;
    return false;
#endif
}

void LinuxUds::close_fd(int& fd) noexcept {
#if defined(__linux__)
    if (fd >= 0) {
        ::close(fd);
        fd = -1;
    }
#else
    fd = -1;
#endif
}

} // namespace readysteam::platform::linux_os

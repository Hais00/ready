/* SPDX-License-Identifier: GPL-3.0-only */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

static int receive_packet(int fd, const char *expected, pid_t pid)
{
    struct pollfd ready = { .fd = fd, .events = POLLIN };
    char bytes[16];
    struct iovec payload = { .iov_base = bytes, .iov_len = sizeof(bytes) };
    union { struct cmsghdr align; char data[CMSG_SPACE(sizeof(struct ucred))]; } controls;
    struct msghdr message = {
        .msg_iov = &payload, .msg_iovlen = 1, .msg_control = controls.data, .msg_controllen = sizeof(controls.data)
    };
    if (poll(&ready, 1, 2000) <= 0) return 0;
    const ssize_t count = recvmsg(fd, &message, MSG_DONTWAIT);
    if (count != (ssize_t)strlen(expected) || memcmp(bytes, expected, (size_t)count)
        || (message.msg_flags & (MSG_TRUNC | MSG_CTRUNC))) return 0;
    for (struct cmsghdr *header = CMSG_FIRSTHDR(&message); header; header = CMSG_NXTHDR(&message, header)) {
        if (header->cmsg_level != SOL_SOCKET || header->cmsg_type != SCM_CREDENTIALS
            || header->cmsg_len != CMSG_LEN(sizeof(struct ucred))) continue;
        struct ucred actual;
        memcpy(&actual, CMSG_DATA(header), sizeof(actual));
        return actual.pid == pid && actual.uid == getuid() && actual.gid == getgid();
    }
    return 0;
}

int main(void)
{
    int peer[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, peer)) {
        printf("seqpacket socketpair_errno=%d\n", errno);
        return 1;
    }
    int type = 0;
    socklen_t length = sizeof(type);
    const int kind = !getsockopt(peer[0], SOL_SOCKET, SO_TYPE, &type, &length) && type == SOCK_SEQPACKET;
    int enabled = 1;
    if (setsockopt(peer[0], SOL_SOCKET, SO_PASSCRED, &enabled, sizeof(enabled))) {
        printf("seqpacket passcred_errno=%d\n", errno);
        return 1;
    }
    const pid_t child = fork();
    if (child < 0) return 2;
    if (!child) {
        close(peer[0]);
        const int sent = send(peer[1], "one", 3, 0) == 3 && send(peer[1], "next", 4, 0) == 4;
        close(peer[1]);
        _exit(sent ? 0 : 1);
    }
    close(peer[1]);
    const int first = receive_packet(peer[0], "one", child);
    const int second = receive_packet(peer[0], "next", child);
    close(peer[0]);
    int status;
    const int completed = waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0;
    printf("seqpacket type=%d first_verified_sender=%d second_verified_sender=%d child=%d\n",
           kind, first, second, completed);
    return !(kind && first && second && completed);
}

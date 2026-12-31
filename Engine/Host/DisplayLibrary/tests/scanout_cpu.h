// SPDX-License-Identifier: GPL-3.0-only
// The offline stand-in for the shared owner's scanout requests. The image is
// memory that both processes map, with the same broker behind it.
#pragma once
#include "Pages.h"
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

enum { CPU_OPEN = 1, CPU_ADD, CPU_SHOW, CPU_END, CPU_COMPOSE, CPU_TAKE, CPU_LEND, CPU_CONFIGURE, CPU_WATCH, CPU_RELEASE,
       CPU_PAGE_TAKE, CPU_PAGE_LEND, CPU_PAGE_LEAVE };
typedef struct {
    uint32_t op, epoch, buffer, value; /* OPEN: the rank, COMPOSE: on, LEND: the form */
    uint64_t serial, bytes;
    RKScanoutImage image;
    uint32_t mode[3], spare;
    uint64_t stream; /* PAGE */
} CPUAsk;
typedef struct {
    int32_t status;
    uint32_t buffer;
    ReadyScanoutMode mode;
    ReadyScanoutPicture picture;
    RKScanoutImage image;
    ReadyScanoutShown shown;
    ReadyPagePicture page;
} CPUAnswer;

static inline bool cpu_send(int socket, const void *data, size_t size, int fd)
{
    struct iovec piece = {(void *)data, size};
    union { struct cmsghdr header; char bytes[CMSG_SPACE(sizeof(int))]; } control = {};
    struct msghdr message = {};
    message.msg_iov = &piece;
    message.msg_iovlen = 1;
    if (fd >= 0) {
        message.msg_control = &control;
        message.msg_controllen = sizeof(control);
        struct cmsghdr *h = CMSG_FIRSTHDR(&message);
        h->cmsg_len = CMSG_LEN(sizeof(fd));
        h->cmsg_level = SOL_SOCKET;
        h->cmsg_type = SCM_RIGHTS;
        memcpy(CMSG_DATA(h), &fd, sizeof(fd));
    }
    return sendmsg(socket, &message, 0) == (ssize_t)size;
}

static inline bool cpu_receive(int socket, void *data, size_t size, int *fd)
{
    struct iovec piece = {data, size};
    union { struct cmsghdr header; char bytes[CMSG_SPACE(sizeof(int))]; } control = {};
    struct msghdr message = {};
    message.msg_iov = &piece;
    message.msg_iovlen = 1;
    message.msg_control = &control;
    message.msg_controllen = sizeof(control);
    *fd = -1;
    if (recvmsg(socket, &message, MSG_WAITALL) != (ssize_t)size) return false;
    struct cmsghdr *h = CMSG_FIRSTHDR(&message);
    if (h && h->cmsg_type == SCM_RIGHTS) memcpy(fd, CMSG_DATA(h), sizeof(*fd));
    return true;
}

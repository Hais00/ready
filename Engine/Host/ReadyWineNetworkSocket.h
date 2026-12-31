// SPDX-License-Identifier: GPL-3.0-only OR LGPL-2.1-or-later
#pragma once

// Host-only policy for the socket calls made by Wine and LKD. No guest
// address, interface index or filename is accepted as a policy update.
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

// The SDK exposes the RFC 3542 constant only when a client opts in before
// including its headers. Clang modules may import those headers first.
#ifdef IPV6_PKTINFO
#define READY_IPV6_PKTINFO IPV6_PKTINFO
#else
#define READY_IPV6_PKTINFO 46
#endif

#define READY_WINE_NETWORK_ENV "READY_WINE_NETWORK_POLICY"
#define READY_WINE_NETWORK_AUTO 0U
#define READY_WINE_NETWORK_DOWN UINT32_MAX

struct ReadyWineNetworkPage {
    uint32_t version;
    _Atomic(uint32_t) index;
};
#define READY_WINE_NETWORK_VERSION 1U
_Static_assert(ATOMIC_INT_LOCK_FREE == 2, "The interface index must be atomic across processes");

static pthread_once_t ready_network_once = PTHREAD_ONCE_INIT;
static const struct ReadyWineNetworkPage *ready_network_page;
static uint32_t ready_network_without_page = READY_WINE_NETWORK_AUTO;

static void ready_network_open(void)
{
    const char *path = getenv(READY_WINE_NETWORK_ENV);
    struct stat st;
    int fd;
    if (!path) return;
    ready_network_without_page = READY_WINE_NETWORK_DOWN;
    if (path[0] != '/') return;
    fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return;
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_uid == geteuid() &&
        !(st.st_mode & 0077) && st.st_size == sizeof(struct ReadyWineNetworkPage)) {
        const struct ReadyWineNetworkPage *page = mmap(NULL, sizeof(*page), PROT_READ, MAP_SHARED, fd, 0);
        if (page != MAP_FAILED) {
            if (page->version == READY_WINE_NETWORK_VERSION) ready_network_page = page;
            else munmap((void *)page, sizeof(*page));
        }
    }
    close(fd);
}

static inline uint32_t ready_network_index(void)
{
    pthread_once(&ready_network_once, ready_network_open);
    return ready_network_page ? atomic_load_explicit(&ready_network_page->index, memory_order_acquire)
                              : ready_network_without_page;
}

// Loopback is also how some games talk to their launchers and services.
static inline int ready_network_family(const struct sockaddr *address, socklen_t length)
{
    if (!address || length < offsetof(struct sockaddr, sa_data)) return AF_UNSPEC;
    if (address->sa_family == AF_INET && length >= sizeof(struct sockaddr_in)) {
        struct sockaddr_in addr;
        memcpy(&addr, address, sizeof(addr));
        return (ntohl(addr.sin_addr.s_addr) >> 24) == 127 ? AF_UNSPEC : AF_INET;
    }
    if (address->sa_family == AF_INET6 && length >= sizeof(struct sockaddr_in6)) {
        struct sockaddr_in6 addr;
        memcpy(&addr, address, sizeof(addr));
        if (IN6_IS_ADDR_LOOPBACK(&addr.sin6_addr) ||
            (IN6_IS_ADDR_V4MAPPED(&addr.sin6_addr) && addr.sin6_addr.s6_addr[12] == 127)) return AF_UNSPEC;
        return AF_INET6;
    }
    return AF_UNSPEC;
}

static inline int ready_network_allowed(const struct sockaddr *address, int family, uint32_t index)
{
    if (index == READY_WINE_NETWORK_DOWN) { errno = ENETDOWN; return 0; }
    if (family == AF_INET6) {
        struct sockaddr_in6 addr;
        memcpy(&addr, address, sizeof(addr));
        if (addr.sin6_scope_id && addr.sin6_scope_id != index) { errno = ENETUNREACH; return 0; }
    }
    return 1;
}

static inline int ready_wine_network_connect(int fd, const struct sockaddr *address, socklen_t length)
{
    int family = ready_network_family(address, length);
    uint32_t index, previous;
    socklen_t size = sizeof(previous);
    int level, option, result, error;

    if (family == AF_UNSPEC) return connect(fd, address, length);
    index = ready_network_index();
    if (index == READY_WINE_NETWORK_AUTO) return connect(fd, address, length);
    if (!ready_network_allowed(address, family, index)) return -1;

    level = family == AF_INET6 ? IPPROTO_IPV6 : IPPROTO_IP;
    option = family == AF_INET6 ? IPV6_BOUND_IF : IP_BOUND_IF;
    if (getsockopt(fd, level, option, &previous, &size) < 0 ||
        setsockopt(fd, level, option, &index, sizeof(index)) < 0) return -1;

    result = connect(fd, address, length);
    error = errno;
    if (result < 0 && error != EINPROGRESS && error != EALREADY && error != EINTR)
        (void)setsockopt(fd, level, option, &previous, sizeof(previous));
    errno = error;
    return result;
}

// Put the chosen scope in each unconnected datagram. This does not mutate
// the socket or race with another sender using the same fd. Preserve the
// caller's traffic class and other ancillary data.
static inline ssize_t ready_wine_network_sendmsg(int fd, const struct msghdr *message, int flags)
{
    union { struct cmsghdr align; char bytes[128]; } stack;
    struct msghdr copy;
    struct cmsghdr *scope;
    const struct sockaddr *address;
    size_t payload, scope_size, original_size, total;
    char *control;
    int family, level, type, error;
    uint32_t index;
    ssize_t result = -1;

    if (!message) return sendmsg(fd, message, flags);
    address = message->msg_name;
    family = ready_network_family(address, message->msg_namelen);
    if (family == AF_UNSPEC) return sendmsg(fd, message, flags);
    index = ready_network_index();
    if (index == READY_WINE_NETWORK_AUTO) return sendmsg(fd, message, flags);
    if (!ready_network_allowed(address, family, index)) return -1;

    if (family == AF_INET6) {
        struct sockaddr_in6 addr;
        memcpy(&addr, address, sizeof(addr));
        if (IN6_IS_ADDR_V4MAPPED(&addr.sin6_addr)) family = AF_INET;
    }
    level = family == AF_INET6 ? IPPROTO_IPV6 : IPPROTO_IP;
    type = family == AF_INET6 ? READY_IPV6_PKTINFO : IP_PKTINFO;
    payload = family == AF_INET6 ? sizeof(struct in6_pktinfo) : sizeof(struct in_pktinfo);
    scope_size = CMSG_SPACE(payload);
    original_size = message->msg_controllen;
    if (original_size > 65536 || (original_size && !message->msg_control)) { errno = EINVAL; return -1; }

    total = scope_size + original_size;
    control = total > sizeof(stack.bytes) ? malloc(total) : stack.bytes;
    if (!control) { errno = ENOMEM; return -1; }
    copy = *message;
    copy.msg_control = control;
    if (original_size) {
        // A caller can supply a source address. Replace just its interface
        // index, so a second scope cannot override the user's selection.
        int has_scope = 0;
        memcpy(control, message->msg_control, original_size);
        for (size_t offset = 0; offset < original_size;) {
            struct cmsghdr *item = (struct cmsghdr *)(control + offset);
            if (original_size - offset < sizeof(*item) || item->cmsg_len < CMSG_LEN(0) ||
                item->cmsg_len > original_size - offset) { errno = EINVAL; goto done; }
            if (item->cmsg_level == level && (item->cmsg_type == type ||
                (family == AF_INET6 && item->cmsg_type == IPV6_2292PKTINFO))) {
                if (item->cmsg_len != CMSG_LEN(payload)) { errno = EINVAL; goto done; }
                if (family == AF_INET6) {
                    struct in6_pktinfo info;
                    memcpy(&info, CMSG_DATA(item), sizeof(info));
                    info.ipi6_ifindex = index;
                    memcpy(CMSG_DATA(item), &info, sizeof(info));
                } else {
                    struct in_pktinfo info;
                    memcpy(&info, CMSG_DATA(item), sizeof(info));
                    info.ipi_ifindex = index;
                    memcpy(CMSG_DATA(item), &info, sizeof(info));
                }
                // Validate and update every matching message.
                has_scope = 1;
            }
            offset += CMSG_SPACE(item->cmsg_len - CMSG_LEN(0));
        }
        if (has_scope) { result = sendmsg(fd, &copy, flags); goto done; }
        memmove(control + scope_size, control, original_size);
    }
    memset(control, 0, scope_size);
    scope = (struct cmsghdr *)control;
    scope->cmsg_level = level;
    scope->cmsg_type = type;
    scope->cmsg_len = CMSG_LEN(payload);
    if (family == AF_INET6) {
        const struct in6_pktinfo info = { .ipi6_ifindex = index };
        memcpy(CMSG_DATA(scope), &info, sizeof(info));
    } else {
        const struct in_pktinfo info = { .ipi_ifindex = index };
        memcpy(CMSG_DATA(scope), &info, sizeof(info));
    }
    copy.msg_controllen = (socklen_t)total;
    result = sendmsg(fd, &copy, flags);
done:
    error = errno;
    if (control != stack.bytes) free(control);
    errno = error;
    return result;
}

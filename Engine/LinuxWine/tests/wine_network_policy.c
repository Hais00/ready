// SPDX-License-Identifier: GPL-3.0-only
// Test the shared host routing code without sending anything off the Mac.
#define __APPLE_USE_RFC_3542 1
#include <assert.h>
#include <net/if.h>
#include <netinet/in.h>
#include <signal.h>
#include <stddef.h>
#include <sys/socket.h>
#include <sys/wait.h>

static int fixture_connect(int fd, const struct sockaddr *, socklen_t);
static ssize_t fixture_sendmsg(int fd, const struct msghdr *, int);
#define connect fixture_connect
#define sendmsg fixture_sendmsg
#include "../../Host/ReadyWineNetworkSocket.h"
#undef connect
#undef sendmsg
#include "ReadyWineNetwork.h"

static uint32_t expected_scope;
static unsigned outbound;

static int fixture_connect(int fd, const struct sockaddr *addr, socklen_t len)
{
    int family = ready_network_family(addr, len);
    if (family == AF_UNSPEC) return connect(fd, addr, len);
    uint32_t index = 0;
    socklen_t size = sizeof(index);
    assert(getsockopt(fd, family == AF_INET6 ? IPPROTO_IPV6 : IPPROTO_IP,
        family == AF_INET6 ? IPV6_BOUND_IF : IP_BOUND_IF, &index, &size) == 0);
    assert(index == expected_scope);
    outbound++;
    errno = EINPROGRESS;
    return -1;
}

static ssize_t fixture_sendmsg(int fd, const struct msghdr *msg, int flags)
{
    if (ready_network_family(msg->msg_name, msg->msg_namelen) == AF_UNSPEC)
        return sendmsg(fd, msg, flags);
    const struct cmsghdr *scope = CMSG_FIRSTHDR(msg);
    if (expected_scope) {
        assert(scope);
        if (scope->cmsg_type == IP_PKTINFO && scope->cmsg_level == IPPROTO_IP) {
            struct in_pktinfo info;
            memcpy(&info, CMSG_DATA(scope), sizeof(info));
            assert(info.ipi_ifindex == expected_scope);
        } else {
            assert(scope->cmsg_type == IPV6_PKTINFO && scope->cmsg_level == IPPROTO_IPV6);
            struct in6_pktinfo info;
            memcpy(&info, CMSG_DATA(scope), sizeof(info));
            assert(info.ipi6_ifindex == expected_scope);
        }
    } else assert(!scope);
    outbound++;
    return 1;
}

static void probe(unsigned setting)
{
    const struct sockaddr_in outside4 = {
        .sin_len = sizeof(outside4), .sin_family = AF_INET,
        .sin_port = htons(9), .sin_addr.s_addr = htonl(0xc0000201)
    };
    struct sockaddr_in6 outside6 = {
        .sin6_len = sizeof(outside6), .sin6_family = AF_INET6, .sin6_port = htons(9)
    };
    outside6.sin6_addr.s6_addr[0] = 0x20;
    outside6.sin6_addr.s6_addr[1] = 0x01;
    outside6.sin6_addr.s6_addr[2] = 0x0d;
    outside6.sin6_addr.s6_addr[3] = 0xb8;
    outside6.sin6_addr.s6_addr[15] = 1;
    const struct sockaddr *addresses[] = {(const struct sockaddr *)&outside4, (const struct sockaddr *)&outside6};
    const socklen_t lengths[] = {sizeof(outside4), sizeof(outside6)};
    expected_scope = setting;
    for (unsigned i = 0; i < 2; i++) {
        const int stream = socket(addresses[i]->sa_family, SOCK_STREAM, 0);
        const int datagram = socket(addresses[i]->sa_family, SOCK_DGRAM, 0);
        assert(stream >= 0 && datagram >= 0);
        unsigned before = outbound;
        assert(ready_wine_network_connect(stream, addresses[i], lengths[i]) == -1);
        assert(errno == (setting == READY_WINE_NETWORK_DOWN ? ENETDOWN : EINPROGRESS));
        char byte = 'A';
        struct iovec iov = { .iov_base = &byte, .iov_len = 1 };
        struct msghdr message = {
            .msg_name = (void *)addresses[i], .msg_namelen = lengths[i], .msg_iov = &iov, .msg_iovlen = 1
        };
        ssize_t sent = ready_wine_network_sendmsg(datagram, &message, 0);
        if (setting == READY_WINE_NETWORK_DOWN) {
            assert(sent == -1 && errno == ENETDOWN && outbound == before);
        } else assert(sent == 1 && outbound == before + 2);
        close(stream);
        close(datagram);
    }

    // A real loopback TCP connection, even if the selected interface is
    // unavailable, uses the kernel's ordinary local route.
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    int client = socket(AF_INET, SOCK_STREAM, 0);
    assert(listener >= 0 && client >= 0);
    struct sockaddr_in loop = {
        .sin_len = sizeof(loop), .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)
    };
    assert(bind(listener, (const struct sockaddr *)&loop, sizeof(loop)) == 0 && listen(listener, 1) == 0);
    socklen_t len = sizeof(loop);
    assert(getsockname(listener, (struct sockaddr *)&loop, &len) == 0);
    assert(ready_wine_network_connect(client, (const struct sockaddr *)&loop, len) == 0);
    close(client);
    close(listener);
}

// Fresh process. Map once, then observe each edit without reopening the
// policy file or restarting Wine.
int main(int argc, char **argv)
{
    alarm(10);
    assert(argc == 2);
    const uint32_t local = if_nametoindex("lo0");
    assert(local != 0 && setenv(READY_WINE_NETWORK_ENV, argv[1], 1) == 0);
    ReadyWineNetworkPage *page = ReadyWineNetworkCreate(argv[1]);
    assert(page);
    int requests[2], replies[2];
    assert(pipe(requests) == 0 && pipe(replies) == 0);
    pid_t pid = fork();
    assert(pid >= 0);
    const uint32_t values[] = { READY_WINE_NETWORK_AUTO, local, READY_WINE_NETWORK_DOWN, READY_WINE_NETWORK_AUTO };
    if (pid == 0) {
        close(requests[1]);
        close(replies[0]);
        for (size_t i = 0; i < sizeof(values) / sizeof(*values); i++) {
            char next;
            assert(read(requests[0], &next, 1) == 1);
            probe(values[i]);
            assert(write(replies[1], &next, 1) == 1);
        }
        _exit(0);
    }
    close(requests[0]);
    close(replies[1]);
    for (size_t i = 0; i < sizeof(values) / sizeof(*values); i++) {
        char next = 0;
        ReadyWineNetworkSetInterface(page, values[i]);
        assert(write(requests[1], &next, 1) == 1 && read(replies[0], &next, 1) == 1);
    }
    int status;
    assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    ReadyWineNetworkClose(page);
    assert(unlink(argv[1]) == 0);
}

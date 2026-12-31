// SPDX-License-Identifier: GPL-3.0-only
#include <stdio.h>
#include <winsock2.h>
#include <ws2tcpip.h>

static int attempt(const char *address, int family, int type)
{
    struct sockaddr_storage destination = {0};
    int length;
    if (family == AF_INET) {
        struct sockaddr_in *v4 = (void *)&destination;
        v4->sin_family = AF_INET;
        v4->sin_port = htons(9);
        if (InetPtonA(AF_INET, address, &v4->sin_addr) != 1) return -1;
        length = sizeof(*v4);
    } else {
        struct sockaddr_in6 *v6 = (void *)&destination;
        v6->sin6_family = AF_INET6;
        v6->sin6_port = htons(9);
        if (InetPtonA(AF_INET6, address, &v6->sin6_addr) != 1) return -1;
        length = sizeof(*v6);
    }
    SOCKET fd = socket(family, type, 0);
    if (fd == INVALID_SOCKET) return -1;
    unsigned long nonblocking = 1;
    int result = ioctlsocket(fd, FIONBIO, &nonblocking);
    if (result != 0) { closesocket(fd); return -1; }
    if (type == SOCK_STREAM) result = connect(fd, (const void *)&destination, length);
    else result = sendto(fd, "R", 1, 0, (const void *)&destination, length);
    int status = result < 0 ? WSAGetLastError() : 0;
    closesocket(fd);
    return status;
}

int main(void)
{
    WSADATA data;
    if (WSAStartup(MAKEWORD(2, 2), &data)) return 1;
    // The test runner denies outbound networking, so no attempt reaches
    // these documentation addresses. It changes the route between phases.
    for (unsigned phase = 0; phase <= 2; phase++) {
        printf("READY_NETWORK_PHASE %u\n", phase);
        fflush(stdout);
        if (getchar() == EOF) return 2;
        int tcp4 = attempt("192.0.2.1", AF_INET, SOCK_STREAM);
        int tcp6 = attempt("2001:db8::1", AF_INET6, SOCK_STREAM);
        int udp4 = attempt("192.0.2.1", AF_INET, SOCK_DGRAM);
        int udp6 = attempt("2001:db8::1", AF_INET6, SOCK_DGRAM);
        printf("READY_NETWORK_ERRORS %d %d %d %d\n", tcp4, tcp6, udp4, udp6);
        fflush(stdout);
    }
    WSACleanup();
    return 0;
}

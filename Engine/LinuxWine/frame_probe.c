// SPDX-License-Identifier: GPL-3.0-only
// Inert producer for the Linux-to-Darwin shared-frame transport smoke test.
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

int main(void)
{
    int channel = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_un address = {.sun_family = AF_UNIX, .sun_path = "/home/frame.sock"};
    if (channel < 0 || connect(channel, (struct sockaddr *)&address, sizeof(address))) {
        perror("connect to frame receiver");
        return 40;
    }
    int frame = memfd_create("ready-frame-probe", MFD_CLOEXEC);
    static const uint32_t pixels[] = {0xffff0000, 0xff00ff00, 0xff0000ff, 0xffffffff};
    if (frame < 0 || write(frame, pixels, sizeof(pixels)) != sizeof(pixels)) {
        perror("write frame buffer");
        return 41;
    }

    char tag = 'F';
    struct iovec payload = {&tag, sizeof(tag)};
    union {
        struct cmsghdr align;
        char data[CMSG_SPACE(sizeof(int))];
    } control = {0};
    struct msghdr message = {.msg_iov = &payload, .msg_iovlen = 1,
                            .msg_control = control.data, .msg_controllen = sizeof(control.data)};
    struct cmsghdr *right = CMSG_FIRSTHDR(&message);
    right->cmsg_len = CMSG_LEN(sizeof(frame));
    right->cmsg_level = SOL_SOCKET;
    right->cmsg_type = SCM_RIGHTS;
    memcpy(CMSG_DATA(right), &frame, sizeof(frame));
    if (sendmsg(channel, &message, 0) != sizeof(tag)) {
        perror("export frame buffer");
        return 42;
    }
    int result = read(channel, &tag, sizeof(tag)) == sizeof(tag) && tag == 'R' ? 0 : 43;
    close(frame);
    close(channel);
    return result;
}

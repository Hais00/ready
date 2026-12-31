/* SPDX-License-Identifier: GPL-3.0-only */
/* WSD v1 requests and events from the protocol pinned by ReadyLinuxGameView. */
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

struct Header { uint32_t type, length; };
struct Message { struct Header header; uint32_t words[32]; };

static int send_words(int fd, uint32_t type, const uint32_t *words, uint32_t count)
{
    struct Message message = {{type, count * sizeof(*words)}, {0}};
    memcpy(message.words, words, message.header.length);
    size_t size = sizeof(message.header) + message.header.length;
    return send(fd, &message, size, MSG_NOSIGNAL) == (ssize_t)size;
}

static int receive(int fd, uint32_t type, uint32_t minimum, struct Message *message)
{
    return recv(fd, &message->header, sizeof(message->header), MSG_WAITALL) == sizeof(message->header) &&
           message->header.type == type && message->header.length >= minimum &&
           message->header.length <= sizeof(message->words) &&
           recv(fd, message->words, message->header.length, MSG_WAITALL) == message->header.length;
}

int main(void)
{
    const struct sockaddr_un address = {.sun_family = AF_UNIX, .sun_path = "/run/wsd.sock"};
    int channel = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct Message message;
    if (channel < 0 || connect(channel, (const struct sockaddr *)&address, sizeof(address))) return 10;
    const struct timeval deadline = {5, 0};
    if (setsockopt(channel, SOL_SOCKET, SO_RCVTIMEO, &deadline, sizeof(deadline))) return 9;
    if (!send_words(channel, 1, (uint32_t[]){1, 0}, 2) || !receive(channel, 101, 48, &message)) return 11;
    if (message.words[2] != 2560 || message.words[3] != 1440 ||
        message.words[4] != 144 || message.words[5] != 1000 ||
        message.words[8] != 2560 || message.words[9] != 1440 ||
        message.words[10] != 2560 || message.words[11] != 1440) return 26;
    if (!send_words(channel, 2, (uint32_t[]){1, 640, 420, 0}, 4) ||
        !send_words(channel, 4, (uint32_t[]){1, 1}, 2) || !receive(channel, 108, 16, &message)) return 12;
    if (!send_words(channel, 17, (uint32_t[]){1, 2, 0, 0, 320, 180}, 6) ||
        !receive(channel, 108, 16, &message) || message.words[1] != 320 || message.words[2] != 180) return 13;
    if (!send_words(channel, 5, (uint32_t[]){1, 1}, 2) ||
        !receive(channel, 108, 16, &message) || message.words[1] != 2560 || message.words[2] != 1440) return 27;
    if (!send_words(channel, 5, (uint32_t[]){1, 0}, 2) ||
        !receive(channel, 108, 16, &message) || message.words[1] != 320 || message.words[2] != 180) return 28;
    // A non-activating splash cannot take input from the visible game window.
    if (!send_words(channel, 2, (uint32_t[]){2, 800, 600, 1u << 6}, 4) ||
        !send_words(channel, 4, (uint32_t[]){2, 1}, 2) || !receive(channel, 108, 16, &message) ||
        !send_words(channel, 32, (uint32_t[]){2}, 1)) return 14;
    struct pollfd before_present = {channel, POLLIN, 0};
    if (poll(&before_present, 1, 250) != 0) return 15;
    int armed = open("/home/input-armed", O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (armed < 0) return 16;
    close(armed);

    // No WSD buffers or GDI frames are sent. The native fixture reports the
    // display handshake, opens the overlay with inputs held, then resumes.
    if (!receive(channel, 107, 8, &message) || message.words[0] != 1 || message.words[1] != 1) return 17;
    if (!receive(channel, 102, 24, &message) || message.words[0] != 1 ||
        message.words[1] != 1 || message.words[2] != 0) return 18;
    if (!receive(channel, 103, 32, &message) || message.words[0] != 1 || message.words[2] != 1) return 19;
    float position[2];
    memcpy(position, &message.words[4], sizeof(position));
    if (position[0] < 239 || position[0] > 241 || position[1] < 44 || position[1] > 46) return 20;
    if (!receive(channel, 102, 24, &message) || message.words[0] != 1 ||
        message.words[1] != 0 || message.words[2] != 0) return 21;
    if (!receive(channel, 103, 32, &message) || message.words[0] != 1 || message.words[2] != 0) return 22;
    if (!receive(channel, 107, 8, &message) || message.words[0] != 1 || message.words[1] != 0) return 23;
    if (!receive(channel, 107, 8, &message) || message.words[0] != 1 || message.words[1] != 1) return 24;
    if (!receive(channel, 102, 24, &message) || message.words[0] != 1 ||
        message.words[1] != 1 || message.words[2] != 8) return 25;
    close(channel);
    puts("READY_LINUX_WSD_INPUT_WITHOUT_FRAMES");
    return 0;
}

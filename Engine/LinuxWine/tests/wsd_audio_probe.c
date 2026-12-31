/* SPDX-License-Identifier: GPL-3.0-only */
/* Independent WSD v1 client. Linux uses the same memfd transport as
 * wineobeliskaudio.drv. On macOS use unlinked POSIX shared memory. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <math.h>
#include <stdint.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#define CHECK(test) do { if (!(test)) { fprintf(stderr, "failed at %d: %s\n", __LINE__, #test); exit(1); } } while (0)
struct Header { uint32_t type, length; };
struct Open { uint32_t id, format, rate, channels, bytes, frames; uint64_t offset, size; };
struct Ring { _Atomic uint64_t written, read, underrun; uint64_t reserved[5]; unsigned char data[]; };
struct Stream { struct Open info; struct Ring *ring; void *map; size_t length; };
_Static_assert(sizeof(struct Ring) == 64 && sizeof(struct Open) == 40, "audio protocol");

static void send_request(int fd, uint32_t type, const void *payload, uint32_t length, int right)
{
    struct Header header = {type, length};
    struct iovec vec[] = {{&header, sizeof(header)}, {(void *)payload, length}};
    struct msghdr packet = {.msg_iov = vec, .msg_iovlen = 2};
    union { struct cmsghdr align; char data[CMSG_SPACE(sizeof(int))]; } control = {0};
    if (right >= 0) {
        packet.msg_control = control.data;
        packet.msg_controllen = sizeof(control);
        struct cmsghdr *c = CMSG_FIRSTHDR(&packet);
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(c), &right, sizeof(right));
    }
    CHECK(sendmsg(fd, &packet, MSG_NOSIGNAL) == (ssize_t)(sizeof(header) + length));
}

static uint32_t receive(int fd, void *target, size_t capacity)
{
    struct Header header;
    CHECK(recv(fd, &header, sizeof(header), MSG_WAITALL) == sizeof(header));
    CHECK(header.length <= capacity);
    CHECK(recv(fd, target, header.length, MSG_WAITALL) == header.length);
    return header.type;
}

static int connect_peer(const char *path)
{
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    CHECK(strlen(path) < sizeof(address.sun_path));
    strcpy(address.sun_path, path);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(fd >= 0 && !connect(fd, (struct sockaddr *)&address, sizeof(address)));
    struct timeval limit = {10, 0};
    CHECK(!setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit)));
    uint32_t hello[] = {1, (uint32_t)getpid()}, reply[12] = {0};
    send_request(fd, 1, hello, sizeof(hello), -1);
    CHECK(receive(fd, reply, sizeof(reply)) == 101 && reply[0] == 1);
    return fd;
}

// OPEN is followed by a PING in the pinned driver. Refusals must arrive
// before its PONG and leave the connection usable for the next stream.
static void sync_request(int fd, uint32_t type, const void *payload, uint32_t length, int right, int expected)
{
    static uint64_t token;
    uint64_t ping[] = {++token, 7}, reply[2] = {0};
    if (type) send_request(fd, type, payload, length, right);
    send_request(fd, 14, ping, sizeof(ping), -1);
    unsigned event = receive(fd, reply, sizeof(reply));
    int result = 0;
    if (event == 113) {
        int32_t error[2];
        memcpy(error, reply, sizeof(error));
        CHECK(error[0] == (int32_t)type);
        result = error[1];
        event = receive(fd, reply, sizeof(reply));
    }
    if (result != expected) fprintf(stderr, "WSD %u returned %d (expected %d)\n", type, result, expected);
    CHECK(result == expected && event == 112 && !memcmp(ping, reply, sizeof(ping)));
}

static void command(int fd, unsigned type, unsigned id, int expected)
{
    uint32_t message[] = {id, 0};
    sync_request(fd, type, message, sizeof(message), -1, expected);
}

static struct Stream open_stream(int peer, unsigned id, unsigned format, unsigned channels, unsigned rate, int checks)
{
    const unsigned widths[] = {0, 2, 3, 4, 4, 1};
    struct Open o = {id, format, rate, channels, widths[format] * channels, rate / 10, checks ? 64 : 0, 0};
    o.size = 64 + (uint64_t)o.bytes * o.frames;
    size_t length = (o.offset + o.size + 65535) & ~(size_t)65535;
#ifdef __linux__
    int fd = memfd_create("wsd-audio", MFD_CLOEXEC);
#else
    char name[32];
    snprintf(name, sizeof(name), "/rdy-a-%08x", arc4random());
    int fd = shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
    CHECK(fd >= 0 && !shm_unlink(name));
#endif
    CHECK(fd >= 0 && !ftruncate(fd, (off_t)length));
    void *map = mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(map != MAP_FAILED);
    struct Ring *ring = (struct Ring *)((unsigned char *)map + o.offset);
    if (checks) {
        struct Open bad = o;
        sync_request(peer, 20, &o, sizeof(o), -1, -22);
        sync_request(peer, 20, &o, sizeof(o) - 1, fd, -22);
        bad.bytes++;
        sync_request(peer, 20, &bad, sizeof(bad), fd, -22);
        bad = o;
        bad.format = 0;
        sync_request(peer, 20, &bad, sizeof(bad), fd, -22);
        bad = o;
        bad.size--;
        sync_request(peer, 20, &bad, sizeof(bad), fd, -22);
        bad = o;
        bad.frames = UINT32_MAX;
        bad.size = 64 + (uint64_t)bad.frames * bad.bytes;
        sync_request(peer, 20, &bad, sizeof(bad), fd, -22);
        bad = o;
        bad.offset = UINT64_MAX - 7;
        sync_request(peer, 20, &bad, sizeof(bad), fd, -22);
        bad.offset = length;
        sync_request(peer, 20, &bad, sizeof(bad), fd, -22);
        bad.offset = 1;
        sync_request(peer, 20, &bad, sizeof(bad), fd, -22);
        ring->written = o.frames + 1;
        sync_request(peer, 20, &o, sizeof(o), fd, -22);
        ring->written = 0;
        // The probe has no usage string and must never ask for microphone access.
        sync_request(peer, 34, &o, sizeof(o), fd, -13);
    }
    // Begin near the end so the first render crosses the ring boundary.
    ring->written = ring->read = o.frames - 8;
    sync_request(peer, 20, &o, sizeof(o), fd, 0);
    if (checks) {
        sync_request(peer, 20, &o, sizeof(o), fd, -17);
        const uint32_t reserved[] = {id, 1};
        sync_request(peer, 21, reserved, sizeof(reserved), -1, -22);
        sync_request(peer, 21, (uint32_t[]){id, 0}, 8, fd, -22);
        CHECK(ring->read == o.frames - 8 && !ring->underrun);
    }
    close(fd);
    return (struct Stream){o, ring, map, length};
}

static void fill(struct Stream stream, int tone)
{
    const struct Open o = stream.info;
    uint64_t start = atomic_load(&stream.ring->written);
    CHECK(start == stream.ring->read);
    memset(stream.ring->data, o.format == 5 ? 128 : 0, o.frames * o.bytes);
    if (tone) {
        CHECK(o.format == 4 && o.channels == 2);
        // Brief, low-amplitude 440 Hz tone with a smooth envelope.
        for (unsigned i = 0; i < o.frames; ++i) {
            double phase = 3.141592653589793 * i / o.rate;
            float v = (float)(0.006 * sin(880 * phase) * sin(10 * phase) * sin(10 * phase));
            float stereo[] = {v, v};
            memcpy(stream.ring->data + ((start + i) % o.frames) * o.bytes, stereo, sizeof(stereo));
        }
    }
    atomic_store_explicit(&stream.ring->written, start + o.frames, memory_order_release);
}

int main(int argc, char **argv)
{
    const char *path = argc > 1 ? argv[1] : "/run/wsd.sock";
    int a = connect_peer(path), b = connect_peer(path);
    struct Stream streams[] = {
        open_stream(a, 1, 4, 2, 48000, 1), open_stream(a, 2, 1, 2, 44100, 0),
        open_stream(a, 3, 2, 2, 48000, 0), open_stream(a, 4, 3, 1, 32000, 0),
        open_stream(a, 5, 5, 1, 22050, 0), open_stream(b, 1, 4, 6, 48000, 0),
    };
    unsigned count = sizeof(streams) / sizeof(*streams);
    struct Ring *first = streams[0].ring, *other = streams[count - 1].ring;
    command(a, 21, 99, -2);
    for (unsigned i = 0; i < count; ++i) {
        fill(streams[i], i == 0);
        command(i + 1 == count ? b : a, 21, streams[i].info.id, 0);
    }
    command(a, 23, 1, -22);
    usleep(650000);
    for (unsigned i = 0; i < count; ++i) {
        struct Ring *ring = streams[i].ring;
        fprintf(stderr, "PCM format=%u channels=%u read=%llu underrun=%llu\n",
                streams[i].info.format, streams[i].info.channels,
                (unsigned long long)ring->read, (unsigned long long)ring->underrun);
        CHECK(ring->read == ring->written && ring->underrun > 0);
    }
    command(a, 22, 1, 0);
    uint64_t paused = first->read, silence = first->underrun;
    fill(streams[0], 0);
    usleep(100000);
    CHECK(first->read == paused && first->underrun == silence);
    command(a, 23, 1, 0);
    CHECK(first->read == first->written && first->underrun == silence);
    fill(streams[0], 0);
    command(a, 21, 1, 0);
    usleep(350000);
    CHECK(first->read == first->written);
    command(a, 24, 1, 0);
    command(a, 21, 1, -2);
    struct Stream reused = open_stream(a, 1, 1, 1, 16000, 0);
    command(a, 24, 1, 0);
    CHECK(!munmap(reused.map, reused.length));
    // Drop a with four streams still playing. b uses the same stream ID.
    close(a);
    usleep(400000);
    uint64_t ended = streams[1].ring->underrun, live = other->underrun;
    usleep(200000);
    CHECK(ended == streams[1].ring->underrun && other->underrun > live);
    command(b, 24, 1, 0);
    close(b);
    for (unsigned i = 0; i < count; ++i) munmap(streams[i].map, streams[i].length);
    puts("READY_WSD_AUDIO_OK");
    return 0;
}

// SPDX-License-Identifier: GPL-3.0-only
// Run from the repository root with an absolute SSD scratch directory:
// xcrun clang -arch arm64 -std=gnu11 -O2 Tests/NativeBench/DirtyBufferTests.c \
//   NativeEmbedding/ReadyNativeShare.c NativeEmbedding/ReadyNativeTrack.c -o "$scratch/dirty" && "$scratch/dirty"
// The two ends of this private socket pair exist only in this test. Never
// open the renderer, attach a device or consult an inherited descriptor.
#include "../../NativeEmbedding/ReadyNativeTransport.c"
#include <assert.h>

enum { Page = 4096, Chunk = 32u << 20 };
static const uint64_t base = 3ull * Chunk;
static uint8_t scratch[Chunk], payload[5 * Page];
static int peer;
static size_t received;

static void publish(void *context, uint64_t offset, uint8_t *bytes, size_t count)
{
    assert(context == scratch && bytes >= scratch && bytes + count <= scratch + sizeof scratch);
    assert(!pthread_mutex_trylock(&sendLock));
    pthread_mutex_unlock(&sendLock);
    assert(!pthread_mutex_trylock(&replyLock));
    pthread_mutex_unlock(&replyLock);
    if (received < 2) {
        assert(offset == base);
        assert(count == (received ? 2 * Page : 23));
    } else if (received == 2) {
        assert(offset == base + 7 * Page && count == 2 * Page + 13);
    } else {
        assert(received == 3 && offset == base + Chunk - Page && count == Page);
    }
    for (size_t i = 0; i < count; ++i) assert(bytes[i] == 0x5a);
    memset(bytes, 0x33, count);
    ++received;
}

// All responses fit the socket queue. Check both the request body and the
// number of publications, including on malformed trailing pages.
static void check(size_t length, uint64_t kind, size_t size, bool accepted, size_t calls)
{
    Reply reply = {.magic=0x314d4e52, .value=kind, .bytes=size};
    assert(size <= sizeof payload);
    assert(transfer(peer, &reply, sizeof reply, true));
    assert(transfer(peer, payload, size, true));
    const size_t before = received;
    assert(RNMReadDirtyBuffer(123, base, length, scratch, publish, scratch) == accepted);
    assert(received == before + calls);
    Request request;
    assert(transfer(peer, &request, sizeof request, false));
    assert(request.magic == reply.magic && request.op == 55 && !request.bytes);
    assert(request.args[0] == 123 && request.args[1] == base && request.args[2] == length);
    for (size_t i = 3; i < 8; ++i) assert(!request.args[i]);
}

int main(void)
{
    int pair[2];
    assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    struct timeval limit = {2, 0};
    int queue = 64 * 1024;
    for (int i = 0; i < 2; ++i) {
        assert(!setsockopt(pair[i], SOL_SOCKET, SO_SNDBUF, &queue, sizeof queue));
        assert(!setsockopt(pair[i], SOL_SOCKET, SO_RCVBUF, &queue, sizeof queue));
        assert(!setsockopt(pair[i], SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof limit));
        assert(!setsockopt(pair[i], SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit));
    }
    atomic_store(&channel, pair[0]);
    peer = pair[1];

    assert(!RNMReadDirtyBuffer(0, base, 1, scratch, publish, NULL));
    assert(!RNMReadDirtyBuffer(1, base, 1, NULL, publish, NULL));
    assert(!RNMReadDirtyBuffer(1, base, 1, scratch, NULL, NULL));
    assert(!RNMReadDirtyBuffer(1, base, 0, scratch, publish, NULL));
    assert(!RNMReadDirtyBuffer(1, base, Chunk + 1, scratch, publish, NULL));
    assert(!RNMReadDirtyBuffer(1, base + 1, 1, scratch, publish, NULL));
    assert(!RNMReadDirtyBuffer(1, UINT64_MAX - Chunk + 1, Chunk, scratch, publish, NULL));

    memset(payload, 0x5a, sizeof payload);
    check(23, 0, 23, true, 1);
    check(Chunk, 1, 0, true, 0);
    check(23, 0, 22, false, 0);
    check(23, 1, 1, false, 0);
    check(23, 3, 0, false, 0);

    const size_t length = 9 * Page + 13;
    const size_t size = 2 + 4 * Page + 13;
    // Pages 0–1, 7–9 span two bitmap bytes. The last is just 13 bytes.
    payload[0] = 0x83;
    payload[1] = 0x03;
    check(length, 2, size, true, 2);
    check(length, 2, size - 1, false, 0);
    check(length, 2, size + 1, false, 0);
    check(length, 2, 1, false, 0);
    payload[1] |= 0x80;
    check(length, 2, size, false, 0);
    payload[0] = payload[1] = 0;
    check(length, 2, 2, false, 0);
    // A delta as large as the original must instead use a full reply.
    payload[0] = 1;
    check(Page + 1, 2, Page + 1, false, 0);

    memset(payload, 0, 1024);
    payload[1023] = 0x80;
    check(Chunk, 2, 1024 + Page, true, 1);
    assert(received == 4 && RNMConnected());
    // Oversized wire replies break framing and close the channel.
    check(23, 0, 24, false, 0);
    assert(!RNMConnected());
    close(peer);
    puts("Dirty buffer transport, coalescing, partial tail and atomic rejection passed.");
    return 0;
}

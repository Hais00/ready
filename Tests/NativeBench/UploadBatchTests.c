// SPDX-License-Identifier: GPL-3.0-only
// xcrun clang -arch arm64 -std=gnu11 -O2 Tests/NativeBench/UploadBatchTests.c \
//   NativeEmbedding/ReadyNativeShare.c NativeEmbedding/ReadyNativeTrack.c -o "$scratch/upload" && "$scratch/upload"
// A private socket pair replaces the renderer. No device or service is used.
#include <assert.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

static bool failAllocation;
static size_t allocations;

static void *packetAllocation(size_t size)
{
    ++allocations;
    if (failAllocation) return NULL;
    void *bytes = malloc(size);
    // Any unwritten padding would appear in the received packet.
    if (bytes) memset(bytes, 0xcc, size);
    return bytes;
}

#define malloc packetAllocation
#include "../../NativeEmbedding/ReadyNativeTransport.c"
#undef malloc

enum { Limit = 16u << 20 };
static const uint64_t handle = UINT64_C(0x123456789ab);
static int peer;

typedef struct {
    const RNMUploadSpan *spans;
    size_t count;
    bool batch, reject;
} Expected;

static void readWord(uint64_t expected)
{
    uint8_t bytes[8];
    assert(transfer(peer, bytes, sizeof bytes, false));
    for (unsigned i = 0; i < 8; ++i) {
        assert(bytes[i] == (expected & 255));
        expected >>= 8;
    }
}

static void readSpan(const RNMUploadSpan *span, bool padded)
{
    uint8_t bytes[16384];
    for (size_t offset = 0; offset < span->length;) {
        size_t n = span->length - offset;
        if (n > sizeof bytes) n = sizeof bytes;
        assert(transfer(peer, bytes, n, false));
        assert(!memcmp(bytes, (const uint8_t *)span->bytes + offset, n));
        offset += n;
    }
    if (padded) for (size_t j = span->length; j % 4; ++j) {
        assert(transfer(peer, bytes, 1, false));
        assert(!bytes[0]);
    }
}

static void *receive(void *context)
{
    const Expected *test = context;
    const RNMUploadSpan *spans = test->spans;
    size_t bytes = 16 * test->count;
    for (size_t i = 0; i < test->count; ++i) bytes += 4 * ((spans[i].length + 3) / 4);
    for (size_t i = 0; i < (test->batch ? 1 : test->count); ++i) {
        Request req;
        assert(transfer(peer, &req, sizeof req, false));
        assert(req.magic == 0x314d4e52 && req.args[0] == handle);
        for (size_t n = test->batch ? 2 : 3; n < 8; ++n) assert(!req.args[n]);
        if (test->batch) {
            assert(req.op == 56 && req.args[1] == test->count && req.bytes == bytes && bytes <= Limit);
            for (size_t j = 0; j < test->count; ++j) {
                readWord(spans[j].offset);
                readWord(spans[j].length);
            }
            for (size_t j = 0; j < test->count; ++j) readSpan(spans + j, true);
        } else {
            assert(req.op == 4 && req.args[1] == spans[i].offset);
            assert(req.args[2] == spans[i].length && req.bytes == spans[i].length);
            readSpan(spans + i, false);
        }
        Reply answer = {.magic=0x314d4e52, .status=test->reject, .bytes=test->reject ? 3 : 0};
        assert(transfer(peer, &answer, sizeof answer, true));
        if (test->reject) {
            char error[] = "bad";
            assert(transfer(peer, error, 3, true));
            break;
        }
    }
    return NULL;
}

static void idle(void)
{
    char byte;
    assert(recv(peer, &byte, 1, MSG_DONTWAIT) < 0 && (errno == EAGAIN || errno == EWOULDBLOCK));
    assert(RNMConnected());
}

static void check(const RNMUploadSpan *spans, size_t count, bool batch, bool noMemory, bool reject)
{
    Expected test = {spans, count, batch, reject};
    pthread_t thread;
    assert(!pthread_create(&thread, NULL, receive, &test));
    failAllocation = noMemory;
    size_t before = allocations;
    assert(RNMWriteBufferBatch(handle, spans, count) == !reject);
    assert(!pthread_join(thread, NULL));
    assert(allocations == before + (batch || noMemory));
    failAllocation = false;
    idle();
}

int main(void)
{
    int pair[2];
    assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    struct timeval limit = {5, 0};
    for (unsigned i = 0; i < 2; ++i) {
        assert(!setsockopt(pair[i], SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof limit));
        assert(!setsockopt(pair[i], SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit));
    }
    atomic_store(&channel, pair[0]);
    peer = pair[1];

    uint8_t source[64];
    for (size_t i = 0; i < sizeof source; ++i) source[i] = (uint8_t)(i + 1);
    RNMUploadSpan spans[32];
    for (size_t i = 0; i < 32; ++i)
        spans[i] = (RNMUploadSpan){UINT64_C(0x123456780000) + 32*i, source + i, 1 + i % 13};
    check(spans, 1, false, false, false);
    check(spans, 2, true, false, false);
    check(spans, 32, true, false, false);
    check(spans, 32, false, true, false);
    check(spans, 2, true, false, true); // no serial replay on a service error
    check(spans, 2, false, true, true); // serial fallback stops at the first rejection

    assert(!RNMWriteBufferBatch(0, spans, 2));
    assert(!RNMWriteBufferBatch(handle, NULL, 2));
    assert(!RNMWriteBufferBatch(handle, spans, 0));
    assert(!RNMWriteBufferBatch(handle, spans, 33));
    assert(!RNMWriteBufferBatch(handle, spans, SIZE_MAX));
    RNMUploadSpan bad[] = {{9, source, 8}, {16, source, 2}};
    assert(!RNMWriteBufferBatch(handle, bad, 2)); // overlap
    bad[1].offset = 0;
    assert(!RNMWriteBufferBatch(handle, bad, 2)); // reversed
    bad[1].offset = 17;
    check(bad, 2, true, false, false); // adjacent, plus tail padding
    bad[1].offset = UINT64_MAX - 1;
    assert(!RNMWriteBufferBatch(handle, bad, 2));
    bad[1] = (RNMUploadSpan){17, NULL, 1};
    assert(!RNMWriteBufferBatch(handle, bad, 2));
    bad[1] = (RNMUploadSpan){17, source, 0};
    assert(!RNMWriteBufferBatch(handle, bad, 2));
    bad[0] = (RNMUploadSpan){0, source, SIZE_MAX};
    assert(!RNMWriteBufferBatch(handle, bad, 1));
    idle();

    static uint8_t large[Limit];
    memset(large, 0x5a, sizeof large);
    RNMUploadSpan boundary[] = {{0, source, 1}, {64, large, Limit - 37}};
    check(boundary, 2, true, false, false); // exactly 16 MiB including padding
    boundary[1].length = Limit - 35;
    check(boundary, 2, false, false, false);
    boundary[0].bytes = large;
    boundary[0].length = Limit;
    boundary[1] = (RNMUploadSpan){Limit, NULL, 1};
    assert(!RNMWriteBufferBatch(handle, boundary, 2)); // no earlier serial send
    idle();
    close(pair[0]);
    close(pair[1]);
    puts("Upload batches: order, zero padding, 16 MiB limit, rejection and serial fallbacks passed.");
    return 0;
}

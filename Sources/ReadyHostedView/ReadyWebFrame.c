// SPDX-License-Identifier: GPL-3.0-only
#include "ReadyWebFrame.h"
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

struct ReadyWebWriter {
    ReadyWebFrameHeader *frame;
    size_t size;
    char name[32];
};

ReadyWebWriter *ReadyWebFrameCreate(const char *name, unsigned width, unsigned height)
{
    size_t size = ReadyWebFrameBytes(width, height);
    if (!size || !name || strncmp(name, "/rw-", 4) || strlen(name) != 28 ||
        strspn(name + 4, "0123456789abcdef") != 24) return NULL;
    ReadyWebWriter *writer = calloc(1, sizeof(*writer));
    if (!writer) return NULL;
    int fd = shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
    if (fd < 0) { free(writer); return NULL; }
    ReadyWebFrameHeader *frame = MAP_FAILED;
    if (ftruncate(fd, size) == 0) frame = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (frame == MAP_FAILED) {
        shm_unlink(name);
        free(writer);
        return NULL;
    }
    writer->frame = frame;
    writer->size = size;
    memcpy(writer->name, name, strlen(name) + 1);
    frame->magic = READY_WEB_MAGIC;
    frame->width = width;
    frame->height = height;
    return writer;
}

// One serial producer. Even sequences are complete frames. The consumer
// checks both sides of its private copy before committing texture uploads.
size_t ReadyWebFramePublish(ReadyWebWriter *writer, const void *bgra, size_t stride, size_t byteCount)
{
    if (!writer || !bgra) return 0;
    ReadyWebFrameHeader *frame = writer->frame;
    unsigned width = frame->width, height = frame->height;
    if (stride < width * 4 || stride > byteCount / height) return 0;
    uint32_t old = ReadyWebFrameSequence(frame);
    uint32_t next = old + 2;
    if (next == 0) next = 2;
    const unsigned char *pixels = bgra;
    unsigned char *output = (unsigned char *)(frame + 1);
    size_t bytes = 0;
    if (frame->stream) { // the pixels count again, even the same as before
        __atomic_store_n(&frame->sequence, next - 1, __ATOMIC_SEQ_CST);
        __atomic_store_n(&frame->stream, 0, __ATOMIC_RELEASE);
        bytes = 1;
    }
    unsigned cell = 0;
    for (unsigned y = 0; y < height; y += ReadyWebCellSize) {
        unsigned bottom = y + ReadyWebCellSize < height ? y + ReadyWebCellSize : height;
        for (unsigned x = 0; x < width; x += ReadyWebCellSize, ++cell) {
            unsigned right = x + ReadyWebCellSize < width ? x + ReadyWebCellSize : width;
            unsigned x0 = x, x1 = right, y0 = y, y1 = bottom;
            if (old) {
                x0 = right; x1 = x; y0 = bottom; y1 = y;
                for (unsigned row = y; row < bottom; ++row) {
                    const unsigned char *a = pixels + row * stride;
                    const unsigned char *b = output + row * width * 4;
                    if (!memcmp(a + x * 4, b + x * 4, (right - x) * 4)) continue;
                    if (y0 == bottom) y0 = row;
                    y1 = row + 1;
                    unsigned left = x, end = right;
                    while (left < x0 && !memcmp(a + left * 4, b + left * 4, 4)) ++left;
                    while (end > x1 && !memcmp(a + (end - 1) * 4, b + (end - 1) * 4, 4)) --end;
                    if (left < x0) x0 = left;
                    if (end > x1) x1 = end;
                }
                if (y0 == bottom) continue;
            }
            if (!bytes) __atomic_store_n(&frame->sequence, next - 1, __ATOMIC_SEQ_CST);
            ReadyWebDamage *damage = &frame->damage[cell];
            *damage = (ReadyWebDamage){damage->changed, next, x0, y0, x1 - x0, y1 - y0};
            for (unsigned row = y0; row < y1; ++row)
                memcpy(output + (row * width + x0) * 4, pixels + row * stride + x0 * 4, (x1 - x0) * 4);
            bytes += (x1 - x0) * (y1 - y0) * 4;
        }
    }
    if (bytes) __atomic_store_n(&frame->sequence, next, __ATOMIC_RELEASE);
    return bytes;
}

void ReadyWebFramePublishImage(ReadyWebWriter *writer, uint64_t stream, uint64_t serial)
{
    if (!writer || !stream) return;
    ReadyWebFrameHeader *frame = writer->frame;
    uint32_t next = ReadyWebFrameSequence(frame) + 2;
    if (next == 0) next = 2;
    __atomic_store_n(&frame->sequence, next - 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&frame->stream, stream, __ATOMIC_RELEASE);
    __atomic_store_n(&frame->serial, serial, __ATOMIC_RELEASE);
    __atomic_store_n(&frame->sequence, next, __ATOMIC_RELEASE);
}

void ReadyWebFrameClose(ReadyWebWriter *writer)
{
    if (!writer) return;
    shm_unlink(writer->name);
    munmap(writer->frame, writer->size);
    free(writer);
}

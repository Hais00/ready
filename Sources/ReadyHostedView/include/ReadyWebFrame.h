// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <fcntl.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef __cplusplus
extern "C" {
#endif

// A stream's two decode slots are visible only to the same user's
// dedicated decoder process. Unlink on the first reply or failed start.
static inline int ReadyWebDecodeOpen(const char *name)
{
    return shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
}

// The launcher owns a single CPU bitmap. The display client maps it read-only.
// Damage is measured independently in each cell. If an update is skipped,
// only cells touched since the last presentation need to be recovered.
enum { ReadyWebCellSize = 128, ReadyWebMaxWidth = 4096, ReadyWebMaxHeight = 2560 };
typedef struct {
    uint32_t previous, changed;
    uint16_t x, y, width, height;
} ReadyWebDamage;

typedef struct {
    uint32_t magic, width, height, sequence;
    // A page that stays on the card has no pixels here, only the name of its
    // newest picture for ReadyPagePort.take(). Zero: the pixels count.
    uint64_t stream, serial;
    ReadyWebDamage damage[((ReadyWebMaxWidth + ReadyWebCellSize - 1) / ReadyWebCellSize) *
                          ((ReadyWebMaxHeight + ReadyWebCellSize - 1) / ReadyWebCellSize)];
} ReadyWebFrameHeader;

#define READY_WEB_MAGIC 0x33574252u
static inline size_t ReadyWebFrameBytes(unsigned width, unsigned height)
{
    if (!width || !height || width > ReadyWebMaxWidth || height > ReadyWebMaxHeight) return 0;
    return sizeof(ReadyWebFrameHeader) + (size_t)width * height * 4;
}

static inline uint32_t ReadyWebFrameSequence(const ReadyWebFrameHeader *frame)
{
    return __atomic_load_n(&frame->sequence, __ATOMIC_ACQUIRE);
}

// Both numbers belong to the same frame. 1: its picture is on the card. 0: only the
// pixels count, or nothing is there yet. -1: the producer is at it, and its notice comes next.
static inline int ReadyWebFrameImage(const ReadyWebFrameHeader *frame, uint64_t *stream, uint64_t *serial)
{
    for (int i = 0; i < 64; ++i) {
        const uint32_t before = ReadyWebFrameSequence(frame);
        *stream = __atomic_load_n(&frame->stream, __ATOMIC_ACQUIRE);
        *serial = __atomic_load_n(&frame->serial, __ATOMIC_ACQUIRE);
        if (!(before & 1) && ReadyWebFrameSequence(frame) == before) return before && *stream;
    }
    return -1;
}

// The launcher and the display client can use different host page sizes.
// Darwin rounds a shared object to a page boundary. The caller owns the map.
static inline const ReadyWebFrameHeader *ReadyWebFrameMap(const char *name, unsigned width, unsigned height)
{
    const size_t bytes = ReadyWebFrameBytes(width, height);
    if (!bytes || !name || strlen(name) != 28 || strncmp(name, "/rw-", 4) ||
        strspn(name + 4, "0123456789abcdef") != 24) return NULL;
    int fd = shm_open(name, O_RDONLY, 0);
    if (fd < 0) return NULL;
    struct stat st;
    void *mapping = MAP_FAILED;
    if (!fstat(fd, &st) && st.st_uid == geteuid() && !(st.st_mode & 0077) &&
        st.st_size >= (off_t)bytes && st.st_size < (off_t)(bytes + 16384))
        mapping = mmap(NULL, bytes, PROT_READ, MAP_SHARED, fd, 0);
    close(fd);
    if (mapping == MAP_FAILED) return NULL;
    const ReadyWebFrameHeader *frame = (const ReadyWebFrameHeader *)mapping;
    if (frame->magic == READY_WEB_MAGIC && frame->width == width && frame->height == height) return frame;
    munmap(mapping, bytes);
    return NULL;
}

typedef struct ReadyWebWriter ReadyWebWriter;
ReadyWebWriter *ReadyWebFrameCreate(const char *name, unsigned width, unsigned height);
// Returns the number of pixel bytes published. A zero result needs no wakeup.
size_t ReadyWebFramePublish(ReadyWebWriter *writer, const void *bgra, size_t stride, size_t byteCount);
// Another picture on the card, in place of any pixels.
void ReadyWebFramePublishImage(ReadyWebWriter *writer, uint64_t stream, uint64_t serial);
void ReadyWebFrameClose(ReadyWebWriter *writer);

#ifdef __cplusplus
}
#endif

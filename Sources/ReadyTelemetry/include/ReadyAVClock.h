/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only */
#ifndef READY_AV_CLOCK_H
#define READY_AV_CLOCK_H

#include "ReadyTelemetry.h"
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

/* A session-local, optional suffix. Old telemetry clients still see the
 * same v4 header, offsets and size. Sharing the mapped suffix requires
 * no socket traffic or callback into the launcher at render time. */
typedef struct ReadyAVClock {
    uint32_t magic, size;
    uint64_t video;      /* latency from Present to Metal */
    uint64_t audio;      /* estimated latency to first PCM sample, before correction */
    uint64_t correction; /* delay applied to the PCM currently playing */
    uint64_t untimed;    /* successive drawable callbacks without a presentation time */
    uint64_t observed;   /* last real Metal presentation, uptime ns */
    uint64_t renders;
    uint64_t underruns;
    uint64_t speaker;        /* active audio writer and the time it reported */
    uint32_t serial;         /* stream identifiers never contain process addresses */
    uint32_t removedPadding; /* unheard device-fill frames reclaimed after short writes */
} ReadyAVClock;
typedef struct ReadyAVFile {
    ReadyTelemetryShared base;
    ReadyAVClock clock;
} ReadyAVFile;

#define READY_AV_MAGIC 0x31435641u
#define READY_AV_AGE_NS 500000000ull
#define READY_AV_MAX_US 250000u
#define READY_AV_GUESS (1u << 19)
#define READY_AV_US_MASK (READY_AV_GUESS - 1u)

static inline void readyAVClockInit(ReadyAVClock *clock)
{
    memset(clock, 0, sizeof(*clock));
    clock->size = sizeof(*clock);
    clock->magic = READY_AV_MAGIC;
}

/* Called at stream setup, never by Core Audio or a Metal completion. */
static inline ReadyAVClock *readyAVClockMap(const char *path)
{
    const char *enabled = getenv("READY_AV_SYNC");
    if (!path || !*path || (enabled && !strcmp(enabled, "0"))) return NULL;
    int fd = open(path, O_RDWR | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return NULL;
    struct stat s;
    void *base = MAP_FAILED;
    if (!fstat(fd, &s) && S_ISREG(s.st_mode) && s.st_uid == geteuid() && !(s.st_mode & 0077) &&
        s.st_size >= (off_t)sizeof(ReadyAVFile))
        base = mmap(NULL, sizeof(ReadyAVFile), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (base == MAP_FAILED) return NULL;
    ReadyAVFile *file = (ReadyAVFile *)base;
    if (file->base.magic != READY_TELEMETRY_MAGIC || file->base.version != READY_TELEMETRY_VERSION ||
        file->base.size != sizeof(file->base) || file->clock.magic != READY_AV_MAGIC ||
        file->clock.size != sizeof(file->clock)) {
        munmap(base, sizeof(*file));
        return NULL;
    }
    return &file->clock;
}

static inline void readyAVClockUnmap(ReadyAVClock *clock)
{
    if (clock) munmap((char *)clock - offsetof(ReadyAVFile, clock), sizeof(ReadyAVFile));
}

/* One naturally aligned atomic sample. 40 bits uptime ms, 4 bits confidence,
 * one estimated bit and 19 bits microseconds. A late Metal callback cannot
 * roll the clock backwards. No spin or lock on the render thread. */
static inline uint64_t readyAVStamp(uint64_t ns, uint32_t us, unsigned count, bool estimate)
{
    return (ns / 1000000ull << 24) | ((uint64_t)(count & 15u) << 20) | (estimate ? READY_AV_GUESS : 0u) |
           (us & READY_AV_US_MASK);
}
static inline uint64_t readyAVTime(uint64_t stamp)
{
    return (stamp >> 24) * 1000000ull;
}
static inline unsigned readyAVCount(uint64_t stamp)
{
    return (unsigned)(stamp >> 20) & 15u;
}
static inline uint32_t readyAVUs(uint64_t stamp)
{
    return (uint32_t)stamp & READY_AV_US_MASK;
}

static inline uint64_t readyAVRead(const uint64_t *field, uint64_t now)
{
    uint64_t sample = __atomic_load_n(field, __ATOMIC_ACQUIRE);
    uint64_t time = readyAVTime(sample);
    if (readyAVCount(sample) < 4 || readyAVUs(sample) > READY_AV_MAX_US || now < time || now - time > READY_AV_AGE_NS)
        return 0;
    return sample;
}

/* The Metal time, not the arrival of the handler, is authoritative. When a
 * headless screen reports only zeros, use the age at callback as a bounded
 * estimate after a run of eight. Do not turn a drop into a shown frame. */
static inline void readyAVVideo(ReadyAVClock *clock, uint64_t begin, uint64_t shown, uint64_t callback)
{
    if (!clock || !begin || callback <= begin) return;
    if (shown) {
        if (shown <= begin || shown > callback + 1000000ull) return;
        __atomic_store_n(&clock->untimed, 0, __ATOMIC_RELAXED);
        uint64_t last = __atomic_load_n(&clock->observed, __ATOMIC_RELAXED);
        if (shown > last)
            __atomic_compare_exchange_n(&clock->observed, &last, shown, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
    } else {
        const uint64_t last = __atomic_load_n(&clock->observed, __ATOMIC_RELAXED);
        if (__atomic_add_fetch(&clock->untimed, 1, __ATOMIC_RELAXED) < 8 ||
            (last && (callback <= last || callback - last < READY_AV_AGE_NS)))
            return;
    }
    const uint64_t now = shown ? shown : callback;
    const uint64_t age = (now - begin) / 1000;
    if (age < 100 || age > READY_AV_MAX_US) return;
    uint64_t old = __atomic_load_n(&clock->video, __ATOMIC_ACQUIRE);
    const uint64_t prev = readyAVTime(old);
    if (now < prev) return;
    unsigned count = readyAVCount(old);
    int us = (int)age;
    if (!count || now - prev > READY_AV_AGE_NS || !!(old & READY_AV_GUESS) != !shown) {
        count = 1;
    } else {
        const int before = (int)readyAVUs(old);
        int delta = us - before;
        /* Bound individual spikes. Weight by elapsed time, not by frame
         * count, so 30 and 144 Hz follow sustained changes at the same rate. */
        const int weight = (int)((now - prev) / 1000000ull);
        if (count < 4) {
            /* Pipeline creation or an initial missing drawable can make
             * the first frame exceptionally late. Acquire the shorter
             * path before tracking steady-state variations. */
            us = us < before ? us : before;
        } else {
            if (delta > 24000) delta = 24000;
            if (delta < -24000) delta = -24000;
            us = before + delta * weight / (100 + weight);
        }
        if (count < 15) ++count;
    }
    const uint64_t update = readyAVStamp(now, (unsigned)us, count, !shown);
    __atomic_compare_exchange_n(&clock->video, &old, update, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
}
#endif

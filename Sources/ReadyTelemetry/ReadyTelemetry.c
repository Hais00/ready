/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only */
#include "ReadyTelemetry.h"
#include "ReadyAVClock.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static bool valid(const ReadyTelemetryShared *t)
{
    return t->magic == READY_TELEMETRY_MAGIC && t->version == READY_TELEMETRY_VERSION &&
           t->size == sizeof(ReadyTelemetryShared) && t->gpu_slots == READY_TELEMETRY_GPU_SLOTS;
}

/* --- Text blocks: sequence locks, odd while written ----------------------- */

static uint64_t text_write(uint64_t *sequence, char *block, const char *text)
{
    const uint64_t begin = __atomic_add_fetch(sequence, 1, __ATOMIC_ACQ_REL);
    size_t n = text ? strlen(text) : 0;
    if (n >= READY_TELEMETRY_TEXT) n = READY_TELEMETRY_TEXT - 1;
    if (n) memcpy(block, text, n);
    block[n] = 0;
    __atomic_store_n(sequence, begin + 1, __ATOMIC_RELEASE);
    return begin + 1;
}

/* Sequence of the copy, 0 when never written or not readable now. */
static uint64_t text_read(const uint64_t *sequence, const char *block, char *out, size_t size)
{
    if (!size) return 0;
    for (int attempt = 0; attempt < 64; ++attempt) {
        const uint64_t before = __atomic_load_n(sequence, __ATOMIC_ACQUIRE);
        if (!before) { out[0] = 0; return 0; }
        if (before & 1) { usleep(50); continue; }
        const size_t n = size < READY_TELEMETRY_TEXT ? size : READY_TELEMETRY_TEXT;
        memcpy(out, block, n);
        out[n - 1] = 0;
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (__atomic_load_n(sequence, __ATOMIC_ACQUIRE) == before) return before;
    }
    out[0] = 0;
    return 0;
}

/* The thread that shows a game's pictures writes here for each of them, and the file is on a disk. macOS writes
 * such pages out when it likes, and a store to one of them then waits for that disk. Held pages do not wait, in any
 * process, as long as one of them holds them. Best effort. */
static void hold(ReadyTelemetryShared *map)
{
    (void)mlock(map, sizeof(*map));
}

/* --- Writers ------------------------------------------------------------- */

static ReadyTelemetryShared *shared;
static pthread_once_t shared_once = PTHREAD_ONCE_INIT;

ReadyTelemetryShared *ready_telemetry_writer_open(const char *path)
{
    if (!path || !*path) return NULL;
    const int fd = open(path, O_RDWR | O_CLOEXEC);
    if (fd < 0) return NULL;
    struct stat info;
    void *map = MAP_FAILED;
    if (fstat(fd, &info) == 0 && info.st_size >= (off_t)sizeof(ReadyTelemetryShared))
        map = mmap(NULL, sizeof(ReadyTelemetryShared), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (map == MAP_FAILED) return NULL;
    if (!valid(map)) { munmap(map, sizeof(ReadyTelemetryShared)); return NULL; }
    hold(map);
    return map;
}

void ready_telemetry_writer_close(ReadyTelemetryShared *mapping)
{
    if (mapping) munmap(mapping, sizeof(*mapping));
}

static void shared_map(void)
{
    shared = ready_telemetry_writer_open(getenv(READY_TELEMETRY_ENVIRONMENT));
}

ReadyTelemetryShared *ready_telemetry_shared(void)
{
    pthread_once(&shared_once, shared_map);
    return shared;
}

void ready_telemetry_record_frame(ReadyTelemetryShared *t, uint64_t now_ns)
{
    static uint32_t self;
    if (!self) self = (uint32_t)getpid();
    uint32_t owner = __atomic_load_n(&t->frame_writer_pid, __ATOMIC_ACQUIRE);
    if (owner != self) {
        /* Another process presents (a launcher, a second window): take over
         * only when it is gone or has not shown a frame for two seconds. */
        const uint64_t count = __atomic_load_n(&t->frame_count, __ATOMIC_ACQUIRE);
        const uint64_t last = count ? t->frame_ns[(count - 1) % READY_TELEMETRY_FRAME_SLOTS] : 0;
        const bool alive = owner && (kill((pid_t)owner, 0) == 0 || errno == EPERM);
        if (alive && now_ns - last < 2000000000ull) return;
        if (!__atomic_compare_exchange_n(&t->frame_writer_pid, &owner, self, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            return;
    }
    const uint64_t n = __atomic_load_n(&t->frame_count, __ATOMIC_RELAXED);
    t->frame_ns[n % READY_TELEMETRY_FRAME_SLOTS] = now_ns;
    __atomic_store_n(&t->frame_count, n + 1, __ATOMIC_RELEASE);
}

bool ready_telemetry_take_tuning(ReadyTelemetryShared *t, uint64_t *seen, char *out, size_t size)
{
    const uint64_t now = __atomic_load_n(&t->tuning_sequence, __ATOMIC_ACQUIRE);
    if (!now || now == *seen || (now & 1)) return false;
    const uint64_t copied = text_read(&t->tuning_sequence, t->tuning, out, size);
    if (!copied) return false;
    *seen = copied;
    return true;
}

void ready_telemetry_publish_capabilities(ReadyTelemetryShared *t, const char *text)
{
    (void)text_write(&t->capability_sequence, t->capabilities, text);
}

void ready_telemetry_publish_status(ReadyTelemetryShared *t, uint64_t request, const char *text)
{
    const uint64_t begin = __atomic_add_fetch(&t->status_sequence, 1, __ATOMIC_ACQ_REL);
    t->status_request = request;
    size_t n = text ? strlen(text) : 0;
    if (n >= READY_TELEMETRY_TEXT) n = READY_TELEMETRY_TEXT - 1;
    if (n) memcpy(t->status, text, n);
    t->status[n] = 0;
    __atomic_store_n(&t->status_sequence, begin + 1, __ATOMIC_RELEASE);
}

void ready_telemetry_publish_stream_info(ReadyTelemetryShared *t, const ReadyTelemetryStreamInfo *info)
{
    const uint64_t begin = __atomic_add_fetch(&t->stream_sequence, 1, __ATOMIC_ACQ_REL);
    t->stream_info = *info;
    __atomic_store_n(&t->stream_sequence, begin + 1, __ATOMIC_RELEASE);
}

void ready_telemetry_record_stream(ReadyTelemetryShared *t, const ReadyTelemetryStreamFrame *frame)
{
    /* The process that owns the frame ring (the one presenting) writes here too. */
    if (__atomic_load_n(&t->frame_writer_pid, __ATOMIC_ACQUIRE) != (uint32_t)getpid()) return;
    const uint64_t n = __atomic_load_n(&t->stream_count, __ATOMIC_RELAXED);
    t->stream[n % READY_TELEMETRY_STREAM_SLOTS] = *frame;
    __atomic_store_n(&t->stream_count, n + 1, __ATOMIC_RELEASE);
}

/* The callback carries the original frame's timings. A missing callback
 * (including a drawable still queued) says nothing about display or drops. */
void ready_telemetry_metal_result(ReadyTelemetryShared *t, const ReadyTelemetryStreamFrame *frame)
{
    if (__atomic_load_n(&t->frame_writer_pid, __ATOMIC_ACQUIRE) != (uint32_t)getpid()) return;
    if (!__atomic_load_n(&t->metal_unshown, __ATOMIC_RELAXED)) {
        uint32_t empty = 0;
        __atomic_compare_exchange_n(&t->metal_unshown, &empty, 1, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
    }
    if (!frame->shown_ns) {
        __atomic_add_fetch(&t->metal_unshown, 1, __ATOMIC_RELAXED);
        return;
    }
    /* Metal may deliver callbacks concurrently. Serialize only the small
     * publication, never the game or GPU work. The reader orders a batch
     * by presentation time so a delayed callback cannot erase a frame. */
    static pthread_mutex_t publish = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&publish);
    ready_telemetry_record_stream(t, frame);
    pthread_mutex_unlock(&publish);
}

void ready_telemetry_kms_flip(void *context, uint64_t start, uint64_t complete)
{
    ReadyTelemetryStreamFrame entry = {.shown_ns = complete};
    if (complete > start && start && (complete - start) / 1000 <= UINT32_MAX)
        entry.latency_us = (uint32_t)((complete - start) / 1000);
    ready_telemetry_record_stream(context, &entry);
}

uint32_t ready_telemetry_requested_mbps(ReadyTelemetryShared *t)
{
    return __atomic_load_n(&t->stream_requested_mbps, __ATOMIC_ACQUIRE);
}

/* --- Readers ------------------------------------------------------------- */

struct ReadyTelemetryReader {
    ReadyTelemetryShared *map;
};

bool ready_telemetry_create(const char *path)
{
    const int fd = open(path, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    bool ok = ftruncate(fd, sizeof(ReadyAVFile)) == 0;
    ReadyTelemetryShared *t = ok ? mmap(NULL, sizeof(ReadyAVFile), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
    close(fd);
    if (t == MAP_FAILED) return false;
    memset(t, 0, sizeof(*t));
    readyAVClockInit(&((ReadyAVFile *)t)->clock);
    for (unsigned i = 0; i < READY_TELEMETRY_GPU_SLOTS; ++i) t->gpu[i] = NAN;
    t->created_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    t->size = sizeof(*t);
    t->gpu_slots = READY_TELEMETRY_GPU_SLOTS;
    t->version = READY_TELEMETRY_VERSION;
    __atomic_store_n(&t->magic, READY_TELEMETRY_MAGIC, __ATOMIC_RELEASE);
    munmap(t, sizeof(ReadyAVFile));
    return true;
}

static ReadyTelemetryReader *reader_open(const char *path, bool observer)
{
    const int fd = open(path, (observer ? O_RDONLY | O_NOFOLLOW | O_NONBLOCK : O_RDWR) | O_CLOEXEC);
    if (fd < 0) return NULL;
    struct stat info;
    void *map = MAP_FAILED;
    if (fstat(fd, &info) == 0 && info.st_size >= (off_t)sizeof(ReadyTelemetryShared) &&
        (!observer || (S_ISREG(info.st_mode) && info.st_uid == geteuid() && !(info.st_mode & 0077))))
        map = mmap(NULL, sizeof(ReadyTelemetryShared), observer ? PROT_READ : PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (map == MAP_FAILED) return NULL;
    if (!valid(map)) { munmap(map, sizeof(ReadyTelemetryShared)); return NULL; }
    ReadyTelemetryReader *reader = calloc(1, sizeof(*reader));
    if (!reader) { munmap(map, sizeof(ReadyTelemetryShared)); return NULL; }
    if (!observer) hold(map);
    reader->map = map;
    return reader;
}

ReadyTelemetryReader *ready_telemetry_reader_open(const char *path)
{
    return reader_open(path, false);
}

ReadyTelemetryReader *ready_telemetry_observer_open(const char *path)
{
    return reader_open(path, true);
}

uint32_t ready_telemetry_frame_writer(ReadyTelemetryReader *reader)
{
    return __atomic_load_n(&reader->map->frame_writer_pid, __ATOMIC_ACQUIRE);
}

void ready_telemetry_reader_close(ReadyTelemetryReader *reader)
{
    if (!reader) return;
    munmap(reader->map, sizeof(ReadyTelemetryShared));
    free(reader);
}

bool ready_telemetry_read_gpu(ReadyTelemetryReader *reader, ReadyTelemetryGPU *gpu)
{
    const ReadyTelemetryShared *t = reader->map;
    for (int attempt = 0; attempt < 64; ++attempt) {
        const uint64_t before = __atomic_load_n(&t->gpu_sequence, __ATOMIC_ACQUIRE);
        if (before & 1) { usleep(50); continue; }
        if (!before) return false;
        gpu->updated_ns = t->gpu_updated_ns;
        gpu->vendor = t->gpu_vendor;
        gpu->device = t->gpu_device;
        memcpy(gpu->driver, t->gpu_driver, sizeof(gpu->driver));
        gpu->driver[sizeof(gpu->driver) - 1] = 0;
        memcpy(&gpu->block, &t->gpu_block, offsetof(ReadyTelemetryGPUBlock, request));
        gpu->block.request = __atomic_load_n(&t->gpu_block.request, __ATOMIC_ACQUIRE);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (__atomic_load_n(&t->gpu_sequence, __ATOMIC_ACQUIRE) == before) return true;
    }
    return false;
}

uint64_t ready_telemetry_frame_count(ReadyTelemetryReader *reader)
{
    return __atomic_load_n(&reader->map->frame_count, __ATOMIC_ACQUIRE);
}

/* Copies records [*first, count) of a ring of SLOTS records of SIZE bytes. */
static size_t ring_read(const uint64_t *counter, const void *ring, size_t slots, size_t size, uint64_t *first, void *out,
                        size_t capacity)
{
    const uint64_t count = __atomic_load_n(counter, __ATOMIC_ACQUIRE);
    /* Keep a margin: the writer may be overwriting the oldest slot right now. */
    const uint64_t oldest = count > slots - 64 ? count - (slots - 64) : 0;
    uint64_t start = *first < oldest ? oldest : *first;
    if (start > count) start = count;
    size_t copied = 0;
    for (uint64_t n = start; n < count && copied < capacity; ++n, ++copied)
        memcpy((char *)out + copied * size, (const char *)ring + (n % slots) * size, size);
    /* Anything overwritten while copying is dropped from the front. */
    const uint64_t after = __atomic_load_n(counter, __ATOMIC_ACQUIRE);
    const uint64_t safe = after > slots - 64 ? after - (slots - 64) : 0;
    if (safe > start) {
        const uint64_t lost = safe - start;
        if (lost >= copied) { *first = safe; return 0; }
        memmove(out, (char *)out + lost * size, (copied - (size_t)lost) * size);
        copied -= (size_t)lost;
        start = safe;
    }
    *first = start + copied;
    return copied;
}

size_t ready_telemetry_read_frames(ReadyTelemetryReader *reader, uint64_t *first, uint64_t *out, size_t capacity)
{
    const ReadyTelemetryShared *t = reader->map;
    return ring_read(&t->frame_count, t->frame_ns, READY_TELEMETRY_FRAME_SLOTS, sizeof(*out), first, out, capacity);
}

uint32_t ready_telemetry_metal_status(ReadyTelemetryReader *reader)
{
    return __atomic_load_n(&reader->map->metal_unshown, __ATOMIC_ACQUIRE);
}

uint64_t ready_telemetry_stream_count(ReadyTelemetryReader *reader)
{
    return __atomic_load_n(&reader->map->stream_count, __ATOMIC_ACQUIRE);
}

size_t ready_telemetry_read_stream(ReadyTelemetryReader *reader, uint64_t *first, ReadyTelemetryStreamFrame *out, size_t capacity)
{
    const ReadyTelemetryShared *t = reader->map;
    return ring_read(&t->stream_count, t->stream, READY_TELEMETRY_STREAM_SLOTS, sizeof(*out), first, out, capacity);
}

bool ready_telemetry_read_stream_info(ReadyTelemetryReader *reader, ReadyTelemetryStreamInfo *info)
{
    const ReadyTelemetryShared *t = reader->map;
    for (int attempt = 0; attempt < 64; ++attempt) {
        const uint64_t before = __atomic_load_n(&t->stream_sequence, __ATOMIC_ACQUIRE);
        if (!before) return false;
        if (before & 1) { usleep(50); continue; }
        *info = t->stream_info;
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (__atomic_load_n(&t->stream_sequence, __ATOMIC_ACQUIRE) == before) return true;
    }
    return false;
}

void ready_telemetry_set_requested_mbps(ReadyTelemetryReader *reader, uint32_t mbps)
{
    __atomic_store_n(&reader->map->stream_requested_mbps, mbps, __ATOMIC_RELEASE);
    __atomic_store_n(&reader->map->stream_policy, 0, __ATOMIC_RELEASE);
}

void ready_telemetry_set_stream_policy(ReadyTelemetryReader *reader, uint32_t mbps, uint32_t chroma)
{
    uint32_t value = 0x80000000u | (chroma == 420 ? 0x40000000u : 0) | (mbps & 0x3fffffffu);
    __atomic_store_n(&reader->map->stream_requested_mbps, mbps, __ATOMIC_RELEASE);
    __atomic_store_n(&reader->map->stream_policy, value, __ATOMIC_RELEASE);
}

uint64_t ready_telemetry_set_tuning(ReadyTelemetryReader *reader, const char *text)
{
    return text_write(&reader->map->tuning_sequence, reader->map->tuning, text);
}

uint64_t ready_telemetry_read_capabilities(ReadyTelemetryReader *reader, char *out, size_t size)
{
    return text_read(&reader->map->capability_sequence, reader->map->capabilities, out, size);
}

uint64_t ready_telemetry_read_status(ReadyTelemetryReader *reader, uint64_t *request, char *out, size_t size)
{
    const ReadyTelemetryShared *t = reader->map;
    for (int attempt = 0; attempt < 64; ++attempt) {
        const uint64_t before = __atomic_load_n(&t->status_sequence, __ATOMIC_ACQUIRE);
        if (!before) { if (size) out[0] = 0; return 0; }
        if (before & 1) { usleep(50); continue; }
        const uint64_t answered = t->status_request;
        const size_t n = size < READY_TELEMETRY_TEXT ? size : READY_TELEMETRY_TEXT;
        if (n) { memcpy(out, t->status, n); out[n - 1] = 0; }
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (__atomic_load_n(&t->status_sequence, __ATOMIC_ACQUIRE) == before) {
            if (request) *request = answered;
            return before;
        }
    }
    return 0;
}

void ready_telemetry_set_sensor_mode(ReadyTelemetryReader *reader, uint32_t mode)
{
    if (reader && mode <= 2) __atomic_store_n(&reader->map->sensor_mode, mode, __ATOMIC_RELEASE);
}

void ready_telemetry_request_sensors(ReadyTelemetryReader *reader, uint64_t mask)
{
    if (reader) __atomic_store_n(&reader->map->gpu_block.request, READY_GPU_REQUEST_V1 | (mask & READY_GPU_ALL),
                                 __ATOMIC_RELEASE);
}

void ready_telemetry_enable_gpu_clock(ReadyTelemetryReader *reader, bool enabled)
{
    __atomic_store_n(&reader->map->gpu_frame_enabled, enabled ? 1u : 0u, __ATOMIC_RELEASE);
}

void ready_telemetry_record_gpu_frame(ReadyTelemetryShared *t, uint64_t host_ns, uint64_t duration_ns)
{
    if (__atomic_load_n(&t->frame_writer_pid, __ATOMIC_ACQUIRE) != (uint32_t)getpid()) return;
    const uint64_t n = __atomic_load_n(&t->gpu_frame_count, __ATOMIC_RELAXED);
    t->gpu_frames[n % READY_TELEMETRY_FRAME_SLOTS] = (ReadyTelemetryGPUFrame){host_ns, duration_ns};
    __atomic_store_n(&t->gpu_frame_count, n + 1, __ATOMIC_RELEASE);
}

uint64_t ready_telemetry_gpu_frame_count(ReadyTelemetryReader *reader)
{
    return __atomic_load_n(&reader->map->gpu_frame_count, __ATOMIC_ACQUIRE);
}

size_t ready_telemetry_read_gpu_frames(ReadyTelemetryReader *reader, uint64_t *first, ReadyTelemetryGPUFrame *out, size_t capacity)
{
    const ReadyTelemetryShared *t = reader->map;
    return ring_read(&t->gpu_frame_count, t->gpu_frames, READY_TELEMETRY_FRAME_SLOTS, sizeof(*out), first, out, capacity);
}

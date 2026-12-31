/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef READY_LINUX_AUDIO_RING_H
#define READY_LINUX_AUDIO_RING_H

#include <stdbool.h>
#include <stdint.h>
#include <stdatomic.h>
#include <string.h>

/* WSD v1 PCM wire layout. See Engine/LinuxWine/source.json, the pinned
 * wineobeliskaudio.drv/wsd_protocol.h and the interoperability notes in
 * Engine/LinuxWine/README.md. Interleaved little-endian whole frames. */
enum { pcmS16 = 1, pcmS24, pcmS32, pcmF32, pcmU8 };
typedef struct {
    uint32_t id, format, rate, channels, frameBytes, frames;
    uint64_t offset, size;
} ReadyAudioOpen;
typedef struct { uint32_t id, reserved; } ReadyAudioCommand;
typedef struct {
    _Atomic uint64_t written, read, underrun;
    uint64_t reserved[5];
    uint8_t pcm[];
} ReadyAudioRing;

_Static_assert(sizeof(ReadyAudioOpen) == 40 && sizeof(ReadyAudioCommand) == 8 &&
               sizeof(ReadyAudioRing) == 64 && ATOMIC_LLONG_LOCK_FREE == 2, "WSD audio ABI");

/* The layout lives on the host. Only the cursors and PCM can change under
 * the callback. Acquire the producer's publication before accessing PCM,
 * then release the consumed slots. At most two copies, even at wrap. */
static inline void readyAudioCopy(const ReadyAudioOpen *o, ReadyAudioRing *ring, uint64_t position,
                                  void *buffer, uint32_t frames, bool input)
{
    size_t index = position % o->frames;
    size_t head = o->frames - index;
    if (head > frames) head = frames;
    head *= o->frameBytes;
    size_t tail = (size_t)frames * o->frameBytes - head;
    uint8_t *start = ring->pcm + index * o->frameBytes;
    uint8_t *next = (uint8_t *)buffer + head;
    if (input) {
        memcpy(start, buffer, head);
        if (tail) memcpy(ring->pcm, next, tail);
    } else {
        memcpy(buffer, start, head);
        if (tail) memcpy(next, ring->pcm, tail);
    }
}

static inline uint32_t readyAudioRender(const ReadyAudioOpen *o, ReadyAudioRing *ring,
                                        void *out, uint32_t frames)
{
    uint64_t read = atomic_load_explicit(&ring->read, memory_order_relaxed);
    uint64_t end = atomic_load_explicit(&ring->written, memory_order_acquire);
    uint64_t available = end - read;
    if (end < read || available > o->frames) available = 0;
    uint32_t n = available < frames ? (uint32_t)available : frames;
    if (n) {
        readyAudioCopy(o, ring, read, out, n, false);
        atomic_store_explicit(&ring->read, read + n, memory_order_release);
    }
    if (n < frames) {
        memset((uint8_t *)out + (size_t)n * o->frameBytes, o->format == pcmU8 ? 128 : 0,
               (size_t)(frames - n) * o->frameBytes);
        atomic_fetch_add_explicit(&ring->underrun, frames - n, memory_order_relaxed);
    }
    return n;
}

static inline void readyAudioCapture(const ReadyAudioOpen *o, ReadyAudioRing *ring,
                                     void *samples, uint32_t frames)
{
    uint64_t written = atomic_load_explicit(&ring->written, memory_order_relaxed);
    uint64_t read = atomic_load_explicit(&ring->read, memory_order_acquire);
    uint64_t used = written - read;
    uint32_t freeFrames = read <= written && used <= o->frames ? o->frames - (uint32_t)used : 0;
    uint32_t n = frames < freeFrames ? frames : freeFrames;
    if (n > UINT64_MAX - written) n = 0;
    if (n) {
        readyAudioCopy(o, ring, written, samples, n, true);
        atomic_store_explicit(&ring->written, written + n, memory_order_release);
    }
    if (n < frames) atomic_fetch_add_explicit(&ring->underrun, frames - n, memory_order_relaxed);
}

#endif

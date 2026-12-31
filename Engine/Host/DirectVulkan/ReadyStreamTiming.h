/* SPDX-License-Identifier: GPL-3.0-only */
#pragma once
#include "ReadyAVClock.h"
#include "ReadyPresentationPolicy.h"
#include <stdio.h>
#include <time.h>

/* Both endpoints use CLOCK_UPTIME_RAW. Metal can report the presentation
 * before the worker has finished with the command buffer. The caller joins
 * the two arrivals before publishing these fields. */
typedef struct ReadyStreamTiming {
    uint64_t begin, submit, fence, packetStart, packetEnd;
    uint64_t acquire, drawable, decoded, shown, callback;
    uint32_t encodeUs, bytes;
    bool trace;
} ReadyStreamTiming;

// A launcher may keep its own swapchain after the game takes over.
// Its delayed callbacks must not steer the new writer's audio.
static inline bool readyStreamOwner(const ReadyTelemetryShared *mapping)
{
    return mapping && __atomic_load_n(&mapping->frame_writer_pid, __ATOMIC_ACQUIRE) == (uint32_t)getpid();
}

static inline bool readyStreamTrace(void)
{
    const char *on = getenv("READY_PYROWAVE_TIMING");
    return on && !strcmp(on, "1");
}

static inline uint32_t readyStreamUs(uint64_t end, uint64_t start)
{
    if (!start || end <= start) return 0;
    uint64_t us = (end - start) / 1000;
    return us > UINT32_MAX ? UINT32_MAX : (uint32_t)us;
}

static inline ReadyTelemetryStreamFrame readyStreamFinish(ReadyAVClock *clock, const ReadyStreamTiming *t)
{
    ReadyTelemetryStreamFrame entry = {0};
    entry.shown_ns = t->shown;
    entry.latency_us = readyStreamUs(t->shown, t->begin);
    entry.gpu_us = readyStreamUs(t->fence, t->submit);
    entry.encode_us = t->encodeUs;
    entry.bytes = t->bytes;
    const uint32_t packet = readyStreamUs(t->packetEnd, t->packetStart);
    const uint32_t drawable = readyStreamUs(t->drawable, t->acquire);
    const uint32_t metal = readyStreamUs(t->decoded, t->drawable);
    entry.decode_us = t->bytes ? packet + metal : 0;
    entry.display_us = drawable + readyStreamUs(t->shown, t->decoded);
    if (t->bytes) readyAVVideo(clock, t->begin, t->shown, t->callback);
    if (t->trace && t->bytes) {
        const uint64_t audio = clock ? readyAVRead(&clock->audio, t->callback) : 0;
        const uint64_t pad = clock ? readyAVRead(&clock->correction, t->callback) : 0;
        const uint64_t video = clock ? readyAVRead(&clock->video, t->callback) : 0;
        fprintf(stderr,
                "READY_PYROWAVE_TIMING begin_ns=%llu bytes=%u queue_us=%u fence_us=%u encode_us=%u "
                "packet_us=%u output_queue_us=%u drawable_us=%u metal_us=%u shown_us=%u callback_us=%u "
                "video_us=%u estimated=%u audio_us=%u pad_us=%u removed_padding=%u\n",
                (unsigned long long)t->begin, t->bytes, readyStreamUs(t->submit, t->begin), entry.gpu_us, t->encodeUs,
                packet, readyStreamUs(t->acquire, t->packetEnd), drawable, metal, entry.latency_us,
                readyStreamUs(t->callback, t->begin), readyAVUs(video), !!(video & READY_AV_GUESS), readyAVUs(audio),
                readyAVUs(pad), clock ? __atomic_load_n(&clock->removedPadding, __ATOMIC_RELAXED) : 0u);
    }
    return entry;
}

/* Keep the user's single-frame queue or low-latency Mailbox preset.
 * Neither setting should wait for a later display refresh to match audio. */
static inline bool readyStreamMayWait(ReadyPresentationPolicy policy)
{
    return policy.flight != 1 && policy.queue != 1;
}

/* When the audio device itself is later, request the refresh nearest its
 * uncorrected deadline. No CPU sleep, no added wait for Immediate or
 * low-latency playback, and never lengthen video based on a dropped frame.
 * Always use the original audio time, not audio + our own delay. */
static inline double readyStreamTarget(ReadyAVClock *clock, uint64_t begin, uint64_t now, uint64_t refresh, bool allow)
{
    if (!clock || !begin || !allow || begin > now || !refresh) return 0;
    const uint64_t audio = readyAVRead(&clock->audio, now);
    const uint64_t video = readyAVRead(&clock->video, now);
    // Feeding the applied audio delay back into this decision can make
    // adjacent refreshes alternate indefinitely at a fixed frame rate.
    if (!audio || !video || (video & READY_AV_GUESS)) return 0;
    const uint64_t limit = refresh < 16000000ull ? refresh : 16000000ull;
    const uint64_t due = begin + 1000ull * readyAVUs(audio);
    if (due <= now + refresh / 2 + 1000000ull) return 0;
    const uint64_t target = due - refresh / 2;
    return (double)(target < now + limit ? target : now + limit) * 1.0e-9;
}

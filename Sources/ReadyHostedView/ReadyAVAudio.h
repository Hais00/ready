/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef READY_AV_AUDIO_H
#define READY_AV_AUDIO_H

#include "../ReadyTelemetry/include/ReadyAVClock.h"
#include <AudioToolbox/AudioToolbox.h>
#include <mach/mach_time.h>
#include <math.h>
#include <time.h>

/* One render stream, owned by its existing serialized audio callback.
 * Never hold a game buffer to delay playout. A stalled producer must still
 * see reads, padding and its device clock progress at the hardware rate. */
enum { readyAVMaxDelayMs = 96, readyAVMaxChannels = 32 };
typedef struct ReadyAVAudio {
    ReadyAVClock *clock;
    mach_timebase_info_data_t timebase;
    uint32_t rate, channels, format, planes, unit, stride;
    uint32_t capacity, cursor, valid;
    uint64_t previous, writtenAt, lastAudio;
    uint32_t remaining, written, measured, confidence;
    uint32_t silent, id, deadline;
    bool started;
    double delay, target;
    uint8_t history[];
} ReadyAVAudio;

static inline ReadyAVAudio *readyAVAudioCreate(ReadyAVClock *clock, uint32_t rate, uint32_t channels, uint32_t format,
                                               uint32_t planar)
{
    const unsigned bytes[] = {0, 2, 3, 4, 4, 1, 8};
    if (!clock || rate < 4000 || rate > 384000 || !channels || channels > readyAVMaxChannels || !format ||
        format >= sizeof(bytes) / sizeof(bytes[0]) || planar > 1)
        return NULL;
    const uint32_t capacity = (rate * readyAVMaxDelayMs + 999) / 1000 + 2;
    const size_t size = (size_t)capacity * channels * bytes[format];
    if (size > 4u * 1024u * 1024u) return NULL;
    ReadyAVAudio *a = (ReadyAVAudio *)calloc(1, sizeof(*a) + size);
    if (!a) return NULL;
    if (mach_timebase_info(&a->timebase) != KERN_SUCCESS || !a->timebase.denom) {
        free(a);
        return NULL;
    }
    a->clock = clock;
    a->id = __atomic_add_fetch(&clock->serial, 1, __ATOMIC_RELAXED);
    a->rate = rate;
    a->channels = channels;
    a->format = format;
    a->unit = bytes[format];
    a->planes = planar ? channels : 1;
    a->stride = planar ? a->unit : channels * a->unit;
    a->capacity = capacity;
    /* Fault in storage outside the render callback. RESET invalidates data
     * by moving a cursor instead of touching the whole allocation. */
    memset(a->history, format == 5 ? 128 : 0, size);
    return a;
}

static inline void readyAVAudioDestroy(ReadyAVAudio *a)
{
    free(a);
}
static inline void readyAVAudioPause(ReadyAVAudio *a)
{
    if (!a) return;
    a->previous = a->writtenAt = a->lastAudio = 0;
    a->written = a->remaining = a->confidence = a->measured = a->deadline = 0;
}
static inline void readyAVAudioReset(ReadyAVAudio *a)
{
    if (!a) return;
    readyAVAudioPause(a);
    a->cursor = a->valid = a->silent = 0;
    a->started = false;
    a->delay = a->target = 0;
}

/* Darwin supplies the actual time of the last ReleaseBuffer. The WSD
 * producer does not timestamp writes, so infer its last batch from the
 * difference between successive cursor observations. */
static inline void readyAVAudioWrite(ReadyAVAudio *a, uint32_t frames)
{
    if (a && frames) {
        a->written = frames;
        a->writtenAt = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    }
}

static inline void readyAVAudioMeasure(ReadyAVAudio *a, uint64_t now, uint64_t output, uint32_t queued, uint32_t frames)
{
    const uint64_t elapsed = now > a->previous ? now - a->previous : 0;
    bool direct = a->writtenAt != 0;
    uint32_t added = direct ? a->written : queued >= a->remaining ? queued - a->remaining : 0;
    uint64_t receipt = direct ? a->writtenAt : now - elapsed / 2;
    bool usable =
        direct ? receipt <= now && now - receipt <= 200000000ull : a->previous && elapsed && elapsed < 100000000ull;
    a->previous = now;
    a->remaining = queued > frames ? queued - frames : 0;
    a->writtenAt = 0;
    a->written = 0;
    if (queued < frames) __atomic_add_fetch(&a->clock->underruns, 1, __ATOMIC_RELAXED);
    if (!usable || !added || added > queued || queued > a->rate / 2 || output < receipt ||
        output - receipt > READY_AV_MAX_US * 1000ull)
        return;
    /* The leading sample of the last write follows all outstanding older
     * frames. mHostTime is its hardware timeline, including the output lead. */
    const uint64_t age = (output - receipt) / 1000 + (uint64_t)(queued - added) * 1000000 / a->rate;
    if (age > READY_AV_MAX_US) return;
    if (!a->confidence || now < a->lastAudio || now - a->lastAudio > READY_AV_AGE_NS) {
        a->measured = (uint32_t)age;
        a->confidence = 1;
    } else {
        const int error = (int)age - (int)a->measured;
        const int delta = error > 18000 ? 18000 : error < -18000 ? -18000 : error;
        a->measured = (uint32_t)((int)a->measured + delta / (a->confidence < 4 ? 2 : 8));
        if (a->confidence < 15) ++a->confidence;
    }
    a->lastAudio = now;
    /* Leave the video deadline alone during startup and small changes
     * of mixer phase. Independent streams still track video individually. */
    if (!a->deadline || abs((int)a->deadline - (int)a->measured) > 1000) a->deadline = a->measured;
}

/* One audio source drives the reverse (video) correction at a time.
 * Device recreation, an incidental sound or a second movie track should
 * not switch the target every callback. A quiet source yields after 100 ms. */
static inline void readyAVAudioPublish(ReadyAVAudio *a, uint64_t now, bool inferred, bool estimatedVideo)
{
    if (a->confidence < 4 || a->lastAudio != now) return;
    const uint32_t ms = (uint32_t)(now / 1000000ull);
    uint64_t lane = __atomic_load_n(&a->clock->speaker, __ATOMIC_RELAXED);
    if ((uint32_t)lane != a->id && lane && ms - (uint32_t)(lane >> 32) < 200) return;
    const bool quiet = a->silent >= a->rate / 10;
    const uint64_t claim = (uint64_t)ms << 32 | a->id;
    if (!quiet &&
        !__atomic_compare_exchange_n(&a->clock->speaker, &lane, claim, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        return;
    if (quiet && (uint32_t)lane != a->id) return;
    __atomic_store_n(&a->clock->audio, readyAVStamp(now, a->deadline, a->confidence, inferred), __ATOMIC_RELEASE);
    __atomic_store_n(&a->clock->correction,
                     readyAVStamp(now, (uint32_t)(a->delay * 1.0e6 / a->rate), a->confidence, estimatedVideo),
                     __ATOMIC_RELEASE);
}

/* Read/write packed and planar PCM without alignment assumptions. The
 * steady-state integer delay copies whole frames bit-for-bit. */
static inline double readyAVSample(const uint8_t *p, uint32_t format)
{
    switch (format) {
    case 1: {
        int16_t v;
        memcpy(&v, p, 2);
        return v;
    }
    case 2:
        return (int32_t)(((uint32_t)p[2] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[0] << 8)) / 256;
    case 3: {
        int32_t v;
        memcpy(&v, p, 4);
        return v;
    }
    case 4: {
        float v;
        memcpy(&v, p, 4);
        return v;
    }
    case 5:
        return (int)*p - 128;
    default: {
        double v;
        memcpy(&v, p, 8);
        return v;
    }
    }
}

static inline void readyAVStore(uint8_t *p, uint32_t format, double v)
{
    switch (format) {
    case 1: {
        int16_t s = (int16_t)lrint(v);
        memcpy(p, &s, 2);
        break;
    }
    case 2: {
        int32_t s = (int32_t)lrint(v);
        memcpy(p, &s, 3);
        break;
    }
    case 3: {
        int32_t s = (int32_t)lrint(v);
        memcpy(p, &s, 4);
        break;
    }
    case 4: {
        float s = (float)v;
        memcpy(p, &s, 4);
        break;
    }
    case 5:
        *p = (uint8_t)(128 + lrint(v));
        break;
    default:
        memcpy(p, &v, 8);
        break;
    }
}

static inline void readyAVAudioDelay(ReadyAVAudio *a, AudioBufferList *buffers, uint32_t frames)
{
    /* Slew in the time domain. Never discard an entire PCM block or
     * stop an audio unit to chase a frame. All channels use one phase. */
    const double limit = (fabs(a->target - a->delay) > 0.012 * a->rate) ? 0.010 : 0.004;
    double step = (a->target - a->delay) / frames;
    if (step > limit) step = limit;
    if (step < -limit) step = -limit;
    const unsigned stride = a->stride;
    for (uint32_t i = 0; i < frames; ++i) {
        double remaining = a->target - a->delay;
        if (fabs(remaining) <= fabs(step) + 1e-8)
            a->delay = a->target;
        else
            a->delay += step;
        const uint32_t lag = (uint32_t)a->delay;
        const double mix = a->delay - lag;
        const uint32_t here = a->cursor >= lag ? a->cursor - lag : a->cursor + a->capacity - lag;
        const uint32_t older = here ? here - 1 : a->capacity - 1;
        if (a->valid < a->capacity) ++a->valid;
        for (unsigned plane = 0; plane < a->planes; ++plane) {
            uint8_t *sample = (uint8_t *)buffers->mBuffers[plane].mData + (size_t)i * stride;
            uint8_t *ring = a->history + (size_t)plane * a->capacity * stride;
            memcpy(ring + a->cursor * stride, sample, stride);
            if (lag >= a->valid)
                memset(sample, a->format == 5 ? 128 : 0, stride);
            else if (!mix)
                memcpy(sample, ring + here * stride, stride);
            else {
                for (unsigned ch = 0; ch < stride; ch += a->unit) {
                    const double x = readyAVSample(ring + here * stride + ch, a->format);
                    const double y = lag + 1 < a->valid ? readyAVSample(ring + older * stride + ch, a->format) : x;
                    readyAVStore(sample + ch, a->format, x + mix * (y - x));
                }
            }
        }
        if (++a->cursor == a->capacity) a->cursor = 0;
    }
}

static inline bool readyAVSilent(const ReadyAVAudio *a, const AudioBufferList *buffers, uint32_t frames)
{
    for (unsigned plane = 0; plane < a->planes; ++plane) {
        const uint8_t *p = (const uint8_t *)buffers->mBuffers[plane].mData;
        const size_t n = (size_t)frames * a->stride;
        const uint8_t zero = a->format == 5 ? 128 : 0;
        if (*p == zero && !memcmp(p, p + 1, n - 1)) continue;
        if (a->format != 4 && a->format != 6) return false;
        /* Some mixers produce negative floating-point zero. */
        for (size_t j = 0; j < n; j += a->unit)
            if (readyAVSample(p + j, a->format) != 0) return false;
    }
    return true;
}

static inline bool readyAVAudioRenderAt(ReadyAVAudio *a, uint64_t now, uint64_t output, uint32_t queued,
                                        uint32_t frames, AudioBufferList *buffers)
{
    if (!a || !frames || !buffers || buffers->mNumberBuffers != a->planes) return false;
    for (unsigned i = 0; i < a->planes; ++i) {
        const AudioBuffer *b = &buffers->mBuffers[i];
        if (!b->mData || frames > b->mDataByteSize / a->stride || b->mNumberChannels != a->channels / a->planes)
            return false;
    }
    /* Only the first render after opening or resetting can pre-roll. A
     * returning video clock must never insert a gap into ongoing audio. */
    const bool first = !a->started;
    const uint64_t video = readyAVRead(&a->clock->video, now);
    if (!video && !a->delay) {
        uint64_t warming = __atomic_load_n(&a->clock->video, __ATOMIC_RELAXED);
        if (!warming || now < readyAVTime(warming) || now - readyAVTime(warming) > READY_AV_AGE_NS) {
            readyAVAudioReset(a);
            a->started = true;
            return false;
        }
    }
    if (a->previous && (now < a->previous || now - a->previous > READY_AV_AGE_NS)) readyAVAudioReset(a);
    a->started = true;
    const bool inferred = !a->writtenAt;
    const uint32_t previousSilence = a->silent;
    a->silent = queued < frames || !readyAVSilent(a, buffers, frames) ? 0
                : frames > a->rate - a->silent                        ? a->rate
                                                                      : a->silent + frames;
    readyAVAudioMeasure(a, now, output, queued, frames);
    __atomic_add_fetch(&a->clock->renders, 1, __ATOMIC_RELAXED);
    const bool beforeOutput = first || (a->delay > 0 && a->valid <= a->delay);
    const bool priming = beforeOutput && video && queued >= frames && queued <= a->rate / 2 && output >= now &&
                         output - now < READY_AV_MAX_US * 1000ull;
    if (priming || (video && a->confidence >= 4 && now >= a->lastAudio && now - a->lastAudio <= READY_AV_AGE_NS)) {
        uint32_t reference = a->measured;
        if (priming && (first || !a->confidence)) {
            /* The end of the initially queued audio gives a conservative
             * first estimate until two cursor observations are available. */
            reference = (uint32_t)((output - now) / 1000 + (uint64_t)queued * 1000000 / a->rate);
            if (reference < a->measured) reference = a->measured;
        }
        const int offset = (int)readyAVUs(video) - (int)reference;
        const int cap = readyAVMaxDelayMs * 1000;
        const uint32_t us = offset > cap ? (uint32_t)cap : offset > 2000 ? (uint32_t)offset : 0;
        const double target = (double)(((uint64_t)us * a->rate + 500000) / 1000000);
        if (!target || fabs(target - a->target) >= 0.002 * a->rate) a->target = target;
        if (priming) a->delay = a->target < a->valid ? a->valid : a->target;
    } else if (!video || !a->confidence || now < a->lastAudio || now - a->lastAudio > READY_AV_AGE_NS) {
        a->target = 0;
    }
    /* Only jump across confirmed digital silence, on every channel.
     * A silent input block alone says nothing about the previous audio
     * still in flight. Otherwise use the continuous slew. */
    if (previousSilence >= a->delay && previousSilence >= a->target) a->delay = a->target;
    const bool active = a->delay > 0 || a->target > 0;
    if (active) {
        readyAVAudioDelay(a, buffers, frames);
        if (queued < frames) {
            /* The callback has already played this interval. At most the
             * last floor(delay) frames are still unheard. Discard only
             * their synthetic underrun padding and shorten the delay by
             * the same amount, leaving the next read position unchanged.
             * The next real write then follows the last valid PCM frame. */
            uint32_t unused = frames - queued;
            if (unused > (uint32_t)a->delay) unused = (uint32_t)a->delay;
            a->cursor = (a->cursor + a->capacity - unused) % a->capacity;
            a->valid = unused > a->valid ? 0 : a->valid - unused;
            a->delay -= unused;
            if (unused) __atomic_add_fetch(&a->clock->removedPadding, unused, __ATOMIC_RELAXED);
        }
    } else
        a->valid = 0;
    readyAVAudioPublish(a, now, inferred, (video & READY_AV_GUESS) != 0);
    return active;
}

static inline bool readyAVAudioRender(ReadyAVAudio *a, uint64_t host_ticks, uint32_t queued, uint32_t frames,
                                      AudioBufferList *buffers)
{
    if (!a) return false;
    const uint64_t output = (uint64_t)(((__uint128_t)host_ticks * a->timebase.numer) / a->timebase.denom);
    return readyAVAudioRenderAt(a, clock_gettime_nsec_np(CLOCK_UPTIME_RAW), output, queued, frames, buffers);
}
#endif

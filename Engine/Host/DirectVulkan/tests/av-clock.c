/* SPDX-License-Identifier: GPL-3.0-only */
// Deterministic host time. No audio device, output window, or GPU.
#include "ReadyStreamTiming.h"
#include "ReadyAVAudio.h"
#include <assert.h>
#include <stdio.h>
#ifdef NDEBUG
#error Enable assertions
#endif

static const uint64_t base = 10000000000ull;
static const uint64_t ms = 1000000ull;

static void measure(void)
{
    ReadyAVClock clock;
    readyAVClockInit(&clock);
    ReadyStreamTiming t = {.begin = base,
                           .submit = base + 3 * ms,
                           .fence = base + 12 * ms,
                           .packetStart = base + 12 * ms,
                           .packetEnd = base + 13 * ms,
                           .acquire = base + 15 * ms,
                           .drawable = base + 21 * ms,
                           .decoded = base + 24 * ms,
                           .shown = base + 31 * ms,
                           .callback = base + 42 * ms,
                           .encodeUs = 4700,
                           .bytes = 1000000};
    ReadyTelemetryStreamFrame entry = readyStreamFinish(&clock, &t);
    assert(entry.shown_ns == t.shown && entry.latency_us == 31000);
    assert(entry.encode_us == 4700 && entry.gpu_us == 9000);
    assert(entry.decode_us == 4000 && entry.display_us == 13000);
    assert(!readyAVRead(&clock.video, t.callback));
    for (unsigned i = 1; i < 10; ++i) {
        uint64_t start = base + i * 17 * ms;
        readyAVVideo(&clock, start, start + 31 * ms, start + 59 * ms);
    }
    const uint64_t stable = readyAVRead(&clock.video, base + 220 * ms);
    assert(readyAVUs(stable) == 31000 && !(stable & READY_AV_GUESS));
    readyAVVideo(&clock, base, base + 8 * ms, base + 240 * ms);
    assert(clock.video == stable);
    // A real callback with no presented time is not a displayed frame.
    t.shown = 0;
    for (unsigned i = 0; i < 14; ++i) {
        t.begin = base + 221 * ms + i * 16 * ms;
        t.callback = t.begin + 27 * ms;
        entry = readyStreamFinish(&clock, &t);
        assert(!entry.shown_ns && !entry.latency_us);
    }
    assert(clock.video == stable && !readyAVRead(&clock.video, base + 950 * ms));
    readyAVClockInit(&clock);
    for (unsigned i = 0; i < 11; ++i) {
        t.begin += 16 * ms;
        t.callback = t.begin + 27 * ms;
        readyStreamFinish(&clock, &t);
        if (i < 10) assert(!readyAVRead(&clock.video, t.callback));
    }
    assert(readyAVUs(clock.video) == 27000 && (clock.video & READY_AV_GUESS));
    clock.audio = readyAVStamp(t.callback, 60000, 10, false);
    assert(!readyStreamTarget(&clock, t.callback, t.callback + ms, 16 * ms, true));
    const uint64_t value = clock.video;
    t.bytes = 0;
    t.shown = t.callback;
    readyStreamFinish(&clock, &t);
    assert(clock.video == value);
}

static void tone(ReadyAVAudio *audio, uint64_t now, uint32_t delay, bool quiet)
{
    float frame[960];
    for (unsigned i = 0; i < 480; ++i) {
        frame[2 * i] = quiet ? 0.0f : 0.125f;
        frame[2 * i + 1] = -frame[2 * i];
    }
    AudioBufferList out = {.mNumberBuffers = 1, .mBuffers = {{2, sizeof(frame), frame}}};
    audio->writtenAt = now - 1000000;
    audio->written = 480;
    readyAVAudioRenderAt(audio, now, now + 1000ull * (delay - 11000), 960, 480, &out);
    for (unsigned i = 0; i < 480; ++i)
        assert(frame[2 * i] == -frame[2 * i + 1]);
}

/* The controller may change the display deadline, and the next audio
 * adjustment will observe the actual resulting vblank. Do not feed the
 * added audio delay into the video deadline in this loop. */
static void cadence(unsigned hz, unsigned phaseUs, unsigned audioUs, bool jitter)
{
    ReadyAVClock clock;
    readyAVClockInit(&clock);
    ReadyAVAudio *a = readyAVAudioCreate(&clock, 48000, 2, 4, 0);
    assert(a);
    const uint64_t refresh = (1000000000ull + hz / 2) / hz;
    uint64_t nextAudio = base, previous = 0;
    unsigned deferred = 0;
    double worst = 0;
    for (unsigned i = 0; i < 12 * hz; ++i) {
        uint64_t begin = base + i * 2 * refresh + phaseUs * 1000ull;
        uint64_t now = begin + 3 * ms;
        while (nextAudio <= now) {
            int change = jitter ? ((int)((nextAudio / (10 * ms)) % 80) - 40) * 15 : 0;
            tone(a, nextAudio, audioUs + change, false);
            nextAudio += 10 * ms;
        }
        assert(!readyStreamTarget(&clock, begin, now, refresh, false));
        uint64_t requested = llround(readyStreamTarget(&clock, begin, now, refresh, true) * 1e9);
        if (requested) {
            assert(requested <= now + refresh && requested <= now + 16 * ms);
            deferred++;
        }
        uint64_t ready = now + ms;
        if (ready < requested) ready = requested;
        const uint64_t shown = base + (ready - base + refresh - 1) / refresh * refresh;
        while (nextAudio <= shown) {
            int change = jitter ? ((int)((nextAudio / (10 * ms)) % 80) - 40) * 15 : 0;
            tone(a, nextAudio, audioUs + change, false);
            nextAudio += 10 * ms;
        }
        readyAVVideo(&clock, begin, shown, shown + 200000);
        if (i >= hz) {
            assert(shown == previous + 2 * refresh);
            const double error = fabs((shown - begin) / 1e6 - audioUs / 1000.0 - a->delay / 48.);
            if (error > worst) worst = error;
        }
        previous = shown;
    }
    assert(deferred > 0);
    assert(worst <= 0.5 * refresh / 1e6 + 2.0);
    printf("cadence %u Hz max residual %.3f ms\n", hz, worst);
    readyAVAudioDestroy(a);
}

static void acquire(void)
{
    ReadyAVClock clock;
    readyAVClockInit(&clock);
    ReadyAVAudio *a = readyAVAudioCreate(&clock, 48000, 2, 4, 0);
    ReadyAVAudio *b = readyAVAudioCreate(&clock, 48000, 2, 4, 0);
    assert(a && b);
    for (unsigned i = 0; i < 25; ++i) {
        const uint64_t now = base + i * 10 * ms;
        readyAVVideo(&clock, now - (i ? 50 : 180) * ms, now, now);
        tone(a, now, 20000, i < 14);
        if (i > 6) assert(fabs(a->delay / 48. - 30.) < 0.02);
        if (i > 15) {
            tone(b, now, 42000, false);
            assert(readyAVUs(clock.audio) == 20000);
        }
    }
    readyAVAudioPause(a);
    const double paused = a->delay;
    assert(paused > 0 && a->valid);
    readyAVAudioReset(a);
    assert(!a->delay && !a->valid && !a->writtenAt);
    readyAVAudioDestroy(a);
    readyAVAudioDestroy(b);
    assert(!readyStreamMayWait((ReadyPresentationPolicy){.flight = 1}));
    assert(!readyStreamMayWait((ReadyPresentationPolicy){.mode = READY_MODE_MAILBOX, .queue = 1, .flight = 2}));
}

/* A 44.1 kHz device pulls 557 or 558 guest frames at 48 kHz. During
 * three consecutive callbacks the producer supplied 216, 0 and 480
 * frames. The unplayed 25 ms of PCM covers the 976-frame shortage. */
static void shortage(void)
{
    ReadyAVClock clock;
    readyAVClockInit(&clock);
    ReadyAVAudio *a = readyAVAudioCreate(&clock, 48000, 1, 4, 0);
    assert(a);
    unsigned emitted = 0, input = 0, started = 0;
    float previous = 0;
    for (unsigned i = 0; i < 100; ++i) {
        const unsigned frames = i % 3 == 2 ? 558 : 557;
        const unsigned queued = i == 60 ? 216 : i == 61 ? 0 : i == 62 ? 480 : frames;
        const uint64_t now = base + 11610000ull * i;
        float pcm[558] = {0};
        AudioBufferList buffers = {.mNumberBuffers = 1, .mBuffers = {{1, sizeof(pcm), pcm}}};
        clock.video = readyAVStamp(now, 35000, 15, false);
        for (unsigned j = 0; j < queued; ++j)
            pcm[j] = ++input;
        a->written = queued;
        a->writtenAt = now - ms;
        assert(readyAVAudioRenderAt(a, now, now + 9 * ms, queued, frames, &buffers));
        for (unsigned j = 0; j < frames; ++j) {
            if (!started && pcm[j] == 0) continue;
            if (!started) {
                assert(pcm[j] == 1 && emitted + j == 1200);
                started = 1;
            }
            const float step = pcm[j] - previous;
            assert(step > 0.97f && step < 1.03f);
            previous = pcm[j];
        }
        emitted += frames;
    }
    assert(started && clock.removedPadding == 976 && clock.underruns == 3);
    readyAVAudioDestroy(a);
}

static void formats(void)
{
    ReadyAVClock clock;
    readyAVClockInit(&clock);
    for (unsigned fmt = 1; fmt <= 6; ++fmt) {
        for (unsigned planar = 0; planar < 2; ++planar) {
            ReadyAVAudio *a = readyAVAudioCreate(&clock, 48000, 2, fmt, planar);
            assert(a);
            uint8_t data[2][16 * 2 * 8];
            AudioBufferList *audio = calloc(1, sizeof(AudioBufferList) + sizeof(AudioBuffer));
            assert(audio);
            audio->mNumberBuffers = a->planes;
            for (unsigned plane = 0; plane < a->planes; ++plane) {
                audio->mBuffers[plane] = (AudioBuffer){2 / a->planes, 16 * a->stride, data[plane]};
            }
            a->target = a->delay = 4;
            for (unsigned step = 0; step < 400; ++step) {
                for (unsigned i = 0; i < 16; ++i) {
                    const double v = (int)((16 * step + i) % 190) - 95;
                    readyAVStore(data[0] + i * a->stride, fmt, v);
                    readyAVStore(data[planar] + i * a->stride + (planar ? 0 : a->unit), fmt, -v);
                }
                readyAVAudioDelay(a, audio, 16);
                for (unsigned i = 0; i < 16; ++i) {
                    const double v = 16 * step + i < 4 ? 0 : (int)((16 * step + i - 4) % 190) - 95;
                    assert(readyAVSample(data[0] + i * a->stride, fmt) == v);
                    assert(readyAVSample(data[planar] + i * a->stride + (planar ? 0 : a->unit), fmt) == -v);
                }
            }
            readyAVAudioDestroy(a);
            free(audio);
        }
    }
}

int main(void)
{
    formats();
    shortage();
    measure();
    acquire();
    cadence(60, 8000, 22000, false);
    cadence(60, 8000, 17000, true);
    cadence(90, 2000, 16000, true);
    cadence(120, 4000, 12500, true);
    puts("PASS PyroWave timing, clock selection, quiet acquisition, cadence and jitter");
}

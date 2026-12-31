// SPDX-License-Identifier: GPL-3.0-only
// Call the production WSD receiver and render callback with a deterministic
// output unit. No real device, microphone, window, GPU or Wine installation.
#import <AudioToolbox/AudioToolbox.h>
#import <AVFoundation/AVFoundation.h>
#include <assert.h>
#include <mach/mach_time.h>
#include <time.h>

// Both the video and the callback advance on synthetic uptime. The audio
// device gives us the first output sample's host time 10 ms in advance.
#include "ReadyAVClock.h"
static uint64_t uptime;
static ReadyAVClock *video;
static unsigned videoMs;
#define clock_gettime_nsec_np(clock) (uptime)
#include "ReadyAVAudio.h"
#undef clock_gettime_nsec_np

static uint64_t ticks(uint64_t ns) {
    mach_timebase_info_data_t tb;
    assert(!mach_timebase_info(&tb));
    return (uint64_t)((__uint128_t)ns * tb.denom / tb.numer);
}
static AURenderCallbackStruct pull;
static OSStatus stopError;
static int disposed;
static OSStatus setFormatOrCallback(AudioUnitPropertyID property, const void *value, UInt32 bytes) {
    if (property == kAudioUnitProperty_SetRenderCallback) {
        assert(bytes == sizeof(pull));
        memcpy(&pull, value, bytes);
    } else {
        const AudioStreamBasicDescription *pcm = value;
        assert(property == kAudioUnitProperty_StreamFormat && bytes == sizeof(*pcm));
        assert(pcm->mSampleRate == 48000 && pcm->mChannelsPerFrame == 2 && pcm->mBytesPerFrame == 4);
    }
    return noErr;
}
static OSStatus stopOutput(void) { return stopError; }
#define AudioComponentFindNext(previous, desc) ((AudioComponent)(desc))
#define AudioComponentInstanceNew(c, out) (*(out) = (AudioUnit)&pull, noErr)
#define AudioUnitSetProperty(u, p, s, bus, v, n) setFormatOrCallback(p, v, n)
#define AudioUnitInitialize(u) noErr
#define AudioOutputUnitStart(u) noErr
#define AudioOutputUnitStop(u) stopOutput()
#define AudioUnitReset(u, s, bus) noErr
#define AudioUnitUninitialize(u) ((void)0)
#define AudioComponentInstanceDispose(u) ((void)++disposed)
#include "ReadyLinuxAudio.m"

enum { period = 240, capacity = 4800 };
static int command(ReadyLinuxAudio *outputs, uint32_t type) {
    ReadyAudioCommand cmd = {.id = 1};
    return [outputs request:type data:&cmd length:sizeof(cmd) fd:-1];
}
static ReadyAudioRing *openRing(ReadyLinuxAudio *outputs) {
    ReadyAudioOpen o = {.id = 1, .rate = 48000, .channels = 2, .frameBytes = 4,
                        .frames = capacity, .format = pcmS16, .size = 64 + capacity * 4};
    FILE *f = tmpfile();
    assert(f && !ftruncate(fileno(f), o.size));
    assert(![outputs request:audioOpen data:&o length:sizeof(o) fd:fileno(f)]);
    assert(!fclose(f));
    AudioStream *stream = pull.inputProcRefCon;
    assert(stream && stream->ring);
    stream->ring->written = stream->ring->read = (uint64_t)capacity * (1ull << 26) - 5;
    return stream->ring;
}
static void put(ReadyAudioRing *ring, int16_t value) {
    AudioStream *stream = pull.inputProcRefCon;
    int16_t pcm[2 * period];
    for (unsigned i = 0; i < 2 * period; ++i) pcm[i] = value;
    readyAudioCapture(&stream->layout, ring, pcm, period);
}
// A valid sample in a delayed tail must survive an empty WSD read.
static unsigned render(ReadyAudioRing *ring, bool validTime) {
    const uint64_t before = ring->read;
    const bool waiting = ring->written > before;
    uptime += 5000000;
    if (videoMs) readyAVVideo(video, uptime - videoMs * 1000000ull, uptime, uptime);
    AudioTimeStamp time = {.mHostTime = ticks(uptime + 10000000),
                           .mFlags = validTime ? kAudioTimeStampHostTimeValid : 0};
    int16_t pcm[2 * period];
    AudioBufferList buffers = {1, {{2, sizeof(pcm), pcm}}};
    AudioUnitRenderActionFlags flags = 0;
    assert(!pull.inputProc(pull.inputProcRefCon, &flags, &time, 0, period, &buffers));
    assert(ring->read == before + (waiting ? period : 0));
    unsigned audible = 0;
    for (unsigned i = 0; i < period; ++i) {
        assert(pcm[2 * i] == pcm[2 * i + 1]);
        audible += pcm[2 * i] != 0;
    }
    if (audible) assert(!(flags & kAudioUnitRenderAction_OutputIsSilence));
    return audible;
}
static void unclocked(void) {
    ReadyLinuxAudio *outputs = [ReadyLinuxAudio new];
    ReadyAudioRing *ring = openRing(outputs);
    assert(!((AudioStream *)pull.inputProcRefCon)->alignment);
    assert(!command(outputs, audioStart));
    put(ring, 1024);
    assert(render(ring, false));
    assert(!render(ring, true) && ring->underrun == period);
    assert(!command(outputs, audioClose));
}
static void clocked(NSString *path) {
    ReadyLinuxAudioClock *clock = [[ReadyLinuxAudioClock alloc] initWithTelemetryPath:path];
    assert(clock);
    // Keep callbacks alive beyond the view and the telemetry session.
    assert(!unlink(path.fileSystemRepresentation));
    ReadyLinuxAudio *outputs = [[ReadyLinuxAudio alloc] initWithClock:clock];
    clock = nil;
    ReadyAudioRing *ring = openRing(outputs);
    assert(((AudioStream *)pull.inputProcRefCon)->alignment);
    assert(!command(outputs, audioStart));
    stopError = kAudio_ParamError;
    assert(command(outputs, audioStop) == -EIO && command(outputs, audioReset) == -EINVAL);
    assert(!atomic_load(&((AudioStream *)pull.inputProcRefCon)->running));
    stopError = 0;
    assert(!command(outputs, audioStop) && !command(outputs, audioStart));
    videoMs = 50;
    for (unsigned i = 0; i < 8; ++i) {
        put(ring, 1200);
        assert(render(ring, false) == period);
    }
    assert(!readyAVRead(&video->audio, uptime)); // no valid host timestamps
    // Lose and regain the video clock, then move video ahead of audio and
    // back. Each cycle is eight simulated seconds with no silent frames.
    const unsigned ages[] = {50, 0, 50, 5, 50};
    for (unsigned cycle = 0; cycle < sizeof(ages) / sizeof(*ages); ++cycle) {
        videoMs = ages[cycle];
        for (unsigned i = 0; i < 1600; ++i) {
            put(ring, 1200);
            assert(render(ring, true) == period);
        }
        const uint64_t delay = readyAVRead(&video->correction, uptime);
        if (videoMs) {
            // A 5 ms producer quantum places its inferred arrival 2.5 ms
            // before the callback. A further 10 ms precede hardware output.
            const uint64_t audio = readyAVRead(&video->audio, uptime);
            assert((audio & READY_AV_GUESS) && abs((int)readyAVUs(audio) - 12500) <= 2);
            assert(abs((int)readyAVUs(readyAVRead(&video->video, uptime)) - (int)videoMs * 1000) < 50);
            // After a live rate change the controller allows 2 ms of hysteresis.
            if (videoMs == 5) assert(!readyAVUs(delay));
            else assert(abs((int)readyAVUs(delay) - 37500) < (cycle == 4 ? 2100 : 100));
        } else {
            assert(!readyAVRead(&video->video, uptime) && !readyAVUs(delay));
        }
    }
    assert(!ring->underrun);
    for (unsigned i = 0; i < 32; ++i) {
        put(ring, 0);
        (void)render(ring, true);
    }
    put(ring, 1500);
    assert(!render(ring, true));
    assert(!command(outputs, audioStop) && !command(outputs, audioStart));
    unsigned tail = 0;
    for (unsigned i = 0; i < 32; ++i) tail += render(ring, true);
    assert(tail > period / 2 && ring->underrun == 32 * period);
    for (unsigned i = 0; i < 1600; ++i) {
        put(ring, 0);
        assert(!render(ring, true));
    }
    put(ring, 1500);
    assert(!render(ring, true));
    put(ring, 2500);
    assert(!command(outputs, audioStop) && !command(outputs, audioReset));
    assert(ring->read == ring->written);
    assert(!command(outputs, audioStart));
    for (unsigned i = 0; i < 32; ++i) assert(!render(ring, true));
    videoMs = 0;
    // The WSD peer disconnects without an explicit close.
}
int main(int argc, char **argv) {
    assert(argc == 2);
    uptime = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    assert(ready_telemetry_create(argv[1]));
    video = readyAVClockMap(argv[1]);
    assert(video);
    @autoreleasepool {
        unclocked();
        clocked(@(argv[1]));
        unclocked();
    }
    readyAVClockUnmap(video);
    assert(disposed == 3);
    puts("PCM alignment: 37.5 ms, continuous transitions, wrap, cursors, pause, tail, reset and disconnect passed");
}

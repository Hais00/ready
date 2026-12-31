// SPDX-License-Identifier: GPL-3.0-only
#import "ReadyLinuxAudio.h"
#import "ReadyLinuxAudioRing.h"
#import "ReadyAVAudio.h"
#import <AudioToolbox/AudioToolbox.h>
#import <AVFoundation/AVFoundation.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

enum { maxStreams = 16, maxRingBytes = 16 << 20, maxMappedBytes = 64 << 20 };

// Only errors with the same wire value on Darwin and Linux cross WSD.
_Static_assert(EINVAL == 22 && EEXIST == 17 && ENOSPC == 28 && EACCES == 13 &&
               ENODEV == 19 && ENOENT == 2 && EIO == 5, "WSD errno values");

@implementation ReadyLinuxAudioClock {
    ReadyAVClock *_clock;
}
- (instancetype)initWithTelemetryPath:(NSString *)path {
    if (!(self = [super init])) return nil;
    _clock = readyAVClockMap(path.fileSystemRepresentation);
    return _clock ? self : nil;
}
- (ReadyAVAudio *)newOutput:(ReadyAudioOpen)o {
    return readyAVAudioCreate(_clock, o.rate, o.channels, o.format, 0);
}
- (void)dealloc {
    if (_clock) readyAVClockUnmap(_clock);
}
@end

// Fixed addresses until the corresponding unit or queue has been disposed.
// The I/O callbacks use the ring and preallocated per-stream state. No
// dispatch, Objective-C objects, logging or allocation in the callback.
typedef struct {
    ReadyAudioOpen layout;
    void *mapping;
    size_t length;
    ReadyAudioRing *ring;
    AudioUnit output;
    ReadyAVAudio *alignment;
    AudioQueueRef input;
    atomic_bool running;
    bool pausePending; // WSD control thread only, after a failed stop
    bool verify;
    uint64_t rendered;
    bool signal;
    _Atomic uint64_t *silentFrames;
} AudioStream;

static OSStatus renderPCM(void *context, AudioUnitRenderActionFlags *flags, const AudioTimeStamp *time,
                          UInt32 bus, UInt32 frames, AudioBufferList *buffers) {
    (void)bus;
    AudioStream *stream = context;
    const ReadyAudioOpen *o = &stream->layout;
    if (!buffers || buffers->mNumberBuffers != 1) return kAudio_ParamError;
    AudioBuffer *out = &buffers->mBuffers[0];
    if (!out->mData || frames > out->mDataByteSize / o->frameBytes) return kAudio_ParamError;
    out->mDataByteSize = frames * o->frameBytes;
    if (!atomic_load_explicit(&stream->running, memory_order_acquire)) {
        memset(out->mData, o->format == pcmU8 ? 128 : 0, out->mDataByteSize);
    } else {
        // WSD carries frame positions, not timestamps. Sample the queue depth
        // before consuming the usual number of frames. Wine derives padding
        // and playback position from this read cursor.
        uint32_t queued = 0;
        if (stream->alignment) {
            uint64_t read = atomic_load_explicit(&stream->ring->read, memory_order_relaxed);
            uint64_t end = atomic_load_explicit(&stream->ring->written, memory_order_acquire);
            if (end >= read && end - read <= o->frames) queued = (uint32_t)(end - read);
        }
        uint32_t n = readyAudioRender(o, stream->ring, out->mData, frames);
        bool tail = false;
        if (stream->alignment) {
            const uint64_t host = time && (time->mFlags & kAudioTimeStampHostTimeValid) ? time->mHostTime : 0;
            // Another write may have arrived between the snapshot and the
            // read. Always process the silence at an underrun as well.
            tail = readyAVAudioRender(stream->alignment, host, queued < n ? n : queued, frames, buffers);
        }
        // The isolated browser fixture measures actual non-silent stereo
        // samples consumed by Core Audio and outputs silence to the device.
        if (stream->silentFrames) {
            uint32_t signal = 0;
            const int16_t *pcm = out->mData;
            for (uint32_t i = 0; i < n; ++i)
                signal += abs(pcm[2*i]) > 32 || abs(pcm[2*i+1]) > 32;
            atomic_fetch_add_explicit(stream->silentFrames, signal, memory_order_relaxed);
            memset(out->mData, 0, out->mDataByteSize);
            *flags |= kAudioUnitRenderAction_OutputIsSilence;
            return noErr;
        }
        if (stream->verify && (n || tail)) {
            stream->rendered += n;
            const uint8_t *pcm = out->mData;
            const uint8_t silence = o->format == pcmU8 ? 128 : 0;
            for (size_t i = 0; !stream->signal && i < (size_t)frames * o->frameBytes; ++i)
                stream->signal = pcm[i] != silence;
        }
        if (n || tail) return noErr;
    }
    *flags |= kAudioUnitRenderAction_OutputIsSilence;
    return noErr;
}

static void recordPCM(void *context, AudioQueueRef queue, AudioQueueBufferRef buffer,
                      const AudioTimeStamp *time, UInt32 packets, const AudioStreamPacketDescription *descriptions) {
    (void)time;
    (void)packets;
    (void)descriptions;
    AudioStream *stream = context;
    if (atomic_load_explicit(&stream->running, memory_order_acquire)) {
        readyAudioCapture(&stream->layout, stream->ring, buffer->mAudioData,
                          buffer->mAudioDataByteSize / stream->layout.frameBytes);
    }
    AudioQueueEnqueueBuffer(queue, buffer, 0, NULL);
}

static AudioStreamBasicDescription pcmDescription(const ReadyAudioOpen *o) {
    AudioFormatFlags flags = kAudioFormatFlagIsPacked;
    if (o->format == pcmF32) flags |= kAudioFormatFlagIsFloat;
    else if (o->format != pcmU8) flags |= kAudioFormatFlagIsSignedInteger;
    return (AudioStreamBasicDescription){
        .mSampleRate = o->rate, .mFormatID = kAudioFormatLinearPCM, .mFormatFlags = flags,
        .mBytesPerPacket = o->frameBytes, .mFramesPerPacket = 1, .mBytesPerFrame = o->frameBytes,
        .mChannelsPerFrame = o->channels, .mBitsPerChannel = 8 * o->frameBytes / o->channels,
    };
}

static OSStatus openOutput(AudioStream *stream) {
    // DefaultOutput tracks the user's output selection, including changes
    // during playback. Its converter pulls at the guest's PCM sample rate.
    const AudioComponentDescription description = {
        .componentType = kAudioUnitType_Output, .componentSubType = kAudioUnitSubType_DefaultOutput,
        .componentManufacturer = kAudioUnitManufacturer_Apple,
    };
    AudioComponent component = AudioComponentFindNext(NULL, &description);
    if (!component) return kAudio_UnimplementedError;
    OSStatus result = AudioComponentInstanceNew(component, &stream->output);
    AudioStreamBasicDescription pcm = pcmDescription(&stream->layout);
    AURenderCallbackStruct callback = {renderPCM, stream};
    if (!result) result = AudioUnitSetProperty(stream->output, kAudioUnitProperty_StreamFormat,
        kAudioUnitScope_Input, 0, &pcm, sizeof(pcm));
    if (!result) result = AudioUnitSetProperty(stream->output, kAudioUnitProperty_SetRenderCallback,
        kAudioUnitScope_Input, 0, &callback, sizeof(callback));
    if (!result) result = AudioUnitInitialize(stream->output);
    return result;
}

static bool microphoneAllowed(void) {
    // Only Ready's permission UI may request access. An unconfigured or
    // denied microphone must not affect other streams on the same socket.
    return [NSBundle.mainBundle objectForInfoDictionaryKey:@"NSMicrophoneUsageDescription"] != nil &&
           [AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeAudio] == AVAuthorizationStatusAuthorized;
}

static OSStatus openInput(AudioStream *stream) {
    AudioStreamBasicDescription pcm = pcmDescription(&stream->layout);
    OSStatus result = AudioQueueNewInput(&pcm, recordPCM, stream, NULL, NULL, 0, &stream->input);
    const UInt32 size = (stream->layout.rate / 100) * stream->layout.frameBytes;
    for (unsigned i = 0; !result && i < 3; ++i) {
        AudioQueueBufferRef buffer = NULL;
        result = AudioQueueAllocateBuffer(stream->input, size, &buffer);
        if (!result) result = AudioQueueEnqueueBuffer(stream->input, buffer, 0, NULL);
    }
    return result;
}

static void closeStream(AudioStream *stream) {
    atomic_store_explicit(&stream->running, false, memory_order_release);
    if (stream->output) {
        AudioOutputUnitStop(stream->output);
        AudioUnitUninitialize(stream->output);
        AudioComponentInstanceDispose(stream->output);
    }
    if (stream->input) AudioQueueDispose(stream->input, true);
    if (stream->alignment) readyAVAudioDestroy(stream->alignment);
    if (stream->verify && stream->output) {
        const uint64_t missing = atomic_load_explicit(&stream->ring->underrun, memory_order_relaxed);
        fprintf(stderr, "READY_WSD_AUDIO format=%u rate=%u channels=%u rendered=%llu signal=%d underrun=%llu\n",
                stream->layout.format, stream->layout.rate, stream->layout.channels,
                (unsigned long long)stream->rendered, stream->signal, (unsigned long long)missing);
    }
    // Disposal is synchronous. Only now may this address be unmapped and
    // the slot be reused by an unrelated stream on the same connection.
    munmap(stream->mapping, stream->length);
    *stream = (AudioStream){0};
}

@implementation ReadyLinuxAudio {
    AudioStream _streams[maxStreams];
    ReadyLinuxAudioClock *_clock;
}

- (instancetype)initWithClock:(ReadyLinuxAudioClock *)clock {
    if ((self = [super init])) _clock = clock;
    return self;
}

- (void)dealloc {
    for (unsigned i = 0; i < maxStreams; ++i)
        if (_streams[i].mapping) closeStream(&_streams[i]);
}

- (int32_t)open:(ReadyAudioOpen)o input:(bool)input fd:(int)fd {
    static const unsigned sampleBytes[] = {0, 2, 3, 4, 4, 1};
    if (fd < 0 || !o.id || !o.format || o.format > pcmU8 || o.rate < 4000 || o.rate > 384000 ||
        !o.channels || o.channels > 8 || o.frameBytes != o.channels * sampleBytes[o.format] ||
        !o.frames || o.size != sizeof(ReadyAudioRing) + (uint64_t)o.frames * o.frameBytes ||
        o.size > maxRingBytes || o.offset > INT64_MAX - o.size || o.offset % _Alignof(ReadyAudioRing)) return -EINVAL;
    AudioStream *slot = NULL;
    size_t used = 0;
    for (unsigned i = 0; i < maxStreams; ++i) {
        if (_streams[i].layout.id == o.id) return -EEXIST;
        if (!_streams[i].mapping) slot = &_streams[i];
        used += _streams[i].length;
    }
    const size_t delta = o.offset % getpagesize(), length = delta + o.size;
    if (!slot || length > maxMappedBytes - used) return -ENOSPC;
    struct stat status;
    if (fstat(fd, &status) || (!S_ISREG(status.st_mode) && (status.st_mode & S_IFMT) != 0) ||
        status.st_size < 0 || (uint64_t)status.st_size < o.offset + o.size) return -EINVAL;
    if (input && !microphoneAllowed()) return -EACCES;
    void *mapping = mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)(o.offset - delta));
    if (mapping == MAP_FAILED) return -EINVAL;
    ReadyAudioRing *ring = (ReadyAudioRing *)((uint8_t *)mapping + delta);
    const uint64_t read = atomic_load_explicit(&ring->read, memory_order_acquire);
    const uint64_t end = atomic_load_explicit(&ring->written, memory_order_acquire);
    if (end < read || end - read > o.frames) {
        munmap(mapping, length);
        return -EINVAL;
    }
    if (!input && o.format == pcmS16 && o.channels == 2) slot->silentFrames = self.silentFrames;
    slot->layout = o;
    slot->mapping = mapping;
    slot->length = length;
    slot->ring = ring;
    atomic_init(&slot->running, false);
    if (!input && _clock) slot->alignment = [_clock newOutput:o];
    OSStatus error = input ? openInput(slot) : openOutput(slot);
    const char *verify = getenv("READY_WSD_AUDIO_VERIFY");
    if (error) {
        if (verify && !strcmp(verify, "1"))
            fprintf(stderr, "READY_WSD_AUDIO input=%d open_error=%d\n", input, (int)error);
        closeStream(slot);
        return -ENODEV;
    }
    slot->verify = verify && !strcmp(verify, "1");
    return 0;
}

- (int32_t)request:(uint32_t)type data:(const void *)bytes length:(size_t)length fd:(int)fd {
    if (type == audioOpen || type == audioOpenInput) {
        ReadyAudioOpen info;
        if (length != sizeof(info)) return -EINVAL;
        memcpy(&info, bytes, sizeof(info));
        return [self open:info input:type == audioOpenInput fd:fd];
    }
    ReadyAudioCommand command;
    if (fd >= 0 || length != sizeof(command)) return -EINVAL;
    memcpy(&command, bytes, sizeof(command));
    if (!command.id || command.reserved) return -EINVAL;
    AudioStream *stream = NULL;
    for (unsigned i = 0; i < maxStreams; ++i)
        if (_streams[i].layout.id == command.id) { stream = &_streams[i]; break; }
    if (!stream) return -ENOENT;
    switch (type) {
    case audioStart:
        if (stream->input && !microphoneAllowed()) return -EACCES;
        if (atomic_exchange_explicit(&stream->running, true, memory_order_acq_rel)) return 0;
        if (stream->input ? AudioQueueStart(stream->input, NULL) : AudioOutputUnitStart(stream->output)) {
            atomic_store_explicit(&stream->running, false, memory_order_release);
            return -EIO;
        }
        return 0;
    case audioStop:
        if (!atomic_exchange_explicit(&stream->running, false, memory_order_acq_rel) && !stream->pausePending) return 0;
        if (stream->input ? AudioQueuePause(stream->input) : AudioOutputUnitStop(stream->output)) {
            // Keep output silent. Do not reset a delay line until a retry
            // has confirmed that the callback has stopped.
            stream->pausePending = stream->alignment != NULL;
            return -EIO;
        }
        // A pause preserves queued PCM. Reset is the explicit discard.
        stream->pausePending = false;
        if (stream->alignment) readyAVAudioPause(stream->alignment);
        return 0;
    case audioReset: {
        if (stream->input || stream->pausePending ||
            atomic_load_explicit(&stream->running, memory_order_acquire)) return -EINVAL;
        uint64_t end = atomic_load_explicit(&stream->ring->written, memory_order_acquire);
        if (end < atomic_load_explicit(&stream->ring->read, memory_order_relaxed)) return -EINVAL;
        atomic_store_explicit(&stream->ring->read, end, memory_order_release);
        if (stream->alignment) readyAVAudioReset(stream->alignment);
        return AudioUnitReset(stream->output, kAudioUnitScope_Global, 0) ? -EIO : 0;
    }
    case audioClose:
        closeStream(stream);
        return 0;
    default:
        return -EINVAL;
    }
}
@end

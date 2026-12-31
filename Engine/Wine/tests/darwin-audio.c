// SPDX-License-Identifier: GPL-3.0-only
// Compile the actual Wine driver with a simulated HAL. No audio device opens.
#undef NDEBUG
#include <assert.h>

#define AudioObjectGetPropertyData mockGet
#define AudioObjectGetPropertyDataSize mockSize
#define AudioObjectSetPropertyData mockSet
#include "coreaudio.c"

static unsigned rate, quantum, writes;

OSStatus mockGet( AudioObjectID id, const AudioObjectPropertyAddress *addr,
                  UInt32 count, const void *input, UInt32 *size, void *data )
{
    switch (addr->mSelector) {
    case kAudioDevicePropertyNominalSampleRate:
        assert( *size == sizeof(Float64) );
        *(Float64 *)data = rate;
        return noErr;
    case kAudioDevicePropertyBufferFrameSize:
        *(UInt32 *)data = quantum;
        return noErr;
    case kAudioDevicePropertyBufferFrameSizeRange:
        *(AudioValueRange *)data = (AudioValueRange){32, 2048};
        return noErr;
    case kAudioDevicePropertyStreams:
        *(AudioStreamID *)data = 2;
        return noErr;
    case kAudioDevicePropertyLatency:
        *(UInt32 *)data = id == 2 ? 24 : 58;
        return noErr;
    default:
        abort();
    }
}

OSStatus mockSize( AudioObjectID id, const AudioObjectPropertyAddress *addr,
                   UInt32 count, const void *input, UInt32 *size )
{
    assert( addr->mSelector == kAudioDevicePropertyStreams );
    *size = sizeof(AudioStreamID);
    return noErr;
}

OSStatus mockSet( AudioObjectID id, const AudioObjectPropertyAddress *addr,
                  UInt32 count, const void *input, UInt32 size, const void *data )
{
    assert( addr->mSelector == kAudioDevicePropertyBufferFrameSize && size == sizeof(UInt32) );
    quantum = *(const UInt32 *)data;
    ++writes;
    return noErr;
}

int __cdecl __wine_dbg_header( enum __wine_debug_class cls, struct __wine_debug_channel *channel, const char *function )
{
    return -1;
}

int __cdecl __wine_dbg_output( const char *message )
{
    return 0;
}

static void test_period(void)
{
    WAVEFORMATEX fmt = {.nSamplesPerSec = 48000, .nBlockAlign = 8};
    struct coreaudio_stream stream = {.fmt = &fmt, .dev_id = 1, .flow = eRender, .share = AUDCLNT_SHAREMODE_SHARED};
    REFERENCE_TIME value = 0;
    struct get_latency_params latency = {.stream = (stream_handle)(UINT_PTR)&stream, .latency = &value};

    rate = 44100;
    quantum = 512;
    for (unsigned i = 0; i < 128; ++i) {
        const int time = muldiv( quantum, 10000000, rate );
        stream.period_frames = muldiv( time, fmt.nSamplesPerSec, 10000000 );
        stream.bufsize_frames = muldiv( 3 * time, fmt.nSamplesPerSec, 10000000 );
        assert( setup_stream_period( &stream ) == S_OK );
        assert( !writes && quantum == 512 && stream.period_frames == 557 && stream.bufsize_frames == 1672 );
        assert( !unix_get_latency( &latency ) && latency.result == S_OK );
        assert( value == time + muldiv( 58 + 24, 10000000, 44100 ) );
    }
    // A small requested period must still leave space for the converted pull.
    stream.period_frames = 64;
    stream.bufsize_frames = 192;
    assert( setup_stream_period( &stream ) == S_OK );
    assert( stream.bufsize_frames == 558 + 64 && stream.period_frames == 64 && !writes );
    assert( !unix_get_latency( &latency ) && value == stream.output_period + muldiv( 82, 10000000, rate ) );
    rate = 48000;
    fmt.nSamplesPerSec = 44100;
    stream.bufsize_frames = 192;
    assert( setup_stream_period( &stream ) == S_OK && stream.bufsize_frames == 471 + 64 && !writes );
    rate = 0;
    assert( setup_stream_period( &stream ) == AUDCLNT_E_DEVICE_INVALIDATED );
    rate = 48000;
    quantum = UINT_MAX;
    assert( setup_stream_period( &stream ) == AUDCLNT_E_BUFFER_SIZE_ERROR );
    stream.share = AUDCLNT_SHAREMODE_EXCLUSIVE;
    assert( setup_stream_period( &stream ) == S_OK && writes == 1 && quantum == 64 );
}


// Exercise the executable export through dlsym, just as Wine resolves it.
// Compile a second time without that symbol to cover standalone Wine.
static struct {
    unsigned opens, closes, writes, frames, queued, renders, pauses, resets;
    uint64_t ticks;
    bool planar;
} trace;

#ifndef STANDALONE_WINE
static int disabled;
static void *clock_create( uint32_t rate, uint32_t channels, uint32_t format, uint32_t planar )
{
    assert( rate == 48000 && channels == 2 && format == (planar ? 4 : 1) );
    if (disabled) return NULL;
    ++trace.opens;
    trace.planar = planar;
    return &trace;
}

static void clock_write( void *ctx, uint32_t frames )
{
    assert( ctx == &trace );
    trace.writes += frames;
}

static void clock_render( void *ctx, uint64_t ticks, uint32_t queued, uint32_t frames, AudioBufferList *out )
{
    assert( ctx == &trace && out->mNumberBuffers == (trace.planar ? 2 : 1) );
    ++trace.renders;
    trace.queued = queued;
    trace.frames = frames;
    trace.ticks = ticks;
    if (trace.planar) {
        const float *left = out->mBuffers[0].mData, *right = out->mBuffers[1].mData;
        assert( left[0] == 0.5f && right[0] == -0.5f && !left[1] && !right[1] );
    } else {
        int16_t *pcm = out->mBuffers[0].mData;
        if (trace.renders == 1) assert( pcm[0] == 1 && pcm[3] == 4 );
        else assert( pcm[0] == 5 && pcm[1] == 6 && !pcm[2] && !pcm[3] );
        pcm[0] = 42;
    }
}

static void clock_pause( void *ctx ) { assert( ctx == &trace ); ++trace.pauses; }
static void clock_reset( void *ctx ) { assert( ctx == &trace ); ++trace.resets; }
static void clock_destroy( void *ctx ) { assert( ctx == &trace ); ++trace.closes; }

__attribute__((used, visibility("default")))
const struct ready_audio_clock_v1 *ready_wine_audio_clock_v1(void)
{
    static const struct ready_audio_clock_v1 api = {
        clock_create, clock_write, clock_render, clock_reset, clock_destroy, clock_pause
    };
    return &api;
}
#endif

static void test_clock(void)
{
    WAVEFORMATEX fmt = {.wFormatTag = WAVE_FORMAT_PCM, .nSamplesPerSec = 48000, .nChannels = 2,
                        .wBitsPerSample = 16, .nBlockAlign = 4};
    int16_t ring[8] = {1, 2, 3, 4, 5, 6}, pcm[4] = {0};
    struct coreaudio_stream stream = {.fmt = &fmt, .flow = eRender, .playing = TRUE, .local_buffer = (BYTE *)ring,
                                      .bufsize_frames = 4, .getbuf_last = 3};
    AudioTimeStamp time = {.mHostTime = (1ULL << 46) + 77, .mFlags = kAudioTimeStampHostTimeValid};
    AudioBufferList out = {.mNumberBuffers = 1, .mBuffers = {{2, sizeof(pcm), pcm}}};
    struct release_render_buffer_params put = {.stream = (stream_handle)(UINT_PTR)&stream, .written_frames = 4};
    struct stop_params stop = {.stream = put.stream};
    struct reset_params reset = {.stream = put.stream};
    static const struct { unsigned type, bits, code; } formats[] = {
        {WAVE_FORMAT_PCM, 8, 5}, {WAVE_FORMAT_PCM, 16, 1}, {WAVE_FORMAT_PCM, 24, 2},
        {WAVE_FORMAT_PCM, 32, 3}, {WAVE_FORMAT_IEEE_FLOAT, 32, 4}, {WAVE_FORMAT_IEEE_FLOAT, 64, 6},
        {WAVE_FORMAT_ALAW, 8, 0}, {WAVE_FORMAT_MULAW, 8, 0}
    };

    for (unsigned i = 0; i < ARRAY_SIZE(formats); ++i) {
        WAVEFORMATEX format = fmt;
        format.wFormatTag = formats[i].type;
        format.wBitsPerSample = formats[i].bits;
        format.nBlockAlign = format.nChannels * format.wBitsPerSample / 8;
        assert( ca_get_audiodesc( &stream.dev_desc, &format ) == S_OK );
        assert( ready_render_format( &stream ) == formats[i].code );
    }
    assert( ca_get_audiodesc( &stream.dev_desc, &fmt ) == S_OK );
    stream.flow = eCapture;
    ready_render_init( &stream );
    assert( !stream.audio_clock && !trace.opens );
    stream.flow = eRender;
#ifndef STANDALONE_WINE
    disabled = 1;
    ready_render_init( &stream );
    assert( !stream.audio_clock && !trace.opens );
    disabled = 0;
#endif
    ready_render_init( &stream );
    assert( !unix_release_render_buffer( &put ) && put.result == AUDCLNT_E_INVALID_SIZE && !trace.writes );
    put.written_frames = 3;
    assert( !unix_release_render_buffer( &put ) && put.result == S_OK );
    assert( !ca_render_cb( &stream, NULL, &time, 0, 2, &out ) );
    assert( stream.held_frames == 1 && stream.written_frames == 3 && stream.lcl_offs_frames == 2 );
    assert( ring[0] == 1 && pcm[3] == 4 );
#ifdef STANDALONE_WINE
    assert( !stream.audio_clock && !trace.renders && pcm[0] == 1 );
#else
    assert( trace.opens == 1 && trace.renders == 1 && trace.writes == 3 && trace.queued == 3 );
    assert( trace.frames == 2 && trace.ticks == time.mHostTime && pcm[0] == 42 );
    assert( !unix_stop( &stop ) && stop.result == S_OK && trace.pauses == 1 && !trace.resets );
    assert( !ca_render_cb( &stream, NULL, NULL, 0, 2, &out ) );
    assert( !pcm[0] && trace.renders == 1 && stream.held_frames == 1 );
    stream.playing = TRUE;
    time.mFlags = 0;
    assert( !ca_render_cb( &stream, NULL, &time, 0, 2, &out ) );
    assert( !trace.ticks && trace.renders == 2 && trace.queued == 1 && trace.frames == 2 );
    assert( !stream.held_frames && stream.written_frames == 3 );
#endif
    assert( !unix_reset( &reset ) && reset.result == AUDCLNT_E_NOT_STOPPED && !trace.resets );
    assert( !unix_stop( &stop ) && stop.result == S_OK );
    assert( !unix_reset( &reset ) && reset.result == S_OK );
    ready_render_destroy( &stream );
#ifndef STANDALONE_WINE
    assert( trace.resets == 1 && trace.pauses == 2 && trace.closes == 1 );
    float left[2] = {0, 1}, right[2] = {0, 1};
    struct { UInt32 count; AudioBuffer buffers[2]; } planes = {
        2, {{1, sizeof(left), left}, {1, sizeof(right), right}}
    };
    ring[0] = 16384;
    ring[1] = -16384;
    stream = (struct coreaudio_stream){.fmt = &fmt, .flow = eRender, .mixer_unit = (void *)1, .playing = TRUE,
                                      .local_buffer = (BYTE *)ring, .bufsize_frames = 4, .held_frames = 1};
    ready_render_init( &stream );
    assert( !ca_render_cb( &stream, NULL, NULL, 0, 2, (AudioBufferList *)&planes ) );
    assert( trace.renders == 3 && trace.planar && trace.queued == 1 && !trace.ticks );
    ready_render_destroy( &stream );
    assert( trace.closes == 2 );
#endif
}

int main(void)
{
    test_clock();
#ifdef STANDALONE_WINE
    puts("PASS standalone Wine without audio clock");
#else
    puts("PASS hosted render clock, packed and planar output, underrun, pause, reset");
#endif
    test_period();
    puts("PASS Core Audio hardware period, 128 shared reopens, latency and small client periods");
}

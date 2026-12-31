// SPDX-License-Identifier: GPL-3.0-only
// Real Darwin callback, Mach semaphore and Wine timer with in-memory PCM.
// No device is opened or linked. A pthread plays the Wine system thread.
#undef NDEBUG
#include <assert.h>
#include <pthread.h>
#include <time.h>
#define AudioOutputUnitStop mock_stop
#define AudioComponentInstanceDispose mock_dispose
#define AudioConverterDispose mock_dispose_converter
#include "coreaudio.c"

OSStatus mock_stop( AudioUnit unit ) { abort(); }
OSStatus mock_dispose( AudioComponentInstance instance ) { abort(); }
OSStatus mock_dispose_converter( AudioConverterRef converter ) { abort(); }

struct event {
    semaphore_t delivered;
    semaphore_t blocked;
    semaphore_t resume;
    unsigned hold;
};

static pthread_t callback_thread;
static int fail_create;
static semaphore_t timer_entered;

static void wait_for( semaphore_t sem )
{
    kern_return_t ret;
    do ret = semaphore_timedwait( sem, (mach_timespec_t){2, 0} ); while (ret == KERN_ABORTED);
    assert( ret == KERN_SUCCESS );
}

NTSTATUS WINAPI NtSetEvent( HANDLE handle, LONG *previous )
{
    struct event *event = (struct event *)handle;
    assert( !pthread_equal( pthread_self(), callback_thread ) && !previous );
    if (__atomic_exchange_n( &event->hold, 0, __ATOMIC_ACQ_REL )) {
        assert( !semaphore_signal( event->blocked ) );
        wait_for( event->resume );
    }
    assert( !semaphore_signal( event->delivered ) );
    return 0;
}

static void *task( void *stream )
{
    unix_timer_loop( stream );
    return NULL;
}

NTSTATUS WINAPI PsCreateSystemThread( PHANDLE out, ULONG access, POBJECT_ATTRIBUTES attr, HANDLE process,
                                      PCLIENT_ID id, PRTL_THREAD_START_ROUTINE entry, PVOID arg )
{
    pthread_t *thread;
    assert( entry == unix_timer_loop );
    if (fail_create) return STATUS_NO_MEMORY;
    thread = malloc( sizeof(*thread) );
    assert( thread && !pthread_create( thread, NULL, task, arg ) );
    *out = (HANDLE)thread;
    return 0;
}

NTSTATUS WINAPI NtWaitForSingleObject( HANDLE handle, BOOLEAN alertable, const LARGE_INTEGER *timeout )
{
    assert( !alertable && !timeout && !pthread_join( *(pthread_t *)handle, NULL ) );
    return 0;
}

NTSTATUS WINAPI NtClose( HANDLE handle ) { free( handle ); return 0; }
NTSTATUS WINAPI NtFreeVirtualMemory( HANDLE process, PVOID *ptr, SIZE_T *size, ULONG flags )
{
    free( *ptr );
    return 0;
}

void WINAPI RtlInitUnicodeString( PUNICODE_STRING out, PCWSTR name ) {}
NTSTATUS WINAPI NtSetInformationThread( HANDLE thread, THREADINFOCLASS type, LPCVOID data, ULONG size ) { return 0; }
NTSTATUS WINAPI NtDelayExecution( BOOLEAN alertable, const LARGE_INTEGER *delay )
{
    assert( !semaphore_signal( timer_entered ) );
    usleep( (useconds_t)(-delay->QuadPart / 10) );
    return 0;
}

NTSTATUS WINAPI NtQueryPerformanceCounter( PLARGE_INTEGER time, PLARGE_INTEGER frequency )
{
    time->QuadPart = clock_gettime_nsec_np( CLOCK_UPTIME_RAW ) / 100;
    if (frequency) frequency->QuadPart = 10000000;
    return 0;
}

static void selection(void)
{
    WAVEFORMATEX fmt = {.nSamplesPerSec = 48000};
    struct coreaudio_stream s = {.fmt = &fmt, .flags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                                 .output_period = 116100, .period_frames = 557, .flow = eRender,
                                 .share = AUDCLNT_SHAREMODE_SHARED};
    assert( follow_output( &s, 116100 ) );
    assert( follow_output( &s, 116100 - 208 ) && follow_output( &s, 116100 + 208 ) );
    assert( !follow_output( &s, 116100 - 209 ) && !follow_output( &s, 116100 + 209 ) );
    assert( !follow_output( &s, 0 ) && !follow_output( &s, 100000 ) && !follow_output( &s, 200000 ) );
    setenv( "READY_CA_PULL_EVENTS", "0", 1 );
    setup_pull_events( &s, 116100 );
    assert( !s.pull );
    unsetenv( "READY_CA_PULL_EVENTS" );
    s.share = AUDCLNT_SHAREMODE_EXCLUSIVE;
    assert( !follow_output( &s, 116100 ) );
    s.share = AUDCLNT_SHAREMODE_SHARED;
    s.flow = eCapture;
    assert( !follow_output( &s, 116100 ) );
    s.flow = eRender;
    s.flags |= AUDCLNT_STREAMFLAGS_LOOPBACK;
    assert( !follow_output( &s, 116100 ) );
    s.flags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_RATEADJUST;
    assert( !follow_output( &s, 116100 ) );
    s.flags = 0;
    assert( !follow_output( &s, 116100 ) );
}

static void deadlines(void)
{
    const uint64_t t = 10000;
    struct coreaudio_stream s = {.period_frames = 557, .half_period = 100, .held_frames = 556};
    assert( refill_time( &s, t, 558 ) == t + 100 );
    assert( refill_time( &s, t + 200, 557 ) == t + 300 );
    s.held_frames = 555;
    assert( refill_time( &s, t + 400, 557 ) == 1 );
    s.held_frames = 557;
    assert( refill_time( &s, t + 800, 557 ) == 1 && !s.use_timer );
    assert( refill_time( &s, t + 1000, 557 ) == t + 1100 && !s.irregular );
    for (unsigned i = 1; i <= 3; ++i) {
        assert( refill_time( &s, t + 1000 + i * 300, 557 ) == 1 );
        assert( !!s.use_timer == (i == 3) );
    }
}

static struct coreaudio_stream *open_mock( struct event *event )
{
    struct coreaudio_stream *s = calloc( 1, sizeof(*s) );
    s->fmt = calloc( 1, sizeof(*s->fmt) );
    *s->fmt = (WAVEFORMATEX){.nSamplesPerSec = 48000, .wFormatTag = WAVE_FORMAT_IEEE_FLOAT,
                             .wBitsPerSample = 32, .nChannels = 2, .nBlockAlign = 8};
    s->flow = eRender;
    s->share = AUDCLNT_SHAREMODE_SHARED;
    s->flags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK;
    s->output_period = 116100; // 512 frames at 44.1 kHz
    s->period = 116042;        // 557 frames at 48 kHz
    s->period_frames = 557;
    s->bufsize_frames = 1672;
    s->held_frames = 1114;
    s->local_buffer = calloc( s->bufsize_frames, s->fmt->nBlockAlign );
    assert( !semaphore_create( mach_task_self(), &event->delivered, SYNC_POLICY_FIFO, 0 ) );
    assert( !semaphore_create( mach_task_self(), &event->blocked, SYNC_POLICY_FIFO, 0 ) );
    assert( !semaphore_create( mach_task_self(), &event->resume, SYNC_POLICY_FIFO, 0 ) );
    s->event = (HANDLE)event;
    setup_pull_events( s, 116100 );
    assert( s->pull && s->half_period );
    return s;
}

static void close_mock( struct coreaudio_stream *s, struct event *event )
{
    struct release_stream_params p = {.stream = (stream_handle)(UINT_PTR)s};
    assert( !unix_release_stream( &p ) && p.result == S_OK );
    assert( !semaphore_destroy( mach_task_self(), event->delivered ) );
    assert( !semaphore_destroy( mach_task_self(), event->blocked ) );
    assert( !semaphore_destroy( mach_task_self(), event->resume ) );
}

static void pull( struct coreaudio_stream *s, unsigned frames )
{
    float data[1116];
    AudioBufferList out = {.mNumberBuffers = 1, .mBuffers = {{2, sizeof(data), data}}};
    AudioUnitRenderActionFlags flags = 0;
    assert( frames <= 558 && !ca_render_cb( s, &flags, NULL, 0, frames, &out ) );
}

static HRESULT begin( struct coreaudio_stream *s )
{
    struct start_params p = {.stream = (stream_handle)(UINT_PTR)s};
    assert( !unix_start( &p ) );
    return p.result;
}

static HRESULT pause_stream( struct coreaudio_stream *s )
{
    struct stop_params p = {.stream = (stream_handle)(UINT_PTR)s};
    assert( !unix_stop( &p ) );
    return p.result;
}

static void check_streams(void)
{
    struct event one = {0}, two = {0};
    struct coreaudio_stream *a = open_mock( &one ), *b = open_mock( &two );
    struct reset_params reset_a = {.stream = (stream_handle)(UINT_PTR)a};

    a->event = NULL;
    assert( begin( a ) == AUDCLNT_E_EVENTHANDLE_NOT_SET && !a->timer_thread );
    a->event = (HANDLE)&one;
    fail_create = 1;
    assert( begin( a ) == E_OUTOFMEMORY && !a->playing && !a->timer_thread );
    fail_create = 0;
    // Block Wine's event delivery and confirm that the callback still runs.
    one.hold = 1;
    assert( begin( a ) == S_OK );
    wait_for( one.blocked );
    pull( a, 558 );
    assert( __atomic_load_n( &a->pending, __ATOMIC_ACQUIRE ) > 1 );
    pull( a, 556 );
    for (unsigned i = 0; i < 2048; ++i) notify_at( a, 1 );
    assert( __atomic_load_n( &a->pending, __ATOMIC_ACQUIRE ) == 1 );
    assert( !a->held_frames && !a->use_timer );
    // The worker is blocked. Inspect and then return its only pending wake.
    assert( semaphore_timedwait( a->pull, (mach_timespec_t){0, 0} ) == KERN_SUCCESS );
    assert( semaphore_timedwait( a->pull, (mach_timespec_t){0, 0} ) == KERN_OPERATION_TIMED_OUT );
    assert( !semaphore_signal( a->pull ) );
    assert( !semaphore_signal( one.resume ) );
    wait_for( one.delivered );
    wait_for( one.delivered );
    assert( pause_stream( a ) == S_OK && pause_stream( a ) == S_FALSE );
    assert( !unix_reset( &reset_a ) && reset_a.result == S_OK );
    assert( begin( a ) == S_OK && begin( a ) == AUDCLNT_E_NOT_STOPPED );
    wait_for( one.delivered );
    assert( !unix_reset( &reset_a ) && reset_a.result == AUDCLNT_E_NOT_STOPPED );
    wait_for( one.delivered ); // No pull arrived. The timed fallback must wake the client.
    assert( begin( b ) == S_OK );
    wait_for( two.delivered );
    pull( a, 128 ); // Changed hardware quantum. Only this stream reverts.
    assert( __atomic_load_n( &a->use_timer, __ATOMIC_ACQUIRE ) && !b->use_timer );
    wait_for( one.delivered );
    wait_for( one.delivered );
    wait_for( timer_entered );
    close_mock( a, &one );
    for (unsigned i = 0; i < 64; ++i) {
        assert( pause_stream( b ) == S_OK );
        assert( begin( b ) == S_OK );
    }
    pull( b, 557 );
    close_mock( b, &two );
}

int main(void)
{
    callback_thread = pthread_self();
    selection();
    deadlines();
    assert( !semaphore_create( mach_task_self(), &timer_entered, SYNC_POLICY_FIFO, 0 ) );
    check_streams();
    assert( !semaphore_destroy( mach_task_self(), timer_entered ) );
    puts("PASS shared output events, phase, blocked delivery, fallback, restart and release");
}

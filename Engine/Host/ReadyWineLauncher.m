// SPDX-License-Identifier: GPL-3.0-only
// Wine ARM64 inside Ready's own process.
//
// --wine EXE [ARGS...] runs a Windows ARM64 executable with the Wine 11.23
// ARM64 macOS runtime (READY_WINE_DIR) in this process: Ready has already
// entered Apple's 4 KiB layout, so Wine's own re-exec is skipped
// (WINELOADERNOEXEC) and ntdll.so's __wine_main runs here.
//
// Wine starts every other Windows process (wineboot, services, explorer)
// through WINELOADER. That is this executable too, so each one also gets the
// 4 KiB layout from the profile: Ready re-enters here as a plain loader.
//
// READY_WINE_GPU=1 (first process only): the NVIDIA backend is started and
// verified before Wine, and Wine's dlopen("libvulkan.1.dylib") is answered
// with Ready's Wine Vulkan facade (exclusive NVIDIA device + Ready
// presentation layer). The GPU is released when the Windows process exits.
#ifndef VK_USE_PLATFORM_METAL_EXT
#define VK_USE_PLATFORM_METAL_EXT 1
#endif
#import <AppKit/AppKit.h>
#import "ReadySeparateWine.h"
#include <dirent.h>
#include <dlfcn.h>
#include <mach/mach.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <mach/mach_vm.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ucontext.h>
#include <sysexits.h>
#include "ReadyDeviceAccess.h"
#include <limits.h>
#include <libproc.h>
#include <mach/thread_act.h>
#include <unistd.h>
#include <sys/wait.h>
#include <sys/un.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <fcntl.h>
#include <time.h>
#include "ReadyNativeVulkanEnvironment.h"
#include <execinfo.h>
#include <errno.h>
#ifdef READY_NVIDIA_DEVICE_PROBE
#include "DirectVulkan/ReadyDirectVulkanLibraryProbe.h"
#include "DirectVulkan/ReadyWineVulkan.h"
#endif

int ready_wine_launch(int argc, const char *argv[]);
int ready_wine_loader(int argc, const char *argv[]);

extern char **environ;

/* Optional, per-stream render clock. Wine calls the host through the C
 * table described in Engine/Wine/patches/0016-darwin-audio-clock.patch.
 * Resolution and mapping happen at stream setup, never on the I/O thread. */
#include "../../Sources/ReadyHostedView/ReadyAVAudio.h"

struct ready_audio_clock_v1 {
    void *(*create)(uint32_t, uint32_t, uint32_t, uint32_t);
    void (*write)(void *, uint32_t);
    void (*render)(void *, uint64_t, uint32_t, uint32_t, AudioBufferList *);
    void (*reset)(void *);
    void (*destroy)(void *);
    void (*pause)(void *);
};

static void *ready_audio_create(uint32_t rate, uint32_t channels, uint32_t format, uint32_t planar)
{
    const char *transport = getenv("READY_VULKAN_PRESENT");
    if (transport && (!strcmp(transport, "display") || !strcmp(transport, "framebuffer"))) return NULL;
    ReadyAVClock *clock = readyAVClockMap(getenv(READY_TELEMETRY_ENVIRONMENT));
    ReadyAVAudio *audio = readyAVAudioCreate(clock, rate, channels, format, planar);
    if (!audio) readyAVClockUnmap(clock);
    return audio;
}

static void ready_audio_write(void *ctx, uint32_t n) { readyAVAudioWrite(ctx, n); }
static void ready_audio_render(void *ctx, uint64_t ticks, uint32_t queued, uint32_t frames, AudioBufferList *buffers)
{
    readyAVAudioRender(ctx, ticks, queued, frames, buffers);
}
static void ready_audio_reset(void *ctx) { readyAVAudioReset(ctx); }
static void ready_audio_pause(void *ctx) { readyAVAudioPause(ctx); }
static void ready_audio_destroy(void *ctx)
{
    ReadyAVAudio *audio = ctx;
    if (audio) readyAVClockUnmap(audio->clock);
    readyAVAudioDestroy(audio);
}

__attribute__((visibility("default"), used))
const struct ready_audio_clock_v1 *ready_wine_audio_clock_v1(void)
{
    static const struct ready_audio_clock_v1 api = {
        ready_audio_create, ready_audio_write, ready_audio_render, ready_audio_reset, ready_audio_destroy, ready_audio_pause
    };
    return &api;
}

/* --- CUDA driver API for Wine's nvcuda -----------------------------------------
 * Wine's nvcuda unix library looks this up with dlsym(RTLD_DEFAULT) and
 * resolves the CUDA driver API through it: libcuda is loaded with the GPU
 * backend's Linux driver, in this process. NULL before the GPU is up or when
 * the device has no CUDA driver. */
static void *(*_Atomic cuda_symbol)(const char *);
#ifdef READY_NVIDIA_DEVICE_PROBE
static int ready_wine_cuda_on_demand(void);
#endif
__attribute__((visibility("default"), used)) void *ready_wine_cuda_symbol(const char *name)
{
    void *(*resolve)(const char *) = atomic_load(&cuda_symbol);
#ifdef READY_NVIDIA_DEVICE_PROBE
    /* A later process of a family opens its own driver at its first CUDA request too:
     * nvcuda asks for cuInit when it is loaded, before any Vulkan call. */
    if (!resolve && name && !ready_wine_cuda_on_demand()) resolve = atomic_load(&cuda_symbol);
#endif
    return resolve && name ? resolve(name) : NULL;
}

/* --- Vulkan loader redirection ---------------------------------------------- */
static _Atomic(const char *) vulkan_facade;


/* Diagnostic switches, read once before Wine starts. The wrappers below run
 * on Wine's threads in every context, signal handlers included: getenv takes
 * libc's environment lock, and a handler calling it on a thread that was
 * interrupted inside getenv relocks an os_unfair_lock, which the system
 * answers by ending the process on the spot (no signal, no report). */
static bool env_trace, env_sigmask_trace, env_sigill_trace;
static void env_switches_read(void)
{
    env_trace = getenv("READY_WINE_TRACE") != NULL;
    env_sigmask_trace = getenv("READY_WINE_SIGMASK_TRACE") != NULL;
    env_sigill_trace = getenv("READY_WINE_SIGILL_TRACE") != NULL;
}
static void *ready_dlopen(const char *path, int mode)
{
    const char *facade = atomic_load_explicit(&vulkan_facade, memory_order_acquire);
    if (env_trace) fprintf(stderr, "READY_WINE dlopen %s\n", path ? path : "(null)");
    const char *separator = path ? strrchr(path, '/') : NULL;
    const char *base = separator ? separator + 1 : path;
    const bool vulkan_loader = base && !strncmp(base, "libvulkan.", sizeof("libvulkan.") - 1) &&
        !strcmp(strrchr(base, '.'), ".dylib");
    if (facade && (vulkan_loader || (base && !strcmp(base, "libMoltenVK.dylib")))) {
        fprintf(stderr, "READY_WINE vulkan_loader %s -> facade\n", path);
        path = facade;
    }
    if (path && !strchr(path, '/')) {
        const char *directory = getenv("READY_WINE_DIR");
        char candidate[PATH_MAX];
        const int length = directory
            ? snprintf(candidate, sizeof(candidate), "%s/lib/wine/aarch64-unix/%s", directory, path) : -1;
        if (length >= 0 && (size_t)length < sizeof(candidate) && access(candidate, R_OK) == 0)
            return dlopen(candidate, mode);
    }
    void *handle = dlopen(path, mode);
    if (!handle && path && !strchr(path, '/')) {
        const char *directory = getenv("READY_WINE_DIR");
        char candidate[PATH_MAX];
        const int length = directory ? snprintf(candidate, sizeof(candidate), "%s/lib/%s", directory, path) : -1;
        if (length >= 0 && (size_t)length < sizeof(candidate) && access(candidate, R_OK) == 0)
            handle = dlopen(candidate, mode);
    }
    if (!handle && vulkan_loader && !facade) {
        // Wine's configure records a versioned SONAME. The bundle exposes
        // the loader under its major-version name.
        @autoreleasepool {
            NSURL *bundled = [NSBundle.mainBundle.bundleURL
                URLByAppendingPathComponent:@"Contents/Frameworks/libvulkan.1.dylib"];
            handle = dlopen(bundled.fileSystemRepresentation, mode);
        }
    }
    return handle;
}

/* --- Windows child processes ----------------------------------------------- *
 * ntdll spawns the next Windows process with its own bin/wine in 4 KiB mode.
 * That loader has no cross-architecture entitlement; this executable does. */
static char ready_executable[PATH_MAX];

static bool is_wine_loader(const char *path)
{
    if (!path) return false;
    const size_t length = strlen(path);
    static const char *const suffixes[] = {"/bin/wine", "/wine.app/Contents/MacOS/wine"};
    for (size_t i = 0; i < sizeof(suffixes) / sizeof(suffixes[0]); ++i) {
        const size_t n = strlen(suffixes[i]);
        if (length >= n && !strcmp(path + length - n, suffixes[i])) return true;
    }
    return false;
}

static int ready_posix_spawn(pid_t *pid, const char *path, const posix_spawn_file_actions_t *actions,
                             const posix_spawnattr_t *attributes, char *const arguments[], char *const environment[])
{
    if (ready_executable[0] && is_wine_loader(path)) {
        if (env_trace) fprintf(stderr, "READY_WINE spawn %s -> Ready\n", path);
        path = ready_executable;
    }
    return posix_spawn(pid, path, actions, attributes, arguments, environment);
}

static int ready_execv(const char *path, char *const arguments[])
{
    if (ready_executable[0] && is_wine_loader(path)) path = ready_executable;
    return execv(path, arguments);
}

/* --- CTR_EL0 for Linux ELF and Windows ARM64 code ----------------------------
 * Both Linux and Windows let user code read CTR_EL0; XNU traps it. Wine owns
 * SIGILL once it starts, so Ready keeps the emulator installed and hands every
 * other SIGILL to the handler Wine asked for. */
#define USER_CTR_EL0 UINT64_C(0x8444c004)
static atomic_bool sigill_guard;
static struct sigaction chained_sigill;

/* Linux libraries in the GPU backend keep their own handlers for synchronous
 * signals (a shader compiler's crash recovery, for one). The backend offers
 * the signal to them when it was raised in their code; Wine's handlers only
 * see what they leave. Set once the GPU backend is up. */
static bool (*_Atomic gpu_elf_signal)(int, siginfo_t *, void *);
/* The GPU stack's crash rescue for signals raised in Linux code (see
 * ready_linux_gpu_crash_v1): asked after the emulations, before Wine. */
static bool (*_Atomic gpu_crash)(int, siginfo_t *, void *);
static inline bool linux_code_crash(int signal, siginfo_t *info, void *context)
{
    bool (*crash)(int, siginfo_t *, void *) = atomic_load(&gpu_crash);
    return crash && crash(signal, info, context);
}

/* --- fatal fault diagnostics --------------------------------------------------
 * XNU kills a process ("unrecoverable exception") when a synchronous fault
 * cannot be delivered: a fault inside a fault handler that overflows the
 * signal stack, or one raised with the signal blocked. The report the kernel
 * leaves names no thread. Every handler entry checks, async-signal-safely,
 * whether this fault interrupted a handler running on the same signal stack
 * or whether little stack is left, and then writes what was interrupted
 * (registers and frame-pointer chain) plus the previous fault seen on this
 * thread. Native ELF code is not known to dyld: map addresses with the
 * ELF_IMAGE lines. */
static pid_t gpu_owner_pid; /* set when the GPU backend is up (see below) */
static struct fault_record { _Atomic uint32_t thread; int signal; unsigned nested; uint64_t pc, addr, lr, sp; } fault_records[256];
static _Atomic unsigned fault_guard_reports;

/* A fault recursing in the handlers ends in the kernel killing the process
 * with the GPU still owned (OpenPCI quarantines it). Before that point the
 * GPU is released by a thread of its own (the faulting thread has almost no
 * stack left and may hold any lock), then the process exits. */
static semaphore_t fatal_request = MACH_PORT_NULL, fatal_done = MACH_PORT_NULL;
static int (*_Atomic fatal_release)(void);
static atomic_bool fatal_fired;
static void *fatal_rescue_main(void *unused)
{
    (void)unused;
    while (semaphore_wait(fatal_request) != KERN_SUCCESS) {}
    int (*release)(void) = atomic_load(&fatal_release);
    const int status = release ? release() : -1;
    fprintf(stderr, "READY_WINE fault_guard emergency release status=%d\n", status);
    (void)semaphore_signal(fatal_done);
    return NULL;
}
static void fatal_rescue_start(int (*release)(void))
{
    if (!release || fatal_request != MACH_PORT_NULL) return;
    if (semaphore_create(mach_task_self(), &fatal_request, SYNC_POLICY_FIFO, 0) != KERN_SUCCESS ||
        semaphore_create(mach_task_self(), &fatal_done, SYNC_POLICY_FIFO, 0) != KERN_SUCCESS)
        return;
    atomic_store(&fatal_release, release);
    pthread_t thread;
    if (pthread_create(&thread, NULL, fatal_rescue_main, NULL) == 0) pthread_detach(thread);
}

static size_t fg_text(char *line, size_t at, size_t size, const char *text)
{
    while (*text && at + 1 < size) line[at++] = *text++;
    return at;
}

static size_t fg_hex(char *line, size_t at, size_t size, uint64_t value)
{
    char digits[16];
    int count = 0;
    do { digits[count++] = "0123456789abcdef"[value & 15]; value >>= 4; } while (value && count < 16);
    at = fg_text(line, at, size, "0x");
    while (count && at + 1 < size) line[at++] = digits[--count];
    return at;
}

static void fault_guard(int signal, siginfo_t *info, ucontext_t *uc)
{
    const uint32_t thread = pthread_mach_thread_np(pthread_self());
    const uint64_t here = (uint64_t)(uintptr_t)__builtin_frame_address(0);
    const uint64_t pc = uc->uc_mcontext->__ss.__pc, sp = uc->uc_mcontext->__ss.__sp, lr = uc->uc_mcontext->__ss.__lr;
    const uint64_t addr = info ? (uint64_t)(uintptr_t)info->si_addr : 0;
    stack_t ss = {0};
    uint64_t low = 0, high = 0;
    bool alt = sigaltstack(NULL, &ss) == 0 && !(ss.ss_flags & SS_DISABLE) && ss.ss_sp &&
               here >= (uint64_t)(uintptr_t)ss.ss_sp && here < (uint64_t)(uintptr_t)ss.ss_sp + ss.ss_size;
    if (alt) {
        low = (uint64_t)(uintptr_t)ss.ss_sp;
        high = low + ss.ss_size;
    } else {
        high = (uint64_t)(uintptr_t)pthread_get_stackaddr_np(pthread_self());
        low = high - pthread_get_stacksize_np(pthread_self());
    }
    const bool nested = alt && sp >= low && sp < high;
    const uint64_t left = here > low ? here - low : 0;
    struct fault_record *record = &fault_records[thread & 255];
    struct fault_record previous = {0};
    const bool same_thread = atomic_load(&record->thread) == thread;
    const unsigned nested_count = nested ? (same_thread ? record->nested : 0) + 1 : 0;
    if (same_thread) {
        previous.signal = record->signal; previous.pc = record->pc; previous.addr = record->addr;
        previous.lr = record->lr; previous.sp = record->sp;
        previous.thread = thread;
    }
    if ((nested || left < 24576) && atomic_fetch_add(&fault_guard_reports, 1) < 24) {
        char line[1536];
        size_t at = fg_text(line, 0, sizeof(line), "READY_WINE fault_guard ");
        at = fg_text(line, at, sizeof(line), nested ? "nested" : "low_stack");
        at = fg_text(line, at, sizeof(line), " signal="); at = fg_hex(line, at, sizeof(line), (uint64_t)signal);
        at = fg_text(line, at, sizeof(line), " code="); at = fg_hex(line, at, sizeof(line), info ? (uint64_t)(uint32_t)info->si_code : 0);
        at = fg_text(line, at, sizeof(line), " thread="); at = fg_hex(line, at, sizeof(line), thread);
        at = fg_text(line, at, sizeof(line), " pc="); at = fg_hex(line, at, sizeof(line), pc);
        at = fg_text(line, at, sizeof(line), " addr="); at = fg_hex(line, at, sizeof(line), addr);
        at = fg_text(line, at, sizeof(line), " lr="); at = fg_hex(line, at, sizeof(line), lr);
        at = fg_text(line, at, sizeof(line), " sp="); at = fg_hex(line, at, sizeof(line), sp);
        at = fg_text(line, at, sizeof(line), " esr="); at = fg_hex(line, at, sizeof(line), uc->uc_mcontext->__es.__esr);
        at = fg_text(line, at, sizeof(line), " stack_left="); at = fg_hex(line, at, sizeof(line), left);
        at = fg_text(line, at, sizeof(line), alt ? " altstack" : " threadstack");
        static const char *const regs[] = {" x0=", " x1=", " x2=", " x8=", " x18=", " x19=", " x29="};
        static const unsigned idx[] = {0, 1, 2, 8, 18, 19};
        for (unsigned r = 0; r < 6; ++r) { at = fg_text(line, at, sizeof(line), regs[r]); at = fg_hex(line, at, sizeof(line), uc->uc_mcontext->__ss.__x[idx[r]]); }
        at = fg_text(line, at, sizeof(line), regs[6]); at = fg_hex(line, at, sizeof(line), uc->uc_mcontext->__ss.__fp);
        if (previous.thread) {
            at = fg_text(line, at, sizeof(line), " | previous signal="); at = fg_hex(line, at, sizeof(line), (uint64_t)previous.signal);
            at = fg_text(line, at, sizeof(line), " pc="); at = fg_hex(line, at, sizeof(line), previous.pc);
            at = fg_text(line, at, sizeof(line), " addr="); at = fg_hex(line, at, sizeof(line), previous.addr);
            at = fg_text(line, at, sizeof(line), " lr="); at = fg_hex(line, at, sizeof(line), previous.lr);
            at = fg_text(line, at, sizeof(line), " sp="); at = fg_hex(line, at, sizeof(line), previous.sp);
        }
        at = fg_text(line, at, sizeof(line), " | frames");
        uint64_t fp = uc->uc_mcontext->__ss.__fp;
        for (unsigned n = 0; n < 16 && fp; ++n) {
            uint64_t pair[2] = {0, 0};
            mach_vm_size_t got = 0;
            if (mach_vm_read_overwrite(mach_task_self(), fp, sizeof(pair), (mach_vm_address_t)pair, &got) != KERN_SUCCESS) break;
            at = fg_text(line, at, sizeof(line), " "); at = fg_hex(line, at, sizeof(line), pair[1]);
            if (pair[0] <= fp) break;
            fp = pair[0];
        }
        if (at + 1 < sizeof(line)) line[at++] = '\n';
        (void)!write(STDERR_FILENO, line, at);
    }
    atomic_store(&record->thread, thread);
    record->signal = signal; record->pc = pc; record->addr = addr; record->lr = lr; record->sp = sp;
    record->nested = nested_count;
    if (nested && (left < 32768 || nested_count >= 6) && fatal_request != MACH_PORT_NULL && getpid() == gpu_owner_pid &&
        !atomic_exchange(&fatal_fired, true)) {
        static const char message[] = "READY_WINE fault_guard fatal: faults recurse in the handlers; releasing the GPU, then exiting\n";
        (void)!write(STDERR_FILENO, message, sizeof(message) - 1);
        (void)semaphore_signal(fatal_request);
        const mach_timespec_t wait = {30, 0};
        (void)semaphore_timedwait(fatal_done, wait);
        _exit(70);
    }
}

/* A fault that none of Ready's handlers took, on a thread that is not a Windows thread (no TEB in
 * x18: a thread the Linux libraries or macOS created). Wine cannot turn it into an exception: its
 * dispatcher faults on the missing TEB, again and again on the thread's own stack, until the
 * stack is gone and the kernel kills the process with the GPU still owned (OpenPCI then
 * quarantines it). Report where it happened, release the GPU, exit. */
static void foreign_thread_fault(int signal, siginfo_t *info, ucontext_t *uc)
{
    if (!uc || !uc->uc_mcontext || uc->uc_mcontext->__ss.__x[18] != 0) return;
    char line[1024];
    size_t at = fg_text(line, 0, sizeof(line), "READY_WINE foreign_thread_fault signal=");
    at = fg_hex(line, at, sizeof(line), (uint64_t)signal);
    at = fg_text(line, at, sizeof(line), " thread="); at = fg_hex(line, at, sizeof(line), pthread_mach_thread_np(pthread_self()));
    at = fg_text(line, at, sizeof(line), " pc="); at = fg_hex(line, at, sizeof(line), uc->uc_mcontext->__ss.__pc);
    at = fg_text(line, at, sizeof(line), " addr="); at = fg_hex(line, at, sizeof(line), info ? (uint64_t)(uintptr_t)info->si_addr : 0);
    at = fg_text(line, at, sizeof(line), " lr="); at = fg_hex(line, at, sizeof(line), uc->uc_mcontext->__ss.__lr);
    at = fg_text(line, at, sizeof(line), " sp="); at = fg_hex(line, at, sizeof(line), uc->uc_mcontext->__ss.__sp);
    at = fg_text(line, at, sizeof(line), " esr="); at = fg_hex(line, at, sizeof(line), uc->uc_mcontext->__es.__esr);
    static const char *const names[] = {" x0=", " x1=", " x2=", " x3=", " x8=", " x16=", " x17="};
    static const unsigned indexes[] = {0, 1, 2, 3, 8, 16, 17};
    for (unsigned r = 0; r < 7; ++r) { at = fg_text(line, at, sizeof(line), names[r]); at = fg_hex(line, at, sizeof(line), uc->uc_mcontext->__ss.__x[indexes[r]]); }
    at = fg_text(line, at, sizeof(line), " frames");
    uint64_t fp = uc->uc_mcontext->__ss.__fp;
    for (unsigned n = 0; n < 16 && fp; ++n) {
        uint64_t pair[2] = {0, 0};
        mach_vm_size_t got = 0;
        if (mach_vm_read_overwrite(mach_task_self(), fp, sizeof(pair), (mach_vm_address_t)pair, &got) != KERN_SUCCESS) break;
        at = fg_text(line, at, sizeof(line), " "); at = fg_hex(line, at, sizeof(line), pair[1]);
        if (pair[0] <= fp) break;
        fp = pair[0];
    }
    at = fg_text(line, at, sizeof(line), ": not a Windows thread; releasing the GPU, then exiting\n");
    (void)!write(STDERR_FILENO, line, at);
    if (fatal_request != MACH_PORT_NULL && getpid() == gpu_owner_pid && !atomic_exchange(&fatal_fired, true)) {
        (void)semaphore_signal(fatal_request);
        const mach_timespec_t wait = {30, 0};
        (void)semaphore_timedwait(fatal_done, wait);
    }
    _exit(70);
}

/* --- undeliverable faults (READY_WINE_FAULT_PORT=1, diagnostic) ----------------
 * A fault on a thread whose stack cannot take the signal frame (overflowed, or
 * a stack pointer outside any writable mapping, and no alternate stack) never
 * reaches a handler: the kernel ends the process at once. A Mach exception
 * port sees every fault before it becomes a signal: this one only looks, logs
 * the faults whose stack is not writable, and passes all of them on. */
extern boolean_t exc_server(mach_msg_header_t *request, mach_msg_header_t *reply);
static mach_port_t fault_port = MACH_PORT_NULL;
static _Atomic unsigned fault_port_seen, fault_port_reports;

/* Every exception the port sees is also kept in a ring in a shared file
 * mapping (READY_WINE_FAULT_RING=<path>): it outlives the process, so the
 * last entries tell what happened when the kernel ends the process without
 * a signal. Decode with Scripts/fault_ring.py. */
struct fault_ring_entry {
    uint64_t sequence, time_ns;
    uint32_t exception, code0, code1, thread;
    uint64_t pc, lr, sp, far;
    uint32_t esr, instruction;
    uint64_t frames[6];
};
#define FAULT_RING_ENTRIES 256u
static struct fault_ring_entry *fault_ring;
static _Atomic uint64_t fault_ring_sequence;

static bool fault_stack_writable(uint64_t sp)
{
    mach_vm_address_t address = sp - 0x4000;
    mach_vm_size_t size = 0;
    vm_region_basic_info_data_64_t info;
    mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t object = MACH_PORT_NULL;
    if (sp < 0x10000 ||
        mach_vm_region(mach_task_self(), &address, &size, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&info, &count, &object) != KERN_SUCCESS)
        return false;
    return address <= sp - 0x4000 && address + size >= sp && (info.protection & VM_PROT_WRITE);
}

__attribute__((visibility("default"), used))
kern_return_t catch_exception_raise(mach_port_t port, mach_port_t thread, mach_port_t task, exception_type_t exception,
                                    exception_data_t code, mach_msg_type_number_t code_count)
{
    (void)port;
    atomic_fetch_add(&fault_port_seen, 1);
    arm_thread_state64_t state;
    mach_msg_type_number_t count = ARM_THREAD_STATE64_COUNT;
    /* Children made by fork inherit the port: only this task's memory can be judged here. */
    if (task == mach_task_self() &&
        thread_get_state(thread, ARM_THREAD_STATE64, (thread_state_t)&state, &count) == KERN_SUCCESS) {
        const uint64_t sp = arm_thread_state64_get_sp(state), pc = arm_thread_state64_get_pc(state);
        if (fault_ring) {
            const uint64_t sequence = atomic_fetch_add(&fault_ring_sequence, 1);
            struct fault_ring_entry *entry = &fault_ring[sequence % FAULT_RING_ENTRIES];
            arm_exception_state64_t es = {0};
            mach_msg_type_number_t es_count = ARM_EXCEPTION_STATE64_COUNT;
            (void)thread_get_state(thread, ARM_EXCEPTION_STATE64, (thread_state_t)&es, &es_count);
            entry->sequence = sequence + 1;
            entry->time_ns = clock_gettime_nsec_np(CLOCK_REALTIME);
            entry->exception = (uint32_t)exception;
            entry->code0 = code_count ? (uint32_t)code[0] : 0;
            entry->code1 = code_count > 1 ? (uint32_t)code[1] : 0;
            entry->thread = thread;
            entry->pc = pc; entry->lr = arm_thread_state64_get_lr(state); entry->sp = sp;
            entry->far = es.__far; entry->esr = es.__esr;
            mach_vm_size_t got = 0;
            entry->instruction = 0;
            (void)mach_vm_read_overwrite(mach_task_self(), pc, 4, (mach_vm_address_t)&entry->instruction, &got);
            uint64_t fp = arm_thread_state64_get_fp(state);
            for (unsigned n = 0; n < 6; ++n) {
                uint64_t pair[2] = {0, 0};
                entry->frames[n] = 0;
                if (!fp || mach_vm_read_overwrite(mach_task_self(), fp, sizeof(pair), (mach_vm_address_t)pair, &got) != KERN_SUCCESS) { fp = 0; continue; }
                entry->frames[n] = pair[1];
                fp = pair[0] > fp ? pair[0] : 0;
            }
        }
        /* Guard violations (a guarded descriptor or port misused: fatal, no signal),
         * resource and crash notifications are always reported. */
        const bool is_fault = exception == EXC_BAD_ACCESS || exception == EXC_BAD_INSTRUCTION || exception == EXC_BREAKPOINT;
        if ((!is_fault || !fault_stack_writable(sp)) && atomic_fetch_add(&fault_port_reports, 1) < 12) {
            arm_exception_state64_t fault = {0};
            mach_msg_type_number_t fault_count = ARM_EXCEPTION_STATE64_COUNT;
            (void)thread_get_state(thread, ARM_EXCEPTION_STATE64, (thread_state_t)&fault, &fault_count);
            char name[64] = "";
            pthread_t handle = pthread_from_mach_thread_np(thread);
            if (handle) (void)pthread_getname_np(handle, name, sizeof(name));
            char line[1024];
            size_t at = fg_text(line, 0, sizeof(line), is_fault ? "READY_WINE fault_port stack not writable: exception="
                                                             : "READY_WINE fault_port fatal exception=");
            at = fg_hex(line, at, sizeof(line), (uint64_t)exception);
            at = fg_text(line, at, sizeof(line), " code="); at = fg_hex(line, at, sizeof(line), code_count ? (uint32_t)code[0] : 0);
            at = fg_text(line, at, sizeof(line), " subcode="); at = fg_hex(line, at, sizeof(line), code_count > 1 ? (uint32_t)code[1] : 0);
            at = fg_text(line, at, sizeof(line), " thread="); at = fg_hex(line, at, sizeof(line), thread);
            at = fg_text(line, at, sizeof(line), " name="); at = fg_text(line, at, sizeof(line), name);
            at = fg_text(line, at, sizeof(line), " pc="); at = fg_hex(line, at, sizeof(line), pc);
            at = fg_text(line, at, sizeof(line), " far="); at = fg_hex(line, at, sizeof(line), fault.__far);
            at = fg_text(line, at, sizeof(line), " esr="); at = fg_hex(line, at, sizeof(line), fault.__esr);
            at = fg_text(line, at, sizeof(line), " lr="); at = fg_hex(line, at, sizeof(line), arm_thread_state64_get_lr(state));
            at = fg_text(line, at, sizeof(line), " sp="); at = fg_hex(line, at, sizeof(line), sp);
            if (handle) {
                const uint64_t top = (uint64_t)(uintptr_t)pthread_get_stackaddr_np(handle);
                at = fg_text(line, at, sizeof(line), " stack="); at = fg_hex(line, at, sizeof(line), top - pthread_get_stacksize_np(handle));
                at = fg_text(line, at, sizeof(line), "-"); at = fg_hex(line, at, sizeof(line), top);
            }
            at = fg_text(line, at, sizeof(line), " frames");
            uint64_t fp = arm_thread_state64_get_fp(state);
            for (unsigned n = 0; n < 24 && fp; ++n) {
                uint64_t pair[2] = {0, 0};
                mach_vm_size_t got = 0;
                if (mach_vm_read_overwrite(mach_task_self(), fp, sizeof(pair), (mach_vm_address_t)pair, &got) != KERN_SUCCESS) break;
                at = fg_text(line, at, sizeof(line), " "); at = fg_hex(line, at, sizeof(line), pair[1]);
                if (pair[0] <= fp) break;
                fp = pair[0];
            }
            if (at + 1 < sizeof(line)) line[at++] = '\n';
            (void)!write(STDERR_FILENO, line, at);
        }
    }
    (void)mach_port_deallocate(mach_task_self(), thread);
    (void)mach_port_deallocate(mach_task_self(), task);
    return KERN_FAILURE; /* not handled here: on to the signal */
}
__attribute__((visibility("default"), used))
kern_return_t catch_exception_raise_state(mach_port_t port, exception_type_t exception, const exception_data_t code,
                                          mach_msg_type_number_t code_count, int *flavor, const thread_state_t old_state,
                                          mach_msg_type_number_t old_count, thread_state_t new_state,
                                          mach_msg_type_number_t *new_count)
{
    (void)port; (void)exception; (void)code; (void)code_count; (void)flavor; (void)old_state; (void)old_count;
    (void)new_state; (void)new_count;
    return KERN_FAILURE;
}
__attribute__((visibility("default"), used))
kern_return_t catch_exception_raise_state_identity(mach_port_t port, mach_port_t thread, mach_port_t task,
                                                   exception_type_t exception, exception_data_t code,
                                                   mach_msg_type_number_t code_count, int *flavor, thread_state_t old_state,
                                                   mach_msg_type_number_t old_count, thread_state_t new_state,
                                                   mach_msg_type_number_t *new_count)
{
    (void)port; (void)exception; (void)code; (void)code_count; (void)flavor; (void)old_state; (void)old_count;
    (void)new_state; (void)new_count;
    (void)mach_port_deallocate(mach_task_self(), thread);
    (void)mach_port_deallocate(mach_task_self(), task);
    return KERN_FAILURE;
}
static void *fault_port_main(void *unused)
{
    (void)unused;
    pthread_setname_np("ready-fault-port");
    (void)mach_msg_server(exc_server, 2048, fault_port, 0);
    return NULL;
}
static void fault_port_start(void)
{
    const char *on = getenv("READY_WINE_FAULT_PORT");
    if (!on || on[0] != '1' || fault_port != MACH_PORT_NULL) return;
    if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &fault_port) != KERN_SUCCESS ||
        mach_port_insert_right(mach_task_self(), fault_port, fault_port, MACH_MSG_TYPE_MAKE_SEND) != KERN_SUCCESS ||
        task_set_exception_ports(mach_task_self(), EXC_MASK_BAD_ACCESS | EXC_MASK_BAD_INSTRUCTION | EXC_MASK_BREAKPOINT |
                                 EXC_MASK_GUARD | EXC_MASK_RESOURCE | EXC_MASK_CRASH | EXC_MASK_CORPSE_NOTIFY,
                                 fault_port, EXCEPTION_DEFAULT, ARM_THREAD_STATE64) != KERN_SUCCESS) {
        fprintf(stderr, "READY_WINE fault_port setup failed\n");
        return;
    }
    const char *ring_path = getenv("READY_WINE_FAULT_RING");
    if (ring_path && ring_path[0]) {
        const int fd = open(ring_path, O_RDWR | O_CREAT | O_TRUNC, 0644);
        const size_t bytes = FAULT_RING_ENTRIES * sizeof(struct fault_ring_entry);
        if (fd >= 0 && ftruncate(fd, (off_t)bytes) == 0) {
            void *map = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            if (map != MAP_FAILED) fault_ring = map;
        }
        if (fd >= 0) close(fd);
    }
    pthread_t thread;
    if (pthread_create(&thread, NULL, fault_port_main, NULL) == 0) pthread_detach(thread);
    fprintf(stderr, "READY_WINE fault_port on ring=%s\n", fault_ring ? ring_path : "(none)");
}

static void sigill_handler(int signal, siginfo_t *info, void *context)
{
    ucontext_t *uc = context;
    fault_guard(signal, info, uc);
    uint32_t instruction = 0;
    memcpy(&instruction, (const void *)uc->uc_mcontext->__ss.__pc, 4);
    if ((instruction & ~UINT32_C(0x1f)) == UINT32_C(0xd53b0020)) {
        const unsigned rt = instruction & 0x1f;
        if (rt < 29) uc->uc_mcontext->__ss.__x[rt] = USER_CTR_EL0;
        else if (rt == 29) uc->uc_mcontext->__ss.__fp = USER_CTR_EL0;
        else if (rt == 30) uc->uc_mcontext->__ss.__lr = USER_CTR_EL0;
        uc->uc_mcontext->__ss.__pc += 4;
        return;
    }
    if (env_sigill_trace) {
        Dl_info where = {0}, caller = {0};
        const uintptr_t pc = uc->uc_mcontext->__ss.__pc, lr = uc->uc_mcontext->__ss.__lr;
        (void)dladdr((const void *)pc, &where);
        (void)dladdr((const void *)lr, &caller);
        fprintf(stderr, "READY_WINE sigill pc=0x%lx %s:%s+0x%lx insn=0x%08x lr=%s:%s+0x%lx\n", (unsigned long)pc,
                where.dli_fname ? where.dli_fname : "?", where.dli_sname ? where.dli_sname : "?",
                (unsigned long)(pc - (uintptr_t)where.dli_saddr), instruction,
                caller.dli_fname ? caller.dli_fname : "?", caller.dli_sname ? caller.dli_sname : "?",
                (unsigned long)(lr - (uintptr_t)caller.dli_saddr));
    }
    {
        bool (*elf_signal)(int, siginfo_t *, void *) = atomic_load(&gpu_elf_signal);
        if (elf_signal && elf_signal(signal, info, context)) return;
    }
    if (linux_code_crash(signal, info, context)) return;
    const struct sigaction *wine_action = &chained_sigill;
    if (wine_action->sa_flags & SA_SIGINFO) {
        if (wine_action->sa_sigaction) { wine_action->sa_sigaction(signal, info, context); return; }
    } else if (wine_action->sa_handler != SIG_DFL && wine_action->sa_handler != SIG_IGN && wine_action->sa_handler) {
        wine_action->sa_handler(signal);
        return;
    }
    struct sigaction fallback = {0};
    fallback.sa_handler = SIG_DFL;
    (void)sigaction(SIGILL, &fallback, NULL);
}

/* The Linux GPU backend resolves faults on Linux user mappings (buffer
 * pages the kernel inserts on first touch) and Device-memory alignment
 * faults. Wine's handlers must only see what it leaves. Set once the GPU
 * backend is up. */
static bool (*_Atomic gpu_user_fault)(int, siginfo_t *, void *);

/* --- SIGBUS on device mappings ------------------------------------------------
 * Diagnostic first: record the instruction that faults on a device (BAR)
 * mapping, then hand the signal to Wine's handler unchanged. */
static struct sigaction chained_sigbus;
static _Atomic unsigned sigbus_reports;

static void sigbus_handler(int signal, siginfo_t *info, void *context)
{
    ucontext_t *uc = context;
    fault_guard(signal, info, uc);
    bool (*gpu_fault)(int, siginfo_t *, void *) = atomic_load(&gpu_user_fault);
    if (gpu_fault && gpu_fault(signal, info, context)) return;
    if (ready_device_access_fault(info, uc)) {         /* device-memory alignment fault completed */
        (void)sigdelset(&uc->uc_sigmask, SIGBUS);
        (void)sigdelset(&uc->uc_sigmask, SIGSEGV);
        return;
    }
    {
        bool (*elf_signal)(int, siginfo_t *, void *) = atomic_load(&gpu_elf_signal);
        if (elf_signal && elf_signal(signal, info, context)) return;
    }
    if (linux_code_crash(signal, info, context)) return;
    foreign_thread_fault(signal, info, uc);
    const uintptr_t pc = uc->uc_mcontext->__ss.__pc;
    if (atomic_fetch_add(&sigbus_reports, 1) < 16) {
        uint32_t words[3] = {0};
        mach_vm_size_t size = 0;
        // JIT code can start on a page boundary with no readable preceding page.
        if (mach_vm_read_overwrite(mach_task_self(), pc - sizeof(uint32_t), sizeof(words),
                                   (mach_vm_address_t)words, &size) != KERN_SUCCESS)
            (void)mach_vm_read_overwrite(mach_task_self(), pc, sizeof(words[1]),
                                         (mach_vm_address_t)&words[1], &size);
        Dl_info where = {0};
        (void)dladdr((const void *)pc, &where);
        fprintf(stderr, "READY_WINE sigbus code=%d addr=%p pc=0x%lx insn=%08x [prev %08x next %08x] esr=0x%x far=0x%llx "
                "image=%s symbol=%s+0x%lx\n", info ? info->si_code : -1, info ? info->si_addr : NULL,
                (unsigned long)pc, words[1], words[0], words[2], uc->uc_mcontext->__es.__esr,
                (unsigned long long)uc->uc_mcontext->__es.__far, where.dli_fname ? where.dli_fname : "?",
                where.dli_sname ? where.dli_sname : "?", (unsigned long)(pc - (uintptr_t)where.dli_saddr));
    }
    const struct sigaction *wine_action = &chained_sigbus;
    if (wine_action->sa_flags & SA_SIGINFO) {
        if (wine_action->sa_sigaction) { wine_action->sa_sigaction(signal, info, context); return; }
    } else if (wine_action->sa_handler != SIG_DFL && wine_action->sa_handler != SIG_IGN && wine_action->sa_handler) {
        wine_action->sa_handler(signal);
        return;
    }
    struct sigaction fallback = {0};
    fallback.sa_handler = SIG_DFL;
    (void)sigaction(SIGBUS, &fallback, NULL);
}

/* READY_WINE_SEGV_LOG=1: report the first SIGSEGVs (pc, lr, fault address,
 * images) before Wine's handler turns them into exceptions. */
static struct sigaction chained_sigsegv;
static _Atomic unsigned sigsegv_reports;
static bool segv_log;

static void sigsegv_handler(int signal, siginfo_t *info, void *context)
{
    ucontext_t *uc = context;
    fault_guard(signal, info, uc);
    bool (*gpu_fault)(int, siginfo_t *, void *) = atomic_load(&gpu_user_fault);
    if (gpu_fault && gpu_fault(signal, info, context)) return;
    {
        bool (*elf_signal)(int, siginfo_t *, void *) = atomic_load(&gpu_elf_signal);
        if (elf_signal && elf_signal(signal, info, context)) return;
    }
    if (linux_code_crash(signal, info, context)) return;
    foreign_thread_fault(signal, info, uc);
    const uintptr_t pc0 = uc->uc_mcontext->__ss.__pc;
    Dl_info probe = {0};
    /* Wine's own expected faults happen in PE code (no Mach-O image). */
    if (segv_log && dladdr((const void *)pc0, &probe) && probe.dli_fname && atomic_fetch_add(&sigsegv_reports, 1) < 8) {
        const uintptr_t pc = pc0, lr = uc->uc_mcontext->__ss.__lr;
        Dl_info at = probe, from = {0};
        (void)dladdr((const void *)lr, &from);
        fprintf(stderr, "READY_WINE sigsegv addr=%p pc=0x%lx %s:%s+0x%lx lr=0x%lx %s:%s+0x%lx x0=0x%llx x1=0x%llx x2=0x%llx x8=0x%llx\n",
                info ? info->si_addr : NULL, (unsigned long)pc, at.dli_fname ? at.dli_fname : "?",
                at.dli_sname ? at.dli_sname : "?", (unsigned long)(pc - (uintptr_t)at.dli_saddr), (unsigned long)lr,
                from.dli_fname ? from.dli_fname : "?", from.dli_sname ? from.dli_sname : "?",
                (unsigned long)(lr - (uintptr_t)from.dli_saddr), uc->uc_mcontext->__ss.__x[0], uc->uc_mcontext->__ss.__x[1],
                uc->uc_mcontext->__ss.__x[2], uc->uc_mcontext->__ss.__x[8]);
    }
    const struct sigaction *wine_action = &chained_sigsegv;
    if (wine_action->sa_flags & SA_SIGINFO) {
        if (wine_action->sa_sigaction) { wine_action->sa_sigaction(signal, info, context); return; }
    } else if (wine_action->sa_handler != SIG_DFL && wine_action->sa_handler != SIG_IGN && wine_action->sa_handler) {
        wine_action->sa_handler(signal);
        return;
    }
    struct sigaction fallback = {0};
    fallback.sa_handler = SIG_DFL;
    (void)sigaction(SIGSEGV, &fallback, NULL);
}

/* READY_WINE_TRAP_LOG=1: report a SIGTRAP (brk in native code, e.g. a
 * compiler's __builtin_trap) once, then hand it to Wine. Async-signal-safe:
 * the trap may hit while the thread holds dyld's, malloc's or stdio's lock,
 * so only write(2) and mach_vm_read_overwrite are used. Native ELF images are
 * not known to dyld; map addresses with the ELF_IMAGE lines. */
static struct sigaction chained_sigtrap;
static atomic_bool sigtrap_reported;
static bool sigtrap_log;

static size_t trap_append(char *line, size_t at, size_t size, const char *text)
{
    while (*text && at + 1 < size) line[at++] = *text++;
    return at;
}

static size_t trap_append_hex(char *line, size_t at, size_t size, uint64_t value)
{
    char digits[16];
    int count = 0;
    do { digits[count++] = "0123456789abcdef"[value & 15]; value >>= 4; } while (value && count < 16);
    at = trap_append(line, at, size, "0x");
    while (count && at + 1 < size) line[at++] = digits[--count];
    return at;
}

/* READY_WINE_TRAP_PRINT=pcoff,print,stream,reg,off1[,off2]  (hex, diagnostic)
 * At the first trap whose pc is <image>+pcoff, call the image's own printer
 *   print(object, stream(), 0)
 * on object = *(x[reg] + off1), and then on *(object + off2) when given, on
 * the faulting thread's stack. For an LLVM-based compiler that traps on a
 * fatal error this prints the IR it was working on (Value::print, errs()). */
static struct { bool on; uint64_t pcoff, print, stream, reg, off1, off2; bool second; } trap_print;
struct trap_print_call { uint64_t base, object, parent_offset; bool second; };
void ready_call_on_stack(void *stack_top, void (*function)(void *), void *argument);
__asm__(".text\n.p2align 2\n.globl _ready_call_on_stack\n_ready_call_on_stack:\n"
        "    stp x29, x30, [sp, #-32]!\n    mov x29, sp\n    str x19, [sp, #16]\n"
        "    mov x19, sp\n    mov sp, x0\n    mov x0, x2\n    blr x1\n"
        "    mov sp, x19\n    ldr x19, [sp, #16]\n    ldp x29, x30, [sp], #32\n    ret\n");
static void trap_print_run(void *opaque)
{
    const struct trap_print_call *call = opaque;
    void *(*stream)(void) = (void *(*)(void))(uintptr_t)(call->base + trap_print.stream);
    void (*print)(void *, void *, int) = (void (*)(void *, void *, int))(uintptr_t)(call->base + trap_print.print);
    (void)!write(STDERR_FILENO, "READY_WINE trap_print object:\n", 30);
    print((void *)(uintptr_t)call->object, stream(), 0);
    if (call->second) {
        uint64_t parent = 0;
        mach_vm_size_t size = 0;
        if (mach_vm_read_overwrite(mach_task_self(), call->object + call->parent_offset, 8, (mach_vm_address_t)&parent,
                                   &size) == KERN_SUCCESS && parent > 0x100000000ull) {
            (void)!write(STDERR_FILENO, "\nREADY_WINE trap_print parent:\n", 31);
            print((void *)(uintptr_t)parent, stream(), 0);
        }
    }
    (void)!write(STDERR_FILENO, "\nREADY_WINE trap_print end\n", 27);
}

static void sigtrap_handler(int signal, siginfo_t *info, void *context)
{
    ucontext_t *uc = context;
    fault_guard(signal, info, uc);
    bool expected = false;
    if (sigtrap_log && atomic_compare_exchange_strong(&sigtrap_reported, &expected, true)) {
        char line[1024];
        size_t at = trap_append(line, 0, sizeof(line), "READY_WINE sigtrap pc=");
        at = trap_append_hex(line, at, sizeof(line), uc->uc_mcontext->__ss.__pc);
        static const char *const names[] = {" x0=", " x1=", " x2=", " x3="};
        for (unsigned reg = 0; reg < 4; ++reg) {
            at = trap_append(line, at, sizeof(line), names[reg]);
            at = trap_append_hex(line, at, sizeof(line), uc->uc_mcontext->__ss.__x[reg]);
        }
        at = trap_append(line, at, sizeof(line), " lr=");
        at = trap_append_hex(line, at, sizeof(line), uc->uc_mcontext->__ss.__lr);
        at = trap_append(line, at, sizeof(line), " fp=");
        at = trap_append_hex(line, at, sizeof(line), uc->uc_mcontext->__ss.__fp);
        /* Up to 16 return addresses from the frame-pointer chain. */
        uint64_t frame = uc->uc_mcontext->__ss.__fp;
        mach_vm_size_t size = 0;
        for (unsigned depth = 0; depth < 16 && frame && !(frame & 7); ++depth) {
            uint64_t record[2] = {0};
            if (mach_vm_read_overwrite(mach_task_self(), frame, sizeof(record), (mach_vm_address_t)record,
                                       &size) != KERN_SUCCESS) break;
            at = trap_append(line, at, sizeof(line), " ret=");
            at = trap_append_hex(line, at, sizeof(line), record[1]);
            if (record[0] <= frame) break;
            frame = record[0];
        }
        at = trap_append(line, at, sizeof(line), "\n");
        (void)!write(STDERR_FILENO, line, at);
        /* The first 64 stack words: a trap handler without a prologue leaves
         * the caller's saved registers and return address there. */
        {
            uint64_t words[64];
            if (mach_vm_read_overwrite(mach_task_self(), uc->uc_mcontext->__ss.__sp, sizeof(words),
                                       (mach_vm_address_t)words, &size) == KERN_SUCCESS) {
                for (unsigned row = 0; row < 64; row += 8) {
                    char line2[256];
                    size_t at2 = trap_append(line2, 0, sizeof(line2), "READY_WINE sigtrap stack");
                    for (unsigned i = 0; i < 8; ++i) {
                        at2 = trap_append(line2, at2, sizeof(line2), " ");
                        at2 = trap_append_hex(line2, at2, sizeof(line2), words[row + i]);
                    }
                    at2 = trap_append(line2, at2, sizeof(line2), "\n");
                    (void)!write(STDERR_FILENO, line2, at2);
                }
            }
        }
        /* An LLVM raw_ostream among the saved registers (start, end, current
         * at +0x10/+0x18/+0x20) may hold the diagnostic printed just before
         * the fatal error: write out its unflushed text. */
        {
            uint64_t words[8];
            if (mach_vm_read_overwrite(mach_task_self(), uc->uc_mcontext->__ss.__sp, sizeof(words),
                                       (mach_vm_address_t)words, &size) == KERN_SUCCESS)
                for (unsigned i = 0; i < 8; ++i) {
                    uint64_t stream[5];
                    if (words[i] < 0x100000000ull ||
                        mach_vm_read_overwrite(mach_task_self(), words[i], sizeof(stream), (mach_vm_address_t)stream,
                                               &size) != KERN_SUCCESS)
                        continue;
                    const uint64_t start = stream[2], end = stream[3], current = stream[4];
                    if (!start || start > current || current > end || current - start > 65536 || current == start) continue;
                    char text[4096];
                    uint64_t length = current - start;
                    if (length > sizeof(text)) length = sizeof(text);
                    const uint64_t from = current - length;
                    if (mach_vm_read_overwrite(mach_task_self(), from, length, (mach_vm_address_t)text, &size) != KERN_SUCCESS)
                        continue;
                    (void)!write(STDERR_FILENO, "READY_WINE sigtrap stream=", 26);
                    (void)!write(STDERR_FILENO, text, (size_t)length);
                    (void)!write(STDERR_FILENO, "\n", 1);
                }
        }
        /* LLVM objects in callee-saved registers (READY_WINE_TRAP_LOG=1 only):
         * for each candidate llvm::Value (type pointer at +0, SubclassID at
         * +0x10, operand count in the low 27 bits at +0x14, Use array of
         * 32-byte entries before it), print subclass, its type's raw words and
         * each operand's type raw words. llvm::Type: ID in the low byte of
         * +8, SubclassData (integer bit width) in its upper 24 bits. */
        for (unsigned reg = 19; reg <= 28; ++reg) {
            const uint64_t value = uc->uc_mcontext->__ss.__x[reg];
            uint64_t object[3];
            if (value < 0x100000000ull || (value & 7) ||
                mach_vm_read_overwrite(mach_task_self(), value, sizeof(object), (mach_vm_address_t)object, &size) != KERN_SUCCESS)
                continue;
            uint64_t type[3];
            if (object[0] < 0x100000000ull || (object[0] & 7) ||
                mach_vm_read_overwrite(mach_task_self(), object[0], sizeof(type), (mach_vm_address_t)type, &size) != KERN_SUCCESS)
                continue;
            uint32_t header[2];
            if (mach_vm_read_overwrite(mach_task_self(), value + 0x10, sizeof(header), (mach_vm_address_t)header, &size) != KERN_SUCCESS)
                continue;
            char line4[1024];
            size_t at4 = trap_append(line4, 0, sizeof(line4), "READY_WINE sigtrap llvm x");
            at4 = trap_append_hex(line4, at4, sizeof(line4), reg);
            at4 = trap_append(line4, at4, sizeof(line4), " value=");
            at4 = trap_append_hex(line4, at4, sizeof(line4), value);
            at4 = trap_append(line4, at4, sizeof(line4), " subclass=");
            at4 = trap_append_hex(line4, at4, sizeof(line4), header[0] & 0xff);
            at4 = trap_append(line4, at4, sizeof(line4), " operands=");
            const uint32_t operands = header[1] & 0x7ffffff;
            at4 = trap_append_hex(line4, at4, sizeof(line4), operands);
            at4 = trap_append(line4, at4, sizeof(line4), " type=");
            at4 = trap_append_hex(line4, at4, sizeof(line4), type[1]);
            at4 = trap_append(line4, at4, sizeof(line4), ",");
            at4 = trap_append_hex(line4, at4, sizeof(line4), type[2]);
            for (uint32_t i = 0; i < operands && i < 6; ++i) {
                uint64_t use = 0, operand_type_pointer = 0, operand_type[3] = {0}, operand_header = 0;
                if (mach_vm_read_overwrite(mach_task_self(), value - 32ull * (operands - i), 8, (mach_vm_address_t)&use, &size) != KERN_SUCCESS ||
                    use < 0x100000000ull || (use & 7) ||
                    mach_vm_read_overwrite(mach_task_self(), use, 8, (mach_vm_address_t)&operand_type_pointer, &size) != KERN_SUCCESS ||
                    mach_vm_read_overwrite(mach_task_self(), use + 0x10, 8, (mach_vm_address_t)&operand_header, &size) != KERN_SUCCESS ||
                    operand_type_pointer < 0x100000000ull ||
                    mach_vm_read_overwrite(mach_task_self(), operand_type_pointer, sizeof(operand_type), (mach_vm_address_t)operand_type, &size) != KERN_SUCCESS)
                    continue;
                at4 = trap_append(line4, at4, sizeof(line4), " op");
                at4 = trap_append_hex(line4, at4, sizeof(line4), i);
                at4 = trap_append(line4, at4, sizeof(line4), "=");
                at4 = trap_append_hex(line4, at4, sizeof(line4), operand_header & 0xff);
                at4 = trap_append(line4, at4, sizeof(line4), ":");
                at4 = trap_append_hex(line4, at4, sizeof(line4), operand_type[1]);
                at4 = trap_append(line4, at4, sizeof(line4), ",");
                at4 = trap_append_hex(line4, at4, sizeof(line4), operand_type[2]);
            }
            at4 = trap_append(line4, at4, sizeof(line4), "\n");
            (void)!write(STDERR_FILENO, line4, at4);
        }
        /* Raw words around x25 (and what its first word points to). */
        {
            const uint64_t base = uc->uc_mcontext->__ss.__x[25];
            uint64_t raw[24];
            if (base > 0x100000000ull &&
                mach_vm_read_overwrite(mach_task_self(), base - 0x80, sizeof(raw), (mach_vm_address_t)raw, &size) == KERN_SUCCESS) {
                for (unsigned row = 0; row < 24; row += 8) {
                    char line5[256];
                    size_t at5 = trap_append(line5, 0, sizeof(line5), "READY_WINE sigtrap x25raw");
                    for (unsigned i = 0; i < 8; ++i) {
                        at5 = trap_append(line5, at5, sizeof(line5), " ");
                        at5 = trap_append_hex(line5, at5, sizeof(line5), raw[row + i]);
                    }
                    at5 = trap_append(line5, at5, sizeof(line5), "\n");
                    (void)!write(STDERR_FILENO, line5, at5);
                }
                uint64_t pointed[6];
                for (unsigned k = 16; k < 18; ++k)   /* words at base+0 and base+8 */
                    if (raw[k] > 0x100000000ull &&
                        mach_vm_read_overwrite(mach_task_self(), raw[k], sizeof(pointed), (mach_vm_address_t)pointed, &size) == KERN_SUCCESS) {
                        char line6[256];
                        size_t at6 = trap_append(line6, 0, sizeof(line6), "READY_WINE sigtrap x25ptr");
                        for (unsigned i = 0; i < 6; ++i) {
                            at6 = trap_append(line6, at6, sizeof(line6), " ");
                            at6 = trap_append_hex(line6, at6, sizeof(line6), pointed[i]);
                        }
                        at6 = trap_append(line6, at6, sizeof(line6), "\n");
                        (void)!write(STDERR_FILENO, line6, at6);
                    }
            }
        }
        /* The object at *(x25 + 0x28) (an LLVM instruction's parent block):
         * its first 16 words, and for each word that is a pointer the first
         * two words it points to (to locate the block's parent function). */
        {
            uint64_t block = 0, words[16];
            if (mach_vm_read_overwrite(mach_task_self(), uc->uc_mcontext->__ss.__x[25] + 0x28, 8,
                                       (mach_vm_address_t)&block, &size) == KERN_SUCCESS && block > 0x100000000ull &&
                mach_vm_read_overwrite(mach_task_self(), block, sizeof(words), (mach_vm_address_t)words, &size) == KERN_SUCCESS)
                for (unsigned i = 0; i < 16; ++i) {
                    char line7[256];
                    uint64_t pointee[2] = {0, 0};
                    size_t at7 = trap_append(line7, 0, sizeof(line7), "READY_WINE sigtrap block+");
                    at7 = trap_append_hex(line7, at7, sizeof(line7), i * 8);
                    at7 = trap_append(line7, at7, sizeof(line7), " = ");
                    at7 = trap_append_hex(line7, at7, sizeof(line7), words[i]);
                    if (words[i] > 0x100000000ull && !(words[i] & 7) &&
                        mach_vm_read_overwrite(mach_task_self(), words[i], sizeof(pointee), (mach_vm_address_t)pointee,
                                               &size) == KERN_SUCCESS) {
                        at7 = trap_append(line7, at7, sizeof(line7), " -> ");
                        at7 = trap_append_hex(line7, at7, sizeof(line7), pointee[0]);
                        at7 = trap_append(line7, at7, sizeof(line7), " ");
                        at7 = trap_append_hex(line7, at7, sizeof(line7), pointee[1]);
                    }
                    at7 = trap_append(line7, at7, sizeof(line7), "\n");
                    (void)!write(STDERR_FILENO, line7, at7);
                }
        }
        /* Callee-saved registers as they were at the trap. */
        {
            char line3[512];
            size_t at3 = trap_append(line3, 0, sizeof(line3), "READY_WINE sigtrap regs");
            for (unsigned reg = 19; reg <= 28; ++reg) {
                at3 = trap_append(line3, at3, sizeof(line3), " ");
                at3 = trap_append_hex(line3, at3, sizeof(line3), uc->uc_mcontext->__ss.__x[reg]);
            }
            at3 = trap_append(line3, at3, sizeof(line3), " sp=");
            at3 = trap_append_hex(line3, at3, sizeof(line3), uc->uc_mcontext->__ss.__sp);
            at3 = trap_append(line3, at3, sizeof(line3), "\n");
            (void)!write(STDERR_FILENO, line3, at3);
        }
        /* The message of an LLVM-style fatal error is usually in x1. */
        char text[200];
        if (uc->uc_mcontext->__ss.__x[1] >= 0x100000000ull &&
            mach_vm_read_overwrite(mach_task_self(), uc->uc_mcontext->__ss.__x[1], sizeof(text),
                                   (mach_vm_address_t)text, &size) == KERN_SUCCESS) {
            size_t length = 0;
            while (length < sizeof(text) && (unsigned char)text[length] >= 0x20 && (unsigned char)text[length] < 0x7f)
                ++length;
            if (length >= 4) {
                (void)!write(STDERR_FILENO, "READY_WINE sigtrap x1_text=", 27);
                (void)!write(STDERR_FILENO, text, length);
                (void)!write(STDERR_FILENO, "\n", 1);
            }
        }
    }
    if (trap_print.on) {
        static atomic_bool printed;
        bool first = false;
        const uint64_t pc = uc->uc_mcontext->__ss.__pc;
        uint32_t instruction = 0;
        mach_vm_size_t size = 0;
        /* Only at a brk whose low 12 pc bits match the image offset given. */
        if (((pc ^ trap_print.pcoff) & 0xfff) == 0 && trap_print.reg < 29 &&
            mach_vm_read_overwrite(mach_task_self(), pc, 4, (mach_vm_address_t)&instruction, &size) == KERN_SUCCESS &&
            (instruction & 0xffe0001f) == 0xd4200000 && atomic_compare_exchange_strong(&printed, &first, true)) {
            struct trap_print_call call = {.base = pc - trap_print.pcoff, .parent_offset = trap_print.off2,
                                           .second = trap_print.second};
            if (mach_vm_read_overwrite(mach_task_self(), uc->uc_mcontext->__ss.__x[trap_print.reg] + trap_print.off1, 8,
                                       (mach_vm_address_t)&call.object, &size) == KERN_SUCCESS &&
                call.object > 0x100000000ull)
                ready_call_on_stack((void *)((uc->uc_mcontext->__ss.__sp - 0x8000) & ~0xfull), trap_print_run, &call);
        }
    }
    {
        bool (*elf_signal)(int, siginfo_t *, void *) = atomic_load(&gpu_elf_signal);
        if (elf_signal && elf_signal(signal, info, context)) return;
    }
    if (linux_code_crash(signal, info, context)) return;
    const struct sigaction *wine_action = &chained_sigtrap;
    if (wine_action->sa_flags & SA_SIGINFO) {
        if (wine_action->sa_sigaction) { wine_action->sa_sigaction(signal, info, context); return; }
    } else if (wine_action->sa_handler != SIG_DFL && wine_action->sa_handler != SIG_IGN && wine_action->sa_handler) {
        wine_action->sa_handler(signal);
        return;
    }
    struct sigaction fallback = {0};
    fallback.sa_handler = SIG_DFL;
    (void)sigaction(SIGTRAP, &fallback, NULL);
}

static atomic_bool sigtrap_guard;

static int ready_sigaction(int signal, const struct sigaction *action, struct sigaction *previous)
{
    if (signal == SIGTRAP && atomic_load(&sigtrap_guard)) {
        if (previous) *previous = chained_sigtrap;
        if (action) {
            /* Keep the mask and flags Wine asked for: its handler runs
             * inside ours and relies on them. */
            chained_sigtrap = *action;
            struct sigaction ours = *action;
            ours.sa_sigaction = sigtrap_handler;
            ours.sa_flags |= SA_SIGINFO;
            (void)sigaction(SIGTRAP, &ours, NULL);
        }
        return 0;
    }
    if (signal == SIGSEGV && atomic_load(&sigill_guard)) {
        if (previous) *previous = chained_sigsegv;
        if (action) chained_sigsegv = *action;
        return 0;
    }
    if (signal == SIGBUS && atomic_load(&sigill_guard)) {
        if (previous) *previous = chained_sigbus;
        if (action) chained_sigbus = *action;
        return 0;
    }
    if (env_trace && action)
        fprintf(stderr, "READY_WINE sigaction %d guard=%d\n", signal, (int)atomic_load(&sigill_guard));
    if (signal != SIGILL || !atomic_load(&sigill_guard)) return sigaction(signal, action, previous);
    if (previous) *previous = chained_sigill;
    if (action) chained_sigill = *action;
    return 0;
}

static void guard_sigill(void)
{
    struct sigaction current = {0};
    (void)sigaction(SIGILL, NULL, &current);
    chained_sigill = current;
    struct sigaction action = {0};
    action.sa_sigaction = sigill_handler;
    action.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESTART;
    sigemptyset(&action.sa_mask);
    (void)sigaction(SIGILL, &action, NULL);
    struct sigaction bus_current = {0};
    (void)sigaction(SIGBUS, NULL, &bus_current);
    chained_sigbus = bus_current;
    struct sigaction bus = {0};
    bus.sa_sigaction = sigbus_handler;
    /* SA_NODEFER: a thread must never run with its fault signals blocked
     * (XNU would leave the fault pending and spin on the instruction). */
    bus.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESTART | SA_NODEFER;
    sigemptyset(&bus.sa_mask);
    (void)sigaction(SIGBUS, &bus, NULL);
    sigtrap_log = getenv("READY_WINE_TRAP_LOG") && !strcmp(getenv("READY_WINE_TRAP_LOG"), "1");
    if (getenv("READY_WINE_TRAP_PRINT")) {
        unsigned long long v[6] = {0};
        const int fields = sscanf(getenv("READY_WINE_TRAP_PRINT"), "%llx,%llx,%llx,%llx,%llx,%llx", &v[0], &v[1], &v[2],
                                  &v[3], &v[4], &v[5]);
        if (fields >= 5) {
            trap_print.pcoff = v[0]; trap_print.print = v[1]; trap_print.stream = v[2]; trap_print.reg = v[3];
            trap_print.off1 = v[4]; trap_print.off2 = v[5]; trap_print.second = fields >= 6; trap_print.on = true;
        }
    }
    {
        struct sigaction trap_current = {0};
        (void)sigaction(SIGTRAP, NULL, &trap_current);
        chained_sigtrap = trap_current;
        struct sigaction trap = {0};
        trap.sa_sigaction = sigtrap_handler;
        trap.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESTART;
        sigemptyset(&trap.sa_mask);
        (void)sigaction(SIGTRAP, &trap, NULL);
        atomic_store(&sigtrap_guard, true);
    }
    segv_log = getenv("READY_WINE_SEGV_LOG") && strcmp(getenv("READY_WINE_SEGV_LOG"), "0");
    {
        struct sigaction segv_current = {0};
        (void)sigaction(SIGSEGV, NULL, &segv_current);
        chained_sigsegv = segv_current;
        struct sigaction segv = {0};
        segv.sa_sigaction = sigsegv_handler;
        segv.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESTART | SA_NODEFER;
        sigemptyset(&segv.sa_mask);
        (void)sigaction(SIGSEGV, &segv, NULL);
    }
    atomic_store(&sigill_guard, true);
}

/* --- x18 -------------------------------------------------------------------
 * Ready runs with the legacy x18 ABI (the NVIDIA Linux code may use x18 as a
 * scratch register), so every thread already preserves x18. Wine switches
 * the per-thread custom x18 mode on when it enters PE code and off for Unix
 * code, and its signal handlers read the mode to learn which side was
 * interrupted. With the mode already permanently on, the real switch traps.
 * Wine gets a per-thread virtual mode instead; x18 stays preserved. */
__attribute__((visibility("hidden"))) pthread_key_t ready_x18_mode_key;
static bool x18_virtual;

/* Wine's assembly dispatchers keep live values (x11: the caller's stack for
 * argument copies) across these calls, relying on the libsystem versions
 * touching only x0, x1, x8-x10. These use x0, x9, x10: the thread's own TSD
 * slot (TPIDRRO_EL0) for ready_x18_mode_key. */
__asm__(".text\n.p2align 2\n"
        "_ready_x18_set:\n"
        "    mrs x9, TPIDRRO_EL0\n"
        "    and x9, x9, #0xfffffffffffffff8\n"
        "    adrp x10, _ready_x18_mode_key@PAGE\n"
        "    ldr x10, [x10, _ready_x18_mode_key@PAGEOFF]\n"
        "    and x0, x0, #1\n"
        "    str x0, [x9, x10, lsl #3]\n"
        "    ret\n"
        "_ready_x18_enabled:\n"
        "    mrs x9, TPIDRRO_EL0\n"
        "    and x9, x9, #0xfffffffffffffff8\n"
        "    adrp x10, _ready_x18_mode_key@PAGE\n"
        "    ldr x10, [x10, _ready_x18_mode_key@PAGEOFF]\n"
        "    ldr x0, [x9, x10, lsl #3]\n"
        "    cmp x0, #0\n"
        "    cset w0, ne\n"
        "    ret\n");
extern void ready_x18_set(bool enabled);
extern bool ready_x18_enabled(void);

static void x18_prepare(void)
{
    bool (*real_enabled)(void) = (bool (*)(void))dlsym(RTLD_DEFAULT, "os_custom_x18_abi_enabled");
    x18_virtual = real_enabled && real_enabled();
    if (x18_virtual) {
        (void)pthread_key_create(&ready_x18_mode_key, NULL);
        /* The assembly accessors index the TSD array directly. */
        (void)pthread_setspecific(ready_x18_mode_key, (void *)1);
        if (!ready_x18_enabled()) { fputs("READY_WINE x18 TSD layout unexpected\n", stderr); abort(); }
        (void)pthread_setspecific(ready_x18_mode_key, NULL);
        if (ready_x18_enabled()) { fputs("READY_WINE x18 TSD layout unexpected\n", stderr); abort(); }
    }
    fprintf(stderr, "READY_WINE x18 %s\n", x18_virtual ? "legacy-preserved (virtual Wine mode)" : "native");
}

/* --- process exit ------------------------------------------------------------
 * Wine ends a Windows process with _exit (or abort), skipping atexit. The GPU
 * owner must release the device first or OpenPCI quarantines it. */
static void (*gpu_release_hook)(void);
static pid_t gpu_owner_pid;
static pthread_mutex_t exit_release_lock = PTHREAD_MUTEX_INITIALIZER;
static bool exit_released;

/* Any thread ending the process waits for the one release in progress.
 * Wine creates processes with fork() + _exit in the intermediate child: a
 * forked child shares none of the GPU state (no LKL threads, no OpenPCI
 * session) and must never touch it. Only the owning process releases. */
/* wineserver sends SIGKILL about one second after a process's last thread
 * ended in its view (Wine's sigkill timer), and threads it terminates are
 * gone for it at once. Releasing the GPU takes longer (Linux halt, interrupt
 * retirement, function reset); killed in the middle, OpenPCI quarantines the
 * device. The release therefore holds wineserver still: our server socket's
 * peer is wineserver; SIGSTOP it for the release, SIGCONT after. A forked
 * guard resumes it anyway after 30 s should this process die first. */
static pid_t find_wineserver(void)
{
    const int limit = getdtablesize();
    for (int fd = 0; fd < limit; ++fd) {
        struct stat st;
        if (fstat(fd, &st) != 0 || !S_ISSOCK(st.st_mode)) continue;
        pid_t peer = 0;
        socklen_t length = sizeof(peer);
        if (getsockopt(fd, SOL_LOCAL, LOCAL_PEERPID, &peer, &length) != 0 || peer <= 0) continue;
        char name[64] = {0};
        if (proc_name(peer, name, sizeof(name)) > 0 && !strcmp(name, "wineserver")) return peer;
    }
    /* Wine may already have closed its server socket (normal exit path):
     * take this user's most recently started wineserver. */
    pid_t pids[4096];
    const int count = proc_listallpids(pids, (int)sizeof(pids));
    pid_t best = -1;
    uint64_t best_start = 0;
    for (int i = 0; i < count; ++i) {
        char name[64] = {0};
        struct proc_bsdinfo info;
        if (pids[i] <= 0 || proc_name(pids[i], name, sizeof(name)) <= 0 || strcmp(name, "wineserver")) continue;
        if (proc_pidinfo(pids[i], PROC_PIDTBSDINFO, 0, &info, sizeof(info)) != (int)sizeof(info)) continue;
        if (info.pbi_uid != getuid()) continue;
        const uint64_t start = info.pbi_start_tvsec * UINT64_C(1000000) + info.pbi_start_tvusec;
        if (start >= best_start) { best_start = start; best = pids[i]; }
    }
    return best;
}

static void release_before_exit(const char *how, int status)
{
    if (!gpu_release_hook || getpid() != gpu_owner_pid) return;
    pthread_mutex_lock(&exit_release_lock);
    if (!exit_released) {
        exit_released = true;
        const pid_t server = find_wineserver();
        pid_t guard = -1;
        bool paused = false;
        if (server > 0) {
            /* posix_spawn, not fork: the process is ending, Wine has stopped
             * threads wherever they were, and fork's handlers take every
             * malloc zone lock, so a lock left held by such a thread blocked
             * the exit for good (seen on the RX 580, 2026-12-09). */
            char command[96];
            snprintf(command, sizeof(command), "sleep 30; kill -CONT %d", (int)server);
            char *const arguments[] = {"/bin/sh", "-c", command, NULL};
            char *const environment[] = {"PATH=/usr/bin:/bin", NULL};
            if (posix_spawn(&guard, "/bin/sh", NULL, NULL, arguments, environment) != 0) guard = -1;
            paused = kill(server, SIGSTOP) == 0;
        }
        fprintf(stderr, "READY_WINE process ending (%s %d): releasing GPU (wineserver %d %s); caller:\n", how, status,
                (int)server, paused ? "paused" : "not paused");
        {
            void *frames[24];
            const int count = backtrace(frames, 24);
            backtrace_symbols_fd(frames, count, 2);
        }
        gpu_release_hook();
        if (paused) (void)kill(server, SIGCONT);
        if (guard > 0) {
            (void)kill(guard, SIGKILL);
            (void)waitpid(guard, NULL, 0);
        }
    }
    pthread_mutex_unlock(&exit_release_lock);
}

/* --- descriptors owned by the GPU subsystem -----------------------------------
 * Linux's RAM is a host descriptor that must outlive every Wine close. Wine
 * closes descriptors by number (fd caches, handle teardown): a close or dup2
 * that would end one owned by the GPU subsystem is refused and reported with
 * its caller, and Wine sees it succeed (the number was never Wine's). */
static bool (*_Atomic gpu_protected_fd)(int);
static _Atomic unsigned fd_guard_reports;
static bool fd_guarded(int fd, const char *how)
{
    bool (*check)(int) = atomic_load(&gpu_protected_fd);
    if (!check || getpid() != gpu_owner_pid || !check(fd)) return false;
    if (atomic_fetch_add(&fd_guard_reports, 1) < 8) {
        fprintf(stderr, "READY_WINE fd_guard refused %s of GPU descriptor %d; caller:\n", how, fd);
        void *frames[16];
        const int count = backtrace(frames, 16);
        backtrace_symbols_fd(frames, count, 2);
    }
    return true;
}
static int ready_close(int fd) { return fd_guarded(fd, "close") ? 0 : close(fd); }
static int ready_dup2(int from, int to)
{
    if (from != to && fd_guarded(to, "dup2")) { errno = EBADF; return -1; }
    return dup2(from, to);
}

static void ready_exit(int status)
{
    release_before_exit("exit", status);
    exit(status);
}
static void ready__exit(int status)
{
    release_before_exit("_exit", status);
    _exit(status);
}
static void ready_abort(void) { release_before_exit("abort", 0); abort(); }

/* --- exact context restore ----------------------------------------------------
 * Wine restores a full thread context (NtContinue, NtSetContextThread: every
 * exception FEX handles in its JIT ends in one) by raising SIGUSR2 at itself:
 * the handler writes all registers into the signal context. If SIGUSR2 is
 * blocked at that moment the raise only leaves it pending, the syscall
 * returns through Wine's fast path, and that path hands back x16 = pc and
 * x17 = sp. FEX's ARM64EC JIT keeps its call-return stack pointer in x17: it
 * then pushes onto the emulator stack and over whatever is mapped above it
 * (Wine's cross-process work list), and the process spins in exception
 * dispatch. The restore signal must therefore always be delivered. */
static _Thread_local void *usr2_blocker;

static _Thread_local bool sigmask_seen;
static _Thread_local sigset_t sigmask_last;

static void sigmask_report(const char *what, sigset_t before, sigset_t expected, int how, void *caller)
{
    static _Atomic unsigned logged;
    if (atomic_fetch_add(&logged, 1) >= 60) return;
    Dl_info info = {0};
    (void)dladdr(caller, &info);
    char thread[64] = {0};
    (void)pthread_getname_np(pthread_self(), thread, sizeof(thread));
    uint64_t tid = 0;
    (void)pthread_threadid_np(NULL, &tid);
    fprintf(stderr, "READY_WINE sigmask %s tid=%#llx name=\"%s\" main=%d queue=\"%s\" mask=%#x expected=%#x how=%d caller=%s+%#lx\n",
            what, (unsigned long long)tid, thread, pthread_main_np(), dispatch_queue_get_label(DISPATCH_CURRENT_QUEUE_LABEL),
            (unsigned)before, (unsigned)expected, how, info.dli_sname ? info.dli_sname : "?",
            info.dli_saddr ? (unsigned long)((uintptr_t)caller - (uintptr_t)info.dli_saddr) : 0UL);
}

/* Wine blocks its signals around every wineserver request and every lock on
 * the address space, so this runs up to a million times a second. One system
 * call each: the mask that results follows from the old one and the request. */
static int ready_pthread_sigmask(int how, const sigset_t *set, sigset_t *previous)
{
    sigset_t before = 0;
    const sigset_t asked = set ? *set : 0; /* set and previous may be the same variable */
    const int result = pthread_sigmask(how, set, &before);
    if (previous) *previous = before;
    sigset_t after = before;
    if (result == 0 && set) {
        after = how == SIG_BLOCK ? before | asked : how == SIG_UNBLOCK ? before & ~asked : asked;
        if (!sigismember(&after, SIGUSR2)) usr2_blocker = NULL;
        else if (!sigismember(&before, SIGUSR2)) usr2_blocker = __builtin_return_address(0);
    }
    if (env_sigmask_trace) {
        /* The mask a Wine thread starts with, and any change made behind Wine's back. */
        if (!sigmask_seen) sigmask_report("first", before, 0, how, __builtin_return_address(0));
        else if (before != sigmask_last) sigmask_report("changed-outside-wine", before, sigmask_last, how, __builtin_return_address(0));
        sigmask_seen = true;
        sigmask_last = after & ~(sigmask(SIGKILL) | sigmask(SIGSTOP));
    }
    return result;
}

static int ready_raise(int signal)
{
    sigset_t now = 0;
    if (signal != SIGUSR2 || pthread_sigmask(SIG_BLOCK, NULL, &now) != 0 || !sigismember(&now, SIGUSR2))
        return raise(signal);
    static _Atomic unsigned logged;
    if (atomic_fetch_add(&logged, 1) < 12) {
        Dl_info info = {0};
        if (usr2_blocker) (void)dladdr(usr2_blocker, &info);
        fprintf(stderr, "READY_WINE context restore: SIGUSR2 blocked (mask=%#x, blocked by %s+%#lx in %s); delivering it\n",
                (unsigned)now, info.dli_sname ? info.dli_sname : "?",
                info.dli_saddr ? (unsigned long)((uintptr_t)usr2_blocker - (uintptr_t)info.dli_saddr) : 0UL,
                info.dli_fname ? info.dli_fname : "signal delivery or another library");
    }
    const int result = raise(signal);
    sigset_t one;
    sigemptyset(&one);
    sigaddset(&one, SIGUSR2);
    /* Delivered inside this call. When the handler restores the context it
     * does not come back here. */
    (void)pthread_sigmask(SIG_UNBLOCK, &one, NULL);
    (void)pthread_sigmask(SIG_BLOCK, &one, NULL);
    return result;
}

/* dyld does not apply the main image's interposing to Wine's dlopen'ed Unix
 * libraries, so their bound GOT entries are redirected as each one is added. */
static void rebind_table(const struct mach_header_64 *header, intptr_t slide, const char *name,
                         const void *const *targets, const void *const *replacements, int entries)
{
    const struct load_command *command = (const struct load_command *)(header + 1);
    unsigned patched = 0;
    for (uint32_t i = 0; i < header->ncmds; ++i, command = (const void *)((const char *)command + command->cmdsize)) {
        if (command->cmd != LC_SEGMENT_64) continue;
        const struct segment_command_64 *segment = (const void *)command;
        const struct section_64 *section = (const void *)(segment + 1);
        for (uint32_t j = 0; j < segment->nsects; ++j, ++section) {
            const uint32_t type = section->flags & SECTION_TYPE;
            if (type != S_NON_LAZY_SYMBOL_POINTERS && type != S_LAZY_SYMBOL_POINTERS &&
                strcmp(section->sectname, "__got") && strcmp(section->sectname, "__auth_got"))
                continue;
            const void **slots = (const void **)(section->addr + slide);
            const size_t count = section->size / sizeof(void *);
            for (size_t k = 0; k < count; ++k) {
                for (int t = 0; t < entries; ++t) {
                    if (!targets[t] || slots[k] != targets[t]) continue;
                    const mach_vm_address_t page = (mach_vm_address_t)&slots[k] & ~(mach_vm_address_t)(vm_page_size - 1);
                    (void)mach_vm_protect(mach_task_self(), page, vm_page_size, FALSE, VM_PROT_READ | VM_PROT_WRITE);
                    slots[k] = replacements[t];
                    ++patched;
                }
            }
        }
    }
    if (env_trace) fprintf(stderr, "READY_WINE rebound %u in %s\n", patched, name);
}

static void rebind_pointers(const struct mach_header_64 *header, intptr_t slide, const char *name)
{
    const void *targets[13] = {(const void *)raise, (const void *)pthread_sigmask,
                               (const void *)dlopen, (const void *)sigaction,
                               x18_virtual ? dlsym(RTLD_DEFAULT, "os_set_custom_x18_abi_enabled") : NULL,
                               x18_virtual ? dlsym(RTLD_DEFAULT, "os_custom_x18_abi_enabled") : NULL,
                               (const void *)posix_spawn, (const void *)execv,
                               (const void *)exit, (const void *)_exit, (const void *)abort,
                               (const void *)close, (const void *)dup2};
    const void *replacements[13] = {(const void *)ready_raise, (const void *)ready_pthread_sigmask,
                                    (const void *)ready_dlopen, (const void *)ready_sigaction,
                                    (const void *)ready_x18_set, (const void *)ready_x18_enabled,
                                    (const void *)ready_posix_spawn, (const void *)ready_execv,
                                    (const void *)ready_exit, (const void *)ready__exit, (const void *)ready_abort,
                                    (const void *)ready_close, (const void *)ready_dup2};
    rebind_table(header, slide, name, targets, replacements, 13);
}

/* Descriptors of Wine's server connection must only be closed by Wine. A
 * close from Ready's own libraries (GPU backend, LKL, ELF loader, present
 * layers) on a socket whose peer is wineserver ends the whole process (the
 * server kills a process whose socket closes): refuse it and report the
 * caller. Pipe closes from those libraries are reported (request pipes). */
static _Atomic unsigned foreign_reports;
static bool foreign_fd_is_wine(int fd, const char *how)
{
    struct stat st;
    if (fd < 0 || fstat(fd, &st) != 0) return false;
    bool wine = false;
    if (S_ISSOCK(st.st_mode)) {
        pid_t peer = 0;
        socklen_t length = sizeof(peer);
        char name[64] = {0};
        wine = getsockopt(fd, SOL_LOCAL, LOCAL_PEERPID, &peer, &length) == 0 && peer > 0 &&
               proc_name(peer, name, sizeof(name)) > 0 && !strcmp(name, "wineserver");
    }
    if ((wine || S_ISFIFO(st.st_mode)) && atomic_fetch_add(&foreign_reports, 1) < 24) {
        fprintf(stderr, "READY_WINE foreign_%s fd=%d %s%s; caller:\n", how, fd, wine ? "wineserver socket" : "pipe",
                wine ? " REFUSED" : "");
        void *frames[16];
        const int count = backtrace(frames, 16);
        backtrace_symbols_fd(frames, count, 2);
    }
    return wine;
}
static int ready_close_foreign(int fd) { return foreign_fd_is_wine(fd, "close") ? 0 : close(fd); }
static int ready_dup2_foreign(int from, int to)
{
    if (from != to && foreign_fd_is_wine(to, "dup2")) { errno = EBADF; return -1; }
    return dup2(from, to);
}

static void image_added(const struct mach_header *header, intptr_t slide)
{
    Dl_info info = {0};
    if (header->magic != MH_MAGIC_64 || !dladdr(header, &info) || !info.dli_fname) return;
    if (getenv("READY_WINE_FAULT_PORT_EARLY")) {
        const struct load_command *command = (const struct load_command *)((const struct mach_header_64 *)header + 1);
        for (uint32_t i = 0; i < header->ncmds; ++i, command = (const void *)((const char *)command + command->cmdsize)) {
            if (command->cmd != LC_SEGMENT_64) continue;
            const struct segment_command_64 *segment = (const void *)command;
            if (strncmp(segment->segname, "__TEXT", sizeof(segment->segname))) continue;
            const uint64_t start = segment->vmaddr + slide;
            fprintf(stderr, "READY_DYLD_IMAGE start=0x%llx end=0x%llx bias=0x%llx path=%s\n",
                    (unsigned long long)start, (unsigned long long)(start + segment->vmsize),
                    (unsigned long long)slide, info.dli_fname);
            break;
        }
    }
    if (strstr(info.dli_fname, "/lib/wine/")) {
        rebind_pointers((const struct mach_header_64 *)header, slide, info.dli_fname);
    } else if (strstr(info.dli_fname, "/Contents/Frameworks/")) {
        static const void *const targets[2] = {(const void *)close, (const void *)dup2};
        static const void *const replacements[2] = {(const void *)ready_close_foreign, (const void *)ready_dup2_foreign};
        rebind_table((const struct mach_header_64 *)header, slide, info.dli_fname, targets, replacements, 2);
    }
}

/* --- GPU session ----------------------------------------------------------- */
#ifdef READY_NVIDIA_DEVICE_PROBE
static ReadyDirectVulkanWineSession *gpu_session;
static char facade_path[PATH_MAX];

static void release_gpu(void)
{
    if (!gpu_session || getpid() != gpu_owner_pid) return;
    /* The Windows process is ending: Wine has already stopped (or is
     * killing) its threads, which may hold Linux or driver locks, and the
     * game's Vulkan objects are still alive. An orderly retirement would go
     * through the driver and LKL and can block until wineserver kills the
     * process. Release the device directly instead: IRQ, DMA, BAR export,
     * function reset. Fast, and independent of Linux state. */
    {
        /* The backend is loaded RTLD_LOCAL: look the symbol up in its own image. */
        NSURL *frameworks = [NSBundle.mainBundle.bundleURL URLByAppendingPathComponent:@"Contents/Frameworks"];
        void *backend = dlopen(ready_gpu_backend(frameworks).fileSystemRepresentation, RTLD_LAZY | RTLD_NOLOAD);
        int (*emergency)(void) = backend ? (int (*)(void))dlsym(backend, "ready_linux_gpu_emergency_release_v1") : NULL;
        if (!emergency) fprintf(stderr, "READY_WINE emergency release entry missing (%s)\n", dlerror());
        const int status = emergency ? emergency() : -1;
        fprintf(stderr, "READY_WINE gpu_emergency_release=%d\n", status);
    }
}
#endif

/* --- GPU profile ------------------------------------------------------------- *
 * Chosen automatically from the GPU that was claimed, before Wine starts, so
 * that every Windows process of the session inherits it. Explicit settings in
 * the environment always win.
 *   nvidia: DXVK reports the real NVIDIA adapter and NVAPI is available
 *           (dxvk-nvapi, installed into the prefix from READY_NVAPI_DIR,
 *           default ~/Library/Application Support/Ready/nvapi).
 *   amd and others: no NVAPI, as on Windows with such a card; DXVK and
 *           VKD3D-Proton report the real adapter on their own. */
static bool copy_file_if_different(const char *source, const char *destination)
{
    int in = open(source, O_RDONLY);
    if (in < 0) return false;
    struct stat a, b;
    if (fstat(in, &a) != 0) { close(in); return false; }
    char *data = malloc((size_t)a.st_size);
    bool ok = data && read(in, data, (size_t)a.st_size) == a.st_size;
    close(in);
    if (ok && stat(destination, &b) == 0 && b.st_size == a.st_size) {
        int old = open(destination, O_RDONLY);
        char *current = old >= 0 ? malloc((size_t)b.st_size) : NULL;
        bool same = current && read(old, current, (size_t)b.st_size) == b.st_size && !memcmp(current, data, (size_t)a.st_size);
        free(current);
        if (old >= 0) close(old);
        if (same) { free(data); return true; }
    }
    if (ok) {
        /* A new file renamed into place: never rewrite one a process may map. */
        char temporary[PATH_MAX];
        snprintf(temporary, sizeof(temporary), "%s.ready-new", destination);
        int out = open(temporary, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        ok = out >= 0 && write(out, data, (size_t)a.st_size) == a.st_size;
        if (out >= 0) close(out);
        ok = ok && rename(temporary, destination) == 0;
        if (!ok) unlink(temporary);
    }
    free(data);
    return ok;
}

/* The 64-bit libraries that this Wine runs as ARM64EC: a game calls them as x86-64 ones, and they run without the
 * translator. READY_NATIVE_GRAPHICS=0 takes the x86-64 ones (which the Linux Wine always uses), for comparison. */
static const char *native_library_arch(void)
{
    const char *wanted = getenv("READY_NATIVE_GRAPHICS");
    return wanted && !strcmp(wanted, "0") ? "x64" : "arm64ec";
}

static void install_nvapi(void)
{
    const char *prefix = getenv("WINEPREFIX");
    char home_prefix[PATH_MAX], source_root[PATH_MAX];
    if (!prefix || !*prefix) {
        snprintf(home_prefix, sizeof(home_prefix), "%s/.wine", getenv("HOME") ? getenv("HOME") : "");
        prefix = home_prefix;
    }
    const char *root = getenv("READY_NVAPI_DIR");
    if (!root || !*root) {
        snprintf(source_root, sizeof(source_root), "%s/Library/Application Support/Ready/nvapi",
                 getenv("HOME") ? getenv("HOME") : "");
        root = source_root;
    }
    static const struct { const char *arch, *dll, *to; } files[] = {
        {"x64", "nvapi64.dll", "drive_c/windows/system32/nvapi64.dll"},
        {"x64", "nvofapi64.dll", "drive_c/windows/system32/nvofapi64.dll"},
        {"x32", "nvapi.dll", "drive_c/windows/syswow64/nvapi.dll"},
    };
    int installed = 0, missing = 0;
    for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); ++i) {
        char from[PATH_MAX], to[PATH_MAX], directory[PATH_MAX];
        snprintf(from, sizeof(from), "%s/%s/%s", root, strcmp(files[i].arch, "x64") ? files[i].arch : native_library_arch(),
                 files[i].dll);
        if (access(from, R_OK) != 0) snprintf(from, sizeof(from), "%s/%s/%s", root, files[i].arch, files[i].dll);
        snprintf(to, sizeof(to), "%s/%s", prefix, files[i].to);
        strlcpy(directory, to, sizeof(directory));
        char *slash = strrchr(directory, '/');
        if (slash) *slash = 0;
        struct stat info;
        if (access(from, R_OK) != 0 || stat(directory, &info) != 0) { ++missing; continue; }
        if (copy_file_if_different(from, to)) ++installed;
        else ++missing;
    }
    fprintf(stderr, "READY_WINE nvapi installed=%d missing=%d source=%s\n", installed, missing, root);
}

/* Ready's display settings: ~/Library/Application Support/Ready/display.conf (READY_DISPLAY_CONF),
 * key=value lines. desktop.mac and desktop.monitor give the resolution of the Windows desktop when
 * the game is shown on the Mac or on the monitor attached to the GPU: "native" (default) or
 * WIDTHxHEIGHT[@HZ]. Returns false when the key is absent, empty or "native". */
static bool display_setting(const char *key, char *value, size_t capacity)
{
    char path[PATH_MAX];
    const char *explicit_path = getenv("READY_DISPLAY_CONF");
    if (explicit_path && *explicit_path) snprintf(path, sizeof(path), "%s", explicit_path);
    else snprintf(path, sizeof(path), "%s/Library/Application Support/Ready/display.conf", getenv("HOME") ? getenv("HOME") : "");
    FILE *file = fopen(path, "r");
    if (!file) return false;
    char line[256];
    bool found = false;
    const size_t key_length = strlen(key);
    while (fgets(line, sizeof(line), file)) {
        char *text = line + strspn(line, " \t");
        if (*text == '#' || strncmp(text, key, key_length)) continue;
        text += key_length;
        text += strspn(text, " \t");
        if (*text != '=') continue;
        text += 1 + strspn(text + 1, " \t");
        text[strcspn(text, " \t\r\n#")] = 0;
        unsigned width = 0, height = 0;
        found = strcmp(text, "native") && sscanf(text, "%ux%u", &width, &height) == 2 && width >= 320 && height >= 200;
        if (found) snprintf(value, capacity, "%s", text);
        else if (*text && strcmp(text, "native")) fprintf(stderr, "READY_WINE display.conf %s=%s ignored\n", key, text);
    }
    fclose(file);
    return found;
}

static int run_prefix_setup(const char *exe, char *const arguments[], char *const environment[])
{
    pid_t pid;
    int error = posix_spawn(&pid, exe, NULL, NULL, arguments, environment);
    if (error) return -error;
    int status = 0;
    pid_t result;
    do { result = waitpid(pid, &status, 0); } while (result == -1 && errno == EINTR);
    return result == pid ? status : -errno;
}

static bool register_ngx(void)
{
    // The setup process has its own 4 KiB re-exec and never opens a GPU.
    __attribute__((objc_precise_lifetime)) NSString *path = NSBundle.mainBundle.executablePath;
    const char *executable = path.fileSystemRepresentation;
    char *const arguments[] = {(char *)executable, "--wine", "C:\\windows\\system32\\reg.exe", "add",
                               "HKLM\\SOFTWARE\\NVIDIA Corporation\\Global\\NGXCore", "/v", "FullPath", "/t",
                               "REG_SZ", "/d", "C:\\Windows\\System32", "/f", NULL};
    size_t count = 0;
    while (environ[count]) ++count;
    char **environment = calloc(count + 2, sizeof(char *));
    if (!environment) return false;
    size_t kept = 0;
    for (size_t i = 0; i < count; ++i) {
        const char *entry = environ[i];
        if (strstr(entry, "READY_IN_PROCESS_WINDOWS_REEXEC_PID=") == entry ||
            strstr(entry, "READY_WINE_GPU=") == entry || strstr(entry, "WINESERVERSOCKET=") == entry) continue;
        // The server wait may occur well after the spawn. Do not retain
        // pointers into the launcher's mutable process environment.
        environment[kept] = strdup(entry);
        if (!environment[kept]) {
            while (kept) free(environment[--kept]);
            free(environment);
            return false;
        }
        ++kept;
    }
    environment[kept] = "READY_WINE_GPU=0";
    const int status = run_prefix_setup(executable, arguments, environment);
    while (kept) free(environment[--kept]);
    free(environment);
    fprintf(stderr, "READY_WINE ngx registry status=%d\n", status);
    return !status;
}

/* NVIDIA's NGX core (DLSS and the other NGX features), the part Windows
 * drivers install: nvngx.dll and _nvngx.dll in system32 and the registry
 * value games use to find them. NVIDIA ships the Wine build of these DLLs
 * with its x86-64 Linux driver; Ready keeps them in READY_NGX_DIR (default
 * ~/Library/Application Support/Ready/ngx). The games bring the feature
 * models (nvngx_dlss*.dll) themselves. */
static void install_ngx(const char *prefix)
{
    char source_root[PATH_MAX];
    const char *root = getenv("READY_NGX_DIR");
    if (!root || !*root) {
        snprintf(source_root, sizeof(source_root), "%s/Library/Application Support/Ready/ngx", getenv("HOME") ? getenv("HOME") : "");
        root = source_root;
    }
    static const char *const names[] = {"nvngx.dll", "_nvngx.dll"};
    int installed = 0, missing = 0;
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
        char from[PATH_MAX], to[PATH_MAX];
        snprintf(from, sizeof(from), "%s/%s", root, names[i]);
        snprintf(to, sizeof(to), "%s/drive_c/windows/system32/%s", prefix, names[i]);
        if (access(from, R_OK) == 0 && copy_file_if_different(from, to)) ++installed;
        else ++missing;
    }
    bool registered = false;
    if (installed == 2) {
        char path[PATH_MAX];
        snprintf(path, sizeof(path), "%s/system.reg", prefix);
        /* The value, not just the key: something else may have created the key
         * empty, and without FullPath NGX finds no core (no DLSS). */
        FILE *registry = fopen(path, "r");
        char line[1024];
        bool in_key = false;
        while (registry && fgets(line, sizeof(line), registry)) {
            if (line[0] == '[') in_key = strcasestr(line, "[Software\\\\NVIDIA Corporation\\\\Global\\\\NGXCore]") != NULL;
            else if (in_key && strcasestr(line, "\"FullPath\"=") && strcasestr(line, "System32")) { registered = true; break; }
        }
        if (registry) fclose(registry);
        if (!registered) registered = register_ngx();
    }
    fprintf(stderr, "READY_WINE ngx installed=%d missing=%d registered=%d source=%s\n", installed, missing, registered, root);
}

/* Adds RULE to WINEDLLOVERRIDES unless the environment already speaks of LIBRARY: explicit settings win. */
static void override_libraries(const char *library, const char *rule)
{
    const char *overrides = getenv("WINEDLLOVERRIDES");
    if (overrides && strstr(overrides, library)) return;
    char value[2048];
    snprintf(value, sizeof(value), "%s%s%s", overrides ? overrides : "", overrides && *overrides ? ";" : "", rule);
    setenv("WINEDLLOVERRIDES", value, 1);
}

/* Apple's D3DMetal on the Mac's own GPU, for the 64-bit Direct3D 11 and 12: READY_D3DMETAL_DIR is the player's copy of
 * the Game Porting Toolkit's libraries (wine/ and external/ of its redist/lib), which Ready does not ship. Wine loads
 * them from there (WINEDLLPATH_PREPEND, patch 0020), and system32 gets the same DLLs, without which an x86-64 program
 * finds none. The 32-bit ones and Direct3D 8 and 9 stay DXVK's. The list in the prefix is for the next start with
 * another renderer, which puts back what was there. READY_D3DMETAL_DLSS=1 adds Apple's DLSS on MetalFX. */
static const char d3dmetal_list[] = "ready-d3dmetal.txt";

/* All of them, or with KEEP, which writes its own list next, only those that this toolkit does not have. */
static void remove_d3dmetal(const char *prefix, const char *keep)
{
    char path[PATH_MAX], name[256];
    snprintf(path, sizeof(path), "%s/%s", prefix, d3dmetal_list);
    FILE *list = fopen(path, "r");
    if (!list) return;
    const char *wine = getenv("READY_WINE_DIR");
    while (fgets(name, sizeof(name), list)) {
        name[strcspn(name, "\r\n")] = 0;
        if (!*name || strchr(name, '/')) continue;
        char from[PATH_MAX], to[PATH_MAX];
        snprintf(from, sizeof(from), "%s/wine/aarch64-windows/%s", keep ? keep : "", name);
        if (keep && strncasecmp(name, "nv", 2) && access(from, R_OK) == 0) continue; /* DLSS: only when asked for */
        snprintf(from, sizeof(from), "%s/lib/wine/aarch64-windows/%s", wine ? wine : "", name);
        snprintf(to, sizeof(to), "%s/drive_c/windows/system32/%s", prefix, name);
        if (access(from, R_OK) != 0 || !copy_file_if_different(from, to)) unlink(to);
    }
    fclose(list);
    if (!keep) unlink(path);
}

/* False: the caller takes away what the list names, this start's or an earlier one's. */
static bool install_d3dmetal(const char *prefix, const char *toolkit)
{
    char path[PATH_MAX], whole[PATH_MAX], names[8192] = "", overrides[1024] = "";
    snprintf(path, sizeof(path), "%s/drive_c/windows/system32", prefix);
    if (access(path, W_OK) != 0) return false;
    snprintf(path, sizeof(path), "%s/wine/aarch64-windows", toolkit);
    DIR *directory = opendir(path);
    if (!directory) return false;
    const char *wanted = getenv("READY_D3DMETAL_DLSS");
    const bool dlss = wanted && !strcmp(wanted, "1");
    struct dirent *entry;
    while ((entry = readdir(directory))) {
        const char *extension = strrchr(entry->d_name, '.');
        if (!extension || strcasecmp(extension, ".dll")) continue;
        const int length = (int)(extension - entry->d_name);
        if (!strncasecmp(entry->d_name, "nvngx-", 6)) continue;
        if (!dlss && (!strncasecmp(entry->d_name, "nvngx", 5) || !strncasecmp(entry->d_name, "nvapi", 5))) continue;
        strlcat(names, entry->d_name, sizeof(names));
        strlcat(names, "\n", sizeof(names));
        const size_t used = strlen(overrides);
        snprintf(overrides + used, sizeof(overrides) - used, "%s%.*s", used ? "," : "", length, entry->d_name);
    }
    closedir(directory);
    /* The list first and whole: a start that stops from here on, or a full disk, leaves nothing unnamed. */
    snprintf(whole, sizeof(whole), "%s/%s", prefix, d3dmetal_list);
    snprintf(path, sizeof(path), "%s.new", whole);
    FILE *list = fopen(path, "w");
    bool ready = list && *names && fputs(names, list) >= 0;
    if (list && fclose(list)) ready = false;
    if (!ready || rename(path, whole)) {
        unlink(path);
        return false;
    }
    int installed = 0;
    for (char *rest = names, *name; (name = strsep(&rest, "\n")) && *name; ++installed) {
        char from[PATH_MAX], to[PATH_MAX];
        snprintf(from, sizeof(from), "%s/wine/aarch64-windows/%s", toolkit, name);
        snprintf(to, sizeof(to), "%s/drive_c/windows/system32/%s", prefix, name);
        if (!copy_file_if_different(from, to)) return false;
    }
    strlcat(overrides, "=n,b", sizeof(overrides));
    override_libraries("d3d12", overrides);
    snprintf(path, sizeof(path), "%s/wine", toolkit);
    setenv("WINEDLLPATH_PREPEND", path, 1);
    setenv("READY_WINE_GRAPHICS_API", "apple-d3d", 1); /* how the hosted window takes its layer */
    if (dlss) setenv("D3DM_ENABLE_METALFX", "1", 0);
    fprintf(stderr, "READY_WINE d3dmetal installed=%d dlss=%d source=%s\n", installed, dlss, toolkit);
    return true;
}

/* Direct3D on Vulkan for every game, whatever the GPU: DXVK (D3D8 to D3D11, DXGI) and vkd3d-proton
 * (D3D12), built by Ready from source (Engine/Windows), into the prefix (64-bit system32, 32-bit
 * syswow64) and preferred to Wine's own. READY_GRAPHICS_LIBRARIES=0 keeps Wine's (wined3d), also in a
 * prefix that got these before. Runs in the program's first process, before Wine; a prefix not created
 * yet is left alone. */
static void install_graphics_libraries(bool card)
{
    const char *engine = getenv("READY_ENGINE_ROOT");
    const char *wanted = getenv("READY_GRAPHICS_LIBRARIES");
    const char *prefix = getenv("WINEPREFIX");
    char home_prefix[PATH_MAX];
    if (!prefix || !*prefix) {
        snprintf(home_prefix, sizeof(home_prefix), "%s/.wine", getenv("HOME") ? getenv("HOME") : "");
        prefix = home_prefix;
    }
    const bool off = wanted && !strcmp(wanted, "0");
    const char *toolkit = getenv("READY_D3DMETAL_DIR");
    if (off || card || !toolkit || !*toolkit) toolkit = NULL;
    remove_d3dmetal(prefix, toolkit);
    if (toolkit && !install_d3dmetal(prefix, toolkit)) {
        fprintf(stderr, "READY_WINE d3dmetal cannot be used: %s\n", toolkit);
        remove_d3dmetal(prefix, NULL);
        toolkit = NULL;
    }
    if (off) {
        override_libraries("d3d11", "d3d8,d3d9,d3d10,d3d10_1,d3d10core,d3d11,dxgi,d3d12,d3d12core=b");
        return;
    }
    if (!engine) return;
    static const struct { const char *project, *dll; } files[] = {
        {"dxvk", "d3d8"}, {"dxvk", "d3d9"}, {"dxvk", "d3d10core"}, {"dxvk", "d3d11"}, {"dxvk", "dxgi"},
        {"vkd3d-proton", "d3d12"}, {"vkd3d-proton", "d3d12core"},
        /* 64-bit only: AMD's Anti-Lag 2 on vkd3d-proton (Engine/Windows/amdxc64); off unless the GPU is AMD
         * (apply_gpu_profile). */
        {"amdxc64", "amdxc64"},
    };
    static const struct { const char *arch, *directory; } arches[] = {{"x64", "system32"}, {"x32", "syswow64"}};
    int installed = 0, missing = 0;
    for (size_t a = 0; a < sizeof(arches) / sizeof(arches[0]); ++a) {
        char directory[PATH_MAX];
        struct stat info;
        snprintf(directory, sizeof(directory), "%s/drive_c/windows/%s", prefix, arches[a].directory);
        if (stat(directory, &info) != 0) continue;
        for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); ++i) {
            char from[PATH_MAX], to[PATH_MAX];
            snprintf(from, sizeof(from), "%s/windows/%s/%s/%s.dll", engine, files[i].project,
                     a ? arches[a].arch : native_library_arch(), files[i].dll);
            if (access(from, R_OK) != 0)
                snprintf(from, sizeof(from), "%s/windows/%s/%s/%s.dll", engine, files[i].project, arches[a].arch, files[i].dll);
            snprintf(to, sizeof(to), "%s/%s.dll", directory, files[i].dll);
            if (access(from, R_OK) != 0) continue;
            if (toolkit && !a) {
                char apple[PATH_MAX];
                snprintf(apple, sizeof(apple), "%s/wine/aarch64-windows/%s.dll", toolkit, files[i].dll);
                if (access(apple, R_OK) == 0) continue;
                /* DXVK's Direct3D 10 needs its own Direct3D 11 below: Wine's says that there is none. */
                const char *wine = getenv("READY_WINE_DIR");
                if (!strcmp(files[i].dll, "d3d10core"))
                    snprintf(from, sizeof(from), "%s/lib/wine/aarch64-windows/d3d10core.dll", wine ? wine : "");
                if (access(from, R_OK) != 0) continue;
            }
            if (copy_file_if_different(from, to)) ++installed;
            else ++missing;
        }
    }
    if (!installed && !missing) return;
    /* D3DMetal's own rule, when it is there, covers what it has. */
    if (toolkit) override_libraries("d3d10core", "d3d10core=n,b");
    override_libraries("d3d11", "d3d10core,d3d11,dxgi,d3d12,d3d12core=n");
    override_libraries("d3d9", "d3d8,d3d9=n");
    fprintf(stderr, "READY_WINE graphics_libraries installed=%d failed=%d\n", installed, missing);
}

/* The x86 translators of this engine, into the prefix. Wine copies them there when it creates the prefix, and again only
 * when wine.inf is newer: an engine with a new translator alone would leave the old one in every existing prefix. */
static void install_translators(void)
{
    const char *wine = getenv("READY_WINE_DIR"), *prefix = getenv("WINEPREFIX");
    if (!wine || !*wine || !prefix || !*prefix) return;
    static const char *const names[] = {"libarm64ecfex.dll", "libwow64fex.dll"};
    int failed = 0;
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
        char from[PATH_MAX], to[PATH_MAX];
        snprintf(from, sizeof(from), "%s/lib/wine/aarch64-windows/%s", wine, names[i]);
        snprintf(to, sizeof(to), "%s/drive_c/windows/system32/%s", prefix, names[i]);
        /* Only where Wine put one: a new prefix gets them from Wine itself. */
        if (access(from, R_OK) == 0 && access(to, F_OK) == 0 && !copy_file_if_different(from, to)) ++failed;
    }
    if (failed) fprintf(stderr, "READY_WINE translators failed=%d\n", failed);
}

static void apply_gpu_profile(uint32_t vendor)
{
    const bool nvidia = vendor == 0x10de;
    const char *profile = nvidia ? "nvidia" : vendor == 0x1002 ? "amd" : vendor == 0x106b ? "apple" : "generic";
    setenv("READY_GPU_PROFILE", profile, 1);
    setenv("DXVK_ENABLE_NVAPI", nvidia ? "1" : "0", 0);
    override_libraries("nvapi", nvidia ? "nvapi,nvapi64,nvofapi64=n" : "nvapi,nvapi64,nvofapi64=d");
    /* AMD: Wine's own amd_ags_x64 (from Proton) instead of the copy games ship, which needs
     * AMD's Windows driver (ADL) and reports no driver at all; Wine's reports the real driver
     * (Mesa RADV) and the GPU from Vulkan. */
    if (vendor == 0x1002) override_libraries("amd_ags_x64", "amd_ags_x64=b");
    /* Ready's amdxc64.dll (AMD Anti-Lag 2 through vkd3d-proton) exists for AMD GPUs only: elsewhere
     * nothing may load it, as before it was installed. */
    else override_libraries("amdxc64", "amdxc64=d");
    if (nvidia && strcmp(getenv("DXVK_ENABLE_NVAPI"), "0")) {
        install_nvapi();
        const char *prefix = getenv("WINEPREFIX");
        char home_prefix[PATH_MAX];
        if (!prefix || !*prefix) {
            snprintf(home_prefix, sizeof(home_prefix), "%s/.wine", getenv("HOME") ? getenv("HOME") : "");
            prefix = home_prefix;
        }
        if (!getenv("READY_NGX") || strcmp(getenv("READY_NGX"), "0")) install_ngx(prefix);
    }
    fprintf(stderr, "READY_WINE gpu_profile=%s vendor=0x%04x DXVK_ENABLE_NVAPI=%s WINEDLLOVERRIDES=%s\n", profile,
            vendor, getenv("DXVK_ENABLE_NVAPI"), getenv("WINEDLLOVERRIDES"));
}

/* --- Apple GPU --------------------------------------------------------------- *
 * A title without the external GPU draws on the Mac's own: the bundled Vulkan loader finds KosmicKrisp, Mesa's driver
 * on Metal (Engine/KosmicKrisp), and nothing else. The title's first process decides (READY_APPLE_VULKAN, inherited);
 * with the external GPU no process of the title sees this driver. */
static void apple_vulkan_environment(void)
{
    const char *title = getenv("READY_APPLE_VULKAN");
    if (!title || strcmp(title, "1")) return;
    @autoreleasepool {
        NSURL *driver = [NSBundle.mainBundle.bundleURL
            URLByAppendingPathComponent:@"Contents/Resources/Engine/apple/kosmickrisp_icd.json"];
        if (!access(driver.fileSystemRepresentation, R_OK)) setenv("VK_DRIVER_FILES", driver.fileSystemRepresentation, 1);
        else fputs("READY_WINE this app has no Vulkan driver for the Apple GPU\n", stderr);
    }
}

#ifdef READY_NVIDIA_DEVICE_PROBE
static int start_gpu(bool first)
{
    NSURL *frameworks = [NSBundle.mainBundle.bundleURL URLByAppendingPathComponent:@"Contents/Frameworks"];
    __attribute__((objc_precise_lifetime)) NSURL *loader = [frameworks URLByAppendingPathComponent:@"libvulkan.1.dylib"];
    __attribute__((objc_precise_lifetime)) NSURL *backend = ready_gpu_backend(frameworks);
    __attribute__((objc_precise_lifetime)) NSURL *wine = [frameworks URLByAppendingPathComponent:@"libReadyWineVulkan.dylib"];
    const ReadyDirectVulkanLibraryProbeRequest request = {
        .trusted_loader_path = loader.fileSystemRepresentation,
        .trusted_backend_path = backend.fileSystemRepresentation,
        .provenance = READY_DIRECT_VULKAN_NVIDIA_OPENPCI,
    };
    ReadyDirectVulkanLibraryProbe *probe = NULL;
    ReadyDirectVulkanLibraryProbeReport report;
    VkResult result = ready_direct_vulkan_library_probe_begin(&request, &probe, &report);
    while (probe != NULL) {
        result = ready_direct_vulkan_library_probe_finish_for_wine(&probe, UINT64_C(1000000000),
                                                                    wine.fileSystemRepresentation, &gpu_session, &report);
    }
    if (result != VK_SUCCESS || !gpu_session || !report.readback_verified) {
        fprintf(stderr, "READY_WINE gpu unavailable result=%d stage=%u %s\n", result, (unsigned)report.stage,
                report.library_error);
        if (gpu_session) release_gpu();
        return -1;
    }
    strlcpy(facade_path, wine.fileSystemRepresentation, sizeof(facade_path));
    atomic_store_explicit(&vulkan_facade, facade_path, memory_order_release);
    atexit(release_gpu);
    gpu_owner_pid = getpid();
    gpu_release_hook = release_gpu;
    {
        /* The backend is loaded RTLD_LOCAL: look the symbol up in its own image. */
        void *image = dlopen(backend.fileSystemRepresentation, RTLD_LAZY | RTLD_NOLOAD);
        bool (*fault)(int, siginfo_t *, void *) =
            image ? (bool (*)(int, siginfo_t *, void *))dlsym(image, "ready_linux_gpu_user_fault_v1") : NULL;
        atomic_store(&gpu_user_fault, fault);
        bool (*elf_signal)(int, siginfo_t *, void *) =
            image ? (bool (*)(int, siginfo_t *, void *))dlsym(image, "ready_linux_elf_signal_v1") : NULL;
        atomic_store(&gpu_elf_signal, elf_signal);
        bool (*crash)(int, siginfo_t *, void *) =
            image ? (bool (*)(int, siginfo_t *, void *))dlsym(image, "ready_linux_gpu_crash_v1") : NULL;
        atomic_store(&gpu_crash, crash);
        fatal_rescue_start(image ? (int (*)(void))dlsym(image, "ready_linux_gpu_emergency_release_v1") : NULL);
        atomic_store(&cuda_symbol, image ? (void *(*)(const char *))dlsym(image, "ready_linux_cuda_symbol_v1") : NULL);
        fault_port_start();
        bool (*protected_fd)(int) = image ? (bool (*)(int))dlsym(image, "ready_linux_gpu_protected_fd_v1") : NULL;
        atomic_store(&gpu_protected_fd, protected_fd);
        fprintf(stderr, "READY_WINE gpu_user_fault=%d gpu_elf_signal=%d gpu_crash=%d gpu_protected_fd=%d\n", fault != NULL,
                elf_signal != NULL, crash != NULL, protected_fd != NULL);
    }
    if (!first) {
        /* A later process of the family: the first one chose output, screen, latency and profile,
         * and its environment carries them here. */
        fprintf(stderr, "READY_WINE gpu ready facade=%s (own driver, pid %d)\n", facade_path, getpid());
        return 0;
    }
    {
        /* Publish the GPU's identity to the Windows child processes (explorer,
         * services, launchers): their facade then shows the same adapter. */
        void *image = dlopen(facade_path, RTLD_LAZY | RTLD_NOLOAD);
        ReadyWineVulkanIdentityV1 identity =
            image ? (ReadyWineVulkanIdentityV1)dlsym(image, READY_WINE_VULKAN_IDENTITY_SYMBOL) : NULL;
        static char hex[8192];
        const VkResult status = identity ? identity(hex, sizeof(hex)) : VK_ERROR_INCOMPATIBLE_DRIVER;
        if (status == VK_SUCCESS) setenv(READY_WINE_GPU_IDENTITY_ENV, hex, 1);
        fprintf(stderr, "READY_WINE gpu_identity published=%d status=%d bytes=%zu\n", status == VK_SUCCESS, status,
                status == VK_SUCCESS ? strlen(hex) / 2 : 0);
    }
    {
        /* Output on the monitor attached to the GPU: that monitor is the screen of the
         * Windows side (its resolution and sizes), not the Mac desktop. */
        /* READY_VULKAN_PRESENT unset or "auto": the GPU's own monitor when one is connected,
         * else the Mac window (PyroWave stream). The monitor list is already settled: the
         * backend waited for the connectors while the driver started. */
        const char *requested = getenv("READY_VULKAN_PRESENT");
        if (!requested || !*requested || !strcmp(requested, "auto")) {
            setenv("READY_DISPLAY_WAIT_MS", "1000", 0);
            void *image = dlopen(facade_path, RTLD_LAZY | RTLD_NOLOAD);
            ReadyWineVulkanScreenV1 screen =
                image ? (ReadyWineVulkanScreenV1)dlsym(image, READY_WINE_VULKAN_SCREEN_SYMBOL) : NULL;
            static char probe[1024];
            bool monitor = screen && screen(probe, sizeof(probe)) == VK_SUCCESS;
            if (monitor) {
                /* A connected monitor is used only when it can show the picture: its receiver for
                 * the GPU's port answers (or cannot be asked: HDMI 1.4 / DVI) and, where DDC/CI
                 * reports it, the monitor is not on another input (backend: ready_display_state.h).
                 * A monitor that is off or busy with another source leaves the game on the Mac. */
                typedef struct { uint32_t id; int kind, connected, awake, signal, locked, frl, power_mode, input;
                                 char name[48], detail[200]; } display_state_view;
                unsigned (*states)(display_state_view *, unsigned, int) =
                    (unsigned (*)(display_state_view *, unsigned, int))dlsym(RTLD_DEFAULT, "ready_linux_gpu_display_states_v1");
                display_state_view outputs[8];
                const unsigned count = states ? states(outputs, 8, 1) : 0;
                bool usable = count == 0; /* no state source: as before, connected is enough */
                for (unsigned k = 0; k < count; ++k) {
                    const display_state_view *o = &outputs[k];
                    const bool input_dp = o->input == 0x0f || o->input == 0x10, input_hdmi = o->input == 0x11 || o->input == 0x12;
                    const bool other_input = (o->kind == 1 && input_dp) || (o->kind == 2 && input_hdmi);
                    const bool ok = o->awake != 0 && !other_input;
                    fprintf(stderr, "READY_WINE monitor %s: %s (awake=%d locked=%d power_mode=%d input=%d) %s\n", o->name,
                            ok ? "available" : other_input ? "on another input" : "receiver off (standby or other input)",
                            o->awake, o->locked, o->power_mode, o->input, o->detail);
                    usable = usable || ok;
                }
                monitor = usable;
            }
            setenv("READY_VULKAN_PRESENT", monitor ? "display" : "pyrowave", 1);
            fprintf(stderr, "READY_WINE output=%s (automatic)\n", monitor ? "display" : "pyrowave");
        }
        const char *present = getenv("READY_VULKAN_PRESENT");
        char setting[64];
        /* The desktop resolution chosen for the monitor drives the monitor itself in that mode. */
        if (present && !strcmp(present, "display") && !getenv("READY_DISPLAY_MODE")) {
            /* Without one, the game keeps the mode the library had there. */
            const char *library = getenv("READY_DISPLAY_LIBRARY_MODE");
            if (display_setting("desktop.monitor", setting, sizeof(setting))) setenv("READY_DISPLAY_MODE", setting, 1);
            else if (library) setenv("READY_DISPLAY_MODE", library, 1);
        }
        if (present && !strcmp(present, "display") && !getenv(READY_WINE_SCREEN_ENV)) {
            void *image = dlopen(facade_path, RTLD_LAZY | RTLD_NOLOAD);
            ReadyWineVulkanScreenV1 screen =
                image ? (ReadyWineVulkanScreenV1)dlsym(image, READY_WINE_VULKAN_SCREEN_SYMBOL) : NULL;
            static char text[1024];
            const VkResult status = screen ? screen(text, sizeof(text)) : VK_ERROR_INCOMPATIBLE_DRIVER;
            if (status == VK_SUCCESS) setenv(READY_WINE_SCREEN_ENV, text, 1);
            fprintf(stderr, "READY_WINE screen monitor status=%d %s\n", status, status == VK_SUCCESS ? text : "");
        }
    }
    {
        /* Low latency for every game (Prestazioni › Performance, the profile's latency.mode;
         * READY_LOW_LATENCY=on|ultra in the environment wins): the present layer decides when the
         * game may go on (ReadyVulkanPresent.m, ll_frame). The D3D translators let the game go
         * when the layer's present wait returns, a number of frames later (3 by default, a queue
         * the layer cannot see): 2 for vkd3d-proton, which keeps a game's simulation and render
         * threads overlapping (1 made Cyberpunk 2077 run them one after the other: 39 -> 26 fps
         * with no hold at all), and 1 for DXVK. */
        if (!getenv("READY_LOW_LATENCY")) {
            int (*profile_mode)(void) = (int (*)(void))dlsym(RTLD_DEFAULT, "ready_linux_gpu_low_latency_v1");
            const int mode = profile_mode ? profile_mode() : 0;
            if (mode) setenv("READY_LOW_LATENCY", mode == 2 ? "ultra" : "on", 1);
        }
        const char *mode = getenv("READY_LOW_LATENCY");
        if (mode && (!strcmp(mode, "on") || !strcmp(mode, "ultra") || mode[0] == '1' || mode[0] == '2')) {
            setenv("VKD3D_SWAPCHAIN_LATENCY_FRAMES", "2", 0);
            const char *dxvk = getenv("DXVK_CONFIG");
            if (!dxvk || !strstr(dxvk, "maxFrameLatency")) {
                char value[1024];
                snprintf(value, sizeof(value), "%s%sdxgi.maxFrameLatency = 1; d3d9.maxFrameLatency = 1", dxvk && *dxvk ? dxvk : "",
                         dxvk && *dxvk ? "; " : "");
                setenv("DXVK_CONFIG", value, 1);
            }
            fprintf(stderr, "READY_WINE low latency=%s (frame latency: vkd3d-proton %s, DXVK 1)\n", mode,
                    getenv("VKD3D_SWAPCHAIN_LATENCY_FRAMES"));
        }
    }
    apply_gpu_profile(report.vendor_id);
    fprintf(stderr, "READY_WINE gpu ready facade=%s\n", facade_path);
    return 0;
}

/* As on Linux, each process of a family opens the driver for itself (Docs/SHARED_LKL.md): a
 * Windows child process that the first one started starts the GPU when it first uses Vulkan,
 * asked by the facade. Wine's services and explorer never do. Decided before Wine starts. */
static bool gpu_on_demand;
static int gpu_on_demand_status = -1;
static void gpu_on_demand_start(void) { gpu_on_demand_status = start_gpu(false); }
__attribute__((visibility("default"), used)) int ready_wine_gpu_on_demand(void)
{
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    if (!gpu_on_demand) return -1;
    pthread_once(&once, gpu_on_demand_start);
    return gpu_on_demand_status;
}
static int ready_wine_cuda_on_demand(void)
{
    const int status = ready_wine_gpu_on_demand();
    static atomic_bool said;
    if (gpu_on_demand && !atomic_exchange(&said, true))
        fprintf(stderr, "READY_WINE cuda on_demand=%d status=%d\n", gpu_on_demand, status);
    return status;
}
#endif

/* --- Wine ------------------------------------------------------------------ */
/* Wine's preloader contract: the main image exports the address ranges it has
 * already reserved for Windows. Ready's profile layout keeps [0, 8 GiB) as an
 * inaccessible __PAGEZERO; above the first 64 KiB it becomes a PROT_NONE
 * reservation that Wine owns (PE images, low allocations, shared user data at
 * 0x7ffe0000). */
struct wine_preload_info { void *addr; size_t size; };
static struct wine_preload_info preload_areas[2];
__attribute__((visibility("default"), used)) struct wine_preload_info *wine_main_preload_info;

#define WINDOWS_LOW_START UINT64_C(0x10000)
#define WINDOWS_LOW_END UINT64_C(0x200000000)

static int reserve_windows_low(void)
{
    mach_vm_address_t region = WINDOWS_LOW_START;
    mach_vm_size_t region_size = 0;
    vm_region_basic_info_data_64_t info;
    mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t object = MACH_PORT_NULL;
    kern_return_t status = mach_vm_region(mach_task_self(), &region, &region_size, VM_REGION_BASIC_INFO_64,
                                          (vm_region_info_t)&info, &count, &object);
    if (object != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), object);
    int flags = VM_FLAGS_FIXED;
    /* Replace only the inaccessible placeholder, never a real mapping. */
    if (status == KERN_SUCCESS && region <= WINDOWS_LOW_START && WINDOWS_LOW_END <= region + region_size &&
        info.protection == VM_PROT_NONE && info.max_protection == VM_PROT_NONE)
        flags |= VM_FLAGS_OVERWRITE;
    mach_vm_address_t base = WINDOWS_LOW_START;
    const mach_vm_size_t size = WINDOWS_LOW_END - WINDOWS_LOW_START;
    status = mach_vm_allocate(mach_task_self(), &base, size, flags);
    if (status == KERN_SUCCESS) status = mach_vm_protect(mach_task_self(), base, size, FALSE, VM_PROT_NONE);
    if (status != KERN_SUCCESS) {
        fprintf(stderr, "READY_WINE low reservation failed (Mach %d, region 0x%llx+0x%llx)\n", status,
                (unsigned long long)region, (unsigned long long)region_size);
        return -1;
    }
    preload_areas[0] = (struct wine_preload_info){(void *)base, (size_t)size};
    wine_main_preload_info = preload_areas;
    return 0;
}

static NSString *wine_directory(void)
{
    const char *configured = getenv("READY_WINE_DIR");
    if (configured && configured[0] == '/') return [NSString stringWithUTF8String:configured];
    return [NSHomeDirectory() stringByAppendingPathComponent:@"Library/Caches/ready-wine-11.23/wine-11.23"];
}

static bool bring_forward; /* only the launched game, not Wine's helper processes */

static int run_wine(int count, const char *arguments[])
{
#ifdef READY_NVIDIA_DEVICE_PROBE
    if (!atomic_load_explicit(&vulkan_facade, memory_order_acquire) && getenv(READY_WINE_GPU_IDENTITY_ENV)) {
        /* A Windows process that does not own the GPU: Vulkan through the
         * facade, which shows the owner's GPU for enumeration only. */
        NSURL *frameworks = [NSBundle.mainBundle.bundleURL URLByAppendingPathComponent:@"Contents/Frameworks"];
        strlcpy(facade_path, [frameworks URLByAppendingPathComponent:@"libReadyWineVulkan.dylib"].fileSystemRepresentation,
                sizeof(facade_path));
        atomic_store_explicit(&vulkan_facade, facade_path, memory_order_release);
        /* A member of the owner's family: the card's service admits it as well. */
        const char *family = getenv("READY_SHARED_FAMILY"), *own = getenv("READY_LINUX_PER_PROCESS");
        /* Not Wine's own programs: explorer lists the GPUs through Vulkan, which the facade answers. */
        static const char *const system[] = {"explorer.exe", "services.exe", "winedevice.exe", "plugplay.exe", "svchost.exe",
                                             "rpcss.exe", "conhost.exe", "rundll32.exe", "start.exe", "wineboot.exe",
                                             "tabtip.exe", "winemenubuilder.exe"};
        const char *name = count > 0 ? arguments[0] : "", *separator;
        if ((separator = strrchr(name, '\\'))) name = separator + 1;
        if ((separator = strrchr(name, '/'))) name = separator + 1;
        bool own_program = true;
        for (size_t i = 0; i < sizeof(system) / sizeof(system[0]); ++i) own_program = own_program && strcasecmp(name, system[i]);
        gpu_on_demand = own_program && family && family[0] == '/' && (!own || *own != '0');
        fprintf(stderr, "READY_WINE gpu_identity child facade on_demand=%d\n", gpu_on_demand);
    }
#endif
    NSString *directory = wine_directory();
    NSString *ntdll = [directory stringByAppendingPathComponent:@"lib/wine/aarch64-unix/ntdll.so"];
    __attribute__((objc_precise_lifetime)) NSString *wine = [directory stringByAppendingPathComponent:@"bin/wine"];
    if (getpagesize() != 4096) {
        fprintf(stderr, "READY_WINE needs the 4 KiB layout (page size %d)\n", getpagesize());
        return EX_UNAVAILABLE;
    }
    /* Children: started through this executable, already in 4 KiB mode. */
    setenv("READY_WINE_DIR", directory.fileSystemRepresentation, 1);
    strlcpy(ready_executable, NSBundle.mainBundle.executablePath.fileSystemRepresentation, sizeof(ready_executable));
    setenv("WINELOADER", ready_executable, 1);
    setenv("WINELOADERNOEXEC", "1", 1);
    if (reserve_windows_low() != 0) return EX_UNAVAILABLE;
    {
        /* A signal mask is inherited across fork/exec and by every thread and
         * child process. A parent that spawned Ready from a dispatch worker
         * hands over that worker's mask: every asynchronous signal blocked,
         * including the SIGUSR1/SIGUSR2 Wine suspends threads and restores
         * contexts with, and SIGTERM/SIGINT. Wine must start from an empty
         * mask, as it does when launched by launchd. */
        sigset_t none, inherited = 0;
        sigemptyset(&none);
        const char *inherit = getenv("READY_WINE_INHERIT_SIGMASK");
        if (inherit && inherit[0] == '1') (void)pthread_sigmask(SIG_SETMASK, NULL, &inherited);
        else if (pthread_sigmask(SIG_SETMASK, &none, &inherited) == 0 && inherited)
            fprintf(stderr, "READY_WINE cleared inherited signal mask %#x\n", (unsigned)inherited);
    }
    ready_device_access_init();
    x18_prepare();
    _dyld_register_func_for_add_image(image_added);
    guard_sigill();
    void *image = dlopen(ntdll.fileSystemRepresentation, RTLD_NOW | RTLD_FIRST);
    if (!image) { fprintf(stderr, "READY_WINE %s\n", dlerror()); return EX_UNAVAILABLE; }
    void (*wine_main)(int, char **, char **) = (void (*)(int, char **, char **))dlsym(image, "__wine_main");
    if (!wine_main) { fprintf(stderr, "READY_WINE __wine_main missing\n"); return EX_UNAVAILABLE; }
    char **wine_arguments = calloc((size_t)count + 2, sizeof(char *));
    wine_arguments[0] = strdup(wine.fileSystemRepresentation);
    for (int i = 0; i < count; ++i) wine_arguments[i + 1] = strdup(arguments[i]);
    /* Hosted by Ready (READY_WINE_HOSTED with Ready's hosted-game service): the
     * game is shown inside Ready's window and Wine's Mac driver keeps this
     * process in the background, without a Dock icon (Engine/Wine/patches/
     * 0002-ready-hosted-presentation.patch). Never activate it or order its
     * windows in. */
    const char *hosted = getenv("READY_WINE_HOSTED");
    const bool hosted_by_ready = hosted && !strcmp(hosted, "1") && getenv("READY_HOSTED_GAME_SERVICE");
    if (bring_forward && !getenv("READY_WINE_BACKGROUND") && !hosted_by_ready) {
        /* Launched from a shell, Ready is not activated: once Wine's Mac
         * driver shows a window, bring this app and its windows forward. */
        for (int i = 1; i <= 20; ++i) {
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)i * 1500 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
                /* Never create the application object: Wine's Mac driver must
                 * create its own NSApplication subclass, or its Cocoa main
                 * loop fails to start and no window can exist. */
                id shared = NSApp;
                NSArray *windows = shared ? [shared valueForKey:@"windows"] : nil;
                NSWindow *game = nil;
                for (NSWindow *window in windows) {
                    if (!window.visible) continue;
                    [NSRunningApplication.currentApplication activateWithOptions:NSApplicationActivateAllWindows];
                    [window orderFrontRegardless];
                    if (!game || window.frame.size.width * window.frame.size.height >
                                     game.frame.size.width * game.frame.size.height) game = window;
                }
                /* Ready's window stays a normal macOS window: the game decides
                 * by itself whether it runs full screen inside it. Only on
                 * request (READY_WINE_FULLSCREEN_SPACE=1) does the game's
                 * (largest) window go to its own macOS full-screen Space. */
                static bool fullscreen_requested;
                const char *space = getenv("READY_WINE_FULLSCREEN_SPACE");
                if (game && !fullscreen_requested && space && space[0] == '1' &&
                    game.frame.size.width >= 640 && !(game.styleMask & NSWindowStyleMaskFullScreen)) {
                    fullscreen_requested = true;
                    game.collectionBehavior = (game.collectionBehavior & ~NSWindowCollectionBehaviorFullScreenAuxiliary) |
                                              NSWindowCollectionBehaviorFullScreenPrimary;
                    [game makeKeyAndOrderFront:nil];
                    [game toggleFullScreen:nil];
                    fprintf(stderr, "READY_WINE fullscreen_space window=%.0fx%.0f\n",
                            game.frame.size.width, game.frame.size.height);
                }
            });
        }
    }
    fprintf(stderr, "READY_WINE pid=%d page=%d exe=%s\n", getpid(), getpagesize(), count ? arguments[0] : "");
    fflush(stderr);
    wine_main(count + 1, wine_arguments, environ); /* does not return */
    return EX_SOFTWARE;
}

bool ready_wine_setup_program(const char *name)
{
    /* taskkill: the title's root closes the game with it while the card's owner is ending. */
    static const char *const programs[] = {"wineboot", "wineboot.exe", "regedit", "regedit.exe", "reg", "reg.exe",
                                           "winecfg", "winecfg.exe", "wineserver", "taskkill", "taskkill.exe"};
    for (size_t i = 0; i < sizeof(programs) / sizeof(programs[0]); ++i)
        if (!strcasecmp(name, programs[i])) return true;
    return false;
}

int ready_wine_launch(int argc, const char *argv[])
{
    if (argc < 3) return EX_USAGE;
    env_switches_read();
    ready_native_vulkan_environment();
    {
        /* The process is about to become this program. Name it now, the way
         * Wine's set_process_name will (basename of argv[0], '\\' or '/'):
         * the GPU stack starts before Wine, and Linux drivers read the
         * program identity (/proc/self/cmdline, comm) when they initialize. */
        const char *name = argv[2], *separator;
        if ((separator = strrchr(name, '\\'))) name = separator + 1;
        if ((separator = strrchr(name, '/'))) name = separator + 1;
        if (*name) setprogname(strdup(name));
    }
    /* READY_WINE_GPU: 1 = the external GPU is required, 0 = none, unset or "auto" = the external
     * GPU OpenPCI offers if there is one (Ready's default), never for Wine's own setup programs. */
    const char *gpu = getenv("READY_WINE_GPU");
    const bool automatic = !gpu || !*gpu || !strcmp(gpu, "auto");
    const bool setup = ready_wine_setup_program(getprogname());
    if (!setup && !getenv("READY_GRAPHICS_LIBRARIES_DONE")) {
        install_translators();
        install_graphics_libraries(!gpu || strcmp(gpu, "0"));
        setenv("READY_GRAPHICS_LIBRARIES_DONE", "1", 1);  /* the program's child processes inherit them */
    }
    const bool required = gpu && !strcmp(gpu, "1");
    /* One owner: Windows child processes never start the GPU. */
    setenv("READY_WINE_GPU", "0", 1);
    if (!setup && (required || automatic)) {
#ifdef READY_NVIDIA_DEVICE_PROBE
        if (start_gpu(true) != 0) {
            if (required) return EX_UNAVAILABLE;
            fputs("READY_WINE external GPU unavailable: running without it\n", stderr);
        }
#else
        if (required) { fputs("READY_WINE no GPU backend is bundled\n", stderr); return EX_UNAVAILABLE; }
#endif
    }

    if (!setup && !atomic_load_explicit(&vulkan_facade, memory_order_acquire)) {
        setenv("READY_APPLE_VULKAN", "1", 0); /* 0: a program that draws nothing */
        apple_vulkan_environment();
        apply_gpu_profile(0x106b);
    } else unsetenv("READY_APPLE_VULKAN");

    {
        /* The screen Windows programs see (Wine's Mac driver reads READY_WINE_SCREEN): the monitor
         * of the GPU when the game is shown there (set above by the GPU's owner, inherited by the
         * other processes), else the Mac display in its real pixels. READY_WINE_SCREEN=off keeps
         * Wine's own view of the Mac desktop (points). */
        const char *screen = getenv("READY_WINE_SCREEN");
        if (screen && !strcmp(screen, "off")) unsetenv("READY_WINE_SCREEN");
        else if (!screen || !*screen) {
            char setting[64];
            setenv("READY_WINE_SCREEN", display_setting("desktop.mac", setting, sizeof(setting)) ? setting : "mac", 1);
        }
        fprintf(stderr, "READY_WINE screen=%s\n", getenv("READY_WINE_SCREEN") ? getenv("READY_WINE_SCREEN") : "off");
    }

    bring_forward = true;
    return run_wine(argc - 2, argv + 2);
}

/* Wine's loader_exec: argv = [loader, unix path or program, args...]. */
int ready_wine_loader(int argc, const char *argv[])
{
    ready_native_vulkan_environment();
    apple_vulkan_environment();
    return run_wine(argc - 1, argv + 1);
}

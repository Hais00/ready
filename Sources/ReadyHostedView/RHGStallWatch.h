// SPDX-License-Identifier: GPL-3.0-only
// Says what Ready was doing when a hosted game had to wait for it: a main
// thread that stops answering, or a drawable that does not come. It costs ten
// wakeups a second and, per frame, one presented handler and a few atomic stores.
#ifndef RHG_STALL_WATCH_H
#define RHG_STALL_WATCH_H
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <mach/mach.h>
#include <pthread.h>
#include <stdatomic.h>
#include <string.h>

#define RHG_STALL_NS (500 * NSEC_PER_MSEC)
#define RHG_STALL_REPORT_NS (10 * NSEC_PER_SEC)  // Apart, for each of the two kinds of line.
#define RHG_STALL_FRAMES 24
// Values for RHGStallDone besides the protocol's operations.
#define RHG_STALL_DECODED 100u

typedef struct { thread_t thread; uintptr_t low, high; } RHGStallThread;

@interface RHGStallWatch : NSObject {
@public
    _Atomic bool running, stopped;      // running: a game is connected.
    _Atomic uint64_t done;              // Operation in the top byte, its time below.
    _Atomic uint64_t acquireBegan;      // Zero outside nextDrawable.
    _Atomic uint64_t presented, shown;  // Present calls, and those the display has taken.
    _Atomic unsigned held;              // Slots the game holds.
    _Atomic uint64_t pingSent;          // Zero once the main thread has answered.
    RHGStallThread main, acquire;       // acquire is valid while acquireBegan is not zero.
}
@end
@implementation RHGStallWatch
@end

static inline uint64_t RHGStallNow(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
static inline RHGStallThread RHGStallThreadSelf(void) {
    pthread_t self = pthread_self();
    const uintptr_t high = (uintptr_t)pthread_get_stackaddr_np(self);
    return (RHGStallThread){pthread_mach_thread_np(self), high - pthread_get_stacksize_np(self), high};
}
static inline void RHGStallDone(RHGStallWatch *watch, uint32_t operation) {
    if (watch) atomic_store(&watch->done, (uint64_t)operation << 56 | (RHGStallNow() & 0x00ffffffffffffffull));
}
static inline void RHGStallAcquireBegin(RHGStallWatch *watch) {
    if (!watch) return;
    watch->acquire = RHGStallThreadSelf();
    atomic_store(&watch->acquireBegan, RHGStallNow());
}
static inline void RHGStallAcquireEnd(RHGStallWatch *watch) {
    if (watch) atomic_store(&watch->acquireBegan, 0);
}

// Return addresses of another thread. Between suspend and resume nothing may
// allocate or lock: the thread may hold that very lock.
static int RHGStallWalk(RHGStallThread target, uintptr_t *out, int capacity) {
    int count = 0;
    if (thread_suspend(target.thread) != KERN_SUCCESS) return 0;
    uintptr_t pc = 0, lr = 0, fp = 0;
#if defined(__arm64__)
    arm_thread_state64_t state;
    mach_msg_type_number_t words = ARM_THREAD_STATE64_COUNT;
    if (thread_get_state(target.thread, ARM_THREAD_STATE64, (thread_state_t)&state, &words) == KERN_SUCCESS) {
        pc = (uintptr_t)arm_thread_state64_get_pc(state);
        lr = (uintptr_t)arm_thread_state64_get_lr(state);
        fp = (uintptr_t)arm_thread_state64_get_fp(state);
    }
#elif defined(__x86_64__)
    x86_thread_state64_t state;
    mach_msg_type_number_t words = x86_THREAD_STATE64_COUNT;
    if (thread_get_state(target.thread, x86_THREAD_STATE64, (thread_state_t)&state, &words) == KERN_SUCCESS) {
        pc = state.__rip;
        fp = state.__rbp;
    }
#endif
    // Signed return addresses carry their signature above the address bits.
    const uintptr_t address = 0x00007fffffffffffull;
    if (pc && count < capacity) out[count++] = pc & address;
    // In a leaf, such as a system call, the caller is only here.
    if (lr && count < capacity) out[count++] = lr & address;
    while (count < capacity && fp >= target.low && fp + 16 <= target.high && !(fp & 7)) {
        const uintptr_t next = ((const uintptr_t *)fp)[0], back = ((const uintptr_t *)fp)[1] & address;
        if (!back) break;
        if (back != (lr & address)) out[count++] = back;
        if (next <= fp) break;
        fp = next;
    }
    thread_resume(target.thread);
    return count;
}

static void RHGStallReport(RHGStallWatch *watch, const char *what, uint64_t waited, const uintptr_t *frames,
                           int count) {
    static const char *const names[] = {"none", "hello", "configure", "acquire", "present", "poll", "done"};
    const uint64_t done = atomic_load(&watch->done);
    const unsigned operation = (unsigned)(done >> 56);
    char name[24];
    if (operation < sizeof names / sizeof *names) strlcpy(name, names[operation], sizeof name);
    else if (operation == RHG_STALL_DECODED) strlcpy(name, "packet-decoded", sizeof name);
    else if (operation == 17) strlcpy(name, "packet-accepted", sizeof name);
    else snprintf(name, sizeof name, "op-%u", operation);
    const uint64_t age = done ? (RHGStallNow() - (done & 0x00ffffffffffffffull)) & 0x00ffffffffffffffull : 0;
    const uint64_t shown = atomic_load(&watch->shown), presented = atomic_load(&watch->presented);
    char line[4096];
    size_t used = (size_t)snprintf(line, sizeof line,
        "READY_HOST %s ms=%llu last=%s last_ms_ago=%llu slots_held=%u presented_not_replaced=%llu stack=",
        what, waited / NSEC_PER_MSEC, name, age / NSEC_PER_MSEC, atomic_load(&watch->held),
        // Those still on their way to the display, and the one it shows.
        (presented > shown ? presented - shown : 0) + (shown ? 1 : 0));
    for (int i = 0; i < count && used + 1 < sizeof line; i++) {
        Dl_info info = {0};
        const char *image = "?";
        const bool found = dladdr((const void *)frames[i], &info) != 0;
        if (found && info.dli_fname) image = strrchr(info.dli_fname, '/') ? strrchr(info.dli_fname, '/') + 1 : info.dli_fname;
        if (found && info.dli_sname)
            used += (size_t)snprintf(line + used, sizeof line - used, "%s%s`%s+%lu", i ? " < " : "", image,
                                     info.dli_sname, (unsigned long)(frames[i] - (uintptr_t)info.dli_saddr));
        else
            used += (size_t)snprintf(line + used, sizeof line - used, "%s%s`0x%lx", i ? " < " : "", image,
                                     (unsigned long)(found ? frames[i] - (uintptr_t)info.dli_fbase : frames[i]));
    }
    fprintf(stderr, "%s\n", line);
}

static void *RHGStallRun(void *context) {
    RHGStallWatch *watch = (__bridge_transfer RHGStallWatch *)context;
    pthread_setname_np("app.ready.hosted.stall-watch");
    uint64_t mainReported = 0, acquireReported = 0;
    while (!atomic_load(&watch->stopped)) {
        @autoreleasepool {
            usleep(100000);
            if (!atomic_load(&watch->running)) continue;
            const uint64_t now = RHGStallNow(), sent = atomic_load(&watch->pingSent);
            uintptr_t frames[RHG_STALL_FRAMES];
            if (!sent) {
                atomic_store(&watch->pingSent, now);
                dispatch_async(dispatch_get_main_queue(), ^{ atomic_store(&watch->pingSent, 0); });
            } else if (now - sent > RHG_STALL_NS && (!mainReported || now - mainReported >= RHG_STALL_REPORT_NS)) {
                const int count = RHGStallWalk(watch->main, frames, RHG_STALL_FRAMES);
                RHGStallReport(watch, "main thread stalled", now - sent, frames, count);
                mainReported = now;
            }
            const uint64_t began = atomic_load(&watch->acquireBegan);
            if (began && now > began + RHG_STALL_NS && (!acquireReported || now - acquireReported >= RHG_STALL_REPORT_NS)) {
                const RHGStallThread thread = watch->acquire;
                const int count = RHGStallWalk(thread, frames, RHG_STALL_FRAMES);
                RHGStallReport(watch, "drawable wait", now - began, frames, count);
                acquireReported = now;
            }
        }
    }
    return NULL;
}
// Call on the main thread.
static inline RHGStallWatch *RHGStallWatchStart(void) {
    RHGStallWatch *watch = [RHGStallWatch new];
    watch->main = RHGStallThreadSelf();
    pthread_t thread;
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
    pthread_attr_set_qos_class_np(&attributes, QOS_CLASS_USER_INITIATED, 0);
    void *owned = (__bridge_retained void *)watch;
    if (pthread_create(&thread, &attributes, RHGStallRun, owned)) {
        (void)(__bridge_transfer RHGStallWatch *)owned;
        watch = nil;
    }
    pthread_attr_destroy(&attributes);
    return watch;
}
#endif

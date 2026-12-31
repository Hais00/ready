// SPDX-License-Identifier: GPL-3.0-only
// Watched pages are write protected. A Mach exception port on every thread, and
// one on the task for threads without, marks and unprotects them on the first
// store; a page written all the time stays writable and is compared with a copy
// in the arena instead. Kernel writes do not fault, they fail: the libc calls
// likely to make them into a game's buffer pin their range.
#include "ReadyNativeTrack.h"
#include <aio.h>
#include <arm_neon.h>
#include <errno.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <os/lock.h>
#include <pthread.h>
#include <pthread/introspection.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <sys/ucontext.h>
#include <sys/uio.h>
#include <sys/xattr.h>
#include <unistd.h>

#define PAGE ((size_t)16384)
#define GRAIN ((size_t)256)
// Measured (Tests/NativeBench/Track.c bench, M4): a fault costs 5 to 6 us, 20 to
// 30 with nine threads faulting, its protection 0.5 more, comparing an unchanged
// page 0.36 us. With 32 rings filled side by side, going hot at the second write
// and cooling after eight quiet compares took 19 % of a core against 27 % for
// three writes and sixteen compares; a single fast ring differed by one point.
enum { kHotWrites = 2, kHotWindow = 8, kCoolCompares = 8 };
enum { kIdle, kClean, kChanged, kHot };   // kIdle: not watched, writable.
enum { kModeProtect, kModeAll, kModeVerify };
enum { kProtectRun = 256, kRecent = 64, kPinWords = 16, kPinEach = 16 };

typedef struct {
    os_unfair_lock lock;        // Around mark+unprotect and around clear+protect.
    _Atomic uint8_t state;
    uint8_t history, quiet;     // history: bit n = written n collects before `written`.
    uint32_t written;
    int32_t slot;
    uint64_t external;          // Bit n: the GPU writes the 256 byte piece n. Region mutex.
} Page;
typedef struct { size_t start, end; uint32_t count; } Segment;

struct RNTRegion {
    uint8_t *base;
    size_t length, pages, words, sums;
    pthread_mutex_t mutex;      // Collect, watch and unwatch.
    Page *page;
    _Atomic uint64_t *pending, *summary;   // Pages Collect has to visit.
    Segment *segments;          // Watched bytes: sorted, disjoint.
    size_t segmentCount, segmentCapacity;
    uint32_t collectNo;
    uint8_t *shadow;            // Verify mode: what the twin must hold.
};

static _Atomic bool gStarted;
static int gMode;
static pthread_mutex_t gStartLock = PTHREAD_MUTEX_INITIALIZER;
static pthread_rwlock_t gRegistry = PTHREAD_RWLOCK_INITIALIZER;
static RNTRegion **gRegions;    // Sorted by base.
static size_t gCount, gCapacity;
static _Atomic uintptr_t gLow = UINTPTR_MAX, gHigh;
static struct { uintptr_t start, end; } gRecent[kRecent];  // Detached regions.
static unsigned gRecentNext;
static _Atomic uint64_t gFaults, gProtects, gCollects, gPages, gHot, gHotBytes, gLost;
static mach_port_t gPort, gTaskPort, gPorts, gServer;
// Ports the game had before ours took their place: declined faults go there.
enum { kEarlier = 256, kForwardable = (int)(EXCEPTION_DEFAULT | MACH_EXCEPTION_CODES) };
static struct { mach_port_t thread, port; } gEarlier[kEarlier];
static _Atomic unsigned gEarlierCount;
static mach_port_t gTaskEarlier;
static pthread_introspection_hook_t gOldHook;
static struct sigaction gOldBus, gOldSegv;
// Tests only: report before protecting, which loses writes.
int RNTTestBreakOrder;

// Arena slots. A retired one waits for the GPU work that last read it.
static pthread_mutex_t gArenaLock = PTHREAD_MUTEX_INITIALIZER;
static uint8_t *gArena;
static uint32_t gSlots, gFreeCount, gRetiredCount;
static uint32_t *gFree, *gRetired;
static uint64_t *gSlotTicket;
static _Atomic uint64_t gCompleted;

// Kernel writes in flight, also into memory that is not tracked yet: a block can
// be attached while a read into it is under way. Lock free, read() may run in a
// signal handler.
static struct { _Atomic uintptr_t start, end; _Atomic(const void *) key; } gPin[kPinWords * 64];
static _Atomic uint64_t gPinUsed[kPinWords];
static _Atomic long gPinOverflow;   // While not zero nothing may be protected.
// Key of the interposers' own pins, which they release by slot: RNTUnpin must
// not take one that happens to cover the same range.
static const char gOwn;

static bool protect(void *at, size_t length, bool writable)
{
    return !mprotect(at, length, writable ? PROT_READ | PROT_WRITE : PROT_READ);
}

static void markPending(RNTRegion *r, size_t page)
{
    // The word before the summary: Collect takes them in the other order.
    atomic_fetch_or(&r->pending[page / 64], UINT64_C(1) << (page % 64));
    atomic_fetch_or(&r->summary[page / 4096], UINT64_C(1) << (page / 64 % 64));
}

// First region that ends after address. Registry lock held.
static size_t findRegion(uintptr_t address)
{
    size_t low = 0, high = gCount;
    while (low < high) {
        const size_t mid = (low + high) / 2;
        if ((uintptr_t)gRegions[mid]->base + gRegions[mid]->length <= address) low = mid + 1;
        else high = mid;
    }
    return low;
}

static bool writableNow(uintptr_t address)
{
    mach_vm_address_t at = address;
    mach_vm_size_t size = 0;
    vm_region_basic_info_data_64_t info;
    mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t object = MACH_PORT_NULL;
    return mach_vm_region(mach_task_self(), &at, &size, VM_REGION_BASIC_INFO_64,
                          (vm_region_info_t)&info, &count, &object) == KERN_SUCCESS &&
           at <= address && (info.protection & VM_PROT_WRITE);
}

// True when the faulting store may run again.
static bool handleFault(uintptr_t address)
{
    bool ours = false;
    pthread_rwlock_rdlock(&gRegistry);
    const size_t i = findRegion(address);
    if (i < gCount && address >= (uintptr_t)gRegions[i]->base) {
        RNTRegion *r = gRegions[i];
        const size_t p = (address - (uintptr_t)r->base) / PAGE;
        Page *page = &r->page[p];
        os_unfair_lock_lock(&page->lock);
        if (atomic_load(&page->state) == kClean) {
            atomic_store(&page->state, kChanged);
            markPending(r, p);
        }
        ours = protect(r->base + p * PAGE, PAGE, true);
        os_unfair_lock_unlock(&page->lock);
    } else {
        // The fault was raised before a detach that has unprotected the page.
        for (unsigned n = 0; n < kRecent && !ours; ++n)
            ours = address >= gRecent[n].start && address < gRecent[n].end && writableNow(address);
    }
    pthread_rwlock_unlock(&gRegistry);
    if (ours) atomic_fetch_add_explicit(&gFaults, 1, memory_order_relaxed);
    return ours;
}

// ---- exceptions -----------------------------------------------------------

#pragma pack(push, 4)
typedef struct {
    mach_msg_header_t header;
    mach_msg_body_t body;
    mach_msg_port_descriptor_t thread, task;
    NDR_record_t ndr;
    exception_type_t exception;
    mach_msg_type_number_t codes;
    int64_t code[2];
    char trailer[64];
} ExceptionRequest;
typedef struct { mach_msg_header_t header; NDR_record_t ndr; kern_return_t result; } ExceptionReply;
#pragma pack(pop)

// Faults an earlier handler has not answered yet. Server thread only.
enum { kPending = 64 };
static struct { mach_port_t answer, kernel; } gPending[kPending];

static void answerKernel(mach_port_t to, kern_return_t result)
{
    ExceptionReply out = {
        .header = {.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0), .msgh_size = sizeof(out),
                   .msgh_remote_port = to, .msgh_id = 2505},
        .ndr = NDR_record, .result = result};
    mach_msg(&out.header, MACH_SEND_MSG, sizeof(out), 0, 0, 0, MACH_PORT_NULL);
}

// The kernel's reply port cannot be passed on, and waiting here would leave the
// other handler's own faults unserved: it answers a port of ours, in the set.
static bool forward(ExceptionRequest *in, mach_port_t to)
{
    unsigned n = 0;
    while (n < kPending && gPending[n].answer) ++n;
    mach_port_t answer;
    if (n == kPending || mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &answer) != KERN_SUCCESS)
        return false;
    ExceptionRequest out = *in;
    out.header.msgh_bits = MACH_MSGH_BITS_COMPLEX |
        MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE);
    out.header.msgh_remote_port = to;
    out.header.msgh_local_port = answer;
    out.header.msgh_voucher_port = MACH_PORT_NULL;
    if (mach_port_insert_member(mach_task_self(), answer, gPorts) != KERN_SUCCESS ||
        mach_msg(&out.header, MACH_SEND_MSG | MACH_SEND_TIMEOUT, in->header.msgh_size, 0, 0, 1000, 0) !=
            MACH_MSG_SUCCESS) {
        mach_port_mod_refs(mach_task_self(), answer, MACH_PORT_RIGHT_RECEIVE, -1);
        return false;
    }
    gPending[n].answer = answer;
    gPending[n].kernel = in->header.msgh_remote_port;
    return true;
}

// The answer to a forwarded fault, or the notice that there will be none.
static bool answered(const ExceptionRequest *in)
{
    for (unsigned n = 0; n < kPending; ++n) {
        if (!gPending[n].answer || gPending[n].answer != in->header.msgh_local_port) continue;
        answerKernel(gPending[n].kernel, in->header.msgh_id == 2505 ?
                     ((const ExceptionReply *)in)->result : KERN_FAILURE);
        mach_port_mod_refs(mach_task_self(), gPending[n].answer, MACH_PORT_RIGHT_RECEIVE, -1);
        gPending[n].answer = MACH_PORT_NULL;
        return true;
    }
    return false;
}

static mach_port_t earlierPort(mach_port_t thread)
{
    for (unsigned i = 0, n = atomic_load(&gEarlierCount); i < n; ++i)
        if (gEarlier[i].thread == thread) return gEarlier[i].port;
    return MACH_PORT_NULL;
}

static void *serveExceptions(void *unused)
{
    (void)unused;
    pthread_setname_np("ready.track");
    // The game's render threads wait for this one.
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    for (;;) {
        ExceptionRequest in;
        if (mach_msg(&in.header, MACH_RCV_MSG, 0, sizeof(in), gPorts, 0, MACH_PORT_NULL) != MACH_MSG_SUCCESS)
            continue;
        if (answered(&in)) continue;
        if (in.header.msgh_id != 2405 || !(in.header.msgh_bits & MACH_MSGH_BITS_COMPLEX)) {
            mach_msg_destroy(&in.header);
            continue;
        }
        const bool taskWide = in.header.msgh_local_port == gTaskPort;
        // Children inherit the task port: their addresses are not ours.
        const bool ours = in.task.name == mach_task_self() && in.code[0] == KERN_PROTECTION_FAILURE &&
                          handleFault((uintptr_t)in.code[1]);
        // Declining passes a foreign fault on to the game's own handlers.
        if (!ours) {
            const mach_port_t earlier = taskWide ? gTaskEarlier : earlierPort(in.thread.name);
            // The send moved our thread and task rights along.
            if (earlier && forward(&in, earlier)) continue;
        }
        answerKernel(in.header.msgh_remote_port, ours ? KERN_SUCCESS : KERN_FAILURE);
        mach_port_deallocate(mach_task_self(), in.thread.name);
        mach_port_deallocate(mach_task_self(), in.task.name);
    }
    return NULL;
}

// A port the game gave this thread stays behind ours. One that wants another
// message than ours is left in place: what it declines reaches the task port.
static void watchThread(mach_port_t thread)
{
    if (thread == gServer) return;
    exception_mask_t masks[EXC_TYPES_COUNT];
    mach_port_t ports[EXC_TYPES_COUNT];
    exception_behavior_t behaviors[EXC_TYPES_COUNT];
    thread_state_flavor_t flavors[EXC_TYPES_COUNT];
    mach_msg_type_number_t count = 0;
    if (thread_get_exception_ports(thread, EXC_MASK_BAD_ACCESS, masks, &count, ports, behaviors,
                                   flavors) == KERN_SUCCESS && count && ports[0] && ports[0] != gPort) {
        // Only threads that ran before RNTStart have one, so only it writes here.
        const unsigned n = atomic_load(&gEarlierCount);
        if ((int)behaviors[0] != kForwardable || n == kEarlier) return;
        // Keeps the thread's name ours to compare with.
        mach_port_mod_refs(mach_task_self(), thread, MACH_PORT_RIGHT_SEND, 1);
        gEarlier[n].thread = thread;
        gEarlier[n].port = ports[0];
        atomic_store(&gEarlierCount, n + 1);
    }
    thread_set_exception_ports(thread, EXC_MASK_BAD_ACCESS, gPort,
                               EXCEPTION_DEFAULT | MACH_EXCEPTION_CODES, THREAD_STATE_NONE);
}

// Raw Mach threads have no port of their own, and no thread data with which the
// signal handler could serve them.
static void watchTask(void)
{
    exception_mask_t masks[EXC_TYPES_COUNT];
    mach_port_t ports[EXC_TYPES_COUNT];
    exception_behavior_t behaviors[EXC_TYPES_COUNT];
    thread_state_flavor_t flavors[EXC_TYPES_COUNT];
    mach_msg_type_number_t count = 0;
    if (task_get_exception_ports(mach_task_self(), EXC_MASK_BAD_ACCESS, masks, &count, ports, behaviors,
                                 flavors) != KERN_SUCCESS) return;
    if (count && ports[0]) {
        if ((int)behaviors[0] != kForwardable) return;
        gTaskEarlier = ports[0];
    }
    task_set_exception_ports(mach_task_self(), EXC_MASK_BAD_ACCESS, gTaskPort,
                             EXCEPTION_DEFAULT | MACH_EXCEPTION_CODES, THREAD_STATE_NONE);
}

static void threadHook(unsigned event, pthread_t thread, void *address, size_t size)
{
    if (event == PTHREAD_INTROSPECTION_THREAD_START && atomic_load(&gStarted) && gPort)
        watchThread(pthread_mach_thread_np(thread));
    if (gOldHook) gOldHook(event, thread, address, size);
}

// For threads whose faults reach neither port: the game replaced them.
static void onSignal(int sig, siginfo_t *info, void *context)
{
    const int saved = errno;
    // Permission faults only: a misaligned atomic would fault again for ever on an
    // unprotected page. si_code does not tell them apart here, the syndrome does.
    const uint32_t syndrome = ((const ucontext_t *)context)->uc_mcontext->__es.__esr;
    if ((syndrome & 0x3c) == 0x0c && handleFault((uintptr_t)info->si_addr)) {
        errno = saved;
        return;
    }
    errno = saved;
    const struct sigaction *old = sig == SIGBUS ? &gOldBus : &gOldSegv;
    // The default can come back with SA_SIGINFO set: look at the handler first.
    if (old->sa_handler == SIG_DFL || old->sa_handler == SIG_IGN)
        signal(sig, SIG_DFL);   // The store runs again and ends the process as usual.
    else if (old->sa_flags & SA_SIGINFO) old->sa_sigaction(sig, info, context);
    else old->sa_handler(sig);
}

static void forkedChild(void)
{
    // Only this thread exists and the shared blocks are not inherited. Locks may
    // have been held by threads that are gone: start over, abandoning regions.
    atomic_store(&gStarted, false);
    gStartLock = (pthread_mutex_t)PTHREAD_MUTEX_INITIALIZER;
    gRegistry = (pthread_rwlock_t)PTHREAD_RWLOCK_INITIALIZER;
    gArenaLock = (pthread_mutex_t)PTHREAD_MUTEX_INITIALIZER;
    gRegions = NULL;
    gCount = gCapacity = 0;
    atomic_store(&gLow, UINTPTR_MAX);
    atomic_store(&gHigh, 0);
    gArena = NULL;
    gSlots = gFreeCount = gRetiredCount = 0;
    gPort = gTaskPort = gPorts = gServer = gTaskEarlier = MACH_PORT_NULL;
    atomic_store(&gEarlierCount, 0);
    memset(gPending, 0, sizeof(gPending));
    for (unsigned i = 0; i < kPinWords; ++i) atomic_store(&gPinUsed[i], 0);
    for (unsigned i = 0; i < kPinWords * 64; ++i) atomic_store(&gPin[i].end, 0);
    atomic_store(&gPinOverflow, 0);
}

// A receive port in the server's set, with the send right the kernel is given.
static bool servedPort(mach_port_t *port)
{
    return mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, port) == KERN_SUCCESS &&
           mach_port_insert_right(mach_task_self(), *port, *port, MACH_MSG_TYPE_MAKE_SEND) == KERN_SUCCESS &&
           mach_port_insert_member(mach_task_self(), *port, gPorts) == KERN_SUCCESS;
}

static bool startExceptions(void)
{
    if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_PORT_SET, &gPorts) != KERN_SUCCESS) return false;
    pthread_t server;
    sigset_t all, previous;
    // A game signal handler on the server thread that wrote a tracked page would wait for itself.
    sigfillset(&all);
    pthread_sigmask(SIG_BLOCK, &all, &previous);
    const bool up = servedPort(&gPort) && servedPort(&gTaskPort) &&
                    !pthread_create(&server, NULL, serveExceptions, NULL);
    pthread_sigmask(SIG_SETMASK, &previous, NULL);
    if (!up) {
        mach_port_destroy(mach_task_self(), gPort);
        mach_port_destroy(mach_task_self(), gTaskPort);
        mach_port_destroy(mach_task_self(), gPorts);
        gPort = gTaskPort = gPorts = MACH_PORT_NULL;
        return false;
    }
    gServer = pthread_mach_thread_np(server);
    pthread_detach(server);
    return true;
}

bool RNTStart(void)
{
    pthread_mutex_lock(&gStartLock);
    bool ok = atomic_load(&gStarted);
    if (!ok && getpagesize() == (int)PAGE) {
        const char *mode = getenv("READY_NATIVE_TRACK");
        gMode = !mode ? kModeProtect : !strcmp(mode, "all") ? kModeAll :
                !strcmp(mode, "verify") ? kModeVerify : kModeProtect;
        ok = gMode == kModeAll || startExceptions();
        if (ok) {
            static bool once;   // Survives fork: handlers and hook stay installed.
            if (!once && gMode != kModeAll) {
                struct sigaction action = {.sa_sigaction = onSignal, .sa_flags = SA_SIGINFO | SA_ONSTACK};
                sigfillset(&action.sa_mask);
                sigaction(SIGBUS, &action, &gOldBus);
                sigaction(SIGSEGV, &action, &gOldSegv);
                gOldHook = pthread_introspection_hook_install(threadHook);
            }
            if (!once) pthread_atfork(NULL, NULL, forkedChild);
            once = once || gMode != kModeAll;
        }
        atomic_store(&gStarted, ok);
        if (ok && gPort) watchTask();
        // After the hook, so that no thread falls between the two.
        thread_act_array_t threads;
        mach_msg_type_number_t count = 0;
        if (ok && gPort && task_threads(mach_task_self(), &threads, &count) == KERN_SUCCESS) {
            for (mach_msg_type_number_t i = 0; i < count; ++i) {
                watchThread(threads[i]);
                mach_port_deallocate(mach_task_self(), threads[i]);
            }
            vm_deallocate(mach_task_self(), (vm_address_t)threads, count * sizeof(*threads));
        }
    }
    pthread_mutex_unlock(&gStartLock);
    return ok;
}

// ---- pins -----------------------------------------------------------------

// Marks and unprotects what is tracked of a range that is already published as
// pinned: from here on no collect protects it again.
static void openRange(uintptr_t start, uintptr_t end)
{
    atomic_thread_fence(memory_order_seq_cst);
    if (end <= atomic_load_explicit(&gLow, memory_order_relaxed) ||
        start >= atomic_load_explicit(&gHigh, memory_order_relaxed)) return;
    pthread_rwlock_rdlock(&gRegistry);
    for (size_t i = findRegion(start); i < gCount && (uintptr_t)gRegions[i]->base < end; ++i) {
        RNTRegion *r = gRegions[i];
        const uintptr_t base = (uintptr_t)r->base;
        const size_t first = start > base ? (start - base) / PAGE : 0;
        const size_t last = ((end < base + r->length ? end : base + r->length) - base - 1) / PAGE;
        bool closed = false;
        for (size_t p = first; p <= last; ++p) {
            Page *page = &r->page[p];
            // The lock waits out a collect that looked before the pin was there.
            os_unfair_lock_lock(&page->lock);
            if (atomic_load(&page->state) == kClean) {
                atomic_store(&page->state, kChanged);
                markPending(r, p);
                closed = true;
            }
            os_unfair_lock_unlock(&page->lock);
        }
        if (closed) protect(r->base + first * PAGE, (last - first + 1) * PAGE, true);
    }
    pthread_rwlock_unlock(&gRegistry);
}

static int pinRange(const void *address, size_t length, const void *key)
{
    if (!address || !length) return -2;
    const uintptr_t start = (uintptr_t)address;
    const uintptr_t end = length > UINTPTR_MAX - start ? UINTPTR_MAX : start + length;
    int slot = -1;
    for (int w = 0; w < kPinWords && slot < 0; ++w) {
        uint64_t used = atomic_load_explicit(&gPinUsed[w], memory_order_relaxed);
        while (~used) {
            const int bit = __builtin_ctzll(~used);
            if (atomic_compare_exchange_weak(&gPinUsed[w], &used, used | UINT64_C(1) << bit)) {
                slot = w * 64 + bit;
                break;
            }
        }
    }
    if (slot < 0) atomic_fetch_add(&gPinOverflow, 1);
    else {
        atomic_store_explicit(&gPin[slot].key, key, memory_order_relaxed);
        atomic_store_explicit(&gPin[slot].start, start, memory_order_relaxed);
        atomic_store_explicit(&gPin[slot].end, end, memory_order_release);
    }
    openRange(start, end);
    return slot;
}

static void releasePin(int slot)
{
    if (slot == -1) atomic_fetch_sub(&gPinOverflow, 1);
    if (slot < 0) return;
    atomic_store_explicit(&gPin[slot].end, 0, memory_order_release);
    atomic_fetch_and(&gPinUsed[slot / 64], ~(UINT64_C(1) << (slot % 64)));
}

// Releases one pin with this key, or without a key with exactly this range.
static void releaseMatching(const void *address, size_t length, const void *key)
{
    for (int w = 0; w < kPinWords; ++w)
        for (uint64_t used = atomic_load(&gPinUsed[w]); used; used &= used - 1) {
            const int slot = w * 64 + __builtin_ctzll(used);
            const uintptr_t start = atomic_load(&gPin[slot].start);
            uintptr_t end = atomic_load(&gPin[slot].end);
            if (!end || atomic_load(&gPin[slot].key) != key ||
                (!key && (start != (uintptr_t)address || end - start != length))) continue;
            // Two threads may give back equal pins at once: each takes one.
            if (!atomic_compare_exchange_strong(&gPin[slot].end, &end, 0)) continue;
            releasePin(slot);
            return;
        }
    if (!key && address && length && atomic_load(&gPinOverflow) > 0) releasePin(-1);
}

void RNTPin(const void *address, size_t length) { pinRange(address, length, NULL); }
void RNTUnpin(const void *address, size_t length) { releaseMatching(address, length, NULL); }

static bool pinned(uintptr_t start, uintptr_t end)
{
    if (atomic_load(&gPinOverflow) > 0) return true;
    for (int w = 0; w < kPinWords; ++w)
        for (uint64_t used = atomic_load(&gPinUsed[w]); used; used &= used - 1) {
            const int slot = w * 64 + __builtin_ctzll(used);
            const uintptr_t until = atomic_load_explicit(&gPin[slot].end, memory_order_acquire);
            if (until > start && atomic_load_explicit(&gPin[slot].start, memory_order_relaxed) < end) return true;
        }
    return false;
}

// ---- arena ----------------------------------------------------------------

void RNTArena(void *base, size_t length)
{
    pthread_mutex_lock(&gArenaLock);
    const size_t slots = length / PAGE;
    if (!gArena && base && slots && slots < INT32_MAX) {
        gFree = malloc(slots * sizeof(*gFree));
        gRetired = malloc(slots * sizeof(*gRetired));
        gSlotTicket = calloc(slots, sizeof(*gSlotTicket));
        if (gFree && gRetired && gSlotTicket) {
            gArena = base;
            gSlots = (uint32_t)slots;
            for (uint32_t i = 0; i < gSlots; ++i) gFree[i] = gSlots - 1 - i;
            gFreeCount = gSlots;
            gRetiredCount = 0;
        }
    }
    pthread_mutex_unlock(&gArenaLock);
}

static int32_t takeSlot(void)
{
    int32_t slot = -1;
    pthread_mutex_lock(&gArenaLock);
    if (!gFreeCount && gRetiredCount) {
        const uint64_t done = atomic_load(&gCompleted);
        uint32_t kept = 0;
        for (uint32_t i = 0; i < gRetiredCount; ++i) {
            if (gSlotTicket[gRetired[i]] <= done) gFree[gFreeCount++] = gRetired[i];
            else gRetired[kept++] = gRetired[i];
        }
        gRetiredCount = kept;
    }
    if (gFreeCount) slot = (int32_t)gFree[--gFreeCount];
    pthread_mutex_unlock(&gArenaLock);
    return slot;
}

static void retireSlot(Page *page)
{
    if (page->slot < 0) return;
    pthread_mutex_lock(&gArenaLock);
    gRetired[gRetiredCount++] = (uint32_t)page->slot;
    pthread_mutex_unlock(&gArenaLock);
    page->slot = -1;
}

void RNTCompleted(uint64_t ticket)
{
    uint64_t done = atomic_load(&gCompleted);
    while (ticket > done && !atomic_compare_exchange_weak(&gCompleted, &done, ticket)) {}
}

// ---- regions --------------------------------------------------------------

static void boundsLocked(void)
{
    atomic_store(&gLow, gCount ? (uintptr_t)gRegions[0]->base : UINTPTR_MAX);
    atomic_store(&gHigh, gCount ? (uintptr_t)gRegions[gCount - 1]->base + gRegions[gCount - 1]->length : 0);
}

static void freeRegion(RNTRegion *r)
{
    if (r->shadow) munmap(r->shadow, r->length);
    pthread_mutex_destroy(&r->mutex);
    free(r->page);
    free(r->pending);
    free(r->summary);
    free(r->segments);
    free(r);
}

RNTRegion *RNTAttach(void *base, size_t length)
{
    const uintptr_t start = (uintptr_t)base;
    if (!atomic_load(&gStarted) || !start || !length || start % PAGE || length % PAGE ||
        length > UINTPTR_MAX - start) return NULL;
    RNTRegion *r = calloc(1, sizeof(*r));
    if (!r) return NULL;
    r->base = base;
    r->length = length;
    r->pages = length / PAGE;
    r->words = (r->pages + 63) / 64;
    r->sums = (r->words + 63) / 64;
    pthread_mutex_init(&r->mutex, NULL);
    r->page = calloc(r->pages, sizeof(*r->page));
    r->pending = calloc(r->words, sizeof(*r->pending));
    r->summary = calloc(r->sums, sizeof(*r->summary));
    if (gMode == kModeVerify) {
        void *shadow = mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
        r->shadow = shadow == MAP_FAILED ? NULL : shadow;
    }
    bool ok = r->page && r->pending && r->summary && (gMode != kModeVerify || r->shadow);
    for (size_t p = 0; ok && p < r->pages; ++p) r->page[p].slot = -1;
    if (ok) {
        pthread_rwlock_wrlock(&gRegistry);
        const size_t at = findRegion(start);
        ok = at == gCount || (uintptr_t)gRegions[at]->base >= start + length;
        if (ok && gCount == gCapacity) {
            RNTRegion **grown = realloc(gRegions, (gCapacity * 2 + 64) * sizeof(*grown));
            if (grown) {
                gRegions = grown;
                gCapacity = gCapacity * 2 + 64;
            } else ok = false;
        }
        if (ok) {
            memmove(gRegions + at + 1, gRegions + at, (gCount - at) * sizeof(*gRegions));
            gRegions[at] = r;
            ++gCount;
            boundsLocked();
        }
        pthread_rwlock_unlock(&gRegistry);
    }
    if (!ok) {
        freeRegion(r);
        return NULL;
    }
    return r;
}

void RNTDetach(RNTRegion *r)
{
    if (!r) return;
    pthread_mutex_lock(&r->mutex);
    pthread_rwlock_wrlock(&gRegistry);
    const size_t at = findRegion((uintptr_t)r->base);
    if (at < gCount && gRegions[at] == r) {
        memmove(gRegions + at, gRegions + at + 1, (gCount - at - 1) * sizeof(*gRegions));
        --gCount;
        boundsLocked();
        // Other threads may still be writing other bytes of the block.
        gRecent[gRecentNext % kRecent].start = (uintptr_t)r->base;
        gRecent[gRecentNext++ % kRecent].end = (uintptr_t)r->base + r->length;
        if (gMode != kModeAll) protect(r->base, r->length, true);
    }
    pthread_rwlock_unlock(&gRegistry);
    for (size_t p = 0; p < r->pages; ++p) retireSlot(&r->page[p]);
    pthread_mutex_unlock(&r->mutex);
    freeRegion(r);
}

// First segment that ends after offset.
static size_t findSegment(const RNTRegion *r, size_t offset)
{
    size_t low = 0, high = r->segmentCount;
    while (low < high) {
        const size_t mid = (low + high) / 2;
        if (r->segments[mid].end <= offset) low = mid + 1;
        else high = mid;
    }
    return low;
}

static void insertSegment(RNTRegion *r, size_t at, Segment s)
{
    memmove(r->segments + at + 1, r->segments + at, (r->segmentCount - at) * sizeof(s));
    r->segments[at] = s;
    ++r->segmentCount;
}

static void removeSegment(RNTRegion *r, size_t at)
{
    --r->segmentCount;
    memmove(r->segments + at, r->segments + at + 1, (r->segmentCount - at) * sizeof(*r->segments));
}

// Makes offset a segment border.
static void splitSegment(RNTRegion *r, size_t offset)
{
    const size_t i = findSegment(r, offset);
    if (i == r->segmentCount || r->segments[i].start >= offset) return;
    Segment head = r->segments[i];
    head.end = offset;
    r->segments[i].start = offset;
    insertSegment(r, i, head);
}

// Adds or removes one watch over [start, end).
static bool countSegments(RNTRegion *r, size_t start, size_t end, bool add)
{
    // Two splits and at most one new gap per existing segment.
    const size_t need = r->segmentCount * 2 + 4;
    if (need > r->segmentCapacity) {
        Segment *grown = realloc(r->segments, need * 2 * sizeof(*grown));
        if (!grown) return false;
        r->segments = grown;
        r->segmentCapacity = need * 2;
    }
    splitSegment(r, start);
    splitSegment(r, end);
    size_t i = findSegment(r, start);
    for (size_t at = start; at < end;) {
        const bool here = i < r->segmentCount && r->segments[i].start < end;
        if (here && r->segments[i].start <= at) {
            at = r->segments[i].end;
            if (add) ++r->segments[i++].count;
            else if (!--r->segments[i].count) removeSegment(r, i);
            else ++i;
        } else {
            const size_t next = here ? r->segments[i].start : end;
            if (add) insertSegment(r, i++, (Segment){at, next, 1});
            at = next;
        }
    }
    // Join equal neighbours around what changed.
    for (i = findSegment(r, start ? start - 1 : 0); i + 1 < r->segmentCount && r->segments[i].start <= end;) {
        if (r->segments[i].end == r->segments[i + 1].start && r->segments[i].count == r->segments[i + 1].count) {
            r->segments[i].end = r->segments[i + 1].end;
            removeSegment(r, i + 1);
        } else ++i;
    }
    return true;
}

static bool clip(const RNTRegion *r, size_t offset, size_t *length)
{
    if (!r || offset >= r->length || !*length) return false;
    if (*length > r->length - offset) *length = r->length - offset;
    return true;
}

void RNTWatch(RNTRegion *r, size_t offset, size_t length)
{
    if (!clip(r, offset, &length)) return;
    pthread_mutex_lock(&r->mutex);
    if (countSegments(r, offset, offset + length, true)) {
        for (size_t p = offset / PAGE; p <= (offset + length - 1) / PAGE; ++p) {
            Page *page = &r->page[p];
            os_unfair_lock_lock(&page->lock);
            const uint8_t state = atomic_load(&page->state);
            // A hot page reports differences only: the new bytes need all of it.
            retireSlot(page);
            if (state == kClean) protect(r->base + p * PAGE, PAGE, true);
            atomic_store(&page->state, kChanged);
            page->history = 0;
            markPending(r, p);
            os_unfair_lock_unlock(&page->lock);
        }
    }
    pthread_mutex_unlock(&r->mutex);
}

void RNTUnwatch(RNTRegion *r, size_t offset, size_t length)
{
    if (!clip(r, offset, &length)) return;
    pthread_mutex_lock(&r->mutex);
    if (countSegments(r, offset, offset + length, false)) {
        for (size_t p = offset / PAGE; p <= (offset + length - 1) / PAGE; ++p) {
            const size_t i = findSegment(r, p * PAGE);
            if (i < r->segmentCount && r->segments[i].start < (p + 1) * PAGE) continue;
            Page *page = &r->page[p];
            os_unfair_lock_lock(&page->lock);
            retireSlot(page);
            if (atomic_load(&page->state) == kClean) protect(r->base + p * PAGE, PAGE, true);
            atomic_store(&page->state, kIdle);
            os_unfair_lock_unlock(&page->lock);
            page->external = 0;
        }
    }
    pthread_mutex_unlock(&r->mutex);
}

void RNTExternal(RNTRegion *r, size_t offset, size_t length)
{
    if (!clip(r, offset, &length)) return;
    pthread_mutex_lock(&r->mutex);
    const size_t end = offset + length;
    for (size_t p = offset / PAGE; p <= (end - 1) / PAGE; ++p) {
        Page *page = &r->page[p];
        const size_t base = p * PAGE;
        const size_t first = offset > base ? (offset - base) / GRAIN : 0;
        const size_t last = (end - base < PAGE ? end - base - 1 : PAGE - 1) / GRAIN;
        page->external |= (~UINT64_C(0) >> (63 - (last - first))) << first;
        os_unfair_lock_lock(&page->lock);
        // The arena copy no longer says what the twin holds: send the page whole next time.
        if (atomic_load(&page->state) == kHot) {
            retireSlot(page);
            atomic_store(&page->state, kChanged);
            page->history = 0;
            markPending(r, p);
        }
        os_unfair_lock_unlock(&page->lock);
    }
    pthread_mutex_unlock(&r->mutex);
}

// ---- collect --------------------------------------------------------------

typedef struct {
    RNTRegion *region;
    void (*run)(void *, RNTRun);
    void *context;
    uint64_t ticket;
    RNTRun next;                // Not yet given to the callback.
    size_t first, count;        // Changed pages that will be protected together.
} Collect;

static void flushRun(Collect *c)
{
    if (!c->next.length) return;
    if (c->region->shadow)
        memcpy(c->region->shadow + c->next.offset,
               c->next.from ? c->next.from : c->region->base + c->next.offset, c->next.length);
    c->run(c->context, c->next);
    c->next.length = 0;
}

// Reports the watched part of [offset, offset + length), joining neighbours.
static bool report(Collect *c, size_t offset, size_t length, const uint8_t *from)
{
    RNTRegion *r = c->region;
    bool any = false;
    for (size_t i = findSegment(r, offset); i < r->segmentCount && r->segments[i].start < offset + length; ++i) {
        const size_t a = r->segments[i].start > offset ? r->segments[i].start : offset;
        const size_t b = r->segments[i].end < offset + length ? r->segments[i].end : offset + length;
        const uint8_t *source = from ? from + (a - offset) : NULL;
        const bool joins = c->next.length && c->next.offset + c->next.length == a &&
            (source ? c->next.from && (const uint8_t *)c->next.from + c->next.length == source : !c->next.from);
        if (!joins) {
            flushRun(c);
            c->next = (RNTRun){a, 0, source};
        }
        c->next.length += b - a;
        if (from) atomic_fetch_add_explicit(&gHotBytes, b - a, memory_order_relaxed);
        any = true;
    }
    return any;
}

// Protects the gathered pages, one call per stretch without a pin, and only then
// reports them: a store after the protection faults and is collected again.
static void protectPages(Collect *c)
{
    RNTRegion *r = c->region;
    const size_t first = c->first, end = first + c->count;
    if (!c->count) return;
    c->count = 0;
    if (RNTTestBreakOrder) for (size_t p = first; p < end; ++p) report(c, p * PAGE, PAGE, NULL), flushRun(c);
    for (size_t p = first; p < end; ++p) os_unfair_lock_lock(&r->page[p].lock);
    const uintptr_t base = (uintptr_t)r->base;
    const bool any = pinned(base + first * PAGE, base + end * PAGE);
    for (size_t p = first; p < end;) {
        if (any && pinned(base + p * PAGE, base + (p + 1) * PAGE)) {
            markPending(r, p++);
            continue;
        }
        size_t q = p + 1;
        while (q < end && !(any && pinned(base + q * PAGE, base + (q + 1) * PAGE))) ++q;
        if (protect(r->base + p * PAGE, (q - p) * PAGE, false)) {
            atomic_fetch_add_explicit(&gProtects, q - p, memory_order_relaxed);
            for (; p < q; ++p) atomic_store(&r->page[p].state, kClean);
        } else {
            for (; p < q; ++p) markPending(r, p);
        }
    }
    for (size_t p = first; p < end; ++p) os_unfair_lock_unlock(&r->page[p].lock);
    if (!RNTTestBreakOrder)
        for (size_t p = first; p < end; ++p)
            if (report(c, p * PAGE, PAGE, NULL)) atomic_fetch_add_explicit(&gPages, 1, memory_order_relaxed);
}

// Bit n: the 256 byte piece n differs.
static uint64_t differences(const uint8_t *a, const uint8_t *b)
{
    uint64_t mask = 0;
    for (unsigned g = 0; g < PAGE / GRAIN; ++g, a += GRAIN, b += GRAIN) {
        uint8x16_t any = vdupq_n_u8(0);
        for (unsigned i = 0; i < GRAIN; i += 64) {
            const uint8x16x4_t x = vld1q_u8_x4(a + i), y = vld1q_u8_x4(b + i);
            any = vorrq_u8(any, vorrq_u8(vorrq_u8(veorq_u8(x.val[0], y.val[0]), veorq_u8(x.val[1], y.val[1])),
                                         vorrq_u8(veorq_u8(x.val[2], y.val[2]), veorq_u8(x.val[3], y.val[3]))));
        }
        mask |= (uint64_t)(vmaxvq_u32(vreinterpretq_u32_u8(any)) != 0) << g;
    }
    return mask;
}

// Brings the arena copy up to date and reports the pieces that changed, from the
// copy: live bytes may be newer than what the copy holds, and a value that then
// returned to the copy's would never be sent again.
static bool updateCopy(Collect *c, size_t p)
{
    RNTRegion *r = c->region;
    const uint8_t *live = r->base + p * PAGE;
    uint8_t *copy = gArena + (size_t)r->page[p].slot * PAGE;
    bool any = false;
    atomic_fetch_add_explicit(&gHot, 1, memory_order_relaxed);
    for (uint64_t mask = differences(live, copy); mask;) {
        const unsigned g = (unsigned)__builtin_ctzll(mask);
        const uint64_t rest = ~(mask >> g);
        const unsigned n = rest ? (unsigned)__builtin_ctzll(rest) : 64;
        memcpy(copy + g * GRAIN, live + g * GRAIN, n * GRAIN);
        if (report(c, p * PAGE + g * GRAIN, n * GRAIN, copy + g * GRAIN)) any = true;
        mask = g + n < 64 ? mask & (~UINT64_C(0) << (g + n)) : 0;
    }
    if (any) gSlotTicket[r->page[p].slot] = c->ticket;
    return any;
}

static void collectHot(Collect *c, size_t p)
{
    RNTRegion *r = c->region;
    Page *page = &r->page[p];
    bool any = updateCopy(c, p);
    page->quiet = any ? 0 : page->quiet + 1;
    bool cooled = false;
    if (page->quiet >= kCoolCompares) {
        const uintptr_t at = (uintptr_t)r->base + p * PAGE;
        os_unfair_lock_lock(&page->lock);
        if (!pinned(at, at + PAGE) && protect((void *)at, PAGE, false)) {
            atomic_fetch_add_explicit(&gProtects, 1, memory_order_relaxed);
            atomic_store(&page->state, kClean);
            cooled = true;
        }
        os_unfair_lock_unlock(&page->lock);
        if (cooled) {
            // A store may have come between the last compare and the protection.
            if (updateCopy(c, p)) any = true;
            page->history = 0;
            retireSlot(page);
        }
    }
    if (!cooled) markPending(r, p);
    if (any) atomic_fetch_add_explicit(&gPages, 1, memory_order_relaxed);
}

static void collectPage(Collect *c, size_t p)
{
    RNTRegion *r = c->region;
    Page *page = &r->page[p];
    const uint8_t state = atomic_load(&page->state);
    if (state == kHot) {
        protectPages(c);
        collectHot(c, p);
        return;
    }
    if (state != kChanged) return;
    const uint32_t ago = r->collectNo - page->written;
    page->history = (uint8_t)((ago < kHotWindow ? page->history << ago : 0) | 1);
    page->written = r->collectNo;
    const int32_t slot = gArena && !page->external && __builtin_popcount(page->history) >= kHotWrites ? takeSlot() : -1;
    if (slot >= 0) {
        protectPages(c);
        os_unfair_lock_lock(&page->lock);
        page->slot = slot;
        page->quiet = 0;
        atomic_store(&page->state, kHot);
        os_unfair_lock_unlock(&page->lock);
        // The twin's copy is unknown here: send the whole page once, from the arena.
        uint8_t *copy = gArena + (size_t)slot * PAGE;
        memcpy(copy, r->base + p * PAGE, PAGE);
        gSlotTicket[slot] = c->ticket;
        if (report(c, p * PAGE, PAGE, copy)) atomic_fetch_add_explicit(&gPages, 1, memory_order_relaxed);
        markPending(r, p);
        return;
    }
    if (c->count && (c->first + c->count != p || c->count == kProtectRun)) protectPages(c);
    if (!c->count) c->first = p;
    ++c->count;
}

static void verify(RNTRegion *r)
{
    for (size_t i = 0; i < r->segmentCount; ++i)
        for (size_t at = r->segments[i].start, next; at < r->segments[i].end; at = next) {
            next = (at / PAGE + 1) * PAGE;
            if (next > r->segments[i].end) next = r->segments[i].end;
            Page *page = &r->page[at / PAGE];
            os_unfair_lock_lock(&page->lock);
            // Protected since its report: it can only differ if a store slipped through.
            bool lost = false;
            if (atomic_load(&page->state) == kClean) {
                for (size_t from = at, to; !lost && from < next; from = to) {
                    to = (from / GRAIN + 1) * GRAIN;
                    if (to > next) to = next;
                    lost = !(page->external >> (from % PAGE / GRAIN) & 1) &&
                           memcmp(r->base + from, r->shadow + from, to - from);
                }
            }
            os_unfair_lock_unlock(&page->lock);
            if (!lost) continue;
            atomic_fetch_add(&gLost, 1);
            fprintf(stderr, "ReadyNativeTrack: lost write in page %zu of region %p (%zu bytes)\n",
                    at / PAGE, (void *)r->base, r->length);
            abort();
        }
}

void RNTCollect(RNTRegion *r, uint64_t ticket, void (*run)(void *context, RNTRun run), void *context)
{
    if (!r || !run) return;
    pthread_mutex_lock(&r->mutex);
    Collect c = {.region = r, .run = run, .context = context, .ticket = ticket};
    ++r->collectNo;
    atomic_fetch_add_explicit(&gCollects, 1, memory_order_relaxed);
    if (gMode == kModeAll) {
        for (size_t i = 0; i < r->segmentCount; ++i) {
            report(&c, r->segments[i].start, r->segments[i].end - r->segments[i].start, NULL);
            atomic_fetch_add_explicit(&gPages, (r->segments[i].end - 1) / PAGE - r->segments[i].start / PAGE + 1,
                                      memory_order_relaxed);
        }
    } else {
        for (size_t s = 0; s < r->sums; ++s) {
            if (!atomic_load(&r->summary[s])) continue;
            for (uint64_t words = atomic_exchange(&r->summary[s], 0); words; words &= words - 1) {
                const size_t w = s * 64 + (size_t)__builtin_ctzll(words);
                for (uint64_t bits = atomic_exchange(&r->pending[w], 0); bits; bits &= bits - 1)
                    collectPage(&c, w * 64 + (size_t)__builtin_ctzll(bits));
            }
        }
        protectPages(&c);
    }
    flushRun(&c);
    if (r->shadow) verify(r);
    pthread_mutex_unlock(&r->mutex);
}

RNTStats RNTReadStats(void)
{
    return (RNTStats){atomic_load(&gFaults), atomic_load(&gProtects), atomic_load(&gCollects), atomic_load(&gPages),
                      atomic_load(&gHot), atomic_load(&gHotBytes), atomic_load(&gLost)};
}

// ---- kernel writes --------------------------------------------------------
// The libc entries with which the kernel writes a caller's buffer of any size,
// as far as data for a buffer can come that way: files, sockets, memory copies,
// attributes. Not every one: stat, fcntl, proc_pidpath, kevent, a mach_msg
// receive or a raw syscall into a watched clean page still fail with EFAULT.
// Before RNTStart each costs one load.

#define INTERPOSE(replacement, original) \
    __attribute__((used)) static struct { const void *with, *instead; } interpose_##replacement \
    __attribute__((section("__DATA,__interpose"))) = {(const void *)&replacement, (const void *)&original}

static inline int hold(const void *address, size_t length)
{
    if (__builtin_expect(!atomic_load_explicit(&gStarted, memory_order_relaxed), 1)) return -2;
    return pinRange(address, length, &gOwn);
}

static inline void letGo(int slot)
{
    if (__builtin_expect(slot != -2, 0)) releasePin(slot);
}

#define WRAP(tag, symbol, type, parameters, arguments, buffer, length) \
    extern type real_##tag parameters __asm(symbol); \
    static type pinned_##tag parameters \
    { \
        const int slot = hold(buffer, length); \
        const type result = real_##tag arguments; \
        letGo(slot); \
        return result; \
    } \
    INTERPOSE(pinned_##tag, real_##tag);

typedef ssize_t Size;
#define READ(tag, symbol) WRAP(tag, symbol, Size, (int f, void *b, size_t n), (f, b, n), b, n)
#define PREAD(tag, symbol) WRAP(tag, symbol, Size, (int f, void *b, size_t n, off_t o), (f, b, n, o), b, n)
#define RECVFROM(tag, symbol) WRAP(tag, symbol, Size, \
    (int f, void *b, size_t n, int fl, struct sockaddr *a, socklen_t *l), (f, b, n, fl, a, l), b, n)
READ(read, "_read")
READ(read_nc, "_read$NOCANCEL")
READ(read_sys, "___read_nocancel")
PREAD(pread, "_pread")
PREAD(pread_nc, "_pread$NOCANCEL")
PREAD(pread_sys, "___pread_nocancel")
RECVFROM(recvfrom, "_recvfrom")
RECVFROM(recvfrom_nc, "_recvfrom$NOCANCEL")
RECVFROM(recvfrom_sys, "___recvfrom_nocancel")
WRAP(recv, "_recv", Size, (int f, void *b, size_t n, int fl), (f, b, n, fl), b, n)
WRAP(fread, "_fread", size_t, (void *b, size_t s, size_t n, FILE *f), (b, s, n, f), b,
     s && n > SIZE_MAX / s ? SIZE_MAX : s * n)
WRAP(entropy, "_getentropy", int, (void *b, size_t n), (b, n), b, n)
WRAP(getxattr, "_getxattr", Size, (const char *p, const char *k, void *b, size_t n, uint32_t at, int o),
     (p, k, b, n, at, o), b, n)
WRAP(fgetxattr, "_fgetxattr", Size, (int f, const char *k, void *b, size_t n, uint32_t at, int o),
     (f, k, b, n, at, o), b, n)
WRAP(sysctl, "_sysctl", int, (int *m, u_int c, void *b, size_t *n, void *v, size_t l), (m, c, b, n, v, l),
     b, n ? *n : 0)
WRAP(sysctlbyname, "_sysctlbyname", int, (const char *m, void *b, size_t *n, void *v, size_t l),
     (m, b, n, v, l), b, n ? *n : 0)
WRAP(vmread, "_vm_read_overwrite", kern_return_t,
     (vm_map_t t, vm_address_t a, vm_size_t n, vm_address_t d, vm_size_t *o), (t, a, n, d, o), (void *)d, n)
WRAP(machread, "_mach_vm_read_overwrite", kern_return_t,
     (vm_map_t t, mach_vm_address_t a, mach_vm_size_t n, mach_vm_address_t d, mach_vm_size_t *o),
     (t, a, n, d, o), (void *)d, n)
WRAP(vmcopy, "_vm_copy", kern_return_t, (vm_map_t t, vm_address_t a, vm_size_t n, vm_address_t d),
     (t, a, n, d), (void *)d, n)
WRAP(machcopy, "_mach_vm_copy", kern_return_t,
     (vm_map_t t, mach_vm_address_t a, mach_vm_size_t n, mach_vm_address_t d), (t, a, n, d), (void *)d, n)

// Scatter lists: each element, or the whole span of a long list.
static void holdList(const struct iovec *list, int count, int slot[kPinEach])
{
    for (int i = 0; i < kPinEach; ++i) slot[i] = -2;
    if (!atomic_load_explicit(&gStarted, memory_order_relaxed) || !list || count <= 0 || count > 1024) return;
    if (count <= kPinEach) {
        for (int i = 0; i < count; ++i) slot[i] = pinRange(list[i].iov_base, list[i].iov_len, &gOwn);
        return;
    }
    uintptr_t low = UINTPTR_MAX, high = 0;
    for (int i = 0; i < count; ++i) {
        const uintptr_t at = (uintptr_t)list[i].iov_base;
        if (!list[i].iov_len) continue;
        if (at < low) low = at;
        if (at + list[i].iov_len > high) high = at + list[i].iov_len;
    }
    if (high > low) slot[0] = pinRange((void *)low, high - low, &gOwn);
}

#define WRAPV(tag, symbol, parameters, arguments, list, count) \
    extern ssize_t real_##tag parameters __asm(symbol); \
    static ssize_t pinned_##tag parameters \
    { \
        int slot[kPinEach]; \
        holdList(list, count, slot); \
        const ssize_t result = real_##tag arguments; \
        for (int i = 0; i < kPinEach; ++i) letGo(slot[i]); \
        return result; \
    } \
    INTERPOSE(pinned_##tag, real_##tag);

#define READV(tag, symbol) WRAPV(tag, symbol, (int f, const struct iovec *v, int n), (f, v, n), v, n)
#define PREADV(tag, symbol) WRAPV(tag, symbol, (int f, const struct iovec *v, int n, off_t o), (f, v, n, o), v, n)
#define RECVMSG(tag, symbol) WRAPV(tag, symbol, (int f, struct msghdr *m, int fl), (f, m, fl), \
    m ? m->msg_iov : NULL, m ? m->msg_iovlen : 0)
READV(readv, "_readv")
READV(readv_nc, "_readv$NOCANCEL")
READV(readv_sys, "___readv_nocancel")
PREADV(preadv, "_preadv")
PREADV(preadv_nc, "_preadv$NOCANCEL")
PREADV(preadv_sys, "___preadv_nocancel")
RECVMSG(recvmsg, "_recvmsg")
RECVMSG(recvmsg_nc, "_recvmsg$NOCANCEL")
RECVMSG(recvmsg_sys, "___recvmsg_nocancel")

// Asynchronous reads stay pinned until the program takes their result.
static void holdAsync(const struct aiocb *cb)
{
    if (atomic_load_explicit(&gStarted, memory_order_relaxed) && cb)
        pinRange((const void *)cb->aio_buf, cb->aio_nbytes, cb);
}

static int pinned_aio_read(struct aiocb *cb)
{
    holdAsync(cb);
    const int result = aio_read(cb);
    if (result && cb && atomic_load(&gStarted)) {
        const int saved = errno;
        releaseMatching(NULL, 0, cb);
        errno = saved;
    }
    return result;
}
INTERPOSE(pinned_aio_read, aio_read);

static int pinned_lio_listio(int mode, struct aiocb *const list[], int count, struct sigevent *event)
{
    for (int i = 0; list && i < count; ++i)
        if (list[i] && list[i]->aio_lio_opcode == LIO_READ) holdAsync(list[i]);
    const int result = lio_listio(mode, list, count, event);
    if (result && atomic_load(&gStarted)) {
        const int saved = errno;
        for (int i = 0; list && i < count; ++i)
            if (list[i] && list[i]->aio_lio_opcode == LIO_READ && aio_error(list[i]) != EINPROGRESS)
                releaseMatching(NULL, 0, list[i]);
        errno = saved;
    }
    return result;
}
INTERPOSE(pinned_lio_listio, lio_listio);

static ssize_t pinned_aio_return(struct aiocb *cb)
{
    const int saved = errno;
    const bool done = atomic_load(&gStarted) && cb && aio_error(cb) != EINPROGRESS;
    errno = saved;
    const ssize_t result = aio_return(cb);
    if (done) releaseMatching(NULL, 0, cb);
    return result;
}
INTERPOSE(pinned_aio_return, aio_return);

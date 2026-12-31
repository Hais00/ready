// SPDX-License-Identifier: GPL-3.0-only
// Page write tracking against a second process that maps the same memory and
// plays the GPU: it copies the reported ranges into a twin later.
// usage: track [seconds of stress] | track bench
#include "ReadyNativeTrack.h"
#include <aio.h>
#include <arm_neon.h>
#include <assert.h>
#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <mach/vm_map.h>
#include <pthread.h>
#include <servers/bootstrap.h>
#include <signal.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/sysctl.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>

#ifndef MAP_MEM_VM_SHARE
#define MAP_MEM_VM_SHARE 0x400000
#endif
#define PG ((size_t)16384)
extern int RNTTestBreakOrder;
extern char **environ;

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "Track.c:%d failed: %s (errno %d)\n", __LINE__, #x, errno); exit(1); } } while (0)
#define OK(x) CHECK((x) == KERN_SUCCESS)

static uint64_t now(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
static uint32_t rnd(uint32_t *s) { *s ^= *s << 13; *s ^= *s >> 17; *s ^= *s << 5; return *s; }

// ---- the other process ----------------------------------------------------

typedef struct { uint64_t dst, src, length; } Copy;
typedef struct { mach_msg_header_t h; mach_msg_body_t b; mach_msg_port_descriptor_t p; mach_msg_trailer_t t; } Message;
static uint8_t *S;              // The game's view of the shared mapping.
static int toRenderer, fromRenderer;

static void readAll(int fd, void *p, size_t n)
{
    while (n) {
        const ssize_t r = read(fd, p, n);
        if (r <= 0 && errno != EINTR) _exit(0);
        if (r > 0) { p = (char *)p + r; n -= (size_t)r; }
    }
}
static void writeAll(int fd, const void *p, size_t n)
{
    while (n) {
        const ssize_t r = write(fd, p, n);
        if (r <= 0 && errno != EINTR) _exit(1);
        if (r > 0) { p = (const char *)p + r; n -= (size_t)r; }
    }
}

// The renderer owns the pages; the game maps them from a memory entry.
static void shareStart(size_t size)
{
    char name[80];
    snprintf(name, sizeof(name), "app.ready.tracktest.%d.%08x", getpid(), arc4random());
    mach_port_t service;
    OK(bootstrap_check_in(bootstrap_port, name, &service));
    int a[2], b[2];
    CHECK(!pipe(a) && !pipe(b));
    const pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        alarm(600);
        close(a[1]); close(b[0]);
        mach_port_t peer, entry;
        OK(bootstrap_look_up(bootstrap_port, name, &peer));
        mach_vm_address_t at = 0;
        OK(mach_vm_map(mach_task_self(), &at, size, 0xffff, VM_FLAGS_ANYWHERE, 0, 0, 0, 3, 3, VM_INHERIT_NONE));
        memory_object_size_t length = size;
        OK(mach_make_memory_entry_64(mach_task_self(), &length, at, 3 | MAP_MEM_VM_SHARE, &entry, 0));
        CHECK(length == size);
        Message m = {.h = {.msgh_bits = MACH_MSGH_BITS_COMPLEX | MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0),
                           .msgh_size = sizeof(m) - sizeof(m.t), .msgh_remote_port = peer},
                     .b = {1}, .p = {.name = entry, .disposition = MACH_MSG_TYPE_COPY_SEND, .type = MACH_MSG_PORT_DESCRIPTOR}};
        OK(mach_msg(&m.h, MACH_SEND_MSG, m.h.msgh_size, 0, 0, 0, 0));
        uint8_t *mem = (uint8_t *)at;
        static Copy copies[1 << 16];
        for (;;) {
            uint32_t n;
            readAll(a[0], &n, 4);
            readAll(a[0], copies, n * sizeof(Copy));
            for (uint32_t i = 0; i < n; ++i) memcpy(mem + copies[i].dst, mem + copies[i].src, copies[i].length);
            writeAll(b[1], &n, 4);
        }
    }
    close(a[0]); close(b[1]);
    Message m = {0};
    OK(mach_msg(&m.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(m), service, 5000, 0));
    mach_vm_address_t at = 0;
    OK(mach_vm_map(mach_task_self(), &at, size, 0xffff, VM_FLAGS_ANYWHERE, m.p.name, 0, FALSE, 3, 3, VM_INHERIT_NONE));
    S = (uint8_t *)at;
    toRenderer = a[1];
    fromRenderer = b[0];
}

static void gpuRun(const Copy *copies, uint32_t n)
{
    uint32_t back;
    writeAll(toRenderer, &n, 4);
    writeAll(toRenderer, copies, n * sizeof(*copies));
    readAll(fromRenderer, &back, 4);
    CHECK(back == n);
}

// ---- collected ranges -----------------------------------------------------

// Master at 0, its twin behind it, then the arena.
enum { kPages = 512, kSlots = 48 };
#define LEN (kPages * PG)
#define TWIN LEN
#define ARENA (2 * LEN)
#define SHARED (ARENA + kSlots * PG)

typedef struct { Copy copy[4096]; uint32_t n; uint64_t live, hot; } List;
static uint8_t watched[LEN];    // Test's own idea of the watched bytes.

static void add(void *context, RNTRun run)
{
    List *l = context;
    CHECK(l->n < 4096 && run.length && run.offset + run.length <= LEN);
    for (size_t i = 0; i < run.length; ++i) CHECK(watched[run.offset + i]);
    uint64_t source = run.offset;
    if (run.from) {
        source = (uint64_t)((const uint8_t *)run.from - S);
        CHECK(source >= ARENA && source + run.length <= SHARED);
        l->hot += run.length;
    } else l->live += run.length;
    l->copy[l->n++] = (Copy){TWIN + run.offset, source, run.length};
}

static RNTRegion *R;
static uint64_t ticket;
static List list;

static void collect(List *l)
{
    l->n = 0;
    l->live = l->hot = 0;
    RNTCollect(R, ++ticket, add, l);
}
static void complete(void) { RNTCompleted(ticket); }
static void sync_(void) { collect(&list); gpuRun(list.copy, list.n); complete(); }
static void watch(size_t offset, size_t length)
{
    memset(watched + offset, 1, length);
    RNTWatch(R, offset, length);
}
static void checkTwin(void)
{
    for (size_t i = 0; i < LEN; ++i)
        if (watched[i] && S[i] != S[TWIN + i]) {
            fprintf(stderr, "twin differs at %zu (page %zu): master %u twin %u\n", i, i / PG, S[i], S[TWIN + i]);
            exit(1);
        }
}

// ---- basics, hot pages ----------------------------------------------------

static void quiet(void) { for (int i = 0; i < 24; ++i) sync_(); }

static void testBasics(void)
{
    watch(100, 3 * PG);             // Pages 0..3.
    watch(PG, PG);                  // Overlapping.
    watch(3 * PG + 100, 500);       // Adjacent to the first.
    collect(&list);
    CHECK(list.live == 3 * PG + 500);
    gpuRun(list.copy, list.n);
    collect(&list);
    CHECK(list.n == 0);
    S[2 * PG + 5] = 7;
    S[20 * PG] = 1;                 // Not watched.
    collect(&list);
    CHECK(list.n == 1 && list.copy[0].dst == TWIN + 2 * PG && list.copy[0].length == PG);
    gpuRun(list.copy, list.n);
    RNTUnwatch(R, PG, PG);          // The first buffer still holds it.
    S[PG] = 3;
    collect(&list);
    CHECK(list.live == PG);
    gpuRun(list.copy, list.n);
    checkTwin();
    RNTUnwatch(R, 100, 3 * PG);
    memset(watched + 100, 0, 3 * PG);
    S[PG] = 4; S[2 * PG] = 4;       // Writable again, and silent.
    collect(&list);
    CHECK(list.n == 0);
    S[3 * PG + 100] = 9;
    collect(&list);
    CHECK(list.live == 500);
    RNTUnwatch(R, 3 * PG + 100, 500);
    memset(watched, 0, LEN);
    puts("basics: watched, clipped and unwatched ranges as expected");
}

// Writes a page until its runs come from the arena.
static const uint8_t *heat(size_t page, bool finishes)
{
    // Few rounds: other hot pages must not cool down meanwhile.
    for (int i = 0; i < 4; ++i) {
        S[page * PG + 64]++;
        collect(&list);
        gpuRun(list.copy, list.n);
        if (finishes) complete();
        for (uint32_t k = 0; k < list.n; ++k)
            if (list.copy[k].src >= ARENA && (list.copy[k].dst - TWIN) / PG == page)
                return S + (list.copy[k].src - list.copy[k].src % PG);
    }
    return NULL;
}

static void testHot(void)
{
    // ABA: A, B, A with the GPU running late.
    static List late[8];
    watch(8 * PG, PG);
    CHECK(heat(8, true));
    uint8_t *p = S + 8 * PG + 3000;
    *p = 'A';
    collect(&late[0]);
    *p = 'B';
    collect(&late[1]);
    CHECK(late[1].hot == 256 && !late[1].live);
    *p = 'A';
    collect(&late[2]);
    CHECK(late[2].hot == 256);
    for (int i = 0; i < 3; ++i) gpuRun(late[i].copy, late[i].n);
    checkTwin();
    *p = 'B'; *p = 'A';             // Back before anyone looked.
    collect(&list);
    CHECK(list.n == 0);
    // Written between a report and its execution: the next collect carries it.
    *p = 'C';
    collect(&late[0]);
    *p = 'D';
    gpuRun(late[0].copy, late[0].n);
    CHECK(S[TWIN + 8 * PG + 3000] == 'C');
    collect(&late[1]);
    *p = 'C';
    gpuRun(late[1].copy, late[1].n);
    CHECK(S[TWIN + 8 * PG + 3000] == 'D');
    sync_();
    checkTwin();
    // Watching again sends the whole page, hot or not.
    watch(8 * PG, 100);
    collect(&list);
    CHECK(list.live == PG);
    gpuRun(list.copy, list.n);
    RNTUnwatch(R, 8 * PG, 100);
    complete();
    quiet();

    // Fill the arena, cool one page, and see its slot wait for the GPU.
    watch(8 * PG, 80 * PG);
    quiet();
    const uint8_t *slot[kSlots];
    for (int i = 0; i < kSlots; ++i) {
        CHECK((slot[i] = heat(10 + (size_t)i, true)));
        // Keep the earlier ones hot.
        for (int k = 0; k < i; ++k) S[(10 + (size_t)k) * PG]++;
    }
    CHECK(!heat(70, true));
    const uint64_t before = ticket;
    for (int round = 0; round < 24; ++round) {      // Page 10 cools; nothing completes.
        for (int k = 1; k < kSlots; ++k) S[(10 + (size_t)k) * PG]++;
        S[10 * PG + 64] += round == 0;              // Its last report.
        collect(&list);
        gpuRun(list.copy, list.n);
    }
    CHECK(!heat(70, false) || (puts("slot reused before completion"), 0));
    RNTCompleted(before);                           // Not far enough.
    for (int k = 1; k < kSlots; ++k) S[(10 + (size_t)k) * PG]++;
    for (int i = 0; i < 4; ++i) {
        S[71 * PG]++;
        collect(&list);
        for (uint32_t k = 0; k < list.n; ++k) CHECK(list.copy[k].dst != TWIN + 71 * PG || list.copy[k].src < ARENA);
        gpuRun(list.copy, list.n);
        for (int k = 1; k < kSlots; ++k) S[(10 + (size_t)k) * PG]++;
    }
    RNTCompleted(ticket);
    const uint8_t *again = heat(72, false);
    CHECK(again == slot[0]);
    quiet();
    checkTwin();
    RNTUnwatch(R, 8 * PG, 80 * PG);
    RNTUnwatch(R, 8 * PG, PG);
    memset(watched, 0, LEN);
    puts("hot: ABA held, slot reused only after its ticket completed");
}

// A counter the CPU resets and the GPU counts: the value put back equals the one last sent.
static void testExternal(void)
{
    watch(8 * PG, PG);
    CHECK(heat(8, true));
    uint8_t *p = S + 8 * PG + 3000;
    *p = 0;
    sync_();
    RNTExternal(R, 8 * PG + 3000, 4);
    *p = 9;                         // The GPU's write, and its refresh of the twin.
    S[TWIN + 8 * PG + 3000] = 9;
    *p = 0;
    sync_();
    checkTwin();
    // Never hot again: every report is of the live bytes.
    for (int i = 0; i < 6; ++i) {
        S[8 * PG + 64]++;
        collect(&list);
        CHECK(list.live == PG && !list.hot);
        gpuRun(list.copy, list.n);
    }
    complete();
    RNTUnwatch(R, 8 * PG, PG);
    watch(8 * PG, PG);
    CHECK(heat(8, true));           // A new owner of the page starts afresh.
    RNTUnwatch(R, 8 * PG, PG);
    memset(watched, 0, LEN);
    complete();
    puts("external: a GPU-written page is sent again after the CPU restores a value, and is not hot");
}

// ---- kernel writes --------------------------------------------------------

static char path[1024];
static uint8_t pattern[4 * PG];
enum { kShort = 256 };

enum { kRead, kPread, kReadv, kPreadv, kRecv, kRecvfrom, kRecvmsg, kFread, kAio, kLio, kVmCopy, kMachCopy,
       kVmRead, kMachRead, kEntropy, kXattr, kFxattr,
       kSysctl, kSysctlName, kCalls };
static const char *const callName[kCalls] = {"read", "pread", "readv", "preadv", "recv", "recvfrom", "recvmsg",
    "fread", "aio_read", "lio_listio", "vm_copy", "mach_vm_copy", "vm_read_overwrite", "mach_vm_read_overwrite",
    "getentropy", "getxattr", "fgetxattr", "sysctl", "sysctlbyname"};

// n bytes of pattern (n is at most 2 pages) into d through one kernel path.
static bool kernelWrite(int call, uint8_t *d, size_t n)
{
    int s[2] = {-1, -1}, fd = -1;
    bool ok = false;
    static uint8_t *aligned;
    if (!aligned) {
        aligned = mmap(0, sizeof(pattern), 3, MAP_ANON | MAP_PRIVATE, -1, 0);
        memcpy(aligned, pattern, sizeof(pattern));
    }
    if (call == kRecv || call == kRecvfrom || call == kRecvmsg) {
        CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, s));
        const int big = 1 << 20;
        setsockopt(s[0], SOL_SOCKET, SO_SNDBUF, &big, sizeof(big));
        setsockopt(s[1], SOL_SOCKET, SO_RCVBUF, &big, sizeof(big));
        CHECK(write(s[0], pattern, n) == (ssize_t)n);
    } else CHECK((fd = open(path, O_RDONLY)) >= 0);
    struct iovec v[2] = {{d, n / 2}, {d + n / 2, n - n / 2}};
    switch (call) {
    case kRead: ok = read(fd, d, n) == (ssize_t)n; break;
    case kPread: ok = pread(fd, d, n, 0) == (ssize_t)n; break;
    case kReadv: ok = readv(fd, v, 2) == (ssize_t)n; break;
    case kPreadv: ok = preadv(fd, v, 2, 0) == (ssize_t)n; break;
    case kRecv: ok = recv(s[1], d, n, MSG_WAITALL) == (ssize_t)n; break;
    case kRecvfrom: ok = recvfrom(s[1], d, n, MSG_WAITALL, 0, 0) == (ssize_t)n; break;
    case kRecvmsg: {
        struct msghdr m = {.msg_iov = v, .msg_iovlen = 2};
        ok = recvmsg(s[1], &m, MSG_WAITALL) == (ssize_t)n;
        break;
    }
    case kFread: {
        FILE *f = fdopen(fd, "r");
        ok = fread(d, 1, n, f) == n;
        fclose(f);
        fd = -1;
        break;
    }
    case kAio: case kLio: {
        struct aiocb c = {.aio_fildes = fd, .aio_buf = d, .aio_nbytes = n, .aio_lio_opcode = LIO_READ};
        struct aiocb *cs[1] = {&c};
        CHECK(call == kAio ? !aio_read(&c) : !lio_listio(LIO_NOWAIT, cs, 1, NULL));
        while (aio_error(&c) == EINPROGRESS) aio_suspend((const struct aiocb *const *)cs, 1, NULL);
        ok = aio_return(&c) == (ssize_t)n;
        break;
    }
    case kVmCopy: ok = !vm_copy(mach_task_self(), (vm_address_t)aligned, n, (vm_address_t)d); break;
    case kMachCopy:
        ok = !mach_vm_copy(mach_task_self(), (mach_vm_address_t)aligned, n, (mach_vm_address_t)d);
        break;
    case kVmRead: {
        vm_size_t got = 0;
        ok = !vm_read_overwrite(mach_task_self(), (vm_address_t)pattern, n, (vm_address_t)d, &got) && got == n;
        break;
    }
    case kMachRead: {
        mach_vm_size_t got = 0;
        ok = !mach_vm_read_overwrite(mach_task_self(), (mach_vm_address_t)pattern, n, (mach_vm_address_t)d, &got) && got == n;
        break;
    }
    case kEntropy: ok = !getentropy(d, n < 256 ? n : 256); break;
    case kXattr: case kFxattr:
        CHECK(!setxattr(path, "app.ready.track", pattern, kShort, 0, 0));
        ok = (call == kXattr ? getxattr(path, "app.ready.track", d, kShort, 0, 0)
                             : fgetxattr(fd, "app.ready.track", d, kShort, 0, 0)) == kShort;
        break;
    case kSysctl: case kSysctlName: {
        int name[2] = {CTL_KERN, KERN_OSTYPE};
        size_t size = n < 256 ? n : 256;
        ok = !(call == kSysctl ? sysctl(name, 2, d, &size, 0, 0) : sysctlbyname("kern.ostype", d, &size, 0, 0)) &&
             size == 7 && !memcmp(d, "Darwin", 7);
        break;
    }
    }
    const int saved = errno;
    if (s[0] >= 0) { close(s[0]); close(s[1]); }
    if (fd >= 0) close(fd);
    errno = saved;
    return ok;
}

struct blocked { int call, fd; uint8_t *d; size_t n; ssize_t result; int error; _Atomic int done; };
static void *blockedRead(void *p)
{
    struct blocked *b = p;
    struct iovec v = {b->d, b->n};
    struct msghdr m = {.msg_iov = &v, .msg_iovlen = 1};
    if (b->call == kRead) b->result = read(b->fd, b->d, b->n);
    else if (b->call == kReadv) b->result = readv(b->fd, &v, 1);
    else if (b->call == kRecv) b->result = recv(b->fd, b->d, b->n, MSG_WAITALL);
    else if (b->call == kRecvmsg) b->result = recvmsg(b->fd, &m, MSG_WAITALL);
    else {
        FILE *f = fdopen(dup(b->fd), "r");
        b->result = (ssize_t)fread(b->d, 1, b->n, f);
        fclose(f);
    }
    b->error = errno;
    atomic_store(&b->done, 1);
    return NULL;
}

static bool writableByKernel(void *d)
{
    const int z = open("/dev/zero", O_RDONLY);
    const uint8_t keep = *(volatile uint8_t *)d;
    // Past the interposers: fails on a protected page.
    const long r = syscall(SYS_read, z, d, 1);
    if (r == 1) *(volatile uint8_t *)d = keep;
    close(z);
    return r == 1;
}

static void testKernel(void)
{
    snprintf(path, sizeof(path), "%strack.%d.tmp", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp/", getpid());
    for (size_t i = 0; i < sizeof(pattern); ++i) pattern[i] = (uint8_t)(i * 7 + i / 251) | 1;
    int w = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0600);
    CHECK(w >= 0 && write(w, pattern, sizeof(pattern)) == (ssize_t)sizeof(pattern));
    close(w);
    watch(100 * PG, 4 * kCalls * PG);
    for (int call = 0; call < kCalls; ++call) {
        uint8_t *d = S + (100 + 4 * (size_t)call) * PG;
        const size_t n = call < kEntropy ? 2 * PG : kShort;
        quiet();
        CHECK(!writableByKernel(d));
        errno = 0;
        if (!kernelWrite(call, d, n)) { fprintf(stderr, "%s into a tracked page failed: %s\n", callName[call], strerror(errno)); exit(1); }
        if (call != kEntropy && call < kSysctl) CHECK(!memcmp(d, pattern, n));
        sync_();
        checkTwin();
        sync_();                            // The pin is gone: protected again.
        if (writableByKernel(d)) { fprintf(stderr, "%s left its range pinned\n", callName[call]); exit(1); }
    }
    printf("kernel writes: %d calls complete into protected pages and reach the twin\n", kCalls);

    // Collects while a call is blocked in the kernel.
    static const int blocking[] = {kRead, kReadv, kRecv, kRecvmsg, kFread};
    for (unsigned i = 0; i < 5; ++i) {
        uint8_t *d = S + (100 + 4 * (size_t)i) * PG;
        int s[2];
        CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, s));
        quiet();
        struct blocked b = {.call = blocking[i], .fd = s[1], .d = d, .n = 2048};
        pthread_t t;
        pthread_create(&t, 0, blockedRead, &b);
        usleep(20000);
        for (int k = 0; k < 24; ++k) sync_();
        CHECK(writableByKernel(d));
        CHECK(write(s[0], pattern, 2048) == 2048);
        pthread_join(t, 0);
        if (b.result != 2048) { fprintf(stderr, "blocked %s: %zd %s\n", callName[b.call], b.result, strerror(b.error)); exit(1); }
        sync_();
        checkTwin();
        sync_();
        CHECK(!writableByKernel(d));
        close(s[0]); close(s[1]);
    }
    // Explicit pins, and a range that stays pinned across collects.
    uint8_t *d = S + 100 * PG;
    quiet();
    RNTPin(d + 10, 2 * PG);
    for (int k = 0; k < 4; ++k) sync_();
    CHECK(writableByKernel(d + 2 * PG));
    RNTUnpin(d + 10, 2 * PG);
    quiet();
    CHECK(!writableByKernel(d + 2 * PG));
    RNTUnwatch(R, 100 * PG, 4 * kCalls * PG);
    memset(watched, 0, LEN);

    // RNTUnpin of a range a blocked read also holds takes only its own pin.
    watch(100 * PG, PG);
    {
        uint8_t *at = S + 100 * PG;
        int two[2];
        CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, two));
        quiet();
        struct blocked held = {.call = kRead, .fd = two[1], .d = at, .n = 2048};
        pthread_t reader;
        pthread_create(&reader, 0, blockedRead, &held);
        usleep(20000);
        RNTPin(at, 2048);
        RNTUnpin(at, 2048);
        RNTUnpin(at, 2048);         // One too many.
        for (int k = 0; k < 4; ++k) sync_();
        CHECK(write(two[0], pattern, 2048) == 2048);
        pthread_join(reader, 0);
        CHECK(held.result == 2048);
        sync_();
        checkTwin();
        close(two[0]); close(two[1]);
    }
    RNTUnwatch(R, 100 * PG, PG);
    memset(watched, 0, LEN);

    // A read under way when its block is first attached.
    uint8_t *block = mmap(0, 16 * PG, 3, MAP_ANON | MAP_SHARED, -1, 0);
    int s[2];
    CHECK(block != MAP_FAILED && !socketpair(AF_UNIX, SOCK_STREAM, 0, s));
    struct blocked b = {.call = kRead, .fd = s[1], .d = block + PG, .n = 4096};
    pthread_t t;
    pthread_create(&t, 0, blockedRead, &b);
    usleep(20000);
    RNTRegion *r = RNTAttach(block, 16 * PG);
    CHECK(r);
    RNTWatch(r, 0, 16 * PG);
    List *none = calloc(1, sizeof(*none));
    memset(watched, 1, 16 * PG);
    for (int k = 0; k < 4; ++k) { none->n = 0; RNTCollect(r, ++ticket, add, none); }
    CHECK(write(s[0], pattern, 4096) == 4096);
    pthread_join(t, 0);
    CHECK(b.result == 4096 && !memcmp(block + PG, pattern, 4096));
    none->n = 0;
    RNTCollect(r, ++ticket, add, none);
    bool covered = false;
    for (uint32_t i = 0; i < none->n; ++i)
        covered |= none->copy[i].dst - TWIN <= PG && none->copy[i].dst - TWIN + none->copy[i].length >= PG + 4096;
    CHECK(covered);
    complete();
    RNTDetach(r);
    munmap(block, 16 * PG);
    memset(watched, 0, LEN);
    free(none);
    close(s[0]); close(s[1]);
    puts("pins: blocked calls survive collects, also one begun before its block was attached");
}

// ---- stress ---------------------------------------------------------------

// Cells in the first half of the region, then a ring filled in 256 byte pieces
// and cells that the kernel writes. Nine writers follow Metal's rule: after a
// commit they leave those bytes alone until it completes.
enum { kWriters = 9, kActors = 11, kRingWriter = 9, kKernelWriter = 10, kCell = 1237, kPerEpoch = 512 };
#define CELLS (256 * PG)
#define NCELL ((int)(CELLS / kCell))
#define RING (300 * PG)
#define RINGLEN (96 * PG)
#define KERNEL (400 * PG)
#define KCELL 5000
#define NKCELL 8
static uint8_t *expected;       // What each writer committed.
typedef struct { uint32_t offset, length; } Range;
typedef struct { Range range[kPerEpoch]; int n; } Epoch;
static Epoch epochs[kActors][4];
static _Atomic long committed[kActors], completed[kActors], stores;
static _Atomic int stop, hold, parked;

static void note(Epoch *e, size_t offset, size_t length)
{
    CHECK(e->n < kPerEpoch);
    e->range[e->n++] = (Range){(uint32_t)offset, (uint32_t)length};
}

// One range, with one of several instruction mixes.
static void put(size_t off, size_t n, uint32_t seed)
{
    uint8_t tmp[kCell + 8];
    uint32_t s = seed | 1;
    // A third of the writes repeat few values: a byte returns to an old one.
    if (seed % 3 == 0) memset(tmp, (seed >> 4) & 1 ? 0 : 255, n);
    else for (size_t i = 0; i < n; i += 4) { const uint32_t v = rnd(&s); memcpy(tmp + i, &v, 4); }
    uint8_t *d = S + off;
    const int how = (seed >> 8) % 5;
    if (how == 0) memcpy(d, tmp, n);
    else if (how == 1) { memset(d, tmp[0], n); memset(tmp, tmp[0], n); }
    else if (how == 2) {
        size_t i = 0;
        for (; i + 32 <= n; i += 32) {
            const uint8x16x2_t q = {{vld1q_u8(tmp + i), vld1q_u8(tmp + i + 16)}};
            __asm__ volatile("stp %q0,%q1,[%2]" ::"w"(q.val[0]), "w"(q.val[1]), "r"(d + i) : "memory");
        }
        for (; i < n; ++i) *(volatile uint8_t *)(d + i) = tmp[i];
    } else if (how == 3) {
        size_t i = 0;
        for (; i + 8 <= n; i += 8) { uint64_t v; memcpy(&v, tmp + i, 8); __asm__ volatile("str %0,[%1]" ::"r"(v), "r"(d + i) : "memory"); }
        for (; i < n; ++i) *(volatile uint8_t *)(d + i) = tmp[i];
    } else for (size_t i = n; i--;) *(volatile uint8_t *)(d + i) = tmp[i];
    memcpy(expected + off, tmp, n);
    const size_t a = (off + 15) & ~(size_t)7;
    if (a + 24 <= off + n) {
        uint64_t e[3];
        memcpy(e, expected + a, 24);
        atomic_fetch_add((_Atomic uint64_t *)(S + a), 3);
        uint64_t v; uint32_t st;
        __asm__ volatile("1: ldxr %0,[%2]\n add %0,%0,#1\n stxr %w1,%0,[%2]\n cbnz %w1,1b" : "=&r"(v), "=&r"(st) : "r"(S + a + 8) : "memory");
        uint64_t old = e[2];
        atomic_compare_exchange_strong((_Atomic uint64_t *)(S + a + 16), &old, e[2] + 7);
        e[0] += 3; e[1] += 1; e[2] += 7;
        memcpy(expected + a, e, 24);
    }
    atomic_fetch_add_explicit(&stores, 1, memory_order_relaxed);
}

static void *writer(void *arg)
{
    const int w = (int)(intptr_t)arg;
    uint32_t s = 12345 + (uint32_t)w * 977;
    size_t ring = 0;
    const int file = w == kKernelWriter ? open(path, O_RDONLY) : -1;
    for (long e = 1; !atomic_load(&stop); ++e) {
        if (atomic_load(&hold)) {
            atomic_fetch_add(&parked, 1);
            while (atomic_load(&hold) && !atomic_load(&stop)) usleep(50);
            atomic_fetch_sub(&parked, 1);
        }
        while (atomic_load(&completed[w]) < e - 2) {
            if (atomic_load(&stop)) return NULL;
            usleep(20);
        }
        Epoch *epoch = &epochs[w][e & 3];
        epoch->n = 0;
        if (w == kRingWriter) {
            for (int i = 1 + (int)(rnd(&s) % 48); i--; ring = (ring + 256) % RINGLEN) {
                put(RING + ring, 256, rnd(&s));
                note(epoch, RING + ring, 256);
            }
            usleep(rnd(&s) % 100);
        } else if (w == kKernelWriter) {
            for (int i = 0; i < NKCELL / 2; ++i) {
                const size_t off = KERNEL + (size_t)(i * 2 + (e & 1)) * KCELL;
                const size_t from = rnd(&s) % (sizeof(pattern) - KCELL);
                CHECK(pread(file, S + off, KCELL, (off_t)from) == KCELL);
                memcpy(expected + off, pattern + from, KCELL);
                note(epoch, off, KCELL);
            }
            usleep(rnd(&s) % 400);
        } else {
            const int k = 1 + (int)(rnd(&s) % ((rnd(&s) & 7) ? 6 : 200));
            for (int i = 0; i < k; ++i) {
                // Mostly a few favourite cells, so that pages stay hot and cool again.
                const int per = NCELL / (kWriters * 2), pick = (int)(rnd(&s) % ((rnd(&s) & 3) ? 3 : per));
                const size_t off = (size_t)(pick * kWriters * 2 + (int)(e & 1) * kWriters + w) * kCell;
                put(off, kCell, rnd(&s));
                note(epoch, off, kCell);
            }
            if (!(rnd(&s) & 31)) usleep(rnd(&s) % 2000);
        }
        atomic_store(&committed[w], e);
    }
    return NULL;
}

typedef struct { List list; uint64_t ticket; long snap[kActors]; } Submission;
enum { kQueue = 4 };
static Submission queue[kQueue];
static _Atomic unsigned long submitted, executed;
static _Atomic long checkedRanges, badRanges;

static void *gpu(void *unused)
{
    (void)unused;
    uint32_t s = 99;
    while (!atomic_load(&stop) || atomic_load(&executed) < atomic_load(&submitted)) {
        if (atomic_load(&executed) == atomic_load(&submitted)) { usleep(20); continue; }
        Submission *q = &queue[atomic_load(&executed) % kQueue];
        if (rnd(&s) & 1) usleep(rnd(&s) % 300);
        gpuRun(q->list.copy, q->list.n);
        // Every byte this submission may read holds what was committed.
        for (int w = 0; w < kActors; ++w) {
            for (long e = atomic_load(&completed[w]) + 1; e <= q->snap[w]; ++e) {
                const Epoch *epoch = &epochs[w][e & 3];
                for (int i = 0; i < epoch->n; ++i) {
                    ++checkedRanges;
                    badRanges += !!memcmp(S + TWIN + epoch->range[i].offset, expected + epoch->range[i].offset,
                                          epoch->range[i].length);
                }
            }
            atomic_store(&completed[w], q->snap[w]);
        }
        RNTCompleted(q->ticket);
        atomic_fetch_add(&executed, 1);
    }
    return NULL;
}

static void submit(void)
{
    while (atomic_load(&submitted) - atomic_load(&executed) >= kQueue) usleep(10);
    Submission *q = &queue[atomic_load(&submitted) % kQueue];
    for (int w = 0; w < kActors; ++w) q->snap[w] = atomic_load(&committed[w]);
    collect(&q->list);
    q->ticket = ticket;
    atomic_fetch_add(&submitted, 1);
}

static void testStress(double seconds)
{
    // Several buffers: adjacent, overlapping, and gaps that stay unwatched.
    watch(0, 64 * PG + 100);
    watch(64 * PG + 100, 100 * PG);
    watch(30 * PG, 50 * PG);
    watch(164 * PG + 100, CELLS - 164 * PG - 100);
    watch(RING, RINGLEN);
    watch(KERNEL, NKCELL * KCELL);
    expected = calloc(1, LEN);
    memcpy(expected, S, LEN);
    atomic_store(&stop, 0);
    const RNTStats before = RNTReadStats();
    pthread_t th[kActors], g;
    pthread_create(&g, 0, gpu, 0);
    for (int w = 0; w < kActors; ++w) {
        atomic_store(&committed[w], 0);
        atomic_store(&completed[w], 0);
        pthread_create(&th[w], 0, writer, (void *)(intptr_t)w);
    }
    const uint64_t end = now() + (uint64_t)(seconds * 1e9);
    uint64_t quietAt = now() + 200000000;
    long collects = 0, quiets = 0;
    uint32_t s = 7;
    while (now() < end) {
        if (now() > quietAt) {
            atomic_store(&hold, 1);
            // Writers waiting for a completion need submissions to get parked.
            while (atomic_load(&parked) < kActors) { submit(); usleep(100); }
            // Gap bytes change too, and must never be reported.
            S[CELLS + PG]++;
            submit();
            while (atomic_load(&executed) < atomic_load(&submitted)) usleep(20);
            checkTwin();
            ++quiets;
            atomic_store(&hold, 0);
            while (atomic_load(&parked)) usleep(20);
            quietAt = now() + 200000000;
        }
        submit();
        ++collects;
        if (rnd(&s) & 1) usleep(rnd(&s) % 200);
    }
    atomic_store(&stop, 1);
    for (int w = 0; w < kActors; ++w) pthread_join(th[w], 0);
    pthread_join(g, 0);
    sync_();
    checkTwin();
    const RNTStats st = RNTReadStats();
    long total = 0;
    for (int w = 0; w < kActors; ++w) total += atomic_load(&committed[w]);
    printf("stress: %.0f s, %ld commits, %ld collects, %ld ranges stored, %ld committed ranges checked, %ld bad, "
           "%ld quiet points; faults %llu, pages %llu, hot compares %llu, %.1f MiB from the arena\n",
           seconds, total, collects, (long)stores, (long)checkedRanges, (long)badRanges, quiets,
           st.faults - before.faults, st.pages - before.pages, st.hot - before.hot,
           (double)(st.hotBytes - before.hotBytes) / (1 << 20));
    CHECK(!badRanges);
    CHECK(getenv("READY_NATIVE_TRACK") || st.hot - before.hot > 100);
    // Undo, so later tests start from nothing.
    RNTUnwatch(R, 0, 64 * PG + 100);
    RNTUnwatch(R, 64 * PG + 100, 100 * PG);
    RNTUnwatch(R, 30 * PG, 50 * PG);
    RNTUnwatch(R, 164 * PG + 100, CELLS - 164 * PG - 100);
    RNTUnwatch(R, RING, RINGLEN);
    RNTUnwatch(R, KERNEL, NKCELL * KCELL);
    memset(watched, 0, LEN);
    free(expected);
}

// ---- lifetimes, threads, processes ----------------------------------------

static uint8_t *churn;
static _Atomic int churnStop;
static void *churnWriter(void *arg)
{
    const size_t w = (size_t)arg;
    uint32_t s = (uint32_t)w * 31 + 5;
    while (!atomic_load(&churnStop)) churn[rnd(&s) % (64 * PG / 2) * 2 + w]++;
    return NULL;
}
static void ignore(void *c, RNTRun r) { (void)c; (void)r; }

static void testDetach(void)
{
    churn = mmap(0, 64 * PG, 3, MAP_ANON | MAP_SHARED, -1, 0);
    churnStop = 0;
    pthread_t t[2];
    for (size_t i = 0; i < 2; ++i) pthread_create(&t[i], 0, churnWriter, (void *)i);
    uint32_t s = 3;
    for (int i = 0; i < 400; ++i) {
        RNTRegion *r = RNTAttach(churn, 64 * PG);
        CHECK(r && !RNTAttach(churn + PG, PG));
        const size_t at = rnd(&s) % (32 * PG), n = 1 + rnd(&s) % (32 * PG);
        RNTWatch(r, at, n);
        for (int k = 0; k < 3; ++k) RNTCollect(r, ++ticket, ignore, 0);
        if (i & 1) RNTUnwatch(r, at, n);
        RNTCollect(r, ++ticket, ignore, 0);
        complete();
        if (i & 2) usleep(rnd(&s) % 100);
        RNTDetach(r);
        // A second block that goes away as soon as it is detached.
        uint8_t *gone = mmap(0, 4 * PG, 3, MAP_ANON | MAP_SHARED, -1, 0);
        RNTRegion *g = RNTAttach(gone, 4 * PG);
        CHECK(g);
        RNTWatch(g, 0, 4 * PG);
        RNTCollect(g, ++ticket, ignore, 0);
        gone[PG]++;
        RNTDetach(g);
        gone[2 * PG]++;
        munmap(gone, 4 * PG);
    }
    atomic_store(&churnStop, 1);
    for (int i = 0; i < 2; ++i) pthread_join(t[i], 0);
    munmap(churn, 64 * PG);
    puts("detach: 400 attach/detach cycles under two writers");
}

static dispatch_semaphore_t oldGo, oldDone;
static void *oldThread(void *unused)
{
    (void)unused;
    dispatch_semaphore_wait(oldGo, DISPATCH_TIME_FOREVER);
    S[200 * PG]++;
    dispatch_semaphore_signal(oldDone);
    return NULL;
}
static void *newThread(void *p) { (*(uint8_t *)p)++; return NULL; }
// A raw Mach thread: no thread data, no port of its own.
static _Atomic int rawDone;
static void rawStore(uint8_t *p)
{
    (*(volatile uint8_t *)p)++;
    atomic_store(&rawDone, 1);
    for (;;) __asm__ volatile("wfe");
}
static void rawThread(uint8_t *p)
{
    thread_act_t thread;
    OK(thread_create(mach_task_self(), &thread));
    void *stack = mmap(0, 4 * PG, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    arm_thread_state64_t state = {0};
    state.__x[0] = (uint64_t)p;
    arm_thread_state64_set_pc_fptr(state, &rawStore);
    arm_thread_state64_set_sp(state, (uint8_t *)stack + 4 * PG - 64);
    atomic_store(&rawDone, 0);
    OK(thread_set_state(thread, ARM_THREAD_STATE64, (thread_state_t)&state, ARM_THREAD_STATE64_COUNT));
    OK(thread_resume(thread));
    for (int i = 0; i < 2000 && !atomic_load(&rawDone); ++i) usleep(1000);
    CHECK(atomic_load(&rawDone));
    OK(thread_terminate(thread));
    mach_port_deallocate(mach_task_self(), thread);
    munmap(stack, 4 * PG);
}

// A runtime with a handler of its own, per thread, from before the tracker.
static mach_port_t ownPort;
static _Atomic int ownDelivered;
static uint8_t *guard;
typedef struct {
    mach_msg_header_t h;
    mach_msg_body_t body;
    mach_msg_port_descriptor_t thread, task;
    NDR_record_t ndr;
    exception_type_t exception;
    mach_msg_type_number_t codes;
    int64_t code[2];
    char trailer[64];
} __attribute__((packed, aligned(4))) Raised;
static void *ownServer(void *unused)
{
    (void)unused;
    for (;;) {
        Raised in;
        if (mach_msg(&in.h, MACH_RCV_MSG, 0, sizeof(in), ownPort, 0, 0)) continue;
        atomic_fetch_add(&ownDelivered, 1);
        const bool its = (uintptr_t)in.code[1] - (uintptr_t)guard < PG;    // Else it declines.
        if (its) mprotect(guard, PG, PROT_READ | PROT_WRITE);
        struct { mach_msg_header_t h; NDR_record_t ndr; kern_return_t result; } out = {
            .h = {.msgh_bits = MACH_MSGH_BITS(MACH_MSGH_BITS_REMOTE(in.h.msgh_bits), 0), .msgh_size = sizeof(out),
                  .msgh_remote_port = in.h.msgh_remote_port, .msgh_id = in.h.msgh_id + 100},
            .ndr = NDR_record, .result = its ? KERN_SUCCESS : KERN_FAILURE};
        mach_msg(&out.h, MACH_SEND_MSG, sizeof(out), 0, 0, 0, 0);
    }
    return NULL;
}
static void ownPorts(bool taskWide)
{
    OK(mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &ownPort));
    OK(mach_port_insert_right(mach_task_self(), ownPort, ownPort, MACH_MSG_TYPE_MAKE_SEND));
    pthread_t t;
    CHECK(!pthread_create(&t, 0, ownServer, 0));
    const exception_behavior_t behavior = (exception_behavior_t)(EXCEPTION_DEFAULT | MACH_EXCEPTION_CODES);
    if (taskWide)
        OK(task_set_exception_ports(mach_task_self(), EXC_MASK_BAD_ACCESS, ownPort, behavior, THREAD_STATE_NONE));
    else
        OK(thread_set_exception_ports(mach_thread_self(), EXC_MASK_BAD_ACCESS, ownPort, behavior, THREAD_STATE_NONE));
}

static void *bareThread(void *p)
{
    // As a thread the hook never saw, with the task port replaced as well: the
    // signal handler has to take it.
    thread_set_exception_ports(mach_thread_self(), EXC_MASK_BAD_ACCESS, MACH_PORT_NULL,
                               EXCEPTION_DEFAULT | MACH_EXCEPTION_CODES, THREAD_STATE_NONE);
    (*(uint8_t *)p)++;
    return NULL;
}
static volatile sig_atomic_t foreign;
static void gameHandler(int sig, siginfo_t *i, void *u)
{
    (void)sig; (void)u;
    ++foreign;
    mprotect((void *)((uintptr_t)i->si_addr & ~(PG - 1)), PG, 3);
}

static void expectDirty(size_t page)
{
    sync_();
    CHECK(list.n >= 1 && list.copy[0].dst == TWIN + page * PG);
}

static int spawn(const char *mode, const char *track)
{
    char self[1024], env[64];
    uint32_t size = sizeof(self);
    CHECK(!_NSGetExecutablePath(self, &size));
    char *argv[] = {self, (char *)mode, NULL};
    snprintf(env, sizeof(env), "READY_NATIVE_TRACK=%s", track ? track : "");
    char *envp[256];
    int n = 0;
    for (char **e = environ; *e && n < 253; ++e)
        if (strncmp(*e, "READY_NATIVE_TRACK=", 19)) envp[n++] = *e;
    if (track) envp[n++] = env;
    envp[n] = NULL;
    pid_t pid;
    CHECK(!posix_spawn(&pid, self, NULL, NULL, argv, envp));
    int status;
    CHECK(waitpid(pid, &status, 0) == pid);
    return status;
}

static void testThreads(pthread_t old)
{
    watch(200 * PG, 8 * PG);
    quiet();
    dispatch_semaphore_signal(oldGo);
    dispatch_semaphore_wait(oldDone, DISPATCH_TIME_FOREVER);
    pthread_join(old, 0);
    expectDirty(200);
    dispatch_sync(dispatch_get_global_queue(0, 0), ^{ S[201 * PG]++; });
    dispatch_group_t group = dispatch_group_create();
    dispatch_group_async(group, dispatch_get_global_queue(0, 0), ^{ S[202 * PG]++; });
    dispatch_group_wait(group, DISPATCH_TIME_FOREVER);
    sync_();
    pthread_t t;
    pthread_create(&t, 0, newThread, S + 203 * PG);
    pthread_join(t, 0);
    expectDirty(203);
    exception_mask_t mask;
    mach_msg_type_number_t ports = 1;
    mach_port_t port;
    exception_behavior_t behavior;
    thread_state_flavor_t flavor;
    OK(task_get_exception_ports(mach_task_self(), EXC_MASK_BAD_ACCESS, &mask, &ports, &port, &behavior, &flavor));
    OK(task_set_exception_ports(mach_task_self(), EXC_MASK_BAD_ACCESS, MACH_PORT_NULL,
                                (exception_behavior_t)(EXCEPTION_DEFAULT | MACH_EXCEPTION_CODES), THREAD_STATE_NONE));
    pthread_create(&t, 0, bareThread, S + 204 * PG);
    pthread_join(t, 0);
    expectDirty(204);
    OK(task_set_exception_ports(mach_task_self(), EXC_MASK_BAD_ACCESS, port, behavior, flavor));
    rawThread(S + 207 * PG);
    expectDirty(207);
    // A handler the game installs afterwards never sees tracked pages.
    struct sigaction mine = {.sa_sigaction = gameHandler, .sa_flags = SA_SIGINFO}, previous;
    sigemptyset(&mine.sa_mask);
    sigaction(SIGBUS, &mine, &previous);
    S[205 * PG]++;
    expectDirty(205);
    CHECK(!foreign);
    uint8_t *own = mmap(0, PG, PROT_READ, MAP_ANON | MAP_PRIVATE, -1, 0);
    *(volatile uint8_t *)own = 1;
    CHECK(foreign == 1);
    sigaction(SIGBUS, &previous, NULL);

    // fork while writers fault and reads are pinned.
    churn = S + 206 * PG;
    churnStop = 0;
    pthread_t w;
    memset(watched + 206 * PG, 1, 2 * PG);
    RNTWatch(R, 206 * PG, 2 * PG);
    uint8_t *heap = mmap(0, 64 * PG, 3, MAP_ANON | MAP_SHARED, -1, 0);
    uint8_t *keep = churn;
    churn = heap;
    pthread_create(&w, 0, churnWriter, (void *)0);
    RNTRegion *h = RNTAttach(heap, 64 * PG);
    CHECK(h);
    RNTWatch(h, 0, 64 * PG);
    for (int i = 0; i < 40; ++i) {
        RNTCollect(h, ++ticket, ignore, 0);
        const pid_t pid = fork();
        if (!pid) {
            alarm(5);
            char c;
            const int z = open("/dev/zero", O_RDONLY);
            if (read(z, &c, 1) != 1) _exit(1);
            // A child can start over.
            if (i == 0) {
                uint8_t *m = mmap(0, PG, 3, MAP_ANON | MAP_PRIVATE, -1, 0);
                if (!RNTStart()) _exit(2);
                RNTRegion *r = RNTAttach(m, PG);
                if (!r) _exit(3);
                RNTWatch(r, 0, PG);
                RNTCollect(r, 1, ignore, 0);
                m[0] = 1;
                if (RNTReadStats().lost) _exit(4);
            }
            _exit(0);
        }
        int status;
        CHECK(pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status));
    }
    pid_t pid;
    char *argv[] = {(char *)"true", NULL};
    int status;
    CHECK(!posix_spawn(&pid, "/usr/bin/true", NULL, NULL, argv, environ) && waitpid(pid, &status, 0) == pid && !status);
    atomic_store(&churnStop, 1);
    pthread_join(w, 0);
    RNTDetach(h);
    munmap(heap, 64 * PG);
    churn = keep;
    RNTUnwatch(R, 200 * PG, 8 * PG);
    RNTUnwatch(R, 206 * PG, 2 * PG);
    memset(watched, 0, LEN);
    puts("threads: earlier, GCD, later, portless and raw Mach threads tracked; fork and exec did not block");
}

// A fault that is not ours must reach whoever handled it before.
static int chainChild(const char *mode)
{
    alarm(10);
    uint8_t *own = mmap(0, PG, PROT_READ, MAP_ANON | MAP_PRIVATE, -1, 0);
    if (!strcmp(mode, "chain")) {
        struct sigaction mine = {.sa_sigaction = gameHandler, .sa_flags = SA_SIGINFO};
        sigemptyset(&mine.sa_mask);
        sigaction(SIGBUS, &mine, NULL);
    }
    // The game's own ports, set before the tracker starts, still get their faults.
    if (!strcmp(mode, "port") || !strcmp(mode, "taskport")) {
        guard = own;
        ownPorts(!strcmp(mode, "taskport"));
        struct sigaction mine = {.sa_sigaction = gameHandler, .sa_flags = SA_SIGINFO};
        sigemptyset(&mine.sa_mask);
        sigaction(SIGBUS, &mine, NULL);
        CHECK(RNTStart());
        *(volatile uint8_t *)own = 1;
        // And this thread's tracked pages still come to the tracker.
        uint8_t *tracked = mmap(0, PG, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
        RNTRegion *r = RNTAttach(tracked, PG);
        CHECK(r);
        RNTWatch(r, 0, PG);
        RNTCollect(r, 1, ignore, 0);
        const uint64_t before = RNTReadStats().faults;
        *(volatile uint8_t *)tracked = 1;
        CHECK(atomic_load(&ownDelivered) == 1 && !foreign && RNTReadStats().faults == before + 1);
        // What its handler declines still reaches the signal handler behind it.
        uint8_t *other = mmap(0, PG, PROT_READ, MAP_ANON | MAP_PRIVATE, -1, 0);
        *(volatile uint8_t *)other = 1;
        return atomic_load(&ownDelivered) == 2 && foreign == 1 ? 0 : 1;
    }
    CHECK(RNTStart());
    if (!strcmp(mode, "align")) {
        RNTRegion *r = RNTAttach(own, PG);
        CHECK(r);
        mprotect(own, PG, PROT_READ | PROT_WRITE);
        RNTWatch(r, 0, PG);
        RNTCollect(r, 1, ignore, 0);
        uint64_t v;
        __asm__ volatile("ldaxr %0,[%1]" : "=r"(v) : "r"(own + 12) : "memory");   // Across 16 bytes.
        return 1;
    }
    *(volatile uint8_t *)own = 1;
    return !strcmp(mode, "chain") && foreign == 1 ? 0 : 1;
}

// Verify and all modes, and the deliberately broken order.
static void breakInCallback(void *context, RNTRun run)
{
    // A store between the report and the protection: nothing will see it.
    if (RNTTestBreakOrder) ((uint8_t *)context)[run.offset + 8]++;
}

static int modeChild(const char *mode)
{
    alarm(60);
    shareStart(SHARED);
    CHECK(RNTStart());
    R = RNTAttach(S, LEN);
    CHECK(R);
    if (!strcmp(mode, "broken")) {
        RNTWatch(R, 0, PG);
        RNTTestBreakOrder = 1;
        RNTCollect(R, 1, breakInCallback, S);
        fputs("the lost write was not noticed\n", stderr);
        return 0;
    }
    snprintf(path, sizeof(path), "%strack.%d.tmp", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp/", getpid());
    for (size_t i = 0; i < sizeof(pattern); ++i) pattern[i] = (uint8_t)(i * 7 + i / 251) | 1;
    int w = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0600);
    CHECK(w >= 0 && write(w, pattern, sizeof(pattern)) == (ssize_t)sizeof(pattern));
    close(w);
    RNTArena(S + ARENA, kSlots * PG);
    testStress(2);
    CHECK(!RNTReadStats().lost);
    if (!strcmp(getenv("READY_NATIVE_TRACK"), "all")) CHECK(!RNTReadStats().faults && !RNTReadStats().protects);
    unlink(path);
    return 0;
}

// ---- measurements ---------------------------------------------------------

static int compare(const void *a, const void *b)
{
    const uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}
static void summary(const char *label, uint64_t *v, size_t n)
{
    qsort(v, n, sizeof(*v), compare);
    printf("%-46s median %9.2f us  p99 %9.2f us\n", label, v[n / 2] / 1e3, v[n * 99 / 100] / 1e3);
}
static double cpuSeconds(void)
{
    struct rusage u;
    getrusage(RUSAGE_SELF, &u);
    return u.ru_utime.tv_sec + u.ru_stime.tv_sec + (u.ru_utime.tv_usec + u.ru_stime.tv_usec) / 1e6;
}

#define BIG ((size_t)512 << 20)
#define BIGPAGES (BIG / PG)
static uint64_t bytes;
static void count(void *c, RNTRun run) { (void)c; bytes += run.length; }

struct faulter { uint8_t *base; size_t first, step, pages; uint64_t *sample; dispatch_semaphore_t go; };
static void *faulter(void *p)
{
    struct faulter *f = p;
    dispatch_semaphore_wait(f->go, DISPATCH_TIME_FOREVER);
    for (size_t i = 0; i < f->pages; ++i) {
        const uint64_t t = now();
        *(volatile uint8_t *)(f->base + (f->first + i * f->step) * PG + 64) = 1;
        f->sample[i] = now() - t;
    }
    return NULL;
}

static _Atomic int ringStop;
static _Atomic uint64_t ringAllowed;    // Pieces of 256 bytes.
static unsigned rings;                  // Filled side by side, a piece each.
static void *ringWriter(void *p)
{
    uint8_t *base = p;
    uint64_t at = 0;
    while (!atomic_load(&ringStop)) {
        const uint64_t until = atomic_load(&ringAllowed);
        if (at == until) { usleep(50); continue; }
        for (; at < until; ++at)
            memset(base + at % rings * (BIG / rings) + at / rings * 256 % (BIG / rings), (int)at | 1, 256);
    }
    return NULL;
}

// 170 pages a frame, 30 collects a frame, 60 frames a second.
static double load(uint8_t *base, RNTRegion *r, double seconds)
{
    enum { kPieces = 170 * 64 / 30 };
    ringStop = 0;
    ringAllowed = 0;
    pthread_t t;
    pthread_create(&t, 0, ringWriter, base);
    const double cpu = cpuSeconds();
    const uint64_t start = now();
    for (uint64_t i = 1; i <= (uint64_t)(seconds * 1800); ++i) {
        atomic_fetch_add(&ringAllowed, kPieces);
        const uint64_t due = start + i * 1000000000 / 1800;
        while (now() < due) usleep((useconds_t)((due - now()) / 1000));
        if (r) {
            RNTCollect(r, ++ticket, count, 0);
            RNTCompleted(ticket > 60 ? ticket - 60 : 0);   // Two frames behind.
        }
    }
    const double used = (cpuSeconds() - cpu) / seconds;
    ringStop = 1;
    pthread_join(t, 0);
    return used;
}

static int bench(void)
{
    alarm(120);
    shareStart(BIG + 512 * PG);
    uint8_t *base = S;
    memset(base, 1, BIG);
    char c;
    // Interposers, on memory that is not tracked.
    const int z = open("/dev/zero", O_RDONLY);
    for (int pass = 0; pass < 3; ++pass) {
        if (pass == 1) CHECK(RNTStart());
        RNTRegion *r = pass == 2 ? RNTAttach(base, BIG) : NULL;
        uint64_t a = now();
        for (int i = 0; i < 1000000; ++i) CHECK(read(z, &c, 0) == 0);
        const double empty = (now() - a) / 1e6;
        a = now();
        for (int i = 0; i < 1000000; ++i) CHECK(read(z, &c, 1) == 1);
        printf("1-byte read, %-32s %6.1f ns (0 bytes, not pinned: %.1f)\n",
               pass == 0 ? "tracking never started:" : pass == 1 ? "started, nothing attached:" : "started, 512 MiB attached:",
               (now() - a) / 1e6, empty);
        if (r) RNTDetach(r);
    }
    RNTRegion *r = RNTAttach(base, BIG);
    CHECK(r);
    RNTWatch(r, 0, BIG);
    uint64_t a = now();
    RNTCollect(r, ++ticket, count, 0);
    printf("first collect, 512 MiB watched and changed:    %.2f ms\n", (now() - a) / 1e6);

    static uint64_t v[BIGPAGES];
    uint32_t s = 11;
    static const int changed[] = {0, 10, 100, 1000};
    for (int layout = 0; layout < 2; ++layout)
        for (int k = 0; k < 4; ++k) {
            const int n = changed[k], rounds = n == 1000 ? 60 : 300;
            if (layout && !n) continue;
            for (int i = 0; i < rounds; ++i) {
                const size_t first = rnd(&s) % (BIGPAGES - 1024);
                for (int j = 0; j < n; ++j) base[(layout ? first + (size_t)j : rnd(&s) % BIGPAGES) * PG]++;
                const uint64_t t = now();
                RNTCollect(r, ++ticket, count, 0);
                v[i] = now() - t;
            }
            char label[64];
            snprintf(label, sizeof(label), "collect, %4d changed pages %s", n, !n ? "" : layout ? "in a row" : "scattered");
            summary(label, v, (size_t)rounds);
        }

    // Faults.
    for (int threads = 1; threads <= 9; threads += 8) {
        const size_t each = 1024;
        uint64_t *sample = malloc(8 * each * (size_t)threads * sizeof(*sample));
        size_t got = 0;
        uint64_t wall = 0;
        for (int round = 0; round < 8; ++round) {
            struct faulter f[9];
            pthread_t t[9];
            dispatch_semaphore_t go = dispatch_semaphore_create(0);
            for (int i = 0; i < threads; ++i) {
                f[i] = (struct faulter){base, (size_t)i, (size_t)threads, each, sample + got, go};
                got += each;
                pthread_create(&t[i], 0, faulter, &f[i]);
            }
            usleep(2000);
            a = now();
            for (int i = 0; i < threads; ++i) dispatch_semaphore_signal(go);
            for (int i = 0; i < threads; ++i) pthread_join(t[i], 0);
            wall += now() - a;
            RNTCollect(r, ++ticket, count, 0);
        }
        char label[64];
        snprintf(label, sizeof(label), "first store to a protected page, %d thread%s", threads, threads > 1 ? "s" : "");
        summary(label, sample, got);
        printf("    %.0f faults/ms in all\n", got / (wall / 1e6));
        free(sample);
    }

    // Hot pages.
    RNTArena(base + BIG, 512 * PG);
    for (int i = 0; i < 4; ++i) {
        for (size_t p = 0; p < 170; ++p) base[p * PG]++;
        RNTCollect(r, ++ticket, count, 0);
    }
    for (int what = 0; what < 2; ++what) {
        RNTStats before = RNTReadStats();
        const int rounds = what ? 300 : 12;     // Unchanged pages cool after 16.
        for (int i = 0; i < rounds; ++i) {
            if (what) for (size_t p = 0; p < 170; ++p) base[p * PG + 256 * (rnd(&s) % 64)]++;
            const uint64_t t = now();
            RNTCollect(r, ++ticket, count, 0);
            v[i] = now() - t;
            complete();
        }
        const uint64_t compares = RNTReadStats().hot - before.hot;
        char label[64];
        snprintf(label, sizeof(label), "collect, 170 hot pages, %s", what ? "256 B changed in each" : "unchanged");
        summary(label, v, (size_t)rounds);
        printf("    per hot page %.2f us (%llu compares)\n", v[rounds / 2] / 1e3 / 170, compares);
    }
    RNTDetach(r);

    // The synthetic frame load: CPU of the whole process, the writer included.
    // One ring fills a page within a collect; 32 side by side take six each.
    static uint8_t *eat;
    eat = mmap(0, 512 * PG, 3, MAP_ANON | MAP_PRIVATE, -1, 0);
    for (rings = 1; rings <= 32; rings *= 32) {
        const double plain = load(base, NULL, 3);
        printf("load, %2u ring(s), writer and pacing alone:      %.1f %% of a core\n", rings, plain * 100);
        for (int arena = 1; arena >= 0; --arena) {
            r = RNTAttach(base, BIG);
            CHECK(r);
            RNTWatch(r, 0, BIG);
            RNTCollect(r, ++ticket, count, 0);
            complete();
            // Without an arena: another block's hot pages take every slot.
            RNTRegion *e = NULL;
            if (!arena) {
                e = RNTAttach(eat, 512 * PG);
                CHECK(e);
                RNTWatch(e, 0, 512 * PG);
                for (int i = 0; i < 4; ++i) {
                    for (size_t p = 0; p < 512; ++p) eat[p * PG]++;
                    RNTCollect(e, ++ticket, count, 0);
                    complete();
                }
            }
            const RNTStats before = RNTReadStats();
            bytes = 0;
            const double used = load(base, r, 3);
            const RNTStats st = RNTReadStats();
            printf("  %-26s %.1f %%, tracking adds %.1f %%; per frame: %.0f faults, %.0f pages reported, "
                   "%.0f hot compares, %.2f MiB reported\n", arena ? "with arena:" : "without free arena slots:",
                   used * 100, (used - plain) * 100, (st.faults - before.faults) / 180.0,
                   (st.pages - before.pages) / 180.0, (st.hot - before.hot) / 180.0, bytes / 180.0 / (1 << 20));
            RNTDetach(r);
            if (e) RNTDetach(e);
        }
    }
    return 0;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    // Injected as the shim is, so that calls inside the system libraries are seen too.
    if (!getenv("DYLD_INSERT_LIBRARIES")) {
        char self[1024], library[1100];
        uint32_t size = sizeof(self);
        CHECK(!_NSGetExecutablePath(self, &size));
        snprintf(library, sizeof(library), "%.*s/libReadyTrack.dylib", (int)(strrchr(self, '/') - self), self);
        setenv("DYLD_INSERT_LIBRARIES", library, 1);
        execv(self, argv);
        CHECK(!"exec");
    }
    unsetenv("DYLD_INSERT_LIBRARIES");  // System programs are another architecture.
    const char *mode = argc > 1 ? argv[1] : "";
    if (!strcmp(mode, "chain") || !strcmp(mode, "crash") || !strcmp(mode, "align") ||
        !strcmp(mode, "port") || !strcmp(mode, "taskport")) return chainChild(mode);
    if (!strcmp(mode, "broken") || !strcmp(mode, "verify") || !strcmp(mode, "all")) return modeChild(mode);
    if (!strcmp(mode, "bench")) return bench();
    const double seconds = argc > 1 ? atof(mode) : 6;
    alarm((unsigned)seconds + 90);
    unsetenv("READY_NATIVE_TRACK");
    const uint64_t began = now();
    shareStart(SHARED);
    oldGo = dispatch_semaphore_create(0);
    oldDone = dispatch_semaphore_create(0);
    pthread_t old;
    pthread_create(&old, 0, oldThread, 0);
    CHECK(!RNTAttach(S, LEN));
    CHECK(RNTStart() && RNTStart());
    RNTArena(S + ARENA, kSlots * PG);
    R = RNTAttach(S, LEN);
    CHECK(R);
    testThreads(old);
    testBasics();
    testHot();
    testExternal();
    testKernel();
    testDetach();
    testStress(seconds);
    unlink(path);
    int status = spawn("chain", NULL);
    CHECK(WIFEXITED(status) && !WEXITSTATUS(status));
    status = spawn("crash", NULL);
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGBUS);
    for (int i = 0; i < 2; ++i) {
        status = spawn(i ? "taskport" : "port", NULL);
        CHECK(WIFEXITED(status) && !WEXITSTATUS(status));
    }
    status = spawn("align", NULL);
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGBUS);
    puts("foreign faults reach the earlier handler, or end the process as before");
    status = spawn("verify", "verify");
    CHECK(WIFEXITED(status) && !WEXITSTATUS(status));
    status = spawn("broken", "verify");
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);
    puts("verify mode passes the right order and catches the broken one");
    status = spawn("all", "all");
    CHECK(WIFEXITED(status) && !WEXITSTATUS(status));
    printf("Page tracking tests passed in %.1f s\n", (now() - began) / 1e9);
    return 0;
}

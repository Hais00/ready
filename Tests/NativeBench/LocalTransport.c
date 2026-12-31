// SPDX-License-Identifier: GPL-3.0-only
// The client against a fake renderer of its own process: its queue, its threads and
// its events, without a GPU. The client holds one session per process, so every
// scenario runs in a child of its own. Link with ReadyNativeTransport, Share and
// Track; with -fsanitize=thread the same scenarios look for races.
#include "ReadyNativeLocal.h"
#include "ReadyNativeShare.h"
#include "ReadyNativeTransport.h"
#include <crt_externs.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "LocalTransport.c:%d: %s (%s)\n", __LINE__, #x, RNMError()); \
    fflush(NULL); _exit(1); } } while (0)
#define AWAIT(x) do { for (unsigned n_ = 0; !(x); ++n_) { CHECK(n_ < 50000); usleep(100); } } while (0)

enum { kThreads = 6, kEach = 62 * 32, kBlock = 1 << 20, kFreed = 40 };
#define CAPS (UINT64_C(0x524e4d0000000000) | 2 | 4 | 8 | 32 | 64)

// ---- A buffer that is lent ----

typedef struct { _Atomic unsigned back; size_t length; uint8_t bytes[]; } Owner;
static _Atomic unsigned lentOut;
static Owner *owner(size_t length, uint8_t fill)
{
    Owner *made = calloc(1, sizeof(*made) + length);
    made->length = length;
    memset(made->bytes, fill, length);
    return made;
}
static void giveBack(void *context)
{
    Owner *mine = context;
    CHECK(atomic_fetch_add(&mine->back, 1) == 0);
    // Whoever holds it now may write it: the renderer must be done.
    memset(mine->bytes, 0xdd, mine->length);
    atomic_fetch_sub(&lentOut, 1);
    free(mine);
}
static RNMLocalPiece lend(Owner *mine)
{
    atomic_fetch_add(&lentOut, 1);
    return (RNMLocalPiece){mine->bytes, mine->length, giveBack, mine};
}

// ---- The fake renderer ----

typedef struct Job {
    struct Job *next;
    uint32_t op;
    uint64_t args[8];
    RNMLocalPiece pieces[2];
} Job;
static struct {
    pthread_mutex_t lock;
    pthread_cond_t changed;
    Job *first, **last;
    pthread_t thread;
    bool ending, closed;
    // What to do, and what was seen.
    uint64_t caps, route;
    size_t infoLength;
    _Atomic bool refuse, hold, askHeld;
    _Atomic unsigned asks[80], posts[80], held;
    uint64_t serial, ticket;
    uint8_t *block;
    uint64_t share;
} fake = {.lock = PTHREAD_MUTEX_INITIALIZER, .changed = PTHREAD_COND_INITIALIZER, .last = &fake.first,
          .caps = CAPS, .infoLength = 280};
static const RNMLocalEvents *tell;

static void drop(Job *job)
{
    for (unsigned i = 0; i < 2; ++i)
        if (job->pieces[i].release) job->pieces[i].release(job->pieces[i].owner);
        else free((void *)job->pieces[i].bytes);
    free(job);
}

static void run(Job *job)
{
    const uint64_t *a = job->args;
    if (job->op == 12) {
        // Numbered in the order of the posts, whoever posted.
        CHECK(a[1] == 2 && a[2] == fake.serial + 1);
        fake.serial = a[2];
        const RNMLocalPiece *records = job->pieces, *data = job->pieces + 1;
        CHECK(records->length == a[0] * sizeof(RNMCommand));
        const uint8_t fill = data->length ? ((const uint8_t *)data->bytes)[0] : 0;
        for (size_t i = 0; i < data->length; ++i) CHECK(((const uint8_t *)data->bytes)[i] == fill);
        CHECK(((const RNMCommand *)records->bytes)[0].op == RNMBeginBlit);
        // As over the GPU: the bytes go back first, the outcome comes later.
        const char *failure = fill == 0xee ? "the work failed" : NULL;
        const uint64_t serial = a[2];
        drop(job);
        tell->completed(tell->context, serial, failure, serial * 10);
        return;
    }
    if (job->op == 65) {
        CHECK(a[3] == fake.ticket + 1);
        fake.ticket = a[3];
        if (a[0] == 404) tell->packet(tell->context, a[3], NULL, 0, 0, "no such texture");
        else {
            uint8_t *bytes = malloc(64);
            memset(bytes, (int)a[3], 64);
            tell->packet(tell->context, a[3], bytes, 64, a[3], NULL);
        }
    } else if (job->op == 11 && a[0] == 7) {
        tell->unshared(tell->context, fake.share);
        // Only now the pages may be used for something else.
        CHECK(!mprotect(fake.block, kBlock, PROT_READ | PROT_WRITE));
        fake.block[0] = 1;
    } else if (job->op == 67) {
        tell->written(tell->context, a[0], 256, 512);
    }
    drop(job);
}

static void *work(void *unused)
{
    (void)unused;
    pthread_mutex_lock(&fake.lock);
    for (;;) {
        while ((!fake.first || atomic_load(&fake.hold)) && !fake.ending) pthread_cond_wait(&fake.changed, &fake.lock);
        Job *job = fake.first;
        if (!job || atomic_load(&fake.hold)) break;
        if (!(fake.first = job->next)) fake.last = &fake.first;
        pthread_mutex_unlock(&fake.lock);
        run(job);
        pthread_mutex_lock(&fake.lock);
    }
    pthread_mutex_unlock(&fake.lock);
    return NULL;
}

static int post(void *session, uint32_t op, const uint64_t args[8], const RNMLocalPiece pieces[2], char *message)
{
    CHECK(session == &fake && op < 80);
    Job *job = calloc(1, sizeof(*job));
    *job = (Job){.op = op, .pieces = {pieces[0], pieces[1]}};
    memcpy(job->args, args, sizeof(job->args));
    for (unsigned i = 0; i < 2; ++i) {
        if (pieces[i].release) continue;
        void *copy = pieces[i].length ? malloc(pieces[i].length) : NULL;
        if (copy) memcpy(copy, pieces[i].bytes, pieces[i].length);
        job->pieces[i].bytes = copy;
    }
    pthread_mutex_lock(&fake.lock);
    const bool taken = !fake.closed && !atomic_load(&fake.refuse);
    if (taken) {
        atomic_fetch_add(&fake.posts[op], 1);
        *fake.last = job;
        fake.last = &job->next;
        pthread_cond_signal(&fake.changed);
    }
    pthread_mutex_unlock(&fake.lock);
    if (taken) return 0;
    snprintf(message, RNMLocalMessage, "refused by the renderer");
    drop(job);
    return 1;
}

static int ask(void *session, uint32_t op, const uint64_t args[8], const RNMLocalPiece pieces[2], void *output,
               size_t capacity, uint64_t *value, size_t *written, char *message)
{
    CHECK(session == &fake && op < 80 && value && written && message && !*written);
    CHECK(!pieces[0].release && !pieces[1].release);
    atomic_fetch_add(&fake.asks[op], 1);
    uint64_t words[5] = {0};
    size_t count = 0;
    switch (op) {
    case 1:
        CHECK(capacity == 280);
        memset(output, 0, capacity);
        memcpy((char *)output + 24, "Local fixture", 13);
        *value = fake.caps;
        *written = fake.infoLength;
        return 0;
    case 16: *value = fake.route; return 0;
    case 3:
        if (args[0] == 666) {
            snprintf(message, RNMLocalMessage, "no buffer of that size");
            return 1;
        }
        *value = 7;
        words[0] = fake.share = 3;
        words[1] = 4096;
        words[2] = 0xabc000;
        count = 3;
        tell->shared(tell->context, fake.share, fake.block, kBlock);
        break;
    case 9:
        // The name follows whatever else belongs to the request.
        CHECK(pieces[0].length == 6 && !memcmp(pieces[0].bytes, "kernel", 6) && args[0] == 5);
        *value = 21;
        words[0] = (UINT64_C(1024) << 32) | 32;
        words[1] = 0x80000004;
        count = 2;
        break;
    case 5:
        atomic_fetch_add(&fake.held, 1);
        while (atomic_load(&fake.askHeld)) usleep(100);
        memset(output, 0x5a, capacity);
        *written = capacity;
        return 0;
    case 13: *written = 0; return 0;
    default: CHECK(!"unexpected request");
    }
    CHECK(count * sizeof(*words) == capacity);
    memcpy(output, words, capacity);
    *written = capacity;
    return 0;
}

static void totals(void *session, RNMLocalTotals *out)
{
    CHECK(session == &fake);
    *out = (RNMLocalTotals){.submitted = fake.serial};
}

static const RNMLocalRenderer renderer = {&fake, ask, post, totals};

// ---- The frontend's handlers ----

static struct {
    _Atomic uint64_t completed, failed, packets, refusedPackets, closed, unshared, written;
    _Atomic uint64_t lastSerial, lastTicket;
} seen;
static void onCompleted(void *context, uint64_t serial, const char *error, uint64_t ns)
{
    CHECK(context == &seen && serial == atomic_load(&seen.lastSerial) + 1);
    atomic_store(&seen.lastSerial, serial);
    if (error) atomic_fetch_add(&seen.failed, 1);
    else {
        CHECK(ns == serial * 10);
        atomic_fetch_add(&seen.completed, 1);
    }
    // An event may not turn to the renderer it comes from. Only the release of what
    // it lets go of is not lost.
    CHECK(!RNMSubmitAsync(&(RNMCommand){.op = RNMBeginBlit}, 1, NULL, 0));
    if (serial <= kFreed) RNMRelease(100 + serial);
}
static void onPacket(void *context, uint64_t ticket, void *bytes, size_t length, uint64_t ns, const char *error)
{
    CHECK(context == &seen && ticket == atomic_load(&seen.lastTicket) + 1);
    atomic_store(&seen.lastTicket, ticket);
    if (error) {
        CHECK(!bytes && !length);
        atomic_fetch_add(&seen.refusedPackets, 1);
        return;
    }
    CHECK(length == 64 && ns == ticket && ((uint8_t *)bytes)[63] == (uint8_t)ticket);
    free(bytes);
    atomic_fetch_add(&seen.packets, 1);
}
static void onClosed(void *context) { CHECK(context == &seen); atomic_fetch_add(&seen.closed, 1); }
static void onUnshared(void *context, uint64_t share)
{
    // The mapping is still known, and still readable.
    CHECK(context == &seen && RNSLength(share) == kBlock);
    atomic_store(&seen.unshared, share);
}
static void onWritten(void *context, uint64_t buffer, uint64_t offset, uint64_t length)
{
    CHECK(context == &seen && buffer == 7 && offset == 256 && length == 512);
    atomic_fetch_add(&seen.written, 1);
}

static void open_(void)
{
    const ReadyNativeLocalHost *host = RNMLocalHost();
    CHECK(host->version == ReadyNativeLocalVersion && host->size == sizeof(*host));
    tell = host->events;
    fake.block = mmap(NULL, kBlock, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    CHECK(!pthread_create(&fake.thread, NULL, work, NULL));
    CHECK(host->install(&renderer) && RNMConnected() && RNMLocalSelected());
    const RNMEvents events = {onCompleted, onPacket, onClosed, onUnshared, onWritten};
    RNMSetEvents(&events, &seen);
}

// The renderer takes nothing more, and gives back what is queued.
static void shut(void)
{
    pthread_mutex_lock(&fake.lock);
    fake.closed = fake.ending = true;
    Job *left = fake.first;
    fake.first = NULL;
    fake.last = &fake.first;
    pthread_cond_broadcast(&fake.changed);
    pthread_mutex_unlock(&fake.lock);
    pthread_join(fake.thread, NULL);
    while (left) {
        Job *next = left->next;
        drop(left);
        left = next;
    }
}

static uint64_t submit(uint8_t fill, size_t length)
{
    Owner *records = owner(2 * sizeof(RNMCommand), 0), *data = owner(length, fill);
    ((RNMCommand *)records->bytes)[0].op = RNMBeginBlit;
    ((RNMCommand *)records->bytes)[1].op = RNMEndEncoding;
    const RNMLocalPiece pieces[2] = {lend(records), lend(data)};
    return RNMSubmitLent(pieces);
}

// ---- Scenarios ----

static void boot(void)
{
    // A bad first answer is final, and no route is left after it.
    fake.infoLength = 279;
    CHECK(!RNMLocalHost()->install(&renderer));
    fake.infoLength = 280;
    CHECK(!RNMLocalHost()->install(&renderer) && !RNMConnected() && !RNMConnect());
    CHECK(!RNMCreateBuffer(16, 0) && RNMError()[0]);
}

static void capabilities(void)
{
    // A renderer that cannot share memory or complete later is not one of ours.
    fake.caps = CAPS & ~UINT64_C(8);
    CHECK(!RNMLocalHost()->install(&renderer) && !RNMConnected());
}

static void session(void)
{
    open_();
    CHECK(!RNMLocalHost()->install(&renderer) && RNMConnect());
    CHECK(!strcmp(RNMDeviceName(), "Local fixture") && RNMAsyncSupported() && !RNMTwinSupported());
    CHECK(!RNMExternalDisplay() && !RNMPyrowave());
    // The runtime's own memory, at the place the reply names.
    CHECK(RNMCreateBuffer(256, 0) == 7 && RNMBufferContents(7) == fake.block + 4096);
    CHECK(RNMBufferGPUAddress(7) == 0xabc000 && !atomic_load(&fake.asks[24]));
    uint64_t share;
    void *base;
    size_t length;
    CHECK(RNMBufferBlock(7, &share, &base, &length) && share == 3 && base == fake.block && length == kBlock);
    CHECK(!RNMCreateBuffer(666, 0) && !strcmp(RNMError(), "no buffer of that size"));
    // One request makes a pipeline and tells all that is asked about it.
    uint32_t width, threads;
    CHECK(RNMCreateCompute(5, "kernel") == 21);
    CHECK(RNMComputeLimits(21, &width, &threads) && width == 32 && threads == 1024);
    CHECK(RNMComputeWriteMask(21) == 0x80000004 && atomic_load(&fake.asks[9]) == 1);
    uint8_t bytes[32];
    CHECK(RNMReadBuffer(7, 0, bytes, sizeof(bytes)) && bytes[31] == 0x5a);
    // Unwatched pages: the client lets go before the renderer reuses them.
    CHECK(!mprotect(fake.block, kBlock, PROT_READ));
    RNMRelease(7);
    AWAIT(atomic_load(&seen.unshared) == 3 && !RNSLength(3));
    CHECK(!RNMBufferContents(7) && fake.block);
    RNMLocalTotals sums;
    CHECK(RNMLocalReadTotals(&sums) && !sums.submitted);
    CHECK(!RNMLocalHost()->uninstall(&seen) && RNMLocalHost()->uninstall(&fake));
    CHECK(!RNMConnected() && !RNMLocalReadTotals(&sums) && !RNMReadBuffer(7, 0, bytes, 4));
    shut();
}

static void *poster(void *argument)
{
    const uintptr_t me = (uintptr_t)argument;
    uint64_t last = 0;
    for (unsigned i = 0; i < kEach; ++i) {
        if (i % 16 == 15) {
            CHECK(RNMWriteBuffer(9, 0, &i, sizeof(i)));
        } else if (i % 16 == 7 && me < 2) {
            CHECK(RNMPresentAsync(i % 32 == 7 ? 404 : 11, 64, 64));
        } else {
            const uint64_t serial = submit((uint8_t)(me * 16 + i % 16), i % 300);
            CHECK(serial > last);
            last = serial;
        }
    }
    return NULL;
}

static void order(void)
{
    fake.route = 2;
    open_();
    CHECK(RNMPyrowave());
    pthread_t threads[kThreads];
    for (uintptr_t i = 0; i < kThreads; ++i) CHECK(!pthread_create(threads + i, NULL, poster, (void *)i));
    for (unsigned i = 0; i < kThreads; ++i) pthread_join(threads[i], NULL);
    const uint64_t submitted = atomic_load(&fake.posts[12]), presented = atomic_load(&fake.posts[65]);
    AWAIT(atomic_load(&seen.lastSerial) == submitted && atomic_load(&seen.lastTicket) == presented);
    CHECK(atomic_load(&seen.completed) == submitted && !atomic_load(&seen.failed));
    CHECK(atomic_load(&seen.packets) + atomic_load(&seen.refusedPackets) == presented);
    CHECK(atomic_load(&seen.packets) == atomic_load(&seen.refusedPackets));
    AWAIT(!atomic_load(&lentOut) && atomic_load(&fake.posts[11]) == kFreed);
    CHECK(RNMLocalHost()->uninstall(&fake));
    shut();
}

static void refusal(void)
{
    fake.route = 2;
    open_();
    CHECK(submit(1, 10) == 1);
    atomic_store(&fake.refuse, true);
    CHECK(!submit(2, 10) && !strcmp(RNMError(), "refused by the renderer"));
    CHECK(!RNMPresentAsync(11, 64, 64) && !RNMSubmitAsync(&(RNMCommand){.op = RNMBeginBlit}, 1, "x", 1));
    atomic_store(&fake.refuse, false);
    // The number of what was refused is given to the next one.
    CHECK(submit(3, 10) == 2 && RNMPresentAsync(11, 64, 64) == 1);
    // Records that are not whole, or too many, never reach the renderer.
    Owner *half = owner(sizeof(RNMCommand) + 1, 0), *none = owner(0, 0);
    ((RNMCommand *)half->bytes)[0].op = RNMBeginBlit;
    const RNMLocalPiece broken[2] = {lend(half), lend(none)};
    const uint64_t odd = RNMSubmitLent(broken);
    CHECK(odd == 0 || odd == 3);
    CHECK(submit(0xee, 4) == (odd ? 4 : 3));
    AWAIT(atomic_load(&seen.failed) == 1 && atomic_load(&seen.packets) == 1);
    AWAIT(!atomic_load(&lentOut));
    CHECK(RNMConnected() && !atomic_load(&seen.closed));
    CHECK(RNMLocalHost()->uninstall(&fake));
    CHECK(!submit(1, 1) && !atomic_load(&lentOut));
    shut();
}

static void *lateSubmitter(void *unused)
{
    (void)unused;
    while (submit(5, 64)) {}
    return NULL;
}

static void lost(void)
{
    fake.route = 2;
    open_();
    for (uint64_t i = 1; i <= 5; ++i) CHECK(submit(1, 8) == i);
    AWAIT(atomic_load(&seen.lastSerial) == 5);
    atomic_store(&fake.hold, true);
    for (uint64_t i = 6; i <= 9; ++i) CHECK(submit(1, 8) == i);
    CHECK(RNMPresentAsync(11, 8, 8) == 1);
    pthread_t threads[4];
    for (unsigned i = 0; i < 4; ++i) CHECK(!pthread_create(threads + i, NULL, lateSubmitter, NULL));
    usleep(3000);
    shut();
    tell->lost(tell->context, "the card is gone");
    for (unsigned i = 0; i < 4; ++i) pthread_join(threads[i], NULL);
    // Everything with a number was answered, once and in order; nothing after it.
    const uint64_t serials = atomic_load(&fake.posts[12]);
    CHECK(atomic_load(&seen.lastSerial) == serials && atomic_load(&seen.completed) == 5);
    CHECK(atomic_load(&seen.failed) == serials - 5 && atomic_load(&seen.refusedPackets) == 1);
    CHECK(atomic_load(&seen.closed) == 1 && !RNMConnected());
    tell->completed(tell->context, serials + 1, NULL, 0);
    tell->packet(tell->context, 2, malloc(4), 4, 0, NULL);
    tell->lost(tell->context, "again");
    CHECK(atomic_load(&seen.lastSerial) == serials && atomic_load(&seen.lastTicket) == 1);
    CHECK(atomic_load(&seen.closed) == 1 && !submit(1, 1) && !RNMCreateBuffer(8, 0));
    CHECK(!atomic_load(&lentOut));
}

// The renderer skips an outcome. What it skipped and what follows has failed: a game
// that waits for it must not wait for ever.
static void skipped(void)
{
    fake.route = 2;
    open_();
    CHECK(submit(1, 8) == 1);
    AWAIT(atomic_load(&seen.completed) == 1);
    atomic_store(&fake.hold, true);
    for (uint64_t i = 2; i <= 5; ++i) CHECK(submit(1, 8) == i);
    CHECK(RNMPresentAsync(11, 8, 8) == 1);
    pthread_t threads[4];
    for (unsigned i = 0; i < 4; ++i) CHECK(!pthread_create(threads + i, NULL, lateSubmitter, NULL));
    tell->completed(tell->context, 3, "refused before its turn", 0);
    AWAIT(atomic_load(&seen.closed) == 1);
    for (unsigned i = 0; i < 4; ++i) pthread_join(threads[i], NULL);
    CHECK(!RNMConnected() && !submit(1, 1) && atomic_load(&seen.refusedPackets) == 1);
    CHECK(atomic_load(&seen.lastSerial) == atomic_load(&fake.posts[12]) && atomic_load(&seen.completed) == 1);
    shut();
    CHECK(!atomic_load(&lentOut));
}

static void *reader(void *unused)
{
    (void)unused;
    uint8_t bytes[16];
    CHECK(RNMReadBuffer(7, 0, bytes, sizeof(bytes)) && bytes[0] == 0x5a);
    return NULL;
}

static _Atomic bool uninstalled;
static void *remover(void *unused)
{
    (void)unused;
    CHECK(RNMLocalHost()->uninstall(&fake));
    atomic_store(&uninstalled, true);
    return NULL;
}

static void running(void)
{
    open_();
    atomic_store(&fake.askHeld, true);
    pthread_t caller, closer;
    CHECK(!pthread_create(&caller, NULL, reader, NULL));
    AWAIT(atomic_load(&fake.held) == 1);
    CHECK(!pthread_create(&closer, NULL, remover, NULL));
    AWAIT(!RNMConnected());
    usleep(5000);
    CHECK(!atomic_load(&uninstalled) && !submit(1, 1));
    atomic_store(&fake.askHeld, false);
    pthread_join(caller, NULL);
    pthread_join(closer, NULL);
    CHECK(atomic_load(&uninstalled));
    shut();
}

static void twins(void)
{
    setenv("READY_NATIVE_TWIN", "1", 1);
    open_();
    CHECK(RNMTwinSupported() && RNMTwinPosted(7));
    AWAIT(atomic_load(&seen.written) == 1);
    CHECK(RNMLocalHost()->uninstall(&fake));
    shut();
}

// The library named by the environment decides nothing for itself: a file others can
// replace, or not a file, is not loaded, and there is no second route.
static void library(const char *path, mode_t mode, bool linked)
{
    char folder[] = "/tmp/ready-local-XXXXXX", file[128], real[1024];
    CHECK(mkdtemp(folder) && realpath(folder, real));
    snprintf(file, sizeof(file), "%s/%s", real, "ReadyNativeLocal.dylib");
    const int fd = open(file, O_CREAT | O_WRONLY, 0600);
    CHECK(fd >= 0 && write(fd, "no library", 10) == 10 && !fchmod(fd, mode) && !close(fd));
    char other[160];
    snprintf(other, sizeof(other), "%s/link.dylib", real);
    if (linked) CHECK(!symlink(file, other));
    setenv("READY_NATIVE_LOCAL", "1", 1);
    setenv("READY_NATIVE_LOCAL_LIBRARY", path ? path : linked ? other : file, 1);
    CHECK(RNMLocalSelected() && !RNMConnect() && !RNMConnected());
    CHECK(strstr(RNMError(), mode & 022 || linked || path ? "replaced" : file));
    // Not again, and not over a socket either.
    unsetenv("READY_NATIVE_LOCAL");
    setenv("READY_NATIVE_GPU_FD", "3", 1);
    CHECK(!RNMConnect() && !RNMCreateFence());
    unlink(other);
    unlink(file);
    rmdir(real);
}
static void unsafe(void) { library(NULL, 0620, false); }
static void redirected(void) { library(NULL, 0600, true); }
static void relative(void) { library("ReadyNativeLocal.dylib", 0600, false); }
static void unloadable(void) { library(NULL, 0600, false); }

static void conflict(void)
{
    setenv("READY_NATIVE_LOCAL", "1", 1);
    setenv("READY_NATIVE_LOCAL_LIBRARY", "/usr/lib/libSystem.B.dylib", 1);
    setenv("READY_NATIVE_GPU_FD", "3", 1);
    CHECK(!RNMConnect() && strstr(RNMError(), "Conflicting") && !RNMConnected());
}

static const struct { const char *name; void (*run)(void); } scenarios[] = {
    {"boot", boot}, {"capabilities", capabilities}, {"session", session}, {"order", order},
    {"refusal", refusal}, {"lost", lost}, {"skipped", skipped}, {"running", running}, {"twins", twins}, {"unsafe", unsafe},
    {"redirected", redirected}, {"relative", relative}, {"unloadable", unloadable}, {"conflict", conflict},
};
enum { kScenarios = sizeof(scenarios) / sizeof(*scenarios) };

int main(int argc, char **argv)
{
    if (argc == 2)
        for (unsigned i = 0; i < kScenarios; ++i)
            if (!strcmp(argv[1], scenarios[i].name)) return alarm(120), scenarios[i].run(), 0;
    // Any other argument is ignored: every scenario runs, side by side.
    pid_t children[kScenarios];
    int failures = 0;
    for (unsigned i = 0; i < kScenarios; ++i) {
        char *arguments[] = {argv[0], (char *)scenarios[i].name, NULL};
        CHECK(!posix_spawn(children + i, argv[0], NULL, NULL, arguments, *_NSGetEnviron()));
    }
    for (unsigned i = 0; i < kScenarios; ++i) {
        int status = 0;
        while (waitpid(children[i], &status, 0) < 0 && errno == EINTR) {}
        if (!status) continue;
        fprintf(stderr, "Local transport: %s failed (%d)\n", scenarios[i].name, status);
        ++failures;
    }
    if (!failures) printf("Local transport: %u scenarios passed.\n", kScenarios);
    return failures != 0;
}

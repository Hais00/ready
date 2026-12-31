/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only */
#include "Scanout.h"
#include "Pages.h"
#include <pthread.h>
#include <pthread/qos.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

enum { LEASES = 8, NO_DEVICE = -19, INVALID = -22, BUSY = -16, STALE = -116, FULL = -28, NO_MEMORY = -12, DENIED = -13,
       AGAIN = -11, UNSUPPORTED = -95 };
enum { SLOW_NS = 50000000, NOTE_NS = 500000000 };
enum { HOLD_NS = 8000000 }; /* for the recorder, after the picture has left the plane */
/* A game's flip goes to KMS shortly before the refresh it is meant for, not right
 * after the former one: the newest picture at that moment is the one that is shown.
 * The lead adapts: a refresh missed adds to it at once, a long run of caught ones
 * takes a little off. READY_SCANOUT_LATCH=0 flips at once as before;
 * READY_SCANOUT_LEAD_US fixes the lead. */
enum { LEAD_DEFAULT_NS = 1500000, LEAD_MIN_NS = 300000, LEAD_UP_NS = 500000, LEAD_DOWN_NS = 25000, LEAD_RUN = 240,
       AGE_BIN_NS = 250000, AGE_BINS = 256 };

/* Who may read a buffer: the display engine (the plane, or a flip under way), the
 * library (taken), or nobody yet while it is the newest of its program. Any of
 * them keeps the program from drawing into it. The recorder does too, as long as
 * that costs the program nothing: see lend_plane(). */
typedef struct {
    uint32_t framebuffer; /* 0: not in use */
    uint32_t name;        /* for the readers, never used twice */
    uint64_t serial;
    bool pending;  /* offered, and no refresh has passed yet */
    bool flipping;
    bool tear;     /* its program allows it to replace the picture at once */
    bool seen;     /* it was on the plane: the recorder may read it */
    uint64_t offered_ns;
    bool lent;     /* `kept` holds files */
    RKScanoutFiles kept;
    RKScanoutImage image;
} Buffer;

struct RKScanoutLease {
    RKScanout *scanout;
    unsigned rank;
    bool deep, wide;
    uint32_t color_key, deep_format;
    uint32_t number; /* grows with every program */
    RKScanoutPage *page;
    Buffer buffers[READY_SCANOUT_BUFFERS];
    int newest; /* the last buffer offered, -1 for none */
    uint64_t serial, flip_ns;
};

typedef struct {
    const RKScanoutImage *image;
    const RKScanoutFiles *files;
    RKScanoutFiles *kept;
    int status;
    uint32_t framebuffer;
    Buffer *drop; /* or the buffers of a lease to close */
    uint32_t epoch;
    const ReadyKmsOutput *output; /* or another output */
    bool change, done, probe_hdr;
    ReadyDisplayColor *color;
    uint32_t color_key;
    bool deep;
} Job;

struct RKScanout {
    RKPages *pages; /* has its own lock */
    pthread_mutex_t lock;
    pthread_cond_t changed;
    pthread_t thread;
    RKScanoutImport import;
    RKScanoutForget forget;
    void *context;
    RKScanoutConfigure configure;
    RKScanoutHDRProbe probe_hdr;
    RKScanoutColorProbe probe_color;
    bool hdr_failed;
    void *configure_context;
    ReadyKmsOutput output; /* version 0: none */
    ReadyScanoutOutputs outputs;
    uint32_t millihz, epoch, names;
    RKScanoutLease *leases[LEASES];
    RKScanoutLease *shown; /* whose picture the plane has, NULL for none */
    int plane;
    RKScanoutLease *composer; /* the library, while its menu is open */
    bool composed;            /* and it has offered a picture since */
    RKScanoutLease *source;   /* whose picture it has taken */
    int taken;
    RKScanoutLease *recorder;
    RKScanoutLease *held;     /* whose picture the recorder reads */
    int hold;
    uint64_t alone_ns;        /* since when only the recorder needs it, 0 while others do */
    uint64_t watched, revoked;
    uint32_t picture;         /* counts what the game in front has shown */
    uint64_t refresh_ns, due_ns; /* the last refresh seen, and the one that a hidden plane stands for */
    unsigned lending;         /* readers that copy a kept file, without the lock */
    Job *job;
    bool stop, lost;
    uint64_t flips, refused, behind;
    uint64_t noted_ns; /* only its own thread */
    /* Only its own thread, after creation. */
    ReadyKmsImmediate immediate; /* a flip without waiting for the refresh, or NULL */
    int tearing;                 /* of this output: 0 not asked yet, 1 it can, -1 it cannot */
    bool latch, adaptive, trace;
    bool waited; /* the flip under way waited for its moment */
    /* READY_SCANOUT_TRACE=1: one record per flip, kept in memory and written when the
     * monitor ends. Writing them as they come would hold the flip on the log's disk. */
    struct TraceRecord { uint64_t shown, asked, aim, end, grid, lead; uint8_t torn; } *records;
    size_t recorded, record_capacity;
    uint64_t lead_ns;
    uint64_t vblank_ns; /* a refresh: the earliest end of an ordinary flip, as waking only adds to it */
    uint32_t run;
    uint64_t caught, missed, torn;
    uint64_t ages[AGE_BINS]; /* from a game's show to the end of its flip */
};

/* Every function below runs with the lock, unless it says otherwise. */

/* The highest rank with a picture. Of two equals the later program. */
static RKScanoutLease *top(const RKScanout *s)
{
    RKScanoutLease *best = NULL;
    for (unsigned i = 0; i < LEASES; ++i) {
        RKScanoutLease *l = s->leases[i];
        if (l && l->newest >= 0 && (!best || l->rank > best->rank || (l->rank == best->rank && l->number > best->number))) best = l;
    }
    return best;
}
static RKScanoutLease *game(const RKScanout *s)
{
    RKScanoutLease *l = top(s);
    return l && l->rank > RK_SCANOUT_LIBRARY ? l : NULL;
}
/* Whose newest picture belongs on the plane. */
static RKScanoutLease *front(const RKScanout *s)
{
    return s->composer && s->composed && s->composer->newest >= 0 ? s->composer : top(s);
}

/* For the monitor or the library. */
static bool needed(const RKScanout *s, const RKScanoutLease *l, int b)
{
    return !l->buffers[b].framebuffer || l->buffers[b].flipping || l->newest == b || (s->shown == l && s->plane == b) ||
        (s->source == l && s->taken == b);
}
static bool busy(const RKScanout *s, const RKScanoutLease *l, int b) { return needed(s, l, b) || (s->held == l && s->hold == b); }

/* While the monitor or the library needs the recorder's picture too, its reading costs
 * nothing. Afterwards it keeps the buffer only while the program has another one to
 * draw into, and not for long. The recorder is told, and its picture is the one lost. */
static void lend_plane(RKScanout *s)
{
    if (!s->held) return;
    if (needed(s, s->held, s->hold)) { s->alone_ns = 0; return; }
    bool other = false;
    for (int b = 0; b < READY_SCANOUT_BUFFERS; ++b) other |= b != s->hold && !needed(s, s->held, b);
    const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (!s->alone_ns) s->alone_ns = now;
    if (other && now - s->alone_ns < HOLD_NS) return;
    s->held = NULL;
    ++s->revoked;
}

static void publish(RKScanout *s)
{
    const RKScanoutLease *first = top(s), *played = game(s);
    lend_plane(s);
    for (unsigned i = 0; i < LEASES; ++i) {
        RKScanoutLease *l = s->leases[i];
        if (!l) continue;
        if (l->rank == RK_SCANOUT_RECORDER) { /* every flip, of any program */
            const ReadyScanoutState state = {.epoch = s->epoch, .serial = l->serial, .flip_ns = l->flip_ns};
            if (rk_scanout_write(l->page, &state, &s->outputs)) rk_scanout_wake(l->page);
            continue;
        }
        const bool library = l->rank == RK_SCANOUT_LIBRARY, hidden = first && first != l && l != s->composer;
        if (hidden && l->newest >= 0) l->buffers[l->newest].pending = false; /* it waits for nothing */
        ReadyScanoutState state = {.epoch = s->epoch, .hidden = hidden,
            .direct = s->shown && s->shown->rank > RK_SCANOUT_LIBRARY && (library || s->shown == l),
            .serial = l->serial, .flip_ns = l->flip_ns,
            /* Nothing wakes the library for a picture that it does not need. */
            .picture = l == s->composer ? s->picture : atomic_load(&l->page->picture)};
        for (int b = 0; b < READY_SCANOUT_BUFFERS; ++b) {
            if (busy(s, l, b)) state.busy |= 1u << b;
            if (l->buffers[b].pending || l->buffers[b].flipping) state.queued |= 1u << b;
            if (library && played) state.images[b] = played->buffers[b].name;
        }
        if (s->source == l && l->newest != s->taken && !(s->shown == l && s->plane == s->taken) && !l->buffers[s->taken].flipping)
            state.taken = 1u << s->taken;
        if (s->held == l && s->alone_ns) state.taken |= 1u << s->hold;
        if (library && played) state.game = played->number;
        if (rk_scanout_write(l->page, &state, &s->outputs)) rk_scanout_wake(l->page);
    }
}

/* Before kept files are closed. Whoever closes them has made sure that no new reader finds them. */
static void lent(RKScanout *s)
{
    while (s->lending) pthread_cond_wait(&s->changed, &s->lock);
}

/* Its own thread. Needs no lock for buffers that no lease has any more. */
static void empty(RKScanout *s, Buffer *b, bool open)
{
    if (b->framebuffer && open) (void)s->output.close_framebuffer(s->output.context, b->framebuffer);
    if (b->lent) s->forget(s->context, &b->kept);
    *b = (Buffer){0};
}

/* The plane keeps its picture. Nothing of the former mode is valid any more. */
static void start_over(RKScanout *s)
{
    lent(s);
    for (unsigned i = 0; i < LEASES; ++i) {
        RKScanoutLease *l = s->leases[i];
        for (unsigned b = 0; l && b < READY_SCANOUT_BUFFERS; ++b) empty(s, &l->buffers[b], s->output.version);
        if (l) { l->newest = -1; l->deep = l->wide = false; l->color_key = 0; }
    }
    s->shown = s->source = s->held = NULL;
    s->composed = false; /* the library's wish stays */
    s->refresh_ns = s->due_ns = 0;
    s->tearing = 0; /* another output answers for itself */
    s->vblank_ns = 0;
    s->output = (ReadyKmsOutput){0};
    ++s->epoch;
}

static void do_job(RKScanout *s)
{
    Job *job = s->job;
    if (job->change) {
        start_over(s);
        if (job->output) s->output = *job->output;
        s->lost = false;
    } else if (job->drop) {
        lent(s);
        const bool open = job->epoch == s->epoch;
        /* The kernel may take its time, and a game must not wait for it. */
        pthread_mutex_unlock(&s->lock);
        for (unsigned b = 0; b < READY_SCANOUT_BUFFERS; ++b) empty(s, &job->drop[b], open);
        pthread_mutex_lock(&s->lock);
    } else if (!s->output.version) job->status = NO_DEVICE;
    else if (job->color) {
        RKScanoutColorProbe probe = s->probe_color;
        pthread_mutex_unlock(&s->lock);
        job->status = probe ? probe(&s->output, job->color, &job->deep, &job->color_key) : UNSUPPORTED;
        pthread_mutex_lock(&s->lock);
    } else if (job->probe_hdr) {
        RKScanoutHDRProbe probe = s->probe_hdr;
        pthread_mutex_unlock(&s->lock);
        job->status = probe ? probe(&s->output) : UNSUPPORTED;
        pthread_mutex_lock(&s->lock);
    } else {
        /* The output cannot change meanwhile: only this thread changes it. */
        pthread_mutex_unlock(&s->lock);
        job->status = s->import(s->context, &s->output, job->image, job->files, &job->framebuffer, job->kept);
        pthread_mutex_lock(&s->lock);
        if (!job->status && !job->framebuffer) job->status = INVALID;
    }
    job->done = true;
    s->job = NULL;
    publish(s);
    pthread_cond_broadcast(&s->changed);
}

/* Without the lock. */
static int flip(const ReadyKmsOutput *output, uint32_t framebuffer)
{
    int fence = -1, rc = BUSY;
    /* The plane's former user may have a flip under way. */
    for (unsigned i = 0; rc == BUSY && i < 100; ++i) {
        rc = output->submit(output->context, framebuffer, -1 /* the client waited for its GPU */, &fence);
        if (rc == BUSY) usleep(1000);
    }
    if (rc) return rc;
    const int ready = output->wait_fence(fence, 2000000000);
    output->close_fd(fence);
    return ready == 1 ? 0 : ready < 0 ? ready : -110;
}

/* A refresh has passed and the plane is the library's. For a game in front that is
 * the moment at which its own flip would have ended. */
static void pass(RKScanout *s, uint64_t now)
{
    RKScanoutLease *g = game(s);
    s->due_ns = 0;
    if (!g || front(s) == g || !g->buffers[g->newest].pending) return;
    g->buffers[g->newest].pending = false;
    g->serial = g->buffers[g->newest].serial;
    g->flip_ns = now;
    ++s->picture;
    ++s->behind;
}

static uint64_t uptime(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

/* Waits for a change. With a game behind the library at most until the refresh that
 * the game waits for. */
static void rest(RKScanout *s)
{
    const RKScanoutLease *g = s->output.version ? game(s) : NULL;
    if (!g || front(s) == g || !g->buffers[g->newest].pending) {
        pthread_cond_wait(&s->changed, &s->lock);
        return;
    }
    const uint64_t now = uptime(), period = 1000000000000 / (s->millihz ? s->millihz : 60000);
    if (!s->due_ns) s->due_ns = s->refresh_ns + ((now - s->refresh_ns) / period + 1) * period;
    if (now >= s->due_ns) {
        s->refresh_ns = s->due_ns;
        pass(s, now);
        publish(s);
        return;
    }
    const struct timespec left = {(time_t)((s->due_ns - now) / 1000000000), (long)((s->due_ns - now) % 1000000000)};
    (void)pthread_cond_timedwait_relative_np(&s->changed, &s->lock, &left);
}

static uint64_t period_ns(const RKScanout *s) { return s->millihz ? UINT64_C(1000000000000) / s->millihz : 0; }

/* The next refresh after `now`, or 0 when no recent one is known. */
static uint64_t next_refresh(const RKScanout *s, uint64_t now)
{
    const uint64_t period = period_ns(s);
    if (!period || !s->vblank_ns || now < s->vblank_ns || now - s->vblank_ns > 2000000000ull) return 0;
    return s->vblank_ns + ((now - s->vblank_ns) / period + 1) * period;
}

/* After an ordinary flip ended, seen at `now`: the refresh grid. An end seen earlier
 * than the grid says moves it there; a later one moves it only a little, since the
 * wait for the fence only ever makes an end look later. */
static void see_refresh(RKScanout *s, uint64_t now)
{
    const uint64_t period = period_ns(s);
    if (!period) return;
    if (!s->vblank_ns || now < s->vblank_ns || now - s->vblank_ns > 2000000000ull) { s->vblank_ns = now; return; }
    const uint64_t passed = (now - s->vblank_ns + period / 2) / period, predicted = s->vblank_ns + passed * period;
    if (now <= predicted) s->vblank_ns = now;
    else s->vblank_ns = predicted + (now - predicted) / 16;
}

/* The refresh that a flip asked for at `now` should reach, or 0. */
static uint64_t aim(const RKScanout *s, uint64_t now) { return next_refresh(s, now); }

/* How long a game's flip should still wait for newer pictures. */
static uint64_t until_latch(const RKScanout *s, uint64_t now)
{
    const uint64_t refresh = next_refresh(s, now);
    return refresh && refresh - now > s->lead_ns ? refresh - now - s->lead_ns : 0;
}

/* After a flip aimed at `target` ended at `now`. Only a flip that waited for its
 * moment says something of the lead: one that came later had no chance. */
static void learn(RKScanout *s, uint64_t target, uint64_t now)
{
    const uint64_t period = period_ns(s);
    if (!target || !period || !s->waited) return;
    if (now > target + period / 2) {
        ++s->missed;
        s->run = 0;
        if (s->adaptive) s->lead_ns = s->lead_ns + LEAD_UP_NS < period / 2 ? s->lead_ns + LEAD_UP_NS : period / 2;
    } else {
        ++s->caught;
        if (s->adaptive && ++s->run >= LEAD_RUN) {
            s->run = 0;
            if (s->lead_ns > LEAD_MIN_NS + LEAD_DOWN_NS) s->lead_ns -= LEAD_DOWN_NS;
        }
    }
}

static void age(RKScanout *s, const Buffer *b, uint64_t now)
{
    if (!b->offered_ns || now < b->offered_ns) return;
    const uint64_t bin = (now - b->offered_ns) / AGE_BIN_NS;
    ++s->ages[bin < AGE_BINS ? bin : AGE_BINS - 1];
}

static double age_ms(const RKScanout *s, double part)
{
    uint64_t all = 0, seen = 0;
    for (unsigned i = 0; i < AGE_BINS; ++i) all += s->ages[i];
    for (unsigned i = 0; i < AGE_BINS && all; ++i)
        if ((seen += s->ages[i]) >= (uint64_t)(part * (double)all + 0.5)) return (i + 0.5) * AGE_BIN_NS / 1e6;
    return 0;
}

static void *show(void *context)
{
    RKScanout *s = context;
    pthread_setname_np("ready.scanout");
    (void)pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    /* Its waits end at a given moment before a refresh: a time-constraint thread is woken
     * on time, an ordinary one may be late by a millisecond. */
    mach_timebase_info_data_t base;
    mach_timebase_info(&base);
    thread_time_constraint_policy_data_t policy = {
        .period = 0,
        .computation = (uint32_t)(UINT64_C(1000000) * base.denom / base.numer),
        .constraint = (uint32_t)(UINT64_C(2000000) * base.denom / base.numer),
        .preemptible = 1,
    };
    (void)thread_policy_set(pthread_mach_thread_np(pthread_self()), THREAD_TIME_CONSTRAINT_POLICY, (thread_policy_t)&policy,
                            THREAD_TIME_CONSTRAINT_POLICY_COUNT);
    pthread_mutex_lock(&s->lock);
    for (;;) {
        RKScanoutLease *next = s->output.version ? front(s) : NULL;
        if (next && next == s->shown && next->newest == s->plane) next = NULL;
        if (s->job) { do_job(s); continue; }
        if (!next) {
            if (s->stop) break;
            rest(s);
            continue;
        }
        const int index = next->newest;
        Buffer *b = &next->buffers[index];
        /* Both pictures must allow tearing. A switch of program (including
         * a return from the menu), a new output or the end of FIFO/Mailbox
         * always goes through an ordinary KMS flip and its completion fence.
         * Compare leases: two games can have the same rank. */
        const bool played = next->rank > RK_SCANOUT_LIBRARY && !s->composer;
        const bool tear = played && b->tear && next == s->shown && next->buffers[s->plane].tear &&
                          s->immediate && s->tearing >= 0;
        if (played && !tear && s->latch && !s->stop) {
            const uint64_t wait = until_latch(s, uptime());
            if (wait) {
                s->waited = true;
                const struct timespec left = {(time_t)(wait / 1000000000), (long)(wait % 1000000000)};
                (void)pthread_cond_timedwait_relative_np(&s->changed, &s->lock, &left);
                continue; /* the newest picture may have changed, or the menu opened */
            }
        }
        b->flipping = true;
        publish(s);
        const uint32_t framebuffer = b->framebuffer;
        /* The rate may change with the output: read under the lock. */
        const uint64_t target = played && !tear && s->latch ? aim(s, uptime()) : 0;
        if (!target) s->waited = false;
        pthread_mutex_unlock(&s->lock);
        const uint64_t asked = uptime();
        int status = 1;
        if (tear) {
            if (!s->tearing) {
                s->tearing = s->immediate(&s->output, 0, -1) ? -1 : 1;
                fprintf(stderr, "RK_SCANOUT tearing=%d\n", s->tearing);
            }
            /* Right after a mode is set KMS wants one ordinary flip first. */
            if (s->tearing > 0) status = s->immediate(&s->output, framebuffer, -1);
            if (status) status = 1; /* the ordinary flip then, which reports its own errors */
        }
        const bool torn = !status;
        if (status == 1) status = flip(&s->output, framebuffer);
        const uint64_t now = uptime();
        if (now - asked > SLOW_NS && now - s->noted_ns > NOTE_NS) { /* a refresh is all it should take: the kernel was held */
            s->noted_ns = now;
            fprintf(stderr, "RK_SCANOUT slow flip ms=%.1f rank=%u status=%d\n", (double)(now - asked) / 1e6, next->rank, status);
        }
        pthread_mutex_lock(&s->lock);
        /* rk_scanout_leave() waits for the flip, so the lease is still here. */
        const unsigned rank = next->rank;
        bool turn = false;
        if (status) {
            ++s->refused;
            /* A real commit/fence can still fail after TEST_ONLY. Do not
             * repeatedly retrain this monitor for the same owner. */
            if (next->deep || next->color_key) s->hdr_failed = true;
            start_over(s);
            s->lost = true;
        } else {
            turn = !s->shown || s->shown->rank != rank;
            s->shown = next;
            s->plane = index;
            b->flipping = b->pending = false;
            b->seen = true;
            next->serial = b->serial;
            next->flip_ns = now;
            /* A torn flip ends between two refreshes: it says nothing of their times. */
            if (!torn) { s->refresh_ns = now; see_refresh(s, now); }
            ++s->flips;
            if (s->recorder) { s->recorder->serial = s->flips; s->recorder->flip_ns = now; }
            if (torn) ++s->torn;
            if (s->trace && s->recorded < s->record_capacity)
                s->records[s->recorded++] = (struct TraceRecord){b->offered_ns, asked, target, now, s->vblank_ns, s->lead_ns, torn};
            learn(s, target, now);
            if (played) age(s, b, now);
            if (rank > RK_SCANOUT_LIBRARY) ++s->picture;
            pass(s, now);
        }
        const bool composing = s->composer != NULL;
        const uint64_t flips = s->flips;
        s->waited = false;
        publish(s);
        pthread_cond_broadcast(&s->changed);
        if (!status && !turn) continue;
        pthread_mutex_unlock(&s->lock); /* the log is a file: a game would wait for its disk */
        if (status) fprintf(stderr, "RK_SCANOUT flip failed=%d rank=%u\n", status, rank);
        else fprintf(stderr, "RK_SCANOUT plane rank=%u composing=%d flips=%llu\n", rank, composing, flips);
        pthread_mutex_lock(&s->lock);
    }
    pthread_mutex_unlock(&s->lock);
    return NULL;
}

static void run_job(RKScanout *s, Job *job)
{
    while (s->job) pthread_cond_wait(&s->changed, &s->lock);
    s->job = job;
    pthread_cond_broadcast(&s->changed);
    while (!job->done) pthread_cond_wait(&s->changed, &s->lock);
}

RKScanout *rk_scanout_create(RKScanoutImport import, RKScanoutForget forget, void *context)
{
    RKScanout *s = calloc(1, sizeof(*s));
    if (!s) return NULL;
    *s = (RKScanout){.lock = PTHREAD_MUTEX_INITIALIZER, .changed = PTHREAD_COND_INITIALIZER, .import = import,
                     .forget = forget, .context = context, .epoch = 1, .latch = true, .adaptive = true,
                     .lead_ns = LEAD_DEFAULT_NS};
    const char *latch = getenv("READY_SCANOUT_LATCH"), *lead = getenv("READY_SCANOUT_LEAD_US");
    if (latch && !strcmp(latch, "0")) s->latch = false;
    s->trace = getenv("READY_SCANOUT_TRACE") && !strcmp(getenv("READY_SCANOUT_TRACE"), "1");
    if (s->trace) {
        s->record_capacity = 1u << 18; /* about 12 minutes at 360 flips a second */
        s->records = calloc(s->record_capacity, sizeof(*s->records));
        if (!s->records) s->trace = false;
    }
    if (lead && *lead) {
        const long us = strtol(lead, NULL, 10);
        if (us >= 100 && us <= 8000) { s->lead_ns = (uint64_t)us * 1000; s->adaptive = false; }
    }
    s->pages = rk_pages_create(forget, context);
    if (s->pages && !pthread_create(&s->thread, NULL, show, s)) return s;
    rk_pages_destroy(s->pages);
    free(s->records);
    free(s);
    return NULL;
}

RKPages *rk_scanout_pages(RKScanout *s) { return s->pages; }

void rk_scanout_color_probe(RKScanout *s, RKScanoutColorProbe probe)
{
    pthread_mutex_lock(&s->lock);
    s->probe_color = probe;
    pthread_mutex_unlock(&s->lock);
}

void rk_scanout_hdr_probe(RKScanout *s, RKScanoutHDRProbe probe)
{
    pthread_mutex_lock(&s->lock);
    s->probe_hdr = probe;
    pthread_mutex_unlock(&s->lock);
}

void rk_scanout_tearing(RKScanout *s, ReadyKmsImmediate immediate)
{
    pthread_mutex_lock(&s->lock);
    s->immediate = immediate;
    s->tearing = 0;
    pthread_mutex_unlock(&s->lock);
}

void rk_scanout_configurable(RKScanout *s, RKScanoutConfigure configure, void *context)
{
    pthread_mutex_lock(&s->lock);
    s->configure = configure;
    s->configure_context = context;
    pthread_mutex_unlock(&s->lock);
}

void rk_scanout_output(RKScanout *s, const ReadyKmsOutput *output, uint32_t millihz)
{
    Job job = {.change = true, .output = output};
    pthread_mutex_lock(&s->lock);
    s->millihz = millihz;
    run_job(s, &job);
    pthread_mutex_unlock(&s->lock);
}

void rk_scanout_describe(RKScanout *s, const ReadyScanoutOutputs *outputs)
{
    pthread_mutex_lock(&s->lock);
    s->outputs = outputs ? *outputs : (ReadyScanoutOutputs){0};
    pthread_mutex_unlock(&s->lock);
}

bool rk_scanout_lost(RKScanout *s)
{
    pthread_mutex_lock(&s->lock);
    const bool lost = s->lost;
    pthread_mutex_unlock(&s->lock);
    return lost;
}

void rk_scanout_destroy(RKScanout *s)
{
    pthread_mutex_lock(&s->lock);
    s->stop = true;
    pthread_cond_broadcast(&s->changed);
    pthread_mutex_unlock(&s->lock);
    pthread_join(s->thread, NULL);
    fprintf(stderr, "RK_SCANOUT flips=%llu refused=%llu behind_library=%llu\n", s->flips, s->refused, s->behind);
    if (s->watched) fprintf(stderr, "RK_SCANOUT recorder watched=%llu revoked=%llu\n", s->watched, s->revoked);
    /* age: from a game's show to the end of the flip that put it on the plane */
    fprintf(stderr, "RK_SCANOUT latch=%d lead_us=%llu adaptive=%d caught=%llu missed=%llu torn=%llu age_ms p50=%.2f p90=%.2f p99=%.2f\n",
            s->latch, (unsigned long long)(s->lead_ns / 1000), s->adaptive, (unsigned long long)s->caught,
            (unsigned long long)s->missed, (unsigned long long)s->torn, age_ms(s, 0.5), age_ms(s, 0.9), age_ms(s, 0.99));
    for (size_t i = 0; i < s->recorded; ++i) {
        const struct TraceRecord *r = &s->records[i];
        fprintf(stderr, "RK_SCANOUT_T shown=%llu asked=%llu aim=%llu end=%llu grid=%llu lead=%llu torn=%d\n",
                (unsigned long long)r->shown, (unsigned long long)r->asked, (unsigned long long)r->aim,
                (unsigned long long)r->end, (unsigned long long)r->grid, (unsigned long long)r->lead, r->torn);
    }
    rk_pages_destroy(s->pages);
    free(s->records);
    free(s);
}

RKScanoutLease *rk_scanout_join(RKScanout *s, unsigned rank, RKScanoutPage *page)
{
    RKScanoutLease *l = NULL;
    pthread_mutex_lock(&s->lock);
    const bool recorder = rank == RK_SCANOUT_RECORDER;
    for (unsigned i = 0; i < LEASES && rank && page && !(recorder && s->recorder); ++i) {
        if (s->leases[i]) continue;
        if ((l = calloc(1, sizeof(*l)))) {
            *l = (RKScanoutLease){.scanout = s, .rank = rank, .number = ++s->names, .page = page, .newest = -1};
            s->leases[i] = l;
            if (recorder) {
                s->recorder = l;
                l->serial = s->flips;
                l->flip_ns = s->shown ? s->shown->flip_ns : 0;
            }
            publish(s);
        }
        break;
    }
    pthread_mutex_unlock(&s->lock);
    return l;
}

static int mode_locked(RKScanoutLease *l, ReadyScanoutMode *mode)
{
    RKScanout *s = l->scanout;
    *mode = (ReadyScanoutMode){.epoch = s->epoch, .compositor = l->rank == RK_SCANOUT_LIBRARY};
    int rc = NO_DEVICE;
    if (s->output.version) {
        const ReadyKmsOutput *o = &s->output;
        mode->width = o->width;
        mode->height = o->height;
        mode->refresh_millihz = s->millihz;
        l->deep_format = l->deep ? ready_display_choose_10bit(o->context, o->modifiers) : 0;
        if (l->deep && !l->deep_format) return UNSUPPORTED;
        mode->fourcc = l->deep ? l->deep_format : RK_SCANOUT_SDR;
        const size_t count = o->modifiers(o->context, mode->fourcc, mode->modifiers, READY_SCANOUT_MODIFIERS);
        mode->modifier_count = count < READY_SCANOUT_MODIFIERS ? (uint32_t)count : READY_SCANOUT_MODIFIERS;
        rc = l->deep && !count ? UNSUPPORTED : 0;
    }
    return rc;
}

int rk_scanout_mode(RKScanoutLease *l, ReadyScanoutMode *mode)
{
    RKScanout *s = l->scanout;
    pthread_mutex_lock(&s->lock);
    const int rc = mode_locked(l, mode);
    pthread_mutex_unlock(&s->lock);
    return rc;
}

static bool page_output(RKScanout *s, bool allow_wide_8)
{
    pthread_mutex_lock(&s->lock);
    bool active = false;
    for (unsigned i = 0; i < LEASES && !active; ++i) {
        const RKScanoutLease *l = s->leases[i];
        if (l && l->rank == RK_SCANOUT_LIBRARY && (l->deep || (allow_wide_8 && l->wide)) && l->buffers[0].framebuffer)
            active = true;
    }
    pthread_mutex_unlock(&s->lock);
    return active;
}

bool rk_scanout_hdr_ready(RKScanout *s) { return page_output(s, false); }
bool rk_scanout_sdr10_ready(RKScanout *s) { return page_output(s, true); }

static int select_mode(RKScanoutLease *l, uint32_t epoch, bool enable, ReadyScanoutMode *mode, ReadyDisplayColor *color)
{
    if (l->rank != RK_SCANOUT_LIBRARY) return DENIED;
    RKScanout *s = l->scanout;
    pthread_mutex_lock(&s->lock);
    int rc = !s->output.version ? NO_DEVICE : epoch != s->epoch ? STALE : 0;
    for (unsigned i = 0; !rc && i < READY_SCANOUT_BUFFERS; ++i)
        if (l->buffers[i].framebuffer) rc = BUSY;
    Job job = {.probe_hdr = enable, .color = color};
    if (!rc && (enable || color)) {
        if (s->hdr_failed || (color ? !s->probe_color : !s->probe_hdr)) rc = UNSUPPORTED;
        else {
            run_job(s, &job);
            rc = epoch == s->epoch ? job.status : STALE;
        }
    }
    if (!rc) {
        l->deep = enable || job.deep;
        l->color_key = job.color_key;
        l->wide = color && color->space > READY_SPACE_SRGB;
        rc = mode_locked(l, mode);
        if (rc) { l->deep = l->wide = false; l->color_key = 0; }
    }
    pthread_mutex_unlock(&s->lock);
    return rc;
}

int rk_scanout_hdr(RKScanoutLease *l, uint32_t epoch, bool enable, ReadyScanoutMode *mode)
{
    return select_mode(l, epoch, enable, mode, NULL);
}

int rk_scanout_color(RKScanoutLease *l, uint32_t epoch, struct RKColorReply *reply)
{
    if (!reply || !ready_display_color_valid(&reply->color)) return INVALID;
    return select_mode(l, epoch, false, &reply->mode, &reply->color);
}

int rk_scanout_add(RKScanoutLease *l, uint32_t epoch, const RKScanoutImage *image, const RKScanoutFiles *files, uint32_t *buffer)
{
    if (l->rank == RK_SCANOUT_RECORDER) return DENIED;
    RKScanout *s = l->scanout;
    pthread_mutex_lock(&s->lock);
    const ReadyKmsOutput *o = &s->output;
    int rc = !o->version ? NO_DEVICE : epoch != s->epoch ? STALE : image->width != o->width || image->height != o->height || !image->pitch || image->spare ||
        image->fourcc != (l->deep ? l->deep_format : RK_SCANOUT_SDR) || (l->deep && image->flags) ? INVALID : 0;
    unsigned slot = 0;
    while (slot < READY_SCANOUT_BUFFERS && l->buffers[slot].framebuffer) ++slot;
    if (!rc && slot == READY_SCANOUT_BUFFERS) rc = FULL;
    if (!rc) {
        Buffer made = {.image = *image, .lent = true}; /* a recorder may come at any time */
        /* spare must be zero on input. Only the monitor receives the
         * negotiated key; it never becomes a client-supplied property. */
        RKScanoutImage offered = *image;
        offered.spare = l->color_key;
        Job job = {.image = &offered, .files = files, .kept = &made.kept};
        run_job(s, &job);
        rc = job.status;
        if (!rc) {
            made.framebuffer = job.framebuffer;
            made.name = ++s->names;
            if (epoch != s->epoch) { /* its output has gone, and the framebuffer with it */
                Buffer late[READY_SCANOUT_BUFFERS] = {made};
                Job close = {.drop = late, .epoch = epoch};
                run_job(s, &close);
                rc = STALE;
            } else {
                l->buffers[slot] = made;
                *buffer = slot;
                publish(s);
            }
        }
    }
    pthread_mutex_unlock(&s->lock);
    return rc;
}

int rk_scanout_show(RKScanoutLease *l, uint32_t epoch, uint32_t buffer, uint64_t serial)
{
    RKScanout *s = l->scanout;
    const bool tear = buffer & READY_SCANOUT_SHOW_TEAR;
    buffer &= ~READY_SCANOUT_SHOW_TEAR;
    if (buffer >= READY_SCANOUT_BUFFERS) return INVALID;
    const uint64_t offered = uptime();
    pthread_mutex_lock(&s->lock);
    int rc = epoch != s->epoch ? STALE : busy(s, l, (int)buffer) ? BUSY : 0;
    if (!rc) {
        if (l->newest >= 0) l->buffers[l->newest].pending = false;
        Buffer *b = &l->buffers[buffer];
        b->serial = serial;
        b->tear = tear;
        b->offered_ns = offered;
        l->newest = (int)buffer;
        if (s->composer == l) s->composed = true;
        b->pending = true;
        publish(s);
        pthread_cond_broadcast(&s->changed);
    }
    pthread_mutex_unlock(&s->lock);
    return rc;
}

static void compose(RKScanout *s, RKScanoutLease *library, bool on)
{
    if (on == (s->composer == library)) return;
    s->source = NULL;
    s->due_ns = 0;
    /* A picture with a game and a menu in it is nothing to come back to. The plane
     * keeps it, like any other, until the game's next flip has ended. */
    if (!on && s->composed && game(s) && library->newest >= 0) {
        library->buffers[library->newest].pending = false;
        library->newest = -1;
    }
    s->composed = false;
    s->composer = on ? library : NULL;
}

void rk_scanout_leave(RKScanoutLease *l)
{
    if (!l) return;
    RKScanout *s = l->scanout;
    Buffer dropped[READY_SCANOUT_BUFFERS];
    pthread_mutex_lock(&s->lock);
    if (s->composer == l) compose(s, l, false);
    if (s->source == l) s->source = NULL; /* the library's import keeps the memory alive, nothing else */
    if (s->recorder == l) s->recorder = s->held = NULL;
    l->newest = -1; /* no further flip starts */
    pthread_cond_broadcast(&s->changed);
    for (;;) {
        bool flipping = false;
        for (unsigned b = 0; b < READY_SCANOUT_BUFFERS; ++b) flipping |= l->buffers[b].flipping;
        if (!flipping) break;
        pthread_cond_wait(&s->changed, &s->lock);
    }
    memcpy(dropped, l->buffers, sizeof(dropped));
    memset(l->buffers, 0, sizeof(l->buffers));
    for (unsigned i = 0; i < LEASES; ++i) if (s->leases[i] == l) s->leases[i] = NULL;
    if (s->shown == l) s->shown = NULL;
    if (s->held == l) s->held = NULL; /* only now: the recorder could ask for its picture during the wait */
    Job job = {.drop = dropped, .epoch = s->epoch};
    run_job(s, &job);
    pthread_mutex_unlock(&s->lock);
    free(l);
}

int rk_scanout_compose(RKScanoutLease *l, bool on)
{
    if (l->rank != RK_SCANOUT_LIBRARY) return DENIED;
    RKScanout *s = l->scanout;
    pthread_mutex_lock(&s->lock);
    const int rc = s->composer && s->composer != l ? BUSY : 0;
    if (!rc) {
        compose(s, l, on);
        publish(s);
        pthread_cond_broadcast(&s->changed);
    }
    pthread_mutex_unlock(&s->lock);
    return rc;
}

int rk_scanout_take(RKScanoutLease *l, ReadyScanoutPicture *picture)
{
    *picture = (ReadyScanoutPicture){0};
    if (l->rank != RK_SCANOUT_LIBRARY) return DENIED;
    RKScanout *s = l->scanout;
    pthread_mutex_lock(&s->lock);
    RKScanoutLease *g = game(s);
    const int rc = s->composer != l ? INVALID : !g ? AGAIN : 0;
    if (s->composer == l) {
        s->source = g;
        s->taken = g ? g->newest : 0;
        publish(s);
    }
    if (!rc) *picture = (ReadyScanoutPicture){.image = g->buffers[g->newest].name, .serial = g->buffers[g->newest].serial};
    pthread_mutex_unlock(&s->lock);
    return rc;
}

int rk_scanout_watch(RKScanoutLease *l, ReadyScanoutShown *shown)
{
    *shown = (ReadyScanoutShown){0};
    if (l->rank != RK_SCANOUT_RECORDER) return DENIED;
    RKScanout *s = l->scanout;
    pthread_mutex_lock(&s->lock);
    RKScanoutLease *const now = s->shown;
    if (now && (now->deep || now->wide)) {
        /* The v6 recorder assumes BGRA8 with sRGB primaries. */
        s->held = NULL;
        publish(s);
        pthread_mutex_unlock(&s->lock);
        return UNSUPPORTED;
    }
    s->held = now; /* a former one goes back */
    s->hold = s->plane;
    s->alone_ns = 0;
    if (now) {
        const Buffer *b = &now->buffers[s->plane];
        *shown = (ReadyScanoutShown){.image = b->name, .program = now->number, .serial = l->serial, .flip_ns = l->flip_ns,
            .width = b->image.width, .height = b->image.height, .game = now->rank > RK_SCANOUT_LIBRARY};
        ++s->watched;
    }
    publish(s);
    pthread_mutex_unlock(&s->lock);
    return now ? 0 : AGAIN;
}

int rk_scanout_release(RKScanoutLease *l)
{
    if (l->rank != RK_SCANOUT_RECORDER) return DENIED;
    RKScanout *s = l->scanout;
    pthread_mutex_lock(&s->lock);
    const int rc = s->held ? 0 : STALE;
    s->held = NULL;
    publish(s);
    pthread_mutex_unlock(&s->lock);
    return rc;
}

/* An image that the reader may have, or NULL. */
static const Buffer *readable(const RKScanout *s, const RKScanoutLease *reader, uint32_t image)
{
    const RKScanoutLease *g = game(s);
    for (unsigned i = 0; i < LEASES; ++i) {
        const RKScanoutLease *l = s->leases[i];
        for (unsigned b = 0; l && b < READY_SCANOUT_BUFFERS; ++b)
            if (l->buffers[b].name == image) return (reader == s->recorder ? l->buffers[b].seen && !l->deep && !l->wide : l == g) ? &l->buffers[b] : NULL;
    }
    return NULL;
}

int rk_scanout_lend(RKScanoutLease *l, uint32_t image, unsigned form, RKScanoutFetch fetch, void *context,
                    RKScanoutImage *description)
{
    if (l->rank != RK_SCANOUT_LIBRARY && l->rank != RK_SCANOUT_RECORDER) return DENIED;
    if (!image || form >= RK_SCANOUT_FORMS) return INVALID;
    RKScanout *s = l->scanout;
    pthread_mutex_lock(&s->lock);
    const Buffer *b = readable(s, l, image);
    const int rc = !b ? STALE : b->kept.file[form] < 0 ? UNSUPPORTED : 0;
    if (rc) {
        pthread_mutex_unlock(&s->lock);
        return rc;
    }
    const RKScanoutFiles kept = b->kept;
    RKScanoutImage found = b->image;
    ++s->lending;
    /* The library asks for all of a game's images when its menu opens. The game goes on. */
    pthread_mutex_unlock(&s->lock);
    const int status = fetch(context, kept.task, kept.file[form]);
    pthread_mutex_lock(&s->lock);
    if (!--s->lending) pthread_cond_broadcast(&s->changed);
    pthread_mutex_unlock(&s->lock);
    if (status) return status;
    found.root = found.memory = 0; /* names of the program */
    found.file = 0;
    *description = found;
    return 0;
}

int rk_scanout_configure(RKScanoutLease *l, const char *connector, const uint32_t mode[3])
{
    if (l->rank != RK_SCANOUT_LIBRARY) return DENIED;
    RKScanout *s = l->scanout;
    pthread_mutex_lock(&s->lock);
    const RKScanoutConfigure configure = s->configure;
    void *const context = s->configure_context;
    pthread_mutex_unlock(&s->lock);
    /* It ends in rk_scanout_output(), so not under the lock. */
    return configure ? configure(context, connector, mode) : UNSUPPORTED;
}

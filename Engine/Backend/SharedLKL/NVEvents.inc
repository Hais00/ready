/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * One sleeping thread per client. It is a Linux task of its own with its own
 * references to the client's event files, so the worker stays free. */
#include "EventPage.h"
#include <lkl/linux/fcntl.h>
#include <lkl/asm-generic/poll.h>
#include <mach/mach_vm.h>

typedef struct EventPump {
    pthread_t thread;
    pthread_mutex_t lock;
    pthread_cond_t changed;
    RKEventPage *page;
    int process, kick; /* worker's pid and eventfd number */
    bool stop, failed;
    unsigned asked, done; /* changes requested and taken over */
    struct { uint64_t id; int fd; } wanted[RK_EVENT_FILES];
    uint64_t wakeups;
} EventPump;

static void *pump_events(void *context)
{
    EventPump *p = context;
    /* GPU completions wake the game through here: its frames, and its flips. */
    (void)pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    struct lkl_pollfd polls[RK_EVENT_FILES];
    uint64_t held[RK_EVENT_FILES] = {0};
    for (unsigned i = 0; i < RK_EVENT_FILES; ++i) polls[i] = (struct lkl_pollfd){.fd = -1};
    int pid, uid;
    int worker = rk_enter_task(&pid, &uid) ? -1 : (int)lkl_sys_pidfd_open(p->process, 0);
    if (worker >= 0) polls[0] = (struct lkl_pollfd){.fd = (int)lkl_sys_pidfd_getfd(worker, p->kick, 0), .events = LKL_POLLIN};
    bool bad = worker < 0 || polls[0].fd < 0;
    unsigned used = 1; /* the slots are handed out from the lowest */
    for (;;) {
        pthread_mutex_lock(&p->lock);
        for (unsigned i = 1; i < RK_EVENT_FILES; ++i) {
            if (held[i] == p->wanted[i].id) continue;
            if (polls[i].fd >= 0) (void)lkl_sys_close((unsigned)polls[i].fd);
            polls[i] = (struct lkl_pollfd){.fd = -1};
            if (p->wanted[i].id && !bad) {
                int fd = (int)lkl_sys_pidfd_getfd(worker, p->wanted[i].fd, 0);
                if (fd < 0) bad = true;
                else polls[i] = (struct lkl_pollfd){.fd = fd, .events = LKL_POLLIN | LKL_POLLPRI};
            }
            held[i] = p->wanted[i].id;
        }
        used = RK_EVENT_FILES;
        while (used > 1 && polls[used - 1].fd < 0) --used;
        p->failed |= bad;
        p->done = p->asked;
        const bool stop = p->stop;
        pthread_cond_broadcast(&p->changed);
        while (bad && !p->stop && p->done == p->asked) pthread_cond_wait(&p->changed, &p->lock);
        pthread_mutex_unlock(&p->lock);
        if (stop) break;
        if (bad) continue;
        long ready = lkl_sys_ppoll(polls, used, NULL, NULL, 0);
        if (ready < 0 && ready != -LKL_EINTR) { bad = true; continue; }
        uint64_t drained;
        if (polls[0].revents) (void)lkl_sys_read((unsigned)polls[0].fd, (char *)&drained, sizeof(drained));
        bool news = false;
        for (unsigned i = 1; i < used; ++i) {
            if (polls[i].fd < 0 || !polls[i].revents) continue;
            /* A lost card reports an error for ever. Say it once. */
            if (polls[i].revents & (LKL_POLLERR | LKL_POLLHUP | LKL_POLLNVAL)) polls[i].events = 0, bad = true;
            atomic_fetch_add(&p->page->pending[i], 1);
            news = true;
        }
        if (news) { rk_events_wake(p->page); ++p->wakeups; }
    }
    for (unsigned i = 0; i < RK_EVENT_FILES; ++i) if (polls[i].fd >= 0) (void)lkl_sys_close((unsigned)polls[i].fd);
    if (worker >= 0) (void)lkl_sys_close((unsigned)worker);
    return NULL;
}

/* Returns once the pump holds exactly the wanted files. */
static int pump_update(Session *s, EventPump *p)
{
    const uint64_t one = 1;
    pthread_mutex_lock(&p->lock);
    const unsigned mine = ++p->asked;
    pthread_cond_broadcast(&p->changed);
    pthread_mutex_unlock(&p->lock);
    (void)lkl_sys_write((unsigned)s->kick, (const char *)&one, sizeof(one));
    pthread_mutex_lock(&p->lock);
    while ((int)(p->done - mine) < 0) pthread_cond_wait(&p->changed, &p->lock);
    const bool failed = p->failed;
    pthread_mutex_unlock(&p->lock);
    return failed ? -LKL_EIO : 0;
}

static int event_page(Session *s, Reply *out)
{
    uint64_t nonce;
    memcpy(&nonce, s->worker->stage, sizeof(nonce));
    if (s->pump || s->kick <= 0) {
        rk_grants_flush(s->worker->grants);
        fprintf(stderr, "RK_EVENTS_REFUSED again=%d kick=%d\n", s->pump != NULL, s->kick);
        return -LKL_EBUSY;
    }
    EventPump *p = calloc(1, sizeof(*p));
    mach_vm_address_t page = 0;
    if (!p || mach_vm_allocate(mach_task_self(), &page, RK_EVENT_BYTES, VM_FLAGS_ANYWHERE)) { free(p); return -LKL_ENOMEM; }
    *p = (EventPump){.lock = PTHREAD_MUTEX_INITIALIZER, .changed = PTHREAD_COND_INITIALIZER,
                     .page = (RKEventPage *)page, .process = s->worker->task, .kick = s->kick};
    int rc = rk_memory_lend(page, RK_EVENT_BYTES, s->worker->grants, &s->worker->peer, nonce, true) ? -LKL_EACCES : 0;
    if (!rc && pthread_create(&p->thread, NULL, pump_events, p)) rc = -LKL_EAGAIN;
    if (rc) {
        rk_grants_flush(s->worker->grants);
        (void)mach_vm_deallocate(mach_task_self(), page, RK_EVENT_BYTES);
        free(p);
        return rc;
    }
    s->pump = p;
    out->token = RK_EVENT_BYTES;
    return 0;
}

static int watch_file(Session *s, const File *f, bool on, unsigned *slot)
{
    EventPump *p = s->pump;
    *slot = 0;
    if (!p) return on ? -LKL_EINVAL : 0;
    unsigned free_slot = 0;
    for (unsigned i = 1; i < RK_EVENT_FILES; ++i) {
        if (p->wanted[i].id == f->id) *slot = i;
        else if (!p->wanted[i].id && !free_slot) free_slot = i;
    }
    if (on == (*slot != 0)) return 0;
    if (on && !free_slot) return -LKL_ENOSPC;
    const unsigned at = on ? free_slot : *slot;
    pthread_mutex_lock(&p->lock);
    p->wanted[at].id = on ? f->id : 0;
    p->wanted[at].fd = f->fd;
    pthread_mutex_unlock(&p->lock);
    *slot = at;
    return pump_update(s, p);
}

static void end_events(Session *s)
{
    EventPump *p = s->pump;
    if (p) {
        pthread_mutex_lock(&p->lock);
        p->stop = true;
        pthread_mutex_unlock(&p->lock);
        (void)pump_update(s, p);
        pthread_join(p->thread, NULL);
        s->worker->wakeups = p->wakeups;
        /* A client that keeps its view keeps only this abandoned page. */
        (void)mach_vm_deallocate(mach_task_self(), (uintptr_t)p->page, RK_EVENT_BYTES);
        free(p);
        s->pump = NULL;
    }
    if (s->kick > 0) (void)lkl_sys_close((unsigned)s->kick);
    s->kick = 0;
}

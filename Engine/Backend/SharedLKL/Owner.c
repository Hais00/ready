/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only */
#include "Owner.h"
#include "Driver.h"
#include "LinuxDRM.h"
#include <lkl_host.h>
#include <lkl/linux/stat.h>
#include <lkl/linux/fcntl.h>

/* Resource IDs, unlike Linux file numbers, are never resolved outside a
 * single live worker. A recipient gets a fresh ID after PRIME import. */
struct RKEntry {
    RKBuffer buffer;
    uint64_t id;
    RKEntry *next;
};

int rk_link_init(RKLink *link)
{
    *link = (RKLink){0};
    int rc = pthread_mutex_init(&link->lock, NULL);
    if (!rc) {
        rc = pthread_cond_init(&link->cv, NULL);
        if (rc) pthread_mutex_destroy(&link->lock);
    }
    return rc;
}

void rk_link_destroy(RKLink *link)
{
    pthread_cond_destroy(&link->cv);
    pthread_mutex_destroy(&link->lock);
}

void rk_link_exit(RKLink *link, bool ok)
{
    pthread_mutex_lock(&link->lock);
    if (ok) link->reaped = true;
    else link->aborted = true;
    pthread_cond_broadcast(&link->cv);
    pthread_mutex_unlock(&link->lock);
}

static bool wait_for(RKLink *link, unsigned op)
{
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += 45;
    while (!link->aborted) {
        if (op == RK_TEST_EXITED ? link->reaped :
            op == RK_TEST_START ? link->arrived == 2 : link->offer != NULL) return true;
        if (pthread_cond_timedwait(&link->cv, &link->lock, &deadline)) break;
    }
    return false;
}

static RKEntry **lookup(RKWorker *w, uint64_t id)
{
    RKEntry **it = &w->entries;
    while (*it && (*it)->id != id) it = &(*it)->next;
    return it;
}

static void install(RKWorker *w, RKEntry *e, Reply *out, uint64_t exclude)
{
    do { e->id = token(); } while (e->id == exclude || *lookup(w, e->id));
    e->next = w->entries;
    w->entries = e;
    out->token = e->id;
}

static int drop(RKWorker *w, RKEntry **cursor)
{
    RKEntry *e = *cursor;
    *cursor = e->next;
    int status = rk_release(&w->task, &e->buffer);
    free(e);
    return status;
}

static int rendezvous(RKWorker *w, const Request *r, Reply *out)
{
    unsigned role = w->join.hello.role;
    RKLink *link = w->link;
    if (role != RK_READER) return -LKL_EPERM;
    pthread_mutex_lock(&link->lock);
    int status = 0;
    if (r->op != RK_TEST_EXITED && link->taken) status = -LKL_EALREADY;
    else if (!wait_for(link, r->op)) status = -LKL_ECANCELED;
    else if (r->op == RK_OBSERVE) out->token = link->offer->id;
    else if (r->op == RK_ACCEPT) {
        if (!link->sender || !link->offer || link->offer->id != r->resource) status = -LKL_EACCES;
        else {
            /* The grantor cannot close or recycle either descriptor until
             * both pidfd_getfd operations complete. No poll under this lock. */
            RKEntry *e = calloc(1, sizeof(*e));
            status = e ? rk_import(&w->task, &link->sender->task, &link->offer->buffer,
                                   &e->buffer) : -LKL_ENOMEM;
            if (status) free(e);
            else {
                install(w, e, out, link->offer->id);
                link->taken = true;
                link->sender = NULL;
                link->offer = NULL;
                ++w->transfers;
            }
        }
    }
    pthread_mutex_unlock(&link->lock);
    return status;
}

static int align_test(RKWorker *w)
{
    if (w->start) return -LKL_EALREADY;
    if (w->join.flags & RK_ALIGN) {
        RKLink *link = w->link;
        pthread_mutex_lock(&link->lock);
        ++link->arrived;
        pthread_cond_broadcast(&link->cv);
        bool paired = wait_for(link, RK_TEST_START);
        pthread_mutex_unlock(&link->lock);
        if (!paired) return -LKL_ECANCELED;
    }
    w->start = rk_now();
    w->begin_request = w->requests;
    return 0;
}

static int node(RKWorker *w, uint64_t id)
{
    /* Existence only. Never hand a display, control or MMIO fd to a client. */
    static const char *const paths[NODE_COUNT] = {NULL, "/dev/nvidiactl", "/dev/nvidia0",
        "/dev/nvidia-uvm", "/dev/nvidia-modeset", "/dev/dri/renderD128", "/dev/dri/card0",
        "/dev/mods", "/proc/driver/nvidia/params", "/sys/module/nvidia/initstate"};
    if (!id || id >= NODE_COUNT) return -LKL_EINVAL;
    struct lkl_stat st = {0};
    int rc = (int)lkl_sys_fstatat(LKL_AT_FDCWD, paths[id], &st, 0);
    if (rc) return rc;
    return id == RENDER ? rk_is_vgem(w->task.render) : -LKL_EACCES;
}

static int dispatch(RKWorker *w, const Request *r, Reply *out)
{
    const Hello *h = &w->join.hello;
    if (r->version != RK_VERSION || r->size != sizeof(*r) || r->generation != h->generation ||
        r->client != h->client) return -LKL_EACCES;
    if (r->direction != (r->op == RK_WRITE_END ? TO_OWNER : FROM_OWNER)) return -LKL_EINVAL;
    if (r->op >= RK_DRM_OPEN && r->op <= RK_FILE_CLOSE) {
        RKEntry *allowed = r->op == RK_PRIME_IMPORT ? *lookup(w, r->offset) : NULL;
        return rk_driver_call(w, r, out, allowed ? &allowed->buffer : NULL);
    }
    if (r->op == RK_WRITE_END || r->op == RK_READ) {
        if (!r->length || r->offset > RK_LENGTH || r->length > RK_LENGTH - r->offset)
            return -LKL_EINVAL;
    } else if (r->offset || r->length) return -LKL_EINVAL;

    RKLink *link = w->link;
    switch (r->op) {
    case RK_CREATE: {
        if (r->resource) return -LKL_EINVAL;
        RKEntry *e = calloc(1, sizeof(*e));
        if (!e) return -LKL_ENOMEM;
        int status = rk_create(&w->task, &e->buffer);
        if (status) free(e);
        else install(w, e, out, 0);
        return status;
    }
    case RK_TEST_START: return r->resource ? -LKL_EINVAL : align_test(w);
    case RK_TEST_READY:
        if (r->resource || !w->start || w->end) return -LKL_EINVAL;
        w->end = rk_now();
        w->between = w->requests - w->begin_request - 1;
        return 0;
    case RK_OBSERVE: case RK_TEST_EXITED:
        if (r->resource) return -LKL_EINVAL;
        return rendezvous(w, r, out);
    case RK_ACCEPT: return !r->resource ? -LKL_EINVAL : rendezvous(w, r, out);
    case RK_QUERY_NODE: return node(w, r->resource);
    case RK_BYE: return r->resource ? -LKL_EINVAL : 0;
    case RK_DROP: case RK_WRITE_BEGIN: case RK_OFFER: case RK_POST: case RK_EVENT:
    case RK_WRITE_END: case RK_POLL: case RK_WAIT: case RK_READ: break;
    default: return -LKL_EOPNOTSUPP;
    }

    RKEntry **ptr = lookup(w, r->resource);
    if (!*ptr) return -LKL_EBADF;
    RKBuffer *b = &(*ptr)->buffer;
    int rc;
    switch (r->op) {
    case RK_DROP:
        pthread_mutex_lock(&link->lock);
        bool in_use = link->offer == *ptr;
        pthread_mutex_unlock(&link->lock);
        return in_use ? -LKL_EBUSY : drop(w, ptr);
    case RK_WRITE_BEGIN: return rk_begin_write(&w->task, b);
    case RK_OFFER:
        if (h->role != RK_PRODUCER || !b->writer || !b->writable) return -LKL_EPERM;
        pthread_mutex_lock(&link->lock);
        rc = link->offer || link->taken || link->aborted ? -LKL_EALREADY : 0;
        if (!rc) {
            link->sender = w;
            link->offer = *ptr;
            pthread_cond_broadcast(&link->cv);
        }
        pthread_mutex_unlock(&link->lock);
        return rc;
    case RK_POST: return rk_post_event(b);
    case RK_EVENT: return rk_wait_event(&w->task, b, RK_WAIT_MS);
    case RK_POLL: return rk_wait_sync(&w->task, b, 0);
    case RK_WAIT: return rk_wait_sync(&w->task, b, RK_WAIT_MS);
    case RK_WRITE_END:
        if (h->role == RK_PRODUCER) {
            pthread_mutex_lock(&link->lock);
            bool granted = link->taken;
            pthread_mutex_unlock(&link->lock);
            if (!granted) return -LKL_EACCES;
        }
        rc = rk_copy(&w->task, b, r->offset, w->stage, r->length, true);
        if (!rc) rc = rk_check_backing(b, r->offset, w->stage, r->length);
        return rc ? rc : rk_signal(&w->task, b);
    case RK_READ: return rk_copy(&w->task, b, r->offset, w->stage, r->length, false);
    default: return -LKL_EOPNOTSUPP;
    }
}

void *rk_serve(void *opaque)
{
    RKWorker *w = opaque;
    w->status = rk_open(&w->task);
    const bool opened = !w->status;
    while (!w->status) {
        Request r;
        if (!recv_all(w->socket, &r, sizeof(r))) break;
        if (w->requests == UINT64_MAX || r.serial != ++w->requests) {
            w->status = -LKL_EPROTO;
            break;
        }
        Reply answer = {.version = RK_VERSION, .size = sizeof(answer),
                        .generation = w->join.hello.generation, .serial = r.serial};
        answer.status = dispatch(w, &r, &answer);
        if (answer.status) ++w->rejected;
        if (!send_all(w->socket, &answer, sizeof(answer))) break;
        if (r.op == RK_BYE && !answer.status) { w->complete = true; break; }
    }
    RKLink *link = w->link;
    pthread_mutex_lock(&link->lock);
    if (link->sender == w) {
        link->offer = NULL;
        link->sender = NULL;
        link->aborted = true;
    }
    if (!w->complete && !(w->join.flags & RK_DROP_TEST)) link->aborted = true;
    pthread_cond_broadcast(&link->cv);
    pthread_mutex_unlock(&link->lock);
    if (rk_driver_close(w)) w->status = -LKL_EIO;
    while (w->entries) {
        int status = drop(w, &w->entries);
        if (status) w->status = status;
    }
    if (opened) {
        int status = rk_close(&w->task);
        if (status) w->status = status;
    }
    shutdown(w->socket, SHUT_RDWR);
    return NULL;
}

// SPDX-License-Identifier: GPL-3.0-only
// An AF_UNIX stream sent with SCM_RIGHTS can be disconnected on Darwin
// when the sender closes the last installed descriptor before recvmsg.
// Keep a reference until the peer takes (or drops) the control message.
#include "net/net_priv.h"
#include <fcntl.h>
#include <sys/event.h>
#include <unistd.h>

struct handoff {
    int ack;
    int socket;
    struct handoff *next;
};

static struct handoff *pending; // protected across fork by LKD's net_lock
static int queue = -1;

static void *reap(void *unused)
{
    (void)unused;
    pthread_setname_np("ready-arm64-rights");
    for (;;) {
        struct kevent event;
        int n = kevent(queue, NULL, 0, &event, 1, NULL);
        if (n < 0 && errno == EINTR) continue;
        if (n != 1) _exit(70);
        net_lock();
        struct handoff **link = &pending;
        while (*link && *link != event.udata) link = &(*link)->next;
        if (*link) {
            struct handoff *held = *link;
            *link = held->next;
            close(held->socket);
            close(held->ack);
            free(held);
        }
        net_unlock();
    }
}

static int start_queue(void)
{
    if (queue >= 0) return 0;
    queue = kqueue();
    if (queue < 0) return (int)LKD_HOST_ERR();
    pthread_t thread;
    if (pthread_create(&thread, NULL, reap, NULL)) {
        close(queue);
        queue = -1;
        return -LX_EAGAIN;
    }
    pthread_detach(thread);
    return 0;
}

void ready_handoff_after_fork(void)
{
    // kqueues and the waiting thread were not inherited.
    queue = -1;
    while (pending) {
        struct handoff *held = pending;
        pending = held->next;
        close(held->socket);
        close(held->ack);
        free(held);
    }
}

int ready_handoff_stream(lkd_fdobj *o, int *fds, int cap)
{
    if (cap < 3) return -LX_ETOOMANYREFS;
    struct handoff *held = calloc(1, sizeof *held);
    if (!held) return -LX_ENOMEM;
    int p[2] = {-1, -1}, record = -1, wire = -1;
    held->socket = -1;
    net_lock();
    int rc = start_queue();
    if (rc < 0) goto fail;
    rc = lkd_fdrec_export(LKD_FDREC_STREAM, atomic_load(&o->status_flags), NULL, 0, &record);
    if (rc < 0) goto fail;
    if (pipe(p) || fcntl(p[0], F_SETFD, FD_CLOEXEC) < 0 ||
        fcntl(p[1], F_SETFD, FD_CLOEXEC) < 0 ||
        (held->socket = fcntl(o->host_fd, F_DUPFD_CLOEXEC, 0)) < 0 ||
        (wire = fcntl(o->host_fd, F_DUPFD_CLOEXEC, 0)) < 0) {
        rc = (int)LKD_HOST_ERR();
        goto fail;
    }
    held->ack = p[0];
    struct kevent ev;
    EV_SET(&ev, held->ack, EVFILT_READ, EV_ADD | EV_ONESHOT, 0, 0, held);
    if (kevent(queue, &ev, 1, NULL, 0, NULL) < 0) {
        rc = (int)LKD_HOST_ERR();
        goto fail;
    }
    held->next = pending;
    pending = held;
    // The writer's final close wakes the reaper, including failed sendmsg,
    // a discarded message, or a peer dying with unread control data.
    fds[0] = record;
    fds[1] = p[1];
    fds[2] = wire;
    net_unlock();
    return 3;
fail:
    if (record >= 0) close(record);
    if (p[0] >= 0) close(p[0]);
    if (p[1] >= 0) close(p[1]);
    if (held->socket >= 0) close(held->socket);
    if (wire >= 0) close(wire);
    net_unlock();
    free(held);
    return rc;
}

/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only */
#pragma once
#include "Channel.h"
#include "Render.h"

/* A one-use directed relationship. Separate links have independent locks.
 * They are only needed while a client explicitly shares a resource. */
typedef struct RKEntry RKEntry;
typedef struct RKWorker RKWorker;
typedef struct {
    pthread_mutex_t lock;
    pthread_cond_t cv;
    RKWorker *sender;
    RKEntry *offer;
    unsigned arrived;
    bool aborted, reaped, taken;
} RKLink;

struct RKWorker {
    RKJoin join;
    RKLink *link;
    int socket;
    unsigned char *stage;
    RKRender task;
    RKEntry *entries;
    struct RKFile *files;
    uint64_t requests, rejected, start, end, begin_request, between, transfers;
    int status;
    bool complete;
};

int rk_link_init(RKLink *link);
void rk_link_destroy(RKLink *link);
void rk_link_exit(RKLink *link, bool ok);
void *rk_serve(void *opaque);

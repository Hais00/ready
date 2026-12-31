/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only */
#pragma once
#include "Control.h"
#include "NVSession.h"

typedef struct RmChild {
    NvHandle handle;
    uint32_t alias, parent, kind;
    uint64_t domain;
    /* A register view: RM's own address stays here, the client has a name. */
    uint64_t linear;
    uint32_t view, view_device;
    struct Custody *custody; /* the window of its memory, also after the view was returned */
    uint64_t bytes;  /* of video memory this client allocated, as RM returned them */
    uint64_t system; /* of the Mac's memory, which the card reaches by DMA */
    uint64_t origin; /* the same for every name of one video memory */
    struct RmChild *next;
} RmChild;
typedef struct RmClient {
    NvHandle handle;
    uint32_t alias;
    bool attached;
    RmChild *children;
    struct RmClient *next;
} RmClient;
typedef struct File {
    unsigned node;
    uint64_t id;
    int fd;
    RmClient *roots;
    bool linked, pinned_gpu, exported;
    uint64_t origin, bytes; /* of the one object exported to it. For a lent file only the bytes */
    uint64_t control;
    struct File *next;
} File;
typedef struct {
    RKControl *worker;
    int root;
    char name[48];
    File *files;
    uint32_t gpu_id;
    bool identified, gpu_zero;
    bool have_instance;
    uint32_t device_instance, subdevice_instance;
    struct Custody *custody;
    int custody_fd, kick;
    int scope_fd, scope_bytes; /* the switch of buffer_request() */
    char scope[12];
    bool sealed;
    struct EventPump *pump;
    NvHandle custody_client, custody_device;
    struct RKScanoutLease *lease;
    struct UvmSpace *uvm; /* CUDA's unified spaces, NVUvm.inc. None until it opens one */
    struct Managed *managed; /* CUDA's managed memory: the client's own address space, NVManaged.inc */
    struct RKScanoutPage *scanout_page;
    int lent_file; /* from fetch_lent() to scanout_lend() */
    struct AmdState *amd; /* an AMD card's client, AMDSession.inc */
} Session;

/* A single UMD can legitimately open multiple RM clients. Resolve share
 * requests only within the authenticated worker. A different process,
 * stale file, or ambiguous handle cannot identify a live source here. */
static inline RmClient *own_root(Session *session, uint32_t alias)
{
    if (!alias) return NULL;
    for (File *f = session->files; f; f = f->next) {
        if (f->node != CONTROL) continue;
        for (RmClient *p = f->roots; p; p = p->next)
            if (p->alias == alias) return p;
    }
    return NULL;
}

/* NVOS02 is the legacy by-value object name API. Reserve an unused
 * name only in this root. An alias chosen by the ELF never selects it. */
static inline NvHandle next_memory_name(RmClient *root, uint32_t client_name)
{
    for (NvHandle candidate = 1; candidate != UINT32_MAX; ++candidate) {
        if (candidate == root->handle || candidate == client_name) continue;
        RmChild *c = root->children;
        while (c && c->handle != candidate) c = c->next;
        if (!c) return candidate;
    }
    return 0;
}

static inline bool private_share(Session *session, RmClient *current, NV0080_ALLOC_PARAMETERS *params,
                                 uint64_t *domain)
{
    if (!current || own_root(session, current->alias) != current || !session->have_instance ||
        params->deviceId != session->device_instance) return false;
    RmClient *source = params->hClientShare ? own_root(session, params->hClientShare) : current;
    if (!source || !rk_private_device(params, source->alias)) return false;
    uint64_t key = 0;
    if (source != current) {
        for (RmChild *c = source->children; c; c = c->next) {
            if (c->kind != NV01_DEVICE_0) continue;
            if (!c->domain || (key && key != c->domain)) return false;
            key = c->domain;
        }
        if (!key) return false;
    }
    *domain = key ? key : token();
    params->hClientShare = source->handle;
    return true;
}

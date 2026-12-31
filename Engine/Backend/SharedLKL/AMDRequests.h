/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * The typed requests of an AMD client: the render node calls of RADV, one kind each.
 *
 * Neither side sends an ioctl number. The client names a kind from the closed list
 * below and sends the argument structure followed by the arrays it points to, in an
 * order that both sides compute from the argument alone. The owner copies all of it
 * out of the shared stage before it looks at it, computes the sizes again from its
 * own copy, points the structure at that copy and only then calls the driver. Every
 * handle is one of the client's own Linux file, so the driver itself keeps clients
 * apart: each one has its own file, contexts and GPU virtual memory.
 *
 * Absolute timeouts are in the client's clock, not the kernel's. The owner always
 * asks the kernel with no time to wait; a client that has to wait arms an event and
 * sleeps on its event page (RK_AMD_ARM), so a waiting thread never holds the channel
 * that another thread needs to submit the work it waits for. */
#pragma once
#include "AMDUapi.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum RKAmdKind {
    RKA_VERSION = 1, RKA_GET_CAP, RKA_GEM_CLOSE, RKA_PRIME_TO_FD, RKA_PRIME_TO_HANDLE,
    RKA_SYNCOBJ_CREATE, RKA_SYNCOBJ_DESTROY, RKA_SYNCOBJ_TO_FD, RKA_SYNCOBJ_TO_HANDLE,
    RKA_SYNCOBJ_WAIT, RKA_SYNCOBJ_RESET, RKA_SYNCOBJ_SIGNAL, RKA_SYNCOBJ_TIMELINE_WAIT,
    RKA_SYNCOBJ_QUERY, RKA_SYNCOBJ_TRANSFER, RKA_SYNCOBJ_TIMELINE_SIGNAL,
    RKA_GEM_CREATE, RKA_GEM_MMAP, RKA_CTX, RKA_BO_LIST, RKA_CS, RKA_INFO, RKA_GEM_METADATA,
    RKA_GEM_WAIT_IDLE, RKA_GEM_VA, RKA_WAIT_CS, RKA_GEM_OP, RKA_WAIT_FENCES, RKA_FENCE_TO_HANDLE,
    RKA_SYNC_MERGE, /* files[0] and files[1]: the two sync files */
    RKA_KINDS
};

typedef struct {
    unsigned long request; /* the Linux number with the size the kernel of the owner knows */
    uint16_t smallest;     /* older user space may send less: the kernel fills the rest with zeros */
} RKAKind;

static inline const RKAKind *rka_kind(unsigned kind)
{
    static const RKAKind kinds[RKA_KINDS] = {
        [RKA_VERSION] = {RKA_IOCTL_VERSION, 64},
        [RKA_GET_CAP] = {RKA_IOCTL_GET_CAP, 16},
        [RKA_GEM_CLOSE] = {RKA_IOCTL_GEM_CLOSE, 8},
        [RKA_PRIME_TO_FD] = {RKA_IOCTL_PRIME_HANDLE_TO_FD, 12},
        [RKA_PRIME_TO_HANDLE] = {RKA_IOCTL_PRIME_FD_TO_HANDLE, 12},
        [RKA_SYNCOBJ_CREATE] = {RKA_IOCTL_SYNCOBJ_CREATE, 8},
        [RKA_SYNCOBJ_DESTROY] = {RKA_IOCTL_SYNCOBJ_DESTROY, 8},
        [RKA_SYNCOBJ_TO_FD] = {RKA_IOCTL_SYNCOBJ_HANDLE_TO_FD, 16},
        [RKA_SYNCOBJ_TO_HANDLE] = {RKA_IOCTL_SYNCOBJ_FD_TO_HANDLE, 16},
        [RKA_SYNCOBJ_WAIT] = {RKA_IOCTL_SYNCOBJ_WAIT, 32},
        [RKA_SYNCOBJ_RESET] = {RKA_IOCTL_SYNCOBJ_RESET, 16},
        [RKA_SYNCOBJ_SIGNAL] = {RKA_IOCTL_SYNCOBJ_SIGNAL, 16},
        [RKA_SYNCOBJ_TIMELINE_WAIT] = {RKA_IOCTL_SYNCOBJ_TIMELINE_WAIT, 40},
        [RKA_SYNCOBJ_QUERY] = {RKA_IOCTL_SYNCOBJ_QUERY, 24},
        [RKA_SYNCOBJ_TRANSFER] = {RKA_IOCTL_SYNCOBJ_TRANSFER, 32},
        [RKA_SYNCOBJ_TIMELINE_SIGNAL] = {RKA_IOCTL_SYNCOBJ_TIMELINE_SIGNAL, 24},
        [RKA_GEM_CREATE] = {RKA_IOCTL_GEM_CREATE, 32},
        [RKA_GEM_MMAP] = {RKA_IOCTL_GEM_MMAP, 8},
        [RKA_CTX] = {RKA_IOCTL_CTX, 16},
        [RKA_BO_LIST] = {RKA_IOCTL_BO_LIST, 24},
        [RKA_CS] = {RKA_IOCTL_CS, 24},
        [RKA_INFO] = {RKA_IOCTL_INFO, 32},
        [RKA_GEM_METADATA] = {RKA_IOCTL_GEM_METADATA, 288},
        [RKA_GEM_WAIT_IDLE] = {RKA_IOCTL_GEM_WAIT_IDLE, 16},
        [RKA_GEM_VA] = {RKA_IOCTL_GEM_VA, 40},
        [RKA_WAIT_CS] = {RKA_IOCTL_WAIT_CS, 32},
        [RKA_GEM_OP] = {RKA_IOCTL_GEM_OP, 16},
        [RKA_WAIT_FENCES] = {RKA_IOCTL_WAIT_FENCES, 24},
        [RKA_FENCE_TO_HANDLE] = {RKA_IOCTL_FENCE_TO_HANDLE, 32},
        [RKA_SYNC_MERGE] = {RKA_IOCTL_SYNC_MERGE, 48},
    };
    return kind && kind < RKA_KINDS ? &kinds[kind] : NULL;
}

/* The kind of a Linux number that a client may send with any size the kernel accepts. */
static inline unsigned rka_kind_of(unsigned long request)
{
    for (unsigned kind = 1; kind < RKA_KINDS; ++kind) {
        const RKAKind *k = rka_kind(kind);
        const unsigned size = RKA_SIZE(request);
        /* The kernel copies by its own table, not by the caller's bits: Mesa sends GEM_VA, which
         * Linux declares write-only, as write-and-read (drm_ioctl_write_read), and Linux takes it. */
        const bool direction = RKA_DIR(request) == RKA_DIR(k->request) || (RKA_DIR(k->request) == 1 && RKA_DIR(request) == 3);
        if (RKA_TYPE(request) == RKA_TYPE(k->request) && RKA_NR(request) == RKA_NR(k->request) &&
            direction && size >= k->smallest && size <= RKA_SIZE(k->request))
            return kind;
    }
    return 0;
}

/* Bounds of one call, the same on both sides. */
enum {
    RKA_ARG_ROOM = 512,            /* the argument, zero filled to the kernel's size */
    RKA_HEADER = 64,               /* RKACall */
    RKA_PAYLOAD_MOST = 4u << 20,   /* what a call may carry in all, in pieces of RK_LENGTH */
    RKA_CHUNKS_MOST = 64,
    RKA_HANDLES_MOST = 65536,
    RKA_INFO_MOST = 60 * 1024,     /* what one query may answer */
    RKA_ENTRIES_MOST = 4096,       /* GEM_OP mapping entries */
};

/* At the start of the stage, or of the payload when the call came in pieces. */
typedef struct {
    uint32_t kind, arg_size;
    uint64_t files[2];   /* the owner's names of descriptors the call refers to (imports) */
    uint64_t arm;        /* for waits: the event whose eventfd the owner drains before it looks */
    uint64_t made;       /* answer: the owner's name of a descriptor the call made (exports) */
    uint32_t nested;     /* bytes after the argument */
    uint32_t answered;   /* RKA_ANSWERED in an answer: the owner wrote it, whatever its status */
    uint32_t reserved[4];
} RKACall;
enum { RKA_ANSWERED = 0x524b4131 };
_Static_assert(sizeof(RKACall) == RKA_HEADER, "AMD call header");

/* Request.offset of RK_AMD_CALL: the payload came in pieces with RK_AMD_PUT first. */
enum { RKA_STAGED = 1 };

/* One array after the argument. In: the client fills it. Out: the kernel does. */
typedef struct { uint64_t bytes; bool in, out; } RKARegion;
enum { RKA_REGIONS = 3 };

static inline uint64_t rka_round(uint64_t n) { return (n + 7) & ~UINT64_C(7); }

/* The arrays of every kind but the command submission, from the argument alone.
 * Returns the number of regions, or -1 for an argument the owner refuses. */
static inline int rka_regions(unsigned kind, const void *arg, RKARegion out[RKA_REGIONS])
{
    for (unsigned i = 0; i < RKA_REGIONS; ++i) out[i] = (RKARegion){0, false, false};
    switch (kind) {
    case RKA_VERSION: {
        const struct rka_version *v = arg;
        if (v->name_len > 4096 || v->date_len > 4096 || v->desc_len > 4096) return -1;
        out[0] = (RKARegion){v->name_len, false, true};
        out[1] = (RKARegion){v->date_len, false, true};
        out[2] = (RKARegion){v->desc_len, false, true};
        return 3;
    }
    case RKA_SYNCOBJ_WAIT: {
        const struct rka_syncobj_wait *w = arg;
        if (!w->count_handles || w->count_handles > RKA_HANDLES_MOST) return -1;
        out[0] = (RKARegion){(uint64_t)w->count_handles * 4, true, false};
        return 1;
    }
    case RKA_SYNCOBJ_TIMELINE_WAIT: {
        const struct rka_syncobj_timeline_wait *w = arg;
        if (!w->count_handles || w->count_handles > RKA_HANDLES_MOST) return -1;
        out[0] = (RKARegion){(uint64_t)w->count_handles * 4, true, false};
        out[1] = (RKARegion){w->points ? (uint64_t)w->count_handles * 8 : 0, true, false};
        return 2;
    }
    case RKA_SYNCOBJ_RESET: case RKA_SYNCOBJ_SIGNAL: {
        const struct rka_syncobj_array *a = arg;
        if (!a->count_handles || a->count_handles > RKA_HANDLES_MOST) return -1;
        out[0] = (RKARegion){(uint64_t)a->count_handles * 4, true, false};
        return 1;
    }
    case RKA_SYNCOBJ_QUERY: case RKA_SYNCOBJ_TIMELINE_SIGNAL: {
        const struct rka_syncobj_timeline_array *a = arg;
        if (!a->count_handles || a->count_handles > RKA_HANDLES_MOST) return -1;
        out[0] = (RKARegion){(uint64_t)a->count_handles * 4, true, false};
        out[1] = (RKARegion){(uint64_t)a->count_handles * 8, kind == RKA_SYNCOBJ_TIMELINE_SIGNAL, kind == RKA_SYNCOBJ_QUERY};
        return 2;
    }
    case RKA_BO_LIST: {
        const union rka_bo_list *l = arg;
        if (l->in.operation == RKA_BO_LIST_OP_DESTROY) return 0;
        if (l->in.bo_number > RKA_HANDLES_MOST || l->in.bo_info_size > 64 || (l->in.bo_number && !l->in.bo_info_size))
            return -1;
        out[0] = (RKARegion){(uint64_t)l->in.bo_number * l->in.bo_info_size, true, false};
        return 1;
    }
    case RKA_INFO: {
        const struct rka_info *i = arg;
        if (!i->return_size || i->return_size > RKA_INFO_MOST) return -1;
        out[0] = (RKARegion){i->return_size, false, true};
        return 1;
    }
    case RKA_GEM_VA: {
        const struct rka_gem_va *v = arg;
        if (v->num_syncobj_handles > 256) return -1;
        out[0] = (RKARegion){(uint64_t)v->num_syncobj_handles * 4, true, false};
        return 1;
    }
    case RKA_GEM_OP: {
        const struct rka_gem_op *o = arg;
        if (o->op == RKA_GEM_OP_GET_GEM_CREATE_INFO) out[0] = (RKARegion){sizeof(struct rka_gem_create_info), false, true};
        else if (o->op == RKA_GEM_OP_GET_MAPPING_INFO) {
            if (o->num_entries > RKA_ENTRIES_MOST) return -1;
            out[0] = (RKARegion){(uint64_t)o->num_entries * sizeof(struct rka_gem_vm_entry), false, true};
        } else return -1; /* SET_PLACEMENT would move a buffer behind a view */
        return 1;
    }
    case RKA_WAIT_FENCES: {
        const union rka_wait_fences *f = arg;
        if (!f->in.fence_count || f->in.fence_count > 4096) return -1;
        out[0] = (RKARegion){(uint64_t)f->in.fence_count * sizeof(struct rka_fence), true, false};
        return 1;
    }
    case RKA_CS: return -1; /* rka_cs_layout */
    default: return 0;
    }
}

/* A command submission: chunk headers, then each chunk's data, then the entries of a
 * BO_HANDLES chunk. The kernel reads all of it, it writes none. */
typedef struct { uint32_t chunk_id, length_dw; } RKAChunk;
static inline bool rka_chunk_allowed(uint32_t id, uint32_t length_dw)
{
    switch (id) {
    case RKA_CHUNK_ID_IB: return length_dw == sizeof(struct rka_cs_chunk_ib) / 4;
    case RKA_CHUNK_ID_FENCE: return length_dw == 2;
    case RKA_CHUNK_ID_DEPENDENCIES: case RKA_CHUNK_ID_SCHEDULED_DEPENDENCIES: return length_dw % 6 == 0 && length_dw <= 6 * 1024;
    case RKA_CHUNK_ID_SYNCOBJ_IN: case RKA_CHUNK_ID_SYNCOBJ_OUT: return length_dw <= 4096;
    case RKA_CHUNK_ID_SYNCOBJ_TIMELINE_WAIT: case RKA_CHUNK_ID_SYNCOBJ_TIMELINE_SIGNAL: return length_dw % 4 == 0 && length_dw <= 4 * 4096;
    case RKA_CHUNK_ID_BO_HANDLES: return length_dw == sizeof(struct rka_bo_list_in) / 4;
    case RKA_CHUNK_ID_CP_GFX_SHADOW: return length_dw == 8;
    default: return false;
    }
}

/* Requests for which the stage holds an RKAArm. */
typedef struct {
    uint32_t kind;       /* RKA_SYNCOBJ_WAIT, RKA_SYNCOBJ_TIMELINE_WAIT, RKA_WAIT_CS or RKA_WAIT_FENCES */
    uint32_t count, flags, reserved;
    /* then count handles (4 bytes) and count points (8 bytes), or count rka_fence */
} RKAArm;
enum { RKA_ARM_MOST = 256 };

/* RK_AMD_MAP: one CPU view of a buffer, at the offset that GEM_MMAP gave. */
typedef struct { uint64_t offset, bytes, nonce; uint32_t writable, pad; } RKAMap;

/* RK_FS_*_PATH: the path follows this header in the stage. */
typedef struct { uint32_t length, flags; } RKAPath;
enum { RKA_PATH_MOST = 512 };

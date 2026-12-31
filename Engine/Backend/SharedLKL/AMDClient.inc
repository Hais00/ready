/* SPDX-License-Identifier: GPL-3.0-only
 * The client's half of an AMD card (AMDRequests.h). Included by DriverClient.c.
 *
 * RADV and libdrm run in this process. Their render node calls become typed requests,
 * their few reads of /dev/dri and of the GPU's directory in sysfs become requests for
 * exactly those names, and their CPU views of buffers come from the owner's lending
 * port. A thread that waits for the GPU sleeps on this client's event page with the
 * table lock released, so the other threads keep submitting. */
#include "AMDRequests.h"

bool rk_amd_client; /* set by ClientBackend.c for a card with PCI vendor 0x1002 */
/* READY_AMD_TRACE=1: every call and its answer on stderr, which Wine does not buffer. */
static bool amd_tracing(void)
{
    static _Atomic int known;
    if (!known) known = getenv("READY_AMD_TRACE") ? 1 : 2;
    return known == 1;
}

static uint64_t amd_calls, amd_waits, amd_arms, amd_views, amd_view_refused, amd_refused;

static uint64_t amd_now(void) { return clock_gettime_nsec_np(CLOCK_MONOTONIC); }

static int amd_read_path(long address, char *path)
{
    for (size_t i = 0; i < RKA_PATH_MOST; ++i) {
        if ((uintptr_t)address > UINTPTR_MAX - i || load_data(path + i, (void *)((uintptr_t)address + i), 1)) return -LKL_EFAULT;
        if (!path[i]) return (int)i;
    }
    return -LKL_ENAMETOOLONG;
}

static bool amd_namespace(const char *path)
{
    return !strcmp(path, "/dev/dri") || !strncmp(path, "/dev/dri/", 9) || !strncmp(path, "/sys/", 5) || !strcmp(path, "/dev");
}

/* With the lock. RK_FS_*_PATH with a path the owner checks again. */
static int amd_path_call(unsigned op, const char *path, uint32_t flags, uint64_t *token)
{
    RKAPath head = {.length = (uint32_t)strlen(path), .flags = flags};
    if (!head.length || head.length >= RKA_PATH_MOST) return -LKL_ENAMETOOLONG;
    memcpy(service->stage, &head, sizeof(head));
    memcpy(service->stage + sizeof(head), path, head.length);
    return rk_call(service, op, 0, 0, 0, token);
}

static int amd_publish(uint64_t id, unsigned kind)
{
    int number = publish(-1, id, false);
    if (number < 0) {
        (void)rk_call(service, RK_FS_CLOSE, id, 0, 0, NULL);
        return number;
    }
    (*lookup(-1, number))->amd = kind;
    return number;
}

/* A directory given by number, as a path: openat() relative to it. */
static int amd_join_path(int directory, const char *name, char *out)
{
    LocalObject *dir = *lookup(-1, directory);
    if (!dir || dir->amd != AMD_PATH) return -LKL_EBADF;
    uint64_t length = 0;
    int rc = rk_call(service, RK_FS_FD_PATH, dir->id, 0, 0, &length);
    if (rc) return rc;
    if (length + 1 + strlen(name) + 1 > RKA_PATH_MOST) return -LKL_ENAMETOOLONG;
    memcpy(out, service->stage, length);
    out[length] = '/';
    strcpy(out + length + 1, name);
    return 0;
}

/* The file calls of the AMD namespace, with the table lock held. */
static bool amd_syscall(long nr, const long *a, long *out)
{
    char path[RKA_PATH_MOST], joined[RKA_PATH_MOST];
    int rc;
    if (nr == __lkl__NR_openat || nr == __lkl__NR_newfstatat || nr == __lkl__NR_faccessat || nr == __lkl__NR_readlinkat) {
        if (amd_read_path(a[1], path) < 0) return false;
        /* realpath() asks Linux for the name of a file it opened. */
        if (nr == __lkl__NR_readlinkat && (int)a[0] == LKL_AT_FDCWD && !strncmp(path, "/proc/self/fd/", 14)) {
            char *end = NULL;
            const long number = strtol(path + 14, &end, 10);
            LocalObject *file = end && !*end && number >= 0 && number < INT_MAX ? *lookup(-1, (int)number) : NULL;
            if (!file || !file->amd || file->amd == AMD_OTHER) return false;
            uint64_t length = 0;
            rc = rk_call(service, RK_FS_FD_PATH, file->id, 0, 0, &length);
            if (!rc) {
                const uint64_t n = length < (uint64_t)a[3] ? length : (uint64_t)a[3];
                rc = store_data((void *)a[2], service->stage, n);
                if (!rc) rc = (int)n;
            }
            *out = rc;
            return true;
        }
        if ((int)a[0] != LKL_AT_FDCWD) {
            if (path[0] == '/' || amd_join_path((int)a[0], path, joined)) return false;
            strcpy(path, joined);
        }
        if (!amd_namespace(path)) return false;
        if (nr == __lkl__NR_openat) {
            const int flags = (int)a[2];
            if (!strcmp(path, "/dev/dri/renderD128") && !(flags & LKL_O_PATH)) {
                rc = (flags & 3) == LKL_O_RDWR ? control_open(RENDER, flags) : -LKL_EACCES;
                if (rc >= 0) (*lookup(-1, rc))->amd = AMD_RENDER;
            } else {
                uint64_t id = 0;
                rc = amd_path_call(RK_FS_OPEN_PATH, path, (uint32_t)flags & ~(uint32_t)LKL_O_CLOEXEC, &id);
                if (!rc) rc = amd_publish(id, AMD_PATH);
            }
        } else if (nr == __lkl__NR_newfstatat) {
            rc = amd_path_call(RK_FS_STAT_PATH, path, (uint32_t)a[3], NULL);
            if (!rc) rc = store_data((void *)a[2], service->stage, sizeof(struct lkl_stat));
        } else if (nr == __lkl__NR_faccessat) {
            rc = a[2] & ~7l ? -LKL_EINVAL : amd_path_call(RK_FS_STAT_PATH, path, 0x80000000u | ((uint32_t)a[2] << 8), NULL);
        } else {
            uint64_t length = 0;
            rc = amd_path_call(RK_FS_LINK_PATH, path, 0, &length);
            if (!rc) {
                const uint64_t n = length < (uint64_t)a[3] ? length : (uint64_t)a[3];
                rc = store_data((void *)a[2], service->stage, n);
                if (!rc) rc = (int)n;
            }
        }
        *out = rc;
        return true;
    }
    if (nr == __lkl__NR_getdents64) {
        LocalObject *dir = *lookup(-1, (int)a[0]);
        if (!dir || dir->amd != AMD_PATH) return false;
        uint64_t n = 0, room = (uint64_t)a[2] < RK_LENGTH ? (uint64_t)a[2] : RK_LENGTH;
        rc = rk_call(service, RK_FS_LIST, dir->id, 0, room, &n);
        if (!rc && n > room) rc = -LKL_EIO;
        if (!rc) rc = store_data((void *)a[1], service->stage, n);
        *out = rc ? rc : (long)n;
        return true;
    }
    if (nr == __lkl__NR_fcntl && ((int)a[1] == LKL_F_DUPFD_CLOEXEC || (int)a[1] == LKL_F_DUPFD)) {
        LocalObject *from = *lookup(-1, (int)a[0]);
        if (!from || !from->amd) return false;
        const unsigned kind = from->amd;
        rc = copy_file((int)a[0]);
        if (rc >= 0) (*lookup(-1, rc))->amd = kind;
        *out = rc;
        return true;
    }
    return false;
}

/* --- render node calls ------------------------------------------------------- */

/* Where the client's own arrays are, by the same rule as the owner's amd_point(). */
static void amd_where(unsigned kind, const void *arg, uint64_t at[RKA_REGIONS])
{
    for (unsigned i = 0; i < RKA_REGIONS; ++i) at[i] = 0;
    switch (kind) {
    case RKA_VERSION: { const struct rka_version *v = arg; at[0] = v->name; at[1] = v->date; at[2] = v->desc; break; }
    case RKA_SYNCOBJ_WAIT: at[0] = ((const struct rka_syncobj_wait *)arg)->handles; break;
    case RKA_SYNCOBJ_TIMELINE_WAIT: {
        const struct rka_syncobj_timeline_wait *w = arg;
        at[0] = w->handles; at[1] = w->points;
        break;
    }
    case RKA_SYNCOBJ_RESET: case RKA_SYNCOBJ_SIGNAL: at[0] = ((const struct rka_syncobj_array *)arg)->handles; break;
    case RKA_SYNCOBJ_QUERY: case RKA_SYNCOBJ_TIMELINE_SIGNAL: {
        const struct rka_syncobj_timeline_array *t = arg;
        at[0] = t->handles; at[1] = t->points;
        break;
    }
    case RKA_BO_LIST: at[0] = ((const union rka_bo_list *)arg)->in.bo_info_ptr; break;
    case RKA_INFO: at[0] = ((const struct rka_info *)arg)->return_pointer; break;
    case RKA_GEM_VA: at[0] = ((const struct rka_gem_va *)arg)->input_fence_syncobj_handles; break;
    case RKA_GEM_OP: at[0] = ((const struct rka_gem_op *)arg)->value; break;
    case RKA_WAIT_FENCES: at[0] = ((const union rka_wait_fences *)arg)->in.fences; break;
    default: break;
    }
}

/* Puts the payload where the owner reads it: in the stage, or in pieces. With the lock. */
static int amd_send(const unsigned char *payload, uint64_t bytes, uint64_t render)
{
    if (bytes <= RK_LENGTH) {
        if (payload != service->stage) memcpy(service->stage, payload, bytes);
        return rk_call(service, RK_AMD_CALL, render, 0, bytes, NULL);
    }
    if (bytes > RKA_PAYLOAD_MOST) return -LKL_E2BIG;
    for (uint64_t at = 0; at < bytes; at += RK_LENGTH) {
        const uint64_t piece = bytes - at < RK_LENGTH ? bytes - at : RK_LENGTH;
        memcpy(service->stage, payload + at, piece);
        int rc = rk_call(service, RK_AMD_PUT, 0, at, piece, NULL);
        if (rc) return rc;
    }
    return rk_call(service, RK_AMD_CALL, render, RKA_STAGED, bytes, NULL);
}

typedef struct {
    unsigned kind;
    unsigned size;                    /* of the client's argument */
    _Alignas(16) unsigned char arg[RKA_ARG_ROOM];
    unsigned char *payload;           /* header, argument, input arrays */
    uint64_t bytes;
    RKARegion regions[RKA_REGIONS];
    uint64_t user[RKA_REGIONS];       /* the client's own addresses of the arrays */
    int count;
} AmdCall;

static unsigned char *amd_scratch(uint64_t bytes)
{
    static _Thread_local unsigned char *buffer;
    static _Thread_local uint64_t room;
    if (bytes <= room) return buffer;
    unsigned char *grown = realloc(buffer, bytes);
    if (!grown) return NULL;
    buffer = grown;
    room = bytes;
    return buffer;
}

/* The input arrays, read from the client's own memory. Without the lock. */
static int amd_build(AmdCall *c, const RKACall *head)
{
    uint64_t total = RKA_HEADER + rka_round(c->size);
    if (c->kind == RKA_CS) {
        const union rka_cs *cs = (const void *)c->arg;
        const unsigned count = cs->in.num_chunks;
        if (!count || count > RKA_CHUNKS_MOST) return -LKL_EINVAL;
        uint64_t list[RKA_CHUNKS_MOST];
        struct rka_cs_chunk chunk[RKA_CHUNKS_MOST];
        if (load_data(list, (const void *)(uintptr_t)cs->in.chunks, count * sizeof(uint64_t))) return -LKL_EFAULT;
        struct rka_bo_list_in lists[RKA_CHUNKS_MOST];
        total += rka_round(count * sizeof(RKAChunk));
        for (unsigned i = 0; i < count; ++i) {
            if (load_data(&chunk[i], (const void *)(uintptr_t)list[i], sizeof(chunk[i]))) return -LKL_EFAULT;
            if (!rka_chunk_allowed(chunk[i].chunk_id, chunk[i].length_dw)) return -LKL_EINVAL;
            total += rka_round((uint64_t)chunk[i].length_dw * 4);
            if (chunk[i].chunk_id == RKA_CHUNK_ID_BO_HANDLES) {
                if (load_data(&lists[i], (const void *)(uintptr_t)chunk[i].chunk_data, sizeof(lists[i]))) return -LKL_EFAULT;
                if (lists[i].bo_number > RKA_HANDLES_MOST || lists[i].bo_info_size > 64) return -LKL_EINVAL;
                total += rka_round((uint64_t)lists[i].bo_number * lists[i].bo_info_size);
            }
        }
        if (total > RKA_PAYLOAD_MOST) return -LKL_E2BIG;
        unsigned char *p = amd_scratch(total);
        if (!p) return -LKL_ENOMEM;
        memset(p, 0, total);
        memcpy(p, head, sizeof(*head));
        memcpy(p + RKA_HEADER, c->arg, c->size);
        uint64_t pos = RKA_HEADER + rka_round(c->size);
        for (unsigned i = 0; i < count; ++i) {
            const RKAChunk h = {chunk[i].chunk_id, chunk[i].length_dw};
            memcpy(p + pos + i * sizeof(h), &h, sizeof(h));
        }
        pos += rka_round(count * sizeof(RKAChunk));
        for (unsigned i = 0; i < count; ++i) {
            const uint64_t data = (uint64_t)chunk[i].length_dw * 4;
            if (load_data(p + pos, (const void *)(uintptr_t)chunk[i].chunk_data, data)) return -LKL_EFAULT;
            pos += rka_round(data);
            if (chunk[i].chunk_id == RKA_CHUNK_ID_BO_HANDLES) {
                const uint64_t entries = (uint64_t)lists[i].bo_number * lists[i].bo_info_size;
                if (entries && load_data(p + pos, (const void *)(uintptr_t)lists[i].bo_info_ptr, entries)) return -LKL_EFAULT;
                pos += rka_round(entries);
            }
        }
        c->payload = p;
        c->bytes = total;
        return 0;
    }
    c->count = rka_regions(c->kind, c->arg, c->regions);
    if (c->count < 0) return -LKL_EINVAL;
    amd_where(c->kind, c->arg, c->user);
    for (int i = 0; i < c->count; ++i) if (c->regions[i].in) total += rka_round(c->regions[i].bytes);
    if (total > RKA_PAYLOAD_MOST) return -LKL_E2BIG;
    unsigned char *p = amd_scratch(total);
    if (!p) return -LKL_ENOMEM;
    memset(p, 0, total);
    memcpy(p, head, sizeof(*head));
    memcpy(p + RKA_HEADER, c->arg, c->size);
    uint64_t pos = RKA_HEADER + rka_round(c->size);
    for (int i = 0; i < c->count; ++i) {
        if (!c->regions[i].in) continue;
        if (c->regions[i].bytes && load_data(p + pos, (const void *)(uintptr_t)c->user[i], c->regions[i].bytes)) return -LKL_EFAULT;
        pos += rka_round(c->regions[i].bytes);
    }
    c->payload = p;
    c->bytes = total;
    return 0;
}

/* One exchange, with the lock. The answer goes into c->arg and the client's arrays. */
static int amd_exchange(AmdCall *c, LocalObject *render, uint64_t arm)
{
    RKACall *head = (RKACall *)c->payload;
    head->arm = arm;
    head->answered = 0;
    int rc = amd_send(c->payload, c->bytes, render->id);
    ++amd_calls;
    RKACall answer;
    memcpy(&answer, service->stage, sizeof(answer));
    /* Refused before the driver saw it: the stage still holds the request. */
    if (answer.answered != RKA_ANSWERED || answer.kind != c->kind || answer.arg_size != c->size) return rc ? rc : -LKL_EIO;
    /* The owner's answer, except for the client's own addresses, which it never had. */
    unsigned char back[RKA_ARG_ROOM] = {0};
    memcpy(back, service->stage + RKA_HEADER, c->size);
    uint64_t at[RKA_REGIONS];
    amd_where(c->kind, c->arg, at);
    uint64_t pos = RKA_HEADER + rka_round(c->size), outs = 0;
    for (int i = 0; c->kind != RKA_CS && i < c->count; ++i) {
        if (!c->regions[i].out) continue;
        const uint64_t bytes = c->regions[i].bytes;
        if (outs + rka_round(bytes) > answer.nested) return -LKL_EIO;
        if (bytes && c->user[i] && store_data((void *)(uintptr_t)c->user[i], service->stage + pos + outs, bytes)) return -LKL_EFAULT;
        outs += rka_round(bytes);
    }
    memcpy(c->arg, back, c->size);
    /* Pointer fields: the client's values again. */
    switch (c->kind) {
    case RKA_VERSION: { struct rka_version *v = (void *)c->arg; v->name = at[0]; v->date = at[1]; v->desc = at[2]; break; }
    case RKA_SYNCOBJ_WAIT: ((struct rka_syncobj_wait *)(void *)c->arg)->handles = at[0]; break;
    case RKA_SYNCOBJ_TIMELINE_WAIT: {
        struct rka_syncobj_timeline_wait *w = (void *)c->arg;
        w->handles = at[0]; w->points = at[1];
        break;
    }
    case RKA_SYNCOBJ_RESET: case RKA_SYNCOBJ_SIGNAL: ((struct rka_syncobj_array *)(void *)c->arg)->handles = at[0]; break;
    case RKA_SYNCOBJ_QUERY: case RKA_SYNCOBJ_TIMELINE_SIGNAL: {
        struct rka_syncobj_timeline_array *t = (void *)c->arg;
        t->handles = at[0]; t->points = at[1];
        break;
    }
    case RKA_BO_LIST: ((union rka_bo_list *)(void *)c->arg)->in.bo_info_ptr = at[0]; break;
    case RKA_INFO: ((struct rka_info *)(void *)c->arg)->return_pointer = at[0]; break;
    case RKA_GEM_VA: ((struct rka_gem_va *)(void *)c->arg)->input_fence_syncobj_handles = at[0]; break;
    case RKA_GEM_OP: ((struct rka_gem_op *)(void *)c->arg)->value = at[0]; break;
    case RKA_WAIT_FENCES: ((union rka_wait_fences *)(void *)c->arg)->in.fences = at[0]; break;
    case RKA_SYNC_MERGE:
        ((struct rka_sync_merge *)(void *)c->arg)->fd2 =
            ((const struct rka_sync_merge *)(const void *)(c->payload + RKA_HEADER))->fd2;
        break;
    case RKA_CS: {
        union rka_cs *cs = (void *)c->arg;
        cs->in.chunks = ((const union rka_cs *)(const void *)(c->payload + RKA_HEADER))->in.chunks;
        break;
    }
    default: break;
    }
    /* A descriptor the owner keeps for this client: a number of its own here. */
    if (!rc && answer.made) {
        const int number = amd_publish(answer.made, AMD_OTHER);
        if (number < 0) return number;
        if (c->kind == RKA_PRIME_TO_FD) ((struct rka_prime_handle *)(void *)c->arg)->fd = number;
        else if (c->kind == RKA_SYNCOBJ_TO_FD) ((struct rka_syncobj_handle *)(void *)c->arg)->fd = number;
        else if (c->kind == RKA_SYNC_MERGE) ((struct rka_sync_merge *)(void *)c->arg)->fence = number;
        else ((union rka_fence_to_handle *)(void *)c->arg)->out.handle = (uint32_t)number;
    }
    return rc;
}

/* An event that wakes this client's page when the fences it waits for change. */
static int amd_arm_for(const AmdCall *c, LocalObject *render, uint64_t *arm, unsigned *slot)
{
    RKAArm head = {.kind = c->kind};
    unsigned char *stage = service->stage;
    unsigned char *data = stage + sizeof(head);
    if (c->kind == RKA_SYNCOBJ_WAIT || c->kind == RKA_SYNCOBJ_TIMELINE_WAIT) {
        const bool timeline = c->kind == RKA_SYNCOBJ_TIMELINE_WAIT;
        const struct rka_syncobj_timeline_wait *t = (const void *)c->arg;
        const struct rka_syncobj_wait *w = (const void *)c->arg;
        head.count = timeline ? t->count_handles : w->count_handles;
        head.flags = (timeline ? t->flags : w->flags) & RKA_SYNCOBJ_WAIT_AVAILABLE;
        if (head.count > RKA_ARM_MOST) return -LKL_E2BIG;
        if (load_data(data, (const void *)(uintptr_t)(timeline ? t->handles : w->handles), head.count * 4)) return -LKL_EFAULT;
        if (timeline && t->points) {
            if (load_data(data + 4 * head.count, (const void *)(uintptr_t)t->points, head.count * 8)) return -LKL_EFAULT;
        } else memset(data + 4 * head.count, 0, head.count * 8);
    } else if (c->kind == RKA_WAIT_CS) {
        const union rka_wait_cs *w = (const void *)c->arg;
        const struct rka_fence f = {w->in.ctx_id, w->in.ip_type, w->in.ip_instance, w->in.ring, w->in.handle};
        head.count = 1;
        memcpy(data, &f, sizeof(f));
    } else {
        const union rka_wait_fences *w = (const void *)c->arg;
        head.count = w->in.fence_count;
        if (head.count > RKA_ARM_MOST) return -LKL_E2BIG;
        if (load_data(data, (const void *)(uintptr_t)w->in.fences, head.count * sizeof(struct rka_fence))) return -LKL_EFAULT;
    }
    memcpy(stage, &head, sizeof(head));
    uint64_t token = 0;
    int rc = rk_call(service, RK_AMD_ARM, render->id, 0, 0, &token);
    if (!rc) {
        memcpy(arm, stage, sizeof(*arm));
        *slot = (unsigned)token;
        ++amd_arms;
    }
    return rc;
}

/* Whether the answer means "not yet". */
static bool amd_pending(const AmdCall *c, int rc)
{
    if (c->kind == RKA_SYNCOBJ_WAIT || c->kind == RKA_SYNCOBJ_TIMELINE_WAIT) return rc == -LKL_ETIME;
    if (rc) return false;
    if (c->kind == RKA_WAIT_CS) return ((const union rka_wait_cs *)(const void *)c->arg)->out.status != 0;
    if (c->kind == RKA_WAIT_FENCES) return ((const union rka_wait_fences *)(const void *)c->arg)->out.status == 0;
    if (c->kind == RKA_GEM_WAIT_IDLE) return ((const union rka_gem_wait_idle *)(const void *)c->arg)->out.status != 0;
    return false;
}

/* The client's absolute deadline, in its own clock. 0: do not wait. UINT64_MAX: for ever.
 * DRM takes a negative time as past; amdgpu (amdgpu_gem_timeout) as no limit. */
static uint64_t amd_deadline(const AmdCall *c)
{
    int64_t value;
    bool amdgpu = true;
    switch (c->kind) {
    case RKA_SYNCOBJ_WAIT: value = ((const struct rka_syncobj_wait *)(const void *)c->arg)->timeout_nsec; amdgpu = false; break;
    case RKA_SYNCOBJ_TIMELINE_WAIT:
        value = ((const struct rka_syncobj_timeline_wait *)(const void *)c->arg)->timeout_nsec;
        amdgpu = false;
        break;
    case RKA_WAIT_CS: value = (int64_t)((const union rka_wait_cs *)(const void *)c->arg)->in.timeout; break;
    case RKA_WAIT_FENCES: value = (int64_t)((const union rka_wait_fences *)(const void *)c->arg)->in.timeout_ns; break;
    case RKA_GEM_WAIT_IDLE: value = (int64_t)((const union rka_gem_wait_idle *)(const void *)c->arg)->in.timeout; break;
    default: return 0;
    }
    if (value < 0) return amdgpu ? UINT64_MAX : 0;
    return (uint64_t)value;
}

/* The owner asked the kernel without a timeout: the client gets its own back. */
static void amd_keep_timeouts(AmdCall *c)
{
    const unsigned char *mine = c->payload + RKA_HEADER;
    size_t at, bytes = 8;
    switch (c->kind) {
    case RKA_SYNCOBJ_WAIT: at = offsetof(struct rka_syncobj_wait, timeout_nsec); break;
    case RKA_SYNCOBJ_TIMELINE_WAIT: at = offsetof(struct rka_syncobj_timeline_wait, timeout_nsec); break;
    case RKA_WAIT_CS: at = 8; break;          /* in.timeout */
    case RKA_WAIT_FENCES: at = 16; break;     /* in.timeout_ns */
    case RKA_GEM_WAIT_IDLE: at = 8; break;    /* in.timeout */
    default: return;
    }
    /* Only where the answer kept the input: a wait for a command submission answers over it. */
    if (c->kind == RKA_WAIT_CS || c->kind == RKA_GEM_WAIT_IDLE || c->kind == RKA_WAIT_FENCES) return;
    if (at + bytes <= c->size) memcpy(c->arg + at, mine + at, bytes);
    if (c->kind == RKA_SYNCOBJ_WAIT || c->kind == RKA_SYNCOBJ_TIMELINE_WAIT) {
        const size_t flags = c->kind == RKA_SYNCOBJ_WAIT ? offsetof(struct rka_syncobj_wait, flags) :
                                                           offsetof(struct rka_syncobj_timeline_wait, flags);
        const size_t deadline = c->kind == RKA_SYNCOBJ_WAIT ? offsetof(struct rka_syncobj_wait, deadline_nsec) :
                                                              offsetof(struct rka_syncobj_timeline_wait, deadline_nsec);
        memcpy(c->arg + flags, mine + flags, 4);
        if (deadline + 8 <= c->size) memcpy(c->arg + deadline, mine + deadline, 8);
    }
}

static int amd_ioctl(int fd, unsigned long request, void *argument)
{
    pthread_mutex_lock(&lock);
    LocalObject *object = *lookup(-1, fd), *render = object;
    const unsigned what = object ? object->amd : 0;
    const uint64_t object_id = what ? object->id : 0;
    /* RADV joins the wait of a submission without work to the queue's own fence with
     * SYNC_IOC_MERGE, and does not look at the answer: a refusal loses the wait, and the
     * queue runs ahead of the one it had to wait for. The file is the session's, so the call
     * goes through any render file still open. */
    if (what == AMD_OTHER)
        for (render = objects; render && render->amd != AMD_RENDER;) render = render->next;
    const uint64_t render_id = render && render->amd == AMD_RENDER ? render->id : 0;
    pthread_mutex_unlock(&lock);
    if (!what) return -LKL_ENOTTY;
    AmdCall c = {.kind = rka_kind_of(request), .size = RKA_SIZE(request)};
    /* The one request of a file that is not the render node, and never one of the node itself. */
    if (what != (c.kind == RKA_SYNC_MERGE ? AMD_OTHER : AMD_RENDER) || !render_id) c.kind = 0;
    if (!c.kind) {
        ++amd_refused;
        fprintf(stderr, "RK_AMD_REFUSED type=%#x nr=%lu size=%u file=%u\n", RKA_TYPE(request), request & 255, RKA_SIZE(request), what);
        return -LKL_ENOTTY;
    }
    if (load_data(c.arg, argument, c.size)) return -LKL_EFAULT;
    RKACall head = {.kind = c.kind, .arg_size = c.size};
    /* Descriptors the call names: the owner's own names of them. */
    if (c.kind == RKA_PRIME_TO_HANDLE || c.kind == RKA_SYNCOBJ_TO_HANDLE) {
        const int number = c.kind == RKA_PRIME_TO_HANDLE ? ((const struct rka_prime_handle *)(const void *)c.arg)->fd :
                                                            ((const struct rka_syncobj_handle *)(const void *)c.arg)->fd;
        pthread_mutex_lock(&lock);
        LocalObject *source = *lookup(-1, number);
        head.files[0] = source && source->amd == AMD_OTHER ? source->id : 0;
        pthread_mutex_unlock(&lock);
        if (!head.files[0]) return -LKL_EBADF;
    } else if (c.kind == RKA_SYNC_MERGE) {
        pthread_mutex_lock(&lock);
        LocalObject *second = *lookup(-1, ((const struct rka_sync_merge *)(const void *)c.arg)->fd2);
        head.files[0] = object_id;
        head.files[1] = second && second->amd == AMD_OTHER ? second->id : 0;
        pthread_mutex_unlock(&lock);
        if (!head.files[1]) return -LKL_EBADF;
    }
    int rc = amd_build(&c, &head);
    if (rc) return rc;
    const uint64_t deadline = amd_deadline(&c);
    uint64_t arm = 0;
    unsigned slot = 0;
    LocalObject shadow = {.id = render_id};
    for (unsigned round = 0;; ++round) {
        uint32_t seen = events ? atomic_load(&events->sequence) : 0;
        pthread_mutex_lock(&lock);
        /* The arguments again, as the client wrote them: an earlier round changed them. */
        if (round) memcpy(c.arg, c.payload + RKA_HEADER, c.size);
        rc = amd_exchange(&c, &shadow, arm);
        const bool pending = amd_pending(&c, rc);
        const uint64_t now = pending ? amd_now() : 0;
        if (!pending || !deadline || now >= deadline) {
            if (arm) (void)rk_call(service, RK_AMD_DISARM, render_id, arm, 0, NULL);
            pthread_mutex_unlock(&lock);
            break;
        }
        ++amd_waits;
        /* Arm once, then look again before sleeping: a change in between is not lost. */
        if (!arm && c.kind != RKA_GEM_WAIT_IDLE && !need_events() && !amd_arm_for(&c, &shadow, &arm, &slot)) {
            pthread_mutex_unlock(&lock);
            continue;
        }
        pthread_mutex_unlock(&lock);
        const uint64_t left = deadline - now;
        if (arm) rk_events_wait(events, seen, left < 100000000 ? left : 100000000);
        else usleep(left < 1000000 ? (useconds_t)(left / 1000) + 1 : 1000);
    }
    if ((rc && !amd_pending(&c, rc) && rc != -LKL_ETIME) || amd_tracing())
        fprintf(stderr, "RK_AMD_CALL kind=%u size=%u status=%d\n", c.kind, c.size, rc);
    amd_keep_timeouts(&c);
    /* What the kernel answered, with the client's own timeouts and addresses. */
    if (store_data(argument, c.arg, c.size)) return -LKL_EFAULT;
    return rc;
}

/* A CPU view of one of the client's buffers. */
static bool amd_mmap(LocalObject *obj, void *address, size_t bytes, int prot, int flags, int64_t offset, void **out)
{
    const bool fixed = flags & 0x10;
    const uint64_t whole = rk_view_bytes(bytes);
    if (!whole || (flags & 15) != 1 /* MAP_SHARED */ || !prot || (prot & ~3) || offset < 0 || (offset & 65535)) {
        ++amd_view_refused;
        return false;
    }
    RKAMap m = {.offset = (uint64_t)offset, .bytes = bytes, .writable = (prot & 2) ? 1 : 0};
    do { arc4random_buf(&m.nonce, sizeof(m.nonce)); } while (!m.nonce);
    mach_port_t reply = MACH_PORT_NULL;
    void *view = NULL;
    int rc = rk_view_request(service->grants, m.nonce, &reply) ? -LKL_EIO : 0;
    if (!rc) {
        memcpy(service->stage, &m, sizeof(m));
        uint64_t lent = 0;
        rc = rk_call(service, RK_AMD_MAP, obj->id, 0, 0, &lent);
        if (!rc && (lent != whole || rk_view_receive(&reply, m.nonce, whole, m.writable, &view))) rc = -LKL_EIO;
    }
    if (reply) (void)mach_port_mod_refs(mach_task_self(), reply, MACH_PORT_RIGHT_RECEIVE, -1);
    if (!rc && prot != (m.writable ? 3 : 1) && mprotect(view, whole, prot)) rc = -LKL_EACCES;
    if (!rc && fixed) {
        if (!put_in_place(view, (uintptr_t)address, whole)) rc = -LKL_ENOMEM;
        (void)rk_view_drop(view, whole);
        view = address;
    }
    if (rc) {
        if (view && !fixed) (void)rk_view_drop(view, whole);
        ++amd_view_refused;
        fprintf(stderr, "RK_AMD_VIEW_REFUSED bytes=%zu prot=%d status=%d\n", bytes, prot, rc);
        return false;
    }
    ++amd_views;
    *out = view;
    return true;
}

static void amd_summary(void)
{
    if (rk_amd_client)
        fprintf(stderr, "RK_AMD_CLIENT calls=%llu waits=%llu arms=%llu views=%llu views_refused=%llu refused=%llu\n",
               amd_calls, amd_waits, amd_arms, amd_views, amd_view_refused, amd_refused);
}

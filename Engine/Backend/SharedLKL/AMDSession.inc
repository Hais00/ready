/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * The owner's half of an AMD client (AMDRequests.h). Included by Control.c.
 *
 * The client runs RADV. Its render node is a Linux file of this client's own task,
 * opened as this client's own unprivileged user, so amdgpu gives it its own contexts,
 * handles and GPU virtual memory, as it does to any process on Linux.
 *
 * Memory that the client sees with the CPU is always the Mac's memory, taken from the
 * client's own part of the exportable reserve: no window of the video memory BAR is
 * ever lent. The client is told that none of the video memory is visible to the CPU,
 * and a buffer that asks for video memory with CPU access is made in GTT instead.
 * Pages of the reserve are only taken while this worker creates such a buffer, and a
 * view is lent only if every page of it lies in a chunk that this client's scope
 * received from the host. A chunk serves one scope until all its pages are free, and
 * gets a new VM object before it serves another (ExportReserve.h), so a view that the
 * client keeps after it freed the buffer can only ever reach its own memory. */
#include "AMDRequests.h"
#include "ExportReserve.h"
#include <lkl/linux/mman.h>

enum { RK_AMD_PATH_FILE = 0xfffe0101u, RK_AMD_DMABUF, RK_AMD_SYNC_FILE, RK_AMD_SYNCOBJ_FILE, RK_AMD_EVENT_FILE };

typedef struct AmdArm {
    uint64_t id;
    File *event;
    uint64_t render;  /* the render file the temporary syncobjs belong to */
    unsigned temps;
    uint32_t temp[RKA_ARM_MOST]; /* syncobjs made for amdgpu fences, freed with the arm */
    struct AmdArm *next;
} AmdArm;

typedef struct AmdState {
    unsigned char *payload, *work, *out;
    uint64_t filled;
    char device[256];            /* the GPU's directory in sysfs, as Linux names it */
    unsigned device_length;
    char scope[12];
    int scope_bytes;
    uint32_t scope_number;
    AmdArm *arms;
    uint64_t calls, refused, views, view_bytes, rewritten, scoped_bytes;
} AmdState;

/* RENDER files of an AMD card exist only after this. */
static AmdState *amd_state(Session *s)
{
    if (s->amd) return s->amd;
    static const char want[] = "0x1002";
    char vendor[16] = {0};
    int fd = (int)lkl_sys_open("/sys/class/drm/renderD128/device/vendor", LKL_O_RDONLY | LKL_O_CLOEXEC, 0);
    if (fd < 0) return NULL;
    long n = lkl_sys_read((unsigned)fd, vendor, sizeof(vendor) - 1);
    (void)lkl_sys_close((unsigned)fd);
    if (n < (long)sizeof(want) - 1 || memcmp(vendor, want, sizeof(want) - 1)) return NULL;
    AmdState *a = calloc(1, sizeof(*a));
    if (!a) return NULL;
    a->payload = malloc(RKA_PAYLOAD_MOST);
    a->work = malloc(RKA_PAYLOAD_MOST + RKA_ARG_ROOM);
    a->out = malloc(RK_LENGTH);
    if (!a->payload || !a->work || !a->out) { free(a->payload); free(a->work); free(a->out); free(a); return NULL; }
    /* The same scope number as the rest of the session, with the bit that makes the
     * kernel fail an allocation the reserve cannot hold instead of using common RAM. */
    uint32_t number = 0;
    for (int i = 0; i < s->scope_bytes; ++i) number = number * 10 + (uint32_t)(s->scope[i] - '0');
    a->scope_number = number;
    const uint32_t strict = number | 0x80000000u;
    char digits[12];
    int count = 0;
    for (uint32_t v = strict; v; v /= 10) digits[count++] = (char)('0' + v % 10);
    for (int i = 0; i < count; ++i) a->scope[i] = digits[count - 1 - i];
    a->scope_bytes = count;
    s->amd = a;
    return a;
}

/* Before the worker becomes the client's user. On Linux udev gives every user the render
 * node of a GPU (and nothing else of it); devtmpfs makes it root's alone. */
static void amd_render_for_all(void)
{
    static const char want[] = "0x1002";
    char vendor[16] = {0};
    int fd = (int)lkl_sys_open("/sys/class/drm/renderD128/device/vendor", LKL_O_RDONLY | LKL_O_CLOEXEC, 0);
    if (fd < 0) return;
    long n = lkl_sys_read((unsigned)fd, vendor, sizeof(vendor) - 1);
    (void)lkl_sys_close((unsigned)fd);
    struct lkl_stat node = {0};
    if (n >= (long)sizeof(want) - 1 && !memcmp(vendor, want, sizeof(want) - 1) &&
        !lkl_sys_fstatat(LKL_AT_FDCWD, "/dev/dri/renderD128", &node, 0) && (node.st_mode & 0777) != 0666)
        (void)lkl_sys_fchmodat(LKL_AT_FDCWD, "/dev/dri/renderD128", 0666);
}

static AmdArm **amd_arm(AmdState *a, uint64_t id)
{
    AmdArm **p = &a->arms;
    while (*p && (*p)->id != id) p = &(*p)->next;
    return p;
}

/* A client may have several render files (RADV and VA-API each open one): the
 * temporary syncobjs go back to the file that made them, if it is still open. */
static void amd_disarm(Session *s, AmdArm **cursor)
{
    AmdArm *arm = *cursor;
    *cursor = arm->next;
    unsigned slot;
    (void)watch_file(s, arm->event, false, &slot);
    File *render = arm->temps ? *find(s, arm->render) : NULL;
    for (unsigned i = 0; render && render->node == RENDER && i < arm->temps; ++i) {
        struct rka_syncobj_destroy d = {.handle = arm->temp[i]};
        (void)lkl_sys_ioctl((unsigned)render->fd, RKA_IOCTL_SYNCOBJ_DESTROY, (uintptr_t)&d);
    }
    File **f = find(s, arm->event->id);
    if (*f) (void)file_close(s, f);
    free(arm);
}

static void amd_end(Session *s)
{
    AmdState *a = s->amd;
    if (!a) return;
    while (a->arms) amd_disarm(s, &a->arms);
    (fprintf)(stderr, "RK_AMD_SESSION calls=%llu refused=%llu views=%llu view_bytes=%llu rewritten=%llu scoped_bytes=%llu\n",
            a->calls, a->refused, a->views, a->view_bytes, a->rewritten, a->scoped_bytes);
    free(a->payload);
    free(a->work);
    free(a->out);
    free(a);
    s->amd = NULL;
}

static int amd_new_file(Session *s, int fd, unsigned node, uint64_t *id)
{
    File *f = calloc(1, sizeof(*f));
    if (!f) { (void)lkl_sys_close((unsigned)fd); return -LKL_ENOMEM; }
    f->fd = fd;
    f->node = node;
    do { f->id = token(); } while (*find(s, f->id));
    f->next = s->files;
    s->files = f;
    *id = f->id;
    ++s->worker->opened; /* every file it makes for a client: exports, events, paths */
    return 0;
}

/* A buffer of the Mac's memory that the client may see: from this client's reserve. */
static int amd_scoped(Session *s, int fd, void *argument)
{
    AmdState *a = s->amd;
    if (!s->worker->reserve || s->sealed) return -LKL_EACCES;
    if (lkl_sys_pwrite64((unsigned)s->scope_fd, a->scope, (size_t)a->scope_bytes, 0) != a->scope_bytes) return -LKL_EIO;
    rk_export_scope(a->scope_number);
    const int rc = (int)lkl_sys_ioctl((unsigned)fd, RKA_IOCTL_GEM_CREATE, (uintptr_t)argument);
    rk_export_scope(0);
    if (lkl_sys_pwrite64((unsigned)s->scope_fd, "0", 1, 0) != 1) s->sealed = true;
    return rc;
}

static int amd_gem_create(Session *s, File *f, union rka_gem_create *g)
{
    AmdState *a = s->amd;
    const uint64_t domains = RKA_GEM_DOMAIN_CPU | RKA_GEM_DOMAIN_GTT | RKA_GEM_DOMAIN_VRAM | RKA_GEM_DOMAIN_GDS |
                             RKA_GEM_DOMAIN_GWS | RKA_GEM_DOMAIN_OA;
    const uint64_t flags = RKA_GEM_CREATE_CPU_ACCESS_REQUIRED | RKA_GEM_CREATE_NO_CPU_ACCESS | RKA_GEM_CREATE_CPU_GTT_USWC |
        RKA_GEM_CREATE_VRAM_CLEARED | RKA_GEM_CREATE_VRAM_CONTIGUOUS | RKA_GEM_CREATE_VM_ALWAYS_VALID |
        RKA_GEM_CREATE_EXPLICIT_SYNC | RKA_GEM_CREATE_VRAM_WIPE_ON_RELEASE | RKA_GEM_CREATE_DISCARDABLE |
        RKA_GEM_CREATE_COHERENT | RKA_GEM_CREATE_UNCACHED | RKA_GEM_CREATE_EXT_COHERENT | RKA_GEM_CREATE_GFX12_DCC;
    if (!g->in.domains || (g->in.domains & ~domains) || (g->in.domain_flags & ~flags) || !g->in.bo_size ||
        g->in.bo_size > (UINT64_C(1) << 40)) return -LKL_EINVAL;
    if (getenv("READY_AMD_TRACE"))
        (fprintf)(stderr, "RK_AMD_GEM size=%llu domains=%#llx flags=%#llx\n", (unsigned long long)g->in.bo_size,
                  (unsigned long long)g->in.domains, (unsigned long long)g->in.domain_flags);
    /* No BAR window for a client: video memory that the CPU may reach is made in GTT. That is
     * video memory not marked NO_CPU_ACCESS: RADV maps some of it without asking for access
     * (its shader arena), and Linux would then move it into the BAR. */
    if ((g->in.domains & RKA_GEM_DOMAIN_VRAM) && !(g->in.domain_flags & RKA_GEM_CREATE_NO_CPU_ACCESS)) {
        g->in.domains = (g->in.domains & ~(uint64_t)RKA_GEM_DOMAIN_VRAM) | RKA_GEM_DOMAIN_GTT;
        g->in.domain_flags &= ~(uint64_t)(RKA_GEM_CREATE_CPU_ACCESS_REQUIRED | RKA_GEM_CREATE_VRAM_CLEARED |
                                          RKA_GEM_CREATE_VRAM_CONTIGUOUS | RKA_GEM_CREATE_VRAM_WIPE_ON_RELEASE);
        ++a->rewritten;
    }
    if (!(g->in.domains & (RKA_GEM_DOMAIN_GTT | RKA_GEM_DOMAIN_CPU)))
        return (int)lkl_sys_ioctl((unsigned)f->fd, RKA_IOCTL_GEM_CREATE, (uintptr_t)g);
    const uint64_t size = g->in.bo_size;
    const int rc = amd_scoped(s, f->fd, g);
    if (!rc) a->scoped_bytes += size;
    return rc;
}

/* Where the arrays of a call are, in the owner's own copy. */
static void amd_point(unsigned kind, void *arg, const uint64_t at[RKA_REGIONS])
{
    switch (kind) {
    case RKA_VERSION: {
        struct rka_version *v = arg;
        v->name = at[0]; v->date = at[1]; v->desc = at[2];
        break;
    }
    case RKA_SYNCOBJ_WAIT: ((struct rka_syncobj_wait *)arg)->handles = at[0]; break;
    case RKA_SYNCOBJ_TIMELINE_WAIT: {
        struct rka_syncobj_timeline_wait *w = arg;
        w->handles = at[0];
        if (w->points) w->points = at[1];
        break;
    }
    case RKA_SYNCOBJ_RESET: case RKA_SYNCOBJ_SIGNAL: ((struct rka_syncobj_array *)arg)->handles = at[0]; break;
    case RKA_SYNCOBJ_QUERY: case RKA_SYNCOBJ_TIMELINE_SIGNAL: {
        struct rka_syncobj_timeline_array *t = arg;
        t->handles = at[0]; t->points = at[1];
        break;
    }
    case RKA_BO_LIST: {
        union rka_bo_list *l = arg;
        l->in.bo_info_ptr = l->in.operation == RKA_BO_LIST_OP_DESTROY ? 0 : at[0];
        break;
    }
    case RKA_INFO: ((struct rka_info *)arg)->return_pointer = at[0]; break;
    case RKA_GEM_VA: {
        struct rka_gem_va *v = arg;
        v->input_fence_syncobj_handles = v->num_syncobj_handles ? at[0] : 0;
        break;
    }
    case RKA_GEM_OP: ((struct rka_gem_op *)arg)->value = at[0]; break;
    case RKA_WAIT_FENCES: ((union rka_wait_fences *)arg)->in.fences = at[0]; break;
    default: break;
    }
}

/* What a query says about memory: none of the video memory is visible to this client. */
static void amd_info_policy(const struct rka_info *q, void *answer, uint32_t bytes)
{
    if (q->query == RKA_INFO_VRAM_GTT && bytes >= offsetof(struct rka_info_vram_gtt, gtt_size)) {
        struct rka_info_vram_gtt *v = answer;
        v->vram_cpu_accessible_size = 0;
    } else if (q->query == RKA_INFO_MEMORY && bytes >= offsetof(struct rka_memory_info, gtt)) {
        struct rka_memory_info *m = answer;
        memset(&m->cpu_accessible_vram, 0, sizeof(m->cpu_accessible_vram));
    } else if (q->query == RKA_INFO_VIS_VRAM_USAGE && bytes >= sizeof(uint64_t)) {
        memset(answer, 0, sizeof(uint64_t));
    }
}

static bool amd_info_allowed(uint32_t query)
{
    switch (query) {
    case RKA_INFO_ACCEL_WORKING: case RKA_INFO_HW_IP_INFO: case RKA_INFO_HW_IP_COUNT: case RKA_INFO_TIMESTAMP:
    case RKA_INFO_FW_VERSION: case RKA_INFO_NUM_BYTES_MOVED: case RKA_INFO_VRAM_USAGE: case RKA_INFO_GTT_USAGE:
    case RKA_INFO_GDS_CONFIG: case RKA_INFO_VRAM_GTT: case RKA_INFO_READ_MMR_REG: case RKA_INFO_DEV_INFO:
    case RKA_INFO_VIS_VRAM_USAGE: case RKA_INFO_NUM_EVICTIONS: case RKA_INFO_MEMORY: case RKA_INFO_VBIOS:
    case RKA_INFO_NUM_HANDLES: case RKA_INFO_SENSOR: case RKA_INFO_NUM_VRAM_CPU_PAGE_FAULTS:
    case RKA_INFO_VRAM_LOST_COUNTER: case RKA_INFO_RAS_ENABLED_FEATURES: case RKA_INFO_VIDEO_CAPS:
    case RKA_INFO_MAX_IBS: case RKA_INFO_GPUVM_FAULT:
        return true;
    default: return false; /* CRTC_FROM_ID needs a primary node, the rest is for user queues */
    }
}

/* A file the call refers to: one this client was given before, of the right kind. */
static File *amd_import(Session *s, uint64_t id, unsigned node)
{
    File *f = id ? *find(s, id) : NULL;
    return f && f->node == node ? f : NULL;
}

/* The command submission. Chunks and their data are already in the owner's copy. */
static int amd_cs(Session *s, File *f, union rka_cs *cs, unsigned char *nested, uint64_t bytes)
{
    const unsigned count = cs->in.num_chunks;
    if (!count || count > RKA_CHUNKS_MOST || bytes < (uint64_t)count * sizeof(RKAChunk)) return -LKL_EINVAL;
    RKAChunk heads[RKA_CHUNKS_MOST];
    memcpy(heads, nested, count * sizeof(RKAChunk));
    uint64_t pos = rka_round(count * sizeof(RKAChunk));
    struct rka_cs_chunk chunks[RKA_CHUNKS_MOST];
    uint64_t pointers[RKA_CHUNKS_MOST];
    for (unsigned i = 0; i < count; ++i) {
        if (!rka_chunk_allowed(heads[i].chunk_id, heads[i].length_dw)) return -LKL_EINVAL;
        const uint64_t data = (uint64_t)heads[i].length_dw * 4;
        if (pos > bytes || data > bytes - pos) return -LKL_EINVAL;
        unsigned char *here = nested + pos;
        pos += rka_round(data);
        if (heads[i].chunk_id == RKA_CHUNK_ID_IB) {
            struct rka_cs_chunk_ib ib;
            memcpy(&ib, here, sizeof(ib));
            if (ib.flags & RKA_IB_FLAGS_SECURE) return -LKL_EACCES;
        } else if (heads[i].chunk_id == RKA_CHUNK_ID_BO_HANDLES) {
            struct rka_bo_list_in list;
            memcpy(&list, here, sizeof(list));
            if (list.bo_number > RKA_HANDLES_MOST || list.bo_info_size > 64 || (list.bo_number && !list.bo_info_size))
                return -LKL_EINVAL;
            const uint64_t entries = (uint64_t)list.bo_number * list.bo_info_size;
            if (pos > bytes || entries > bytes - pos) return -LKL_EINVAL;
            list.bo_info_ptr = entries ? (uint64_t)(uintptr_t)(nested + pos) : 0;
            memcpy(here, &list, sizeof(list));
            pos += rka_round(entries);
        }
        chunks[i] = (struct rka_cs_chunk){heads[i].chunk_id, heads[i].length_dw, (uint64_t)(uintptr_t)here};
        pointers[i] = (uint64_t)(uintptr_t)&chunks[i];
    }
    if (pos != bytes) return -LKL_EINVAL;
    cs->in.chunks = (uint64_t)(uintptr_t)pointers;
    return (int)lkl_sys_ioctl((unsigned)f->fd, RKA_IOCTL_CS, (uintptr_t)cs);
}

static int amd_drain(AmdState *a, uint64_t id)
{
    if (!id) return 0;
    AmdArm *arm = *amd_arm(a, id);
    if (!arm) return -LKL_ENOENT;
    uint64_t count;
    long n = lkl_sys_read((unsigned)arm->event->fd, (char *)&count, sizeof(count));
    return n == sizeof(count) || n == -LKL_EAGAIN ? 0 : (int)(n < 0 ? n : -LKL_EIO);
}

static int amd_call(Session *s, File *f, const Request *r, Reply *out)
{
    AmdState *a = s->amd;
    unsigned char *stage = s->worker->stage;
    if (!a || f->node != RENDER) return -LKL_EBADF;
    if (r->offset & ~(uint64_t)RKA_STAGED) return -LKL_EINVAL;
    const bool staged = r->offset & RKA_STAGED;
    const uint64_t total = r->length;
    if (total < RKA_HEADER || total > (staged ? a->filled : (uint64_t)RK_LENGTH)) return -LKL_EINVAL;
    /* The client can change the stage at any moment: from here on only the copy. */
    unsigned char *work = a->work;
    memcpy(work, staged ? a->payload : stage, total);
    if (staged) a->filled = 0;
    ++a->calls;
    RKACall head;
    memcpy(&head, work, sizeof(head));
    const RKAKind *k = rka_kind(head.kind);
    if (!k || head.arg_size < k->smallest || head.arg_size > RKA_SIZE(k->request) ||
        total - RKA_HEADER < rka_round(head.arg_size)) return -LKL_EINVAL;
    _Alignas(16) unsigned char arg[RKA_ARG_ROOM] = {0};
    memcpy(arg, work + RKA_HEADER, head.arg_size);
    unsigned char *nested = work + RKA_HEADER + rka_round(head.arg_size);
    const uint64_t nested_bytes = total - RKA_HEADER - rka_round(head.arg_size);
    RKACall answer = {.kind = head.kind, .arg_size = head.arg_size, .answered = RKA_ANSWERED};
    RKARegion regions[RKA_REGIONS];
    uint64_t at[RKA_REGIONS] = {0};
    int count = 0, rc = 0, target = f->fd;
    uint64_t out_bytes = 0;
    if (head.kind == RKA_CS) {
        rc = amd_cs(s, f, (union rka_cs *)arg, nested, nested_bytes);
        goto answer;
    }
    count = rka_regions(head.kind, arg, regions);
    if (count < 0) { ++a->refused; return -LKL_EINVAL; }
    uint64_t in_pos = 0;
    for (int i = 0; i < count; ++i) {
        const uint64_t bytes = rka_round(regions[i].bytes);
        if (regions[i].in) {
            if (in_pos > nested_bytes || bytes > nested_bytes - in_pos) return -LKL_EINVAL;
            at[i] = (uint64_t)(uintptr_t)(nested + in_pos);
            in_pos += bytes;
        } else {
            if (out_bytes > RK_LENGTH || bytes > RK_LENGTH - out_bytes) return -LKL_E2BIG;
            at[i] = (uint64_t)(uintptr_t)(a->out + out_bytes);
            memset(a->out + out_bytes, 0, bytes);
            out_bytes += bytes;
        }
    }
    if (in_pos != nested_bytes) return -LKL_EINVAL;
    amd_point(head.kind, arg, at);
    /* Policies of single kinds. */
    switch (head.kind) {
    case RKA_GEM_CREATE:
        rc = amd_gem_create(s, f, (union rka_gem_create *)arg);
        goto answer;
    case RKA_CTX: {
        const union rka_ctx *c = (const void *)arg;
        if (c->in.op < RKA_CTX_OP_ALLOC_CTX || c->in.op > RKA_CTX_OP_GET_STABLE_PSTATE) { rc = -LKL_EPERM; goto answer; }
        break;
    }
    case RKA_INFO:
        if (!amd_info_allowed(((const struct rka_info *)arg)->query)) { rc = -LKL_EINVAL; goto answer; }
        break;
    case RKA_SYNCOBJ_WAIT: {
        struct rka_syncobj_wait *w = (void *)arg;
        w->timeout_nsec = 0;
        w->flags &= ~RKA_SYNCOBJ_WAIT_DEADLINE;
        w->deadline_nsec = 0;
        rc = amd_drain(a, head.arm);
        break;
    }
    case RKA_SYNCOBJ_TIMELINE_WAIT: {
        struct rka_syncobj_timeline_wait *w = (void *)arg;
        w->timeout_nsec = 0;
        w->flags &= ~RKA_SYNCOBJ_WAIT_DEADLINE;
        w->deadline_nsec = 0;
        rc = amd_drain(a, head.arm);
        break;
    }
    case RKA_WAIT_CS: ((union rka_wait_cs *)(void *)arg)->in.timeout = 0; rc = amd_drain(a, head.arm); break;
    case RKA_WAIT_FENCES: ((union rka_wait_fences *)(void *)arg)->in.timeout_ns = 0; rc = amd_drain(a, head.arm); break;
    case RKA_GEM_WAIT_IDLE: ((union rka_gem_wait_idle *)(void *)arg)->in.timeout = 0; break;
    case RKA_PRIME_TO_FD: {
        struct rka_prime_handle *p = (void *)arg;
        if (p->flags & ~(uint32_t)(RKA_CLOEXEC | RKA_RDWR)) { rc = -LKL_EINVAL; goto answer; }
        p->flags |= RKA_CLOEXEC;
        break;
    }
    case RKA_PRIME_TO_HANDLE: {
        /* Its own, or the library's file of an image of the game in front (RK_SCANOUT_LEND). */
        File *source = amd_import(s, head.files[0], RK_AMD_DMABUF);
        if (!source) source = amd_import(s, head.files[0], RK_LENT_FILE);
        if (!source) { rc = -LKL_EBADF; goto answer; }
        ((struct rka_prime_handle *)(void *)arg)->fd = source->fd;
        break;
    }
    case RKA_SYNCOBJ_TO_FD: {
        struct rka_syncobj_handle *h = (void *)arg;
        if (h->flags & ~(uint32_t)(RKA_SYNCOBJ_HANDLE_TO_FD_EXPORT_SYNC_FILE | RKA_SYNCOBJ_HANDLE_TO_FD_TIMELINE)) {
            rc = -LKL_EINVAL;
            goto answer;
        }
        break;
    }
    case RKA_SYNCOBJ_TO_HANDLE: {
        struct rka_syncobj_handle *h = (void *)arg;
        const bool file = h->flags & RKA_SYNCOBJ_FD_TO_HANDLE_IMPORT_SYNC_FILE;
        File *source = amd_import(s, head.files[0], file ? RK_AMD_SYNC_FILE : RK_AMD_SYNCOBJ_FILE);
        if (h->flags & ~(uint32_t)(RKA_SYNCOBJ_FD_TO_HANDLE_IMPORT_SYNC_FILE | RKA_SYNCOBJ_FD_TO_HANDLE_TIMELINE)) rc = -LKL_EINVAL;
        else if (!source) rc = -LKL_EBADF;
        else h->fd = source->fd;
        if (rc) goto answer;
        break;
    }
    case RKA_FENCE_TO_HANDLE: {
        const uint32_t what = ((const union rka_fence_to_handle *)(const void *)arg)->in.what;
        if (what > RKA_FENCE_TO_HANDLE_GET_SYNC_FILE_FD) { rc = -LKL_EINVAL; goto answer; }
        break;
    }
    case RKA_SYNC_MERGE: {
        File *first = amd_import(s, head.files[0], RK_AMD_SYNC_FILE), *second = amd_import(s, head.files[1], RK_AMD_SYNC_FILE);
        if (!first || !second) { rc = -LKL_EBADF; goto answer; }
        target = first->fd;
        ((struct rka_sync_merge *)(void *)arg)->fd2 = second->fd;
        break;
    }
    default: break;
    }
    if (!rc) rc = (int)lkl_sys_ioctl((unsigned)target, (unsigned)k->request, (uintptr_t)arg);
    if (!rc && head.kind == RKA_INFO) amd_info_policy((const struct rka_info *)arg, (void *)(uintptr_t)at[0], regions[0].bytes);
    /* Descriptors the kernel made stay here. The client gets a name for them. */
    if (!rc && (head.kind == RKA_PRIME_TO_FD || head.kind == RKA_SYNCOBJ_TO_FD || head.kind == RKA_FENCE_TO_HANDLE ||
                head.kind == RKA_SYNC_MERGE)) {
        int fd = -1;
        unsigned node = 0;
        if (head.kind == RKA_PRIME_TO_FD) {
            struct rka_prime_handle *p = (void *)arg;
            fd = p->fd; p->fd = -1; node = RK_AMD_DMABUF;
        } else if (head.kind == RKA_SYNC_MERGE) {
            struct rka_sync_merge *m = (void *)arg;
            fd = m->fence; m->fence = -1; m->fd2 = -1; node = RK_AMD_SYNC_FILE;
        } else if (head.kind == RKA_SYNCOBJ_TO_FD) {
            struct rka_syncobj_handle *h = (void *)arg;
            fd = h->fd; h->fd = -1;
            node = (h->flags & RKA_SYNCOBJ_HANDLE_TO_FD_EXPORT_SYNC_FILE) ? RK_AMD_SYNC_FILE : RK_AMD_SYNCOBJ_FILE;
        } else {
            union rka_fence_to_handle *t = (void *)arg;
            if (t->in.what != RKA_FENCE_TO_HANDLE_GET_SYNCOBJ) {
                node = t->in.what == RKA_FENCE_TO_HANDLE_GET_SYNC_FILE_FD ? RK_AMD_SYNC_FILE : RK_AMD_SYNCOBJ_FILE;
                fd = (int)t->out.handle;
                t->out.handle = UINT32_MAX;
            }
        }
        if (node) rc = fd < 0 ? -LKL_EIO : amd_new_file(s, fd, node, &answer.made);
    }
answer:
    if (rc && rc != -LKL_ETIME && rc != -LKL_EBUSY) ++a->refused;
    /* The answer: the header, the argument as long as the client's, the outputs. */
    if (RKA_HEADER + rka_round(head.arg_size) + out_bytes > RK_LENGTH) return -LKL_E2BIG;
    answer.nested = (uint32_t)out_bytes;
    memcpy(stage, &answer, sizeof(answer));
    memcpy(stage + RKA_HEADER, arg, head.arg_size);
    if (out_bytes) memcpy(stage + RKA_HEADER + rka_round(head.arg_size), a->out, out_bytes);
    out->token = 0;
    return rc;
}

/* Pieces of a call too large for the stage. */
static int amd_put(Session *s, const Request *r)
{
    AmdState *a = s->amd;
    if (a && !r->offset) a->filled = 0; /* a new call; one given up halfway leaves nothing */
    if (!a || r->resource || !r->length || r->length > RK_LENGTH || r->offset != a->filled ||
        r->offset > RKA_PAYLOAD_MOST - r->length) return -LKL_EINVAL;
    memcpy(a->payload + r->offset, s->worker->stage, r->length);
    a->filled += r->length;
    return 0;
}

/* A CPU view of one buffer of the client, from its own reserve only. */
#define AMD_USER_FAULT (-0x4c4b46) /* LKL_SYSCALL_USER_FAULT, arch/lkl/kernel/syscalls.c */

static uint64_t amd_captured(const RKCapture *c)
{
    uint64_t total = 0;
    for (unsigned i = 0; i < c->count; ++i) total += c->runs[i].bytes;
    return total;
}

/* Linux faults the pages of a mapping of this task in, as an access to them would. TTM
 * inserts up to 16 pages for one fault: go on after the last page it inserted, so no page
 * is asked twice (Linux would map an already present page again, and the capture would
 * count it twice). A page TTM cannot give yet (object busy) is asked again for up to 2 s. */
static int amd_touch(uint64_t vma, uint64_t bytes, bool writable, RKCapture *c)
{
    for (uint64_t at = 0; at < bytes;) {
        long params[6] = {(long)(vma + at), writable ? 1 : 0};
        const unsigned count = c->count;
        const uint64_t last = count ? c->runs[count - 1].bytes : 0, before = amd_captured(c);
        long rc = lkl_syscall(AMD_USER_FAULT, params);
        for (unsigned wait = 0; rc == -LKL_EAGAIN && wait < 200; ++wait) {
            const struct timespec pause = {0, 10 * 1000 * 1000};
            (void)nanosleep(&pause, NULL);
            rc = lkl_syscall(AMD_USER_FAULT, params);
        }
        if (rc < 0) return rc == -LKL_EAGAIN ? -LKL_EBUSY : (int)rc;
        if (rc == 1) { /* it was present: what Linux mapped again is not a new page */
            c->count = count;
            if (count) c->runs[count - 1].bytes = last;
        }
        const uint64_t step = amd_captured(c) - before;
        at += step ? step : 65536; /* none: not system memory, and the total will not match */
    }
    return 0;
}

static int amd_map(Session *s, File *f, Reply *out)
{
    AmdState *a = s->amd;
    RKAMap m;
    memcpy(&m, s->worker->stage, sizeof(m));
    const uint64_t bytes = rk_view_bytes(m.bytes);
    if (!a || f->node != RENDER || !m.nonce || !bytes || (m.offset & 65535) || m.pad || m.writable > 1) {
        rk_grants_flush(s->worker->grants);
        return -LKL_EINVAL;
    }
    RKRun runs[RK_RUNS];
    RKCapture seen = {.runs = runs, .most = RK_RUNS, .scope = a->scope_number};
    int rc = s->worker->reserve && !s->sealed ? 0 : -LKL_EACCES;
    if (!rc) {
        rk_export_capture(&seen);
        long vma = lkl_sys_mmap_pgoff(0, bytes, m.writable ? LKL_PROT_READ | LKL_PROT_WRITE : LKL_PROT_READ,
                                      LKL_MAP_SHARED | LKL_MAP_POPULATE, f->fd, m.offset >> 16);
        if (vma < 0 && vma >= -4095) rc = (int)vma;
        /* TTM maps a buffer page by page as it is touched (VM_PFNMAP: MAP_POPULATE does not
         * reach it). Touch each one here, on this thread, so the capture sees where it is. */
        if (vma > 0) rc = amd_touch((uint64_t)vma, bytes, m.writable, &seen);
        if (vma > 0 && lkl_sys_munmap(vma, bytes) && !rc) rc = -LKL_EIO;
        rk_export_capture(NULL);
    }
    uint64_t total = 0;
    bool reserve = !rc;
    for (unsigned i = 0; i < seen.count; ++i) {
        total += runs[i].bytes;
        for (uint64_t at = 0; at < runs[i].bytes; at += 65536)
            if (!rk_export_contains(runs[i].address + at, 65536)) reserve = false;
    }
    if (!rc && (seen.failed || total != bytes)) rc = seen.failed ? -LKL_E2BIG : -LKL_EIO;
    if (!rc && (!reserve || seen.foreign)) rc = -LKL_EACCES;
    if (!rc && rk_runs_lend(runs, seen.count, s->worker->grants, &s->worker->peer, m.nonce, m.writable))
        rc = -LKL_EACCES;
    if (rc) rk_grants_flush(s->worker->grants);
    if (rc || getenv("READY_AMD_TRACE"))
        (fprintf)(stderr, "RK_AMD_VIEW bytes=%llu writable=%u runs=%u reserve=%d foreign=%d status=%d\n",
            bytes, m.writable, seen.count, reserve, seen.foreign, rc);
    if (rc) { ++a->refused; return rc; }
    ++a->views;
    a->view_bytes += bytes;
    s->worker->shared_views++;
    out->token = bytes;
    return 0;
}

/* An eventfd that the kernel signals for the fences a client waits for. The event
 * pump watches it, so the client sleeps on its event page and not in this worker. */
static int amd_arm_request(Session *s, File *render, Reply *out)
{
    AmdState *a = s->amd;
    unsigned char *copy = a->work;
    memcpy(copy, s->worker->stage, sizeof(RKAArm) + RKA_ARM_MOST * (sizeof(struct rka_fence) + 4));
    RKAArm head;
    memcpy(&head, copy, sizeof(head));
    if (!a || render->node != RENDER || !head.count || head.count > RKA_ARM_MOST || head.reserved ||
        (head.flags & ~(uint32_t)RKA_SYNCOBJ_WAIT_AVAILABLE)) return -LKL_EINVAL;
    const bool syncobjs = head.kind == RKA_SYNCOBJ_WAIT || head.kind == RKA_SYNCOBJ_TIMELINE_WAIT;
    if (!syncobjs && head.kind != RKA_WAIT_CS && head.kind != RKA_WAIT_FENCES) return -LKL_EINVAL;
    const int raw = (int)lkl_sys_eventfd2(0, LKL_O_CLOEXEC | LKL_O_NONBLOCK);
    if (raw < 0) return raw;
    AmdArm *arm = calloc(1, sizeof(*arm));
    uint64_t id = 0;
    int rc = arm ? amd_new_file(s, raw, RK_AMD_EVENT_FILE, &id) : -LKL_ENOMEM;
    if (!arm) (void)lkl_sys_close((unsigned)raw);
    if (rc) { free(arm); return rc; }
    arm->event = *find(s, id);
    arm->render = render->id;
    do { arm->id = token(); } while (*amd_arm(a, arm->id));
    arm->next = a->arms;
    a->arms = arm;
    const unsigned char *data = copy + sizeof(head);
    for (unsigned i = 0; !rc && i < head.count; ++i) {
        struct rka_syncobj_eventfd e = {.fd = raw};
        if (syncobjs) {
            memcpy(&e.handle, data + 4 * i, 4);
            memcpy(&e.point, data + 4 * head.count + 8 * i, 8);
            e.flags = head.flags;
        } else {
            union rka_fence_to_handle t = {0};
            memcpy(&t.in.fence, data + sizeof(struct rka_fence) * i, sizeof(struct rka_fence));
            t.in.what = RKA_FENCE_TO_HANDLE_GET_SYNCOBJ;
            rc = (int)lkl_sys_ioctl((unsigned)render->fd, RKA_IOCTL_FENCE_TO_HANDLE, (uintptr_t)&t);
            if (rc) break;
            arm->temp[arm->temps++] = t.out.handle;
            e.handle = t.out.handle;
        }
        rc = (int)lkl_sys_ioctl((unsigned)render->fd, RKA_IOCTL_SYNCOBJ_EVENTFD, (uintptr_t)&e);
    }
    unsigned slot = 0;
    if (!rc) rc = watch_file(s, arm->event, true, &slot);
    if (rc) {
        amd_disarm(s, amd_arm(a, arm->id));
        return rc;
    }
    memcpy(s->worker->stage, &arm->id, sizeof(arm->id));
    out->token = slot;
    return 0;
}

/* --- the few files of the system that RADV and libdrm read --------------------- */

/* Linux's own name for an open file of this task. */
static int amd_name_of(int fd, char *out, unsigned room)
{
    char link[40] = "/proc/self/fd/";
    unsigned n = 14;
    char digits[12];
    int count = 0;
    for (unsigned v = (unsigned)fd; ; v /= 10) { digits[count++] = (char)('0' + v % 10); if (v < 10) break; }
    while (count) link[n++] = digits[--count];
    link[n] = 0;
    long length = lkl_sys_readlinkat(LKL_AT_FDCWD, link, out, room - 1);
    if (length < 0) return (int)length;
    if ((unsigned long)length >= room - 1) return -LKL_ENAMETOOLONG;
    out[length] = 0;
    return (int)length;
}

static bool amd_device(AmdState *a)
{
    if (a->device_length) return true;
    int fd = (int)lkl_sys_open("/sys/dev/char/226:128/device", LKL_O_PATH | LKL_O_CLOEXEC, 0);
    if (fd < 0) return false;
    int n = amd_name_of(fd, a->device, sizeof(a->device));
    (void)lkl_sys_close((unsigned)fd);
    if (n <= 5 || strncmp(a->device, "/sys/", 5)) { a->device[0] = 0; return false; }
    a->device_length = (unsigned)n;
    return true;
}

static bool amd_inside(const AmdState *a, const char *name)
{
    return a->device_length && !strncmp(name, a->device, a->device_length) &&
           (name[a->device_length] == 0 || name[a->device_length] == '/');
}

/* Only these, wherever a client starts from: the DRM nodes, and the GPU's own
 * directory in sysfs with what is below it. Opened as the client's own user. */
static bool amd_open_allowed(const AmdState *a, const char *name)
{
    return !strcmp(name, "/dev/dri") || !strcmp(name, "/dev/dri/renderD128") || !strcmp(name, "/dev/dri/card0") ||
           !strcmp(name, "/sys/class/drm") || amd_inside(a, name);
}

/* For stat and readlink: the directory that holds the name must be one of those, or one
 * of the few that only lead to them. */
static bool amd_parent_allowed(const AmdState *a, const char *parent, const char *base)
{
    if (!strcmp(parent, "/dev")) return !strcmp(base, "dri");
    if (!strcmp(parent, "/sys/dev/char")) return !strcmp(base, "226:128") || !strcmp(base, "226:0");
    if (!strcmp(parent, "/sys/class")) return !strcmp(base, "drm");
    if (!strcmp(parent, "/dev/dri")) return !strcmp(base, "renderD128") || !strcmp(base, "card0");
    return !strcmp(parent, "/sys/class/drm") || amd_inside(a, parent);
}

static int amd_take_path(Session *s, char *path, RKAPath *head)
{
    memcpy(head, s->worker->stage, sizeof(*head));
    if (!head->length || head->length >= RKA_PATH_MOST) return -LKL_EINVAL;
    memcpy(path, s->worker->stage + sizeof(*head), head->length);
    path[head->length] = 0;
    if (path[0] != '/' || strlen(path) != head->length || strstr(path, "/..") || strstr(path, "//")) return -LKL_EINVAL;
    return 0;
}

/* The directory that holds a name, opened, with Linux's own name for it. */
static int amd_parent(AmdState *a, char *path, char *parent, unsigned room, const char **base)
{
    char *slash = strrchr(path, '/');
    if (!slash || !slash[1]) return -LKL_EINVAL;
    *slash = 0;
    const int fd = (int)lkl_sys_open(slash == path ? "/" : path, LKL_O_PATH | LKL_O_DIRECTORY | LKL_O_CLOEXEC, 0);
    *slash = '/';
    if (fd < 0) return fd;
    const int n = amd_name_of(fd, parent, room);
    *base = slash + 1;
    if (n < 0 || !amd_parent_allowed(a, parent, *base) || strchr(*base, '/')) {
        (void)lkl_sys_close((unsigned)fd);
        return n < 0 ? n : -LKL_ENOENT;
    }
    return fd;
}

static int amd_path_request(Session *s, const Request *r, Reply *out)
{
    AmdState *a = s->amd;
    if (!a || !amd_device(a)) return -LKL_ENOENT;
    char path[RKA_PATH_MOST], name[RKA_PATH_MOST];
    RKAPath head;
    int rc = amd_take_path(s, path, &head);
    if (rc) return rc;
    unsigned char *stage = s->worker->stage;
    if (r->op == RK_FS_OPEN_PATH) {
        const int allowed = LKL_O_DIRECTORY | LKL_O_PATH | LKL_O_CLOEXEC | LKL_O_NONBLOCK | LKL_O_LARGEFILE | LKL_O_NOFOLLOW;
        if ((head.flags & 3) != LKL_O_RDONLY || (head.flags & ~(unsigned)(allowed | 3))) return -LKL_EACCES;
        const int fd = (int)lkl_sys_open(path, (int)head.flags | LKL_O_CLOEXEC, 0);
        if (fd < 0) return fd;
        rc = amd_name_of(fd, name, sizeof(name));
        if (rc < 0 || !amd_open_allowed(a, name)) {
            (void)lkl_sys_close((unsigned)fd);
            return rc < 0 ? rc : -LKL_ENOENT;
        }
        return amd_new_file(s, fd, RK_AMD_PATH_FILE, &out->token);
    }
    const char *base;
    const int dir = amd_parent(a, path, name, sizeof(name), &base);
    if (dir < 0) return dir;
    if (r->op == RK_FS_STAT_PATH) {
        if (head.flags & 0x80000000u) {
            rc = (int)lkl_sys_faccessat(dir, base, (int)((head.flags >> 8) & 7));
        } else {
            struct lkl_stat st = {0};
            if (head.flags & ~(unsigned)LKL_AT_SYMLINK_NOFOLLOW) rc = -LKL_EINVAL;
            else rc = (int)lkl_sys_fstatat(dir, base, &st, (int)head.flags);
            if (!rc) memcpy(stage, &st, sizeof(st));
        }
    } else if (r->op == RK_FS_LINK_PATH) {
        long n = head.flags ? -LKL_EINVAL : lkl_sys_readlinkat(dir, base, (char *)stage, RKA_PATH_MOST);
        if (n >= 0) out->token = (uint64_t)n;
        rc = n < 0 ? (int)n : 0;
    } else rc = -LKL_EINVAL;
    (void)lkl_sys_close((unsigned)dir);
    return rc;
}

/* What a file of this client is called, for realpath(), and what a directory holds. */
static int amd_file_request(Session *s, File *f, const Request *r, Reply *out)
{
    if (!s->amd || (f->node != RK_AMD_PATH_FILE && f->node != RENDER) || r->offset) return -LKL_EBADF;
    unsigned char *stage = s->worker->stage;
    if (r->op == RK_FS_FD_PATH) {
        if (r->length) return -LKL_EINVAL;
        const int n = amd_name_of(f->fd, (char *)stage, RKA_PATH_MOST);
        if (n >= 0) out->token = (uint64_t)n;
        return n < 0 ? n : 0;
    }
    if (f->node != RK_AMD_PATH_FILE || !r->length || r->length > RK_LENGTH) return -LKL_EINVAL;
    long n = lkl_sys_getdents64((unsigned)f->fd, (void *)stage, (unsigned)r->length);
    if (n >= 0) out->token = (uint64_t)n;
    return n < 0 ? (int)n : 0;
}

/* --- the monitor ------------------------------------------------------------- */

/* The image is memory that the client's RADV exported to a dma-buf of the client's own
 * file table (vkGetMemoryFdKHR). Its size is the buffer's own, and only the monitor's
 * thread imports a copy of it into the owner's KMS file. */
static int amd_scanout_image(Session *s, RKScanoutImage *described, RKScanoutFiles *files)
{
    RKScanoutImage image;
    memcpy(&image, s->worker->stage, sizeof(image));
    File *offer = image.file ? *find(s, image.file) : NULL;
    if (!offer || offer->node != RK_AMD_DMABUF || image.root || image.memory) return -LKL_EACCES;
    const long size = lkl_sys_lseek((unsigned)offer->fd, 0, 2 /* SEEK_END */);
    (void)lkl_sys_lseek((unsigned)offer->fd, 0, 0);
    if (size <= 0) return size < 0 ? (int)size : -LKL_EINVAL;
    if (!scanout_sane(&image, (uint64_t)size)) return -LKL_EINVAL;
    *described = image;
    *files = (RKScanoutFiles){s->worker->task, {offer->fd, -1}};
    return 0;
}

static unsigned amd_lent_files(Session *s)
{
    unsigned alive = 0;
    for (File *f = s->files; f; f = f->next) alive += f->node == RK_LENT_FILE;
    return alive;
}

static int amd_serve(Session *s, const Request *r, Reply *out);

/* READY_AMD_TRACE=1: what the owner refused, also in a quiet run. */
static int amd_request(Session *s, const Request *r, Reply *out)
{
    static _Atomic int known;
    if (!known) known = getenv("READY_AMD_TRACE") ? 1 : 2;
    const int rc = amd_serve(s, r, out);
    if (known == 1 || (rc && rc != -LKL_ETIME && rc != -LKL_EBUSY && rc != -LKL_ENOENT))
        (fprintf)(stderr, "RK_AMD_REQUEST op=%u resource=%llu offset=%llu length=%llu status=%d\n", r->op,
                  (unsigned long long)r->resource, (unsigned long long)r->offset, (unsigned long long)r->length, rc);
    return rc;
}

static int amd_serve(Session *s, const Request *r, Reply *out)
{
    if (!amd_state(s)) return -LKL_EOPNOTSUPP;
    switch (r->op) {
    case RK_AMD_PUT: return amd_put(s, r);
    case RK_FS_OPEN_PATH: case RK_FS_STAT_PATH: case RK_FS_LINK_PATH:
        return r->resource || r->offset ? -LKL_EINVAL : amd_path_request(s, r, out);
    case RK_AMD_DISARM: {
        AmdArm **arm = amd_arm(s->amd, r->offset);
        File *render = *find(s, r->resource);
        if (!*arm || !render || render->node != RENDER || r->length) return -LKL_EINVAL;
        amd_disarm(s, arm);
        return 0;
    }
    default: break;
    }
    File *f = *find(s, r->resource);
    if (!f) return -LKL_EBADF;
    switch (r->op) {
    case RK_AMD_CALL: return amd_call(s, f, r, out);
    case RK_AMD_MAP: return r->offset || r->length ? -LKL_EINVAL : amd_map(s, f, out);
    case RK_AMD_ARM: return r->offset || r->length ? -LKL_EINVAL : amd_arm_request(s, f, out);
    case RK_FS_FD_PATH: case RK_FS_LIST: return amd_file_request(s, f, r, out);
    default: return -LKL_EOPNOTSUPP;
    }
}

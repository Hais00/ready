/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * The owner's side of NVUvm.h. Each request becomes one known ioctl of
 * nvidia-uvm on a file of the client's own Linux task, with a record built here.
 *
 * Two things keep one client away from another. The names below are looked up in
 * the client's own root, so no other handle reaches UVM. And when UVM duplicates
 * an object, RM compares the owner of the object with the task that made the
 * call (cliresShareCallback): the request runs in this client's own task, which
 * has a user and a process number that no other client has. */
typedef struct UvmPool {
    uint64_t base;
    uint32_t root, memory; /* names in the client's roots, the second one is ours */
    struct UvmPool *next;
} UvmPool;
typedef struct UvmSpace {
    uint64_t file;
    bool mm;
    /* The address space of the GPU that this file has registered. */
    uint64_t control;
    uint32_t root, space, device;
    NvProcessorUuid uuid;
    UvmPool *pools;
    struct UvmSpace *next;
} UvmSpace;

static UvmSpace *uvm_space(Session *s, const File *f)
{
    for (UvmSpace *u = s->uvm; u; u = u->next) if (u->file == f->id) return u;
    return NULL;
}

/* The client's control file and, in its own root, the named object. */
static RmChild *uvm_object(Session *s, const RKUvm *p, File **file, RmClient **root)
{
    *file = *find(s, p->file);
    *root = *file && (*file)->node == CONTROL ? *session_slot(*file, p->root) : NULL;
    return *root ? object_for(*root, p->object) : NULL;
}

#include "NVManaged.inc"

#define UVM_CALL(file, command, record) ({ \
    int rc_ = (int)lkl_sys_ioctl((unsigned)(file)->fd, (unsigned)(command), (uintptr_t)(record)); \
    *status = (record)->rmStatus; \
    rc_; \
})

static int uvm_map(File *f, const RKUvm *p, const File *control, const RmClient *root, NvHandle memory, uint32_t *status)
{
    UVM_MAP_EXTERNAL_ALLOCATION_PARAMS *q = calloc(1, sizeof(*q));
    if (!q) return -LKL_ENOMEM;
    q->base = p->base;
    q->length = p->length;
    q->offset = p->offset;
    q->perGpuAttributes[0] = (UvmGpuMappingAttributes){.gpuUuid = p->uuid, .gpuMappingType = p->mapping, .gpuCachingType = p->caching,
        .gpuFormatType = p->format, .gpuElementBits = p->element, .gpuCompressionType = p->compression};
    q->gpuAttributesCount = 1;
    q->rmCtrlFd = control->fd;
    q->hClient = root->handle;
    q->hMemory = memory;
    int rc = UVM_CALL(f, UVM_MAP_EXTERNAL_ALLOCATION, q);
    free(q);
    return rc;
}

static int uvm_free(File *f, uint64_t base, uint32_t *status)
{
    UVM_FREE_PARAMS q = {.base = base};
    return UVM_CALL(f, UVM_FREE, &q);
}

static int uvm_drop_memory(Session *s, const File *control, RmClient *root, RmChild *memory)
{
    NVOS00_PARAMETERS drop = {.hRoot = root->handle, .hObjectOld = memory->handle};
    const int rc = (int)lkl_sys_ioctl(control->fd, RK_NV_CLOSE, (uintptr_t)&drop);
    if (rc || drop.status) return -LKL_EIO;
    discard_children(s, root, memory->alias);
    return 0;
}

/* UVM takes the pages of its own semaphore pools from ordinary kernel memory,
 * with the flags it also uses for page tables. No reserve can tell the two
 * apart, so a client never gets a view of either. The same range is made of
 * the client's own RM memory instead: an external range, mapped for the GPU as
 * asked, with a CPU view from the reserve. UVM_FREE and the end of the file
 * retire it like any other range. */
static int uvm_pool(Session *s, File *f, UvmSpace *u, const RKUvm *asked, uint32_t *status)
{
    /* What a pool gets when nothing is said (uvm_va_range_create_semaphore_pool). */
    RKUvm map = *asked;
    const RKUvm *p = &map;
    if (map.mapping == UvmGpuMappingTypeDefault) map.mapping = UvmGpuMappingTypeReadWriteAtomic;
    map.caching = UvmGpuCachingTypeForceUncached;
    File *control = *find(s, u->control);
    RmClient *root = control ? *session_slot(control, u->root) : NULL;
    RmChild *device = root ? object_for(root, u->device) : NULL;
    if (!device || memcmp(&p->uuid, &u->uuid, sizeof(p->uuid))) return -LKL_EACCES;
    UvmPool *pool = calloc(1, sizeof(*pool));
    if (!pool) return -LKL_ENOMEM;
    NVOS32_PARAMETERS q = {.hRoot = root->handle, .hObjectParent = device->handle, .function = NVOS32_FUNCTION_ALLOC_SIZE};
    q.data.AllocSize.owner = 1;
    q.data.AllocSize.type = NVOS32_TYPE_IMAGE;
    q.data.AllocSize.flags = NVOS32_ALLOC_FLAGS_MAP_NOT_REQUIRED | NVOS32_ALLOC_FLAGS_IGNORE_BANK_PLACEMENT;
    q.data.AllocSize.attr = DRF_DEF(OS32, _ATTR, _LOCATION, _PCI) | DRF_DEF(OS32, _ATTR, _PHYSICALITY, _NONCONTIGUOUS) |
                            DRF_DEF(OS32, _ATTR, _COHERENCY, _CACHED);
    q.data.AllocSize.attr2 = DRF_DEF(OS32, _ATTR2, _GPU_CACHEABLE, _NO);
    q.data.AllocSize.size = p->length;
    int rc = buffer_request(s, control->fd, RK_NV_HEAP, &q);
    *status = q.status;
    if (rc || q.status || !q.data.AllocSize.hMemory) { free(pool); return rc || q.status ? rc : -LKL_EIO; }
    RmChild *memory = adopt_object(s, root, 0, device->alias, RK_PAGE_OBJECT, device->domain, q.data.AllocSize.hMemory);
    if (!memory) { free(pool); return -LKL_ENOMEM; } /* it ends with the root */
    memory->bytes = q.data.AllocSize.size;
    if (memory->bytes < p->length) rc = -LKL_EIO;
    UVM_CREATE_EXTERNAL_RANGE_PARAMS range = {.base = p->base, .length = p->length};
    if (!rc) rc = UVM_CALL(f, UVM_CREATE_EXTERNAL_RANGE, &range);
    const bool made = !rc && !*status;
    if (made) rc = uvm_map(f, p, control, root, memory->handle, status);
    if (!rc && !*status) {
        File view = {.node = CONTROL, .fd = (int)lkl_sys_open(rk_path(CONTROL), LKL_O_RDWR | LKL_O_CLOEXEC, 0)};
        if (view.fd < 0) rc = view.fd;
        else {
            Reply lent = {0};
            const RKMap op = {.nonce = p->nonce};
            rc = lend_memory(s, control, root, device, memory, &view, op, p->length, &lent);
            *status = (uint32_t)(lent.token >> 32);
            if (lkl_sys_close((unsigned)view.fd) && !rc) rc = -LKL_EIO;
        }
    }
    if (rc || *status) {
        uint32_t undone;
        if (made) (void)uvm_free(f, p->base, &undone);
        (void)uvm_drop_memory(s, control, root, memory);
        free(pool);
        return rc;
    }
    *pool = (UvmPool){p->base, root->alias, memory->alias, u->pools};
    u->pools = pool;
    fprintf(stderr, "RK_UVM_POOL bytes=%llu\n", p->length);
    return 0;
}

static int uvm_free_range(Session *s, File *f, UvmSpace *u, const RKUvm *p, uint32_t *status)
{
    int rc = uvm_free(f, p->base, status);
    if (rc || *status) return rc;
    for (UvmPool **cur = &u->pools; *cur; cur = &(*cur)->next) {
        UvmPool *pool = *cur;
        if (pool->base != p->base) continue;
        *cur = pool->next;
        for (File *c = s->files; c; c = c->next) {
            RmClient *root = c->node == CONTROL ? *session_slot(c, pool->root) : NULL;
            RmChild *memory = root ? object_for(root, pool->memory) : NULL;
            if (memory && uvm_drop_memory(s, c, root, memory)) rc = -LKL_EIO;
            if (root) break;
        }
        free(pool);
        break;
    }
    return rc;
}

/* The three requests CUDA makes on its control file. */
static int uvm_build(Session *s, File *f, const Request *r, Reply *out)
{
    RmClient *root = *session_slot(f, (uint32_t)r->offset);
    if (r->offset > UINT32_MAX || r->length || !root) return -LKL_EBADF;
    RKUvmBuild *b = calloc(1, sizeof(*b));
    if (!b) return -LKL_ENOMEM;
    NV0000_CTRL_SYSTEM_GET_BUILD_VERSION_PARAMS q = {.sizeOfStrings = RK_UVM_STRINGS,
        .pDriverVersionBuffer = (NvP64)(uintptr_t)b->driver, .pVersionBuffer = (NvP64)(uintptr_t)b->version,
        .pTitleBuffer = (NvP64)(uintptr_t)b->title};
    NVOS54_PARAMETERS info = {.hClient = root->handle, .hObject = root->handle, .cmd = NV0000_CTRL_CMD_SYSTEM_GET_BUILD_VERSION,
                              .params = (NvP64)(uintptr_t)&q, .paramsSize = sizeof(q)};
    ++s->worker->queries;
    int rc = (int)lkl_sys_ioctl(f->fd, RK_NV_CONTROL, (uintptr_t)&info);
    out->token = info.status;
    b->driver[RK_UVM_STRINGS - 1] = b->version[RK_UVM_STRINGS - 1] = b->title[RK_UVM_STRINGS - 1] = 0;
    b->change = q.changelistNumber;
    b->official = q.officialChangelistNumber;
    if (!rc && !info.status) memcpy(s->worker->stage, b, sizeof(*b));
    free(b);
    return rc;
}

/* NV_ESC_RM_SHARE: a policy for the root itself or one object in it (rk_share_policy). RM gets every policy
 * whose names exist for this client and gives its own answer. Where a name does not exist RM is not
 * asked, since the number would be somebody else's there, and the answer is RM's status for that case:
 *   a kind of policy RM does not have   NV_ERR_INVALID_ARGUMENT (serverShareResourceAccess, before anything else);
 *   a target that is no client          NV_ERR_INVALID_OBJECT_HANDLE (_serverLockDualClientWithLockInfo): a client
 *                                       names roots by its own names, and only its own exist for it;
 *   an object the root does not have    NV_ERR_OBJECT_NOT_FOUND (clientGetResourceRef). */
static int share_object(Session *s, File *f, RmClient *root, uint32_t name, const RKUvmShare *p, Reply *out)
{
    NVOS57_PARAMETERS q = {.hClient = root->handle};
    memcpy(&q.sharePolicy.accessMask, &p->mask, sizeof(p->mask));
    q.sharePolicy.type = (NvU16)p->type;
    q.sharePolicy.action = (NvU8)p->action;
    if (!rk_share_policy(p)) { out->token = NV_ERR_INVALID_ARGUMENT; return 0; }
    /* The target is a client only in a CLIENT policy; elsewhere RM keeps the number and compares it
     * with nothing but itself. One of the client's own roots goes by RM's name either way. */
    const RmClient *to = own_root(s, p->target);
    if (p->type == RS_SHARE_TYPE_CLIENT && !to) { out->token = NV_ERR_INVALID_OBJECT_HANDLE; return 0; }
    q.sharePolicy.target = to ? to->handle : p->target;
    const RmChild *object = name == root->alias ? NULL : object_for(root, name);
    if (name != root->alias && !object) { out->token = NV_ERR_OBJECT_NOT_FOUND; return 0; }
    q.hObject = object ? object->handle : root->handle;
    ++s->worker->queries;
    const int rc = (int)lkl_sys_ioctl(f->fd, RK_NV_SHARE, (uintptr_t)&q);
    out->token = q.status;
    return rc;
}

/* NV_ESC_SYS_PARAMS: the size of a memory block, which the libraries read from the kernel and hand to the
 * driver. The driver keeps one value for every process (nv_ctl_device.numa_memblock_size, nv.c): the first
 * caller sets it, the same value is accepted later and another one gets EBUSY. That is so on Linux for any
 * two processes, and so it is here for two clients: the request goes to the driver with that number alone
 * and the driver's answer comes back. On a file of the card the driver says EINVAL. */
static int block_size(Session *s, File *f, const Request *r, Reply *out)
{
    (void)out;
    if (r->offset || r->length || (f->node != CONTROL && f->node != GPU)) return -LKL_EACCES;
    nv_ioctl_sys_params_t q = {0};
    memcpy(&q.memblock_size, s->worker->stage, sizeof(q.memblock_size));
    return (int)lkl_sys_ioctl(f->fd, RK_NV_SYS_PARAMS, (uintptr_t)&q);
}

static int uvm_share(Session *s, File *f, const Request *r, Reply *out)
{
    RmClient *root = *session_slot(f, (uint32_t)r->offset);
    RKUvmShare p;
    memcpy(&p, s->worker->stage, sizeof(p));
    if (r->offset > UINT32_MAX || r->length > UINT32_MAX || !root) return -LKL_EBADF;
    if (r->length) return share_object(s, f, root, (uint32_t)r->length, &p, out);
    if (!rk_uvm_share(&p, root->alias)) return -LKL_EACCES;
    NV0000_CTRL_CLIENT_SET_INHERITED_SHARE_POLICY_PARAMS q = {0};
    q.sharePolicy.target = root->handle;
    memcpy(&q.sharePolicy.accessMask, &p.mask, sizeof(p.mask));
    q.sharePolicy.type = (NvU16)p.type;
    q.sharePolicy.action = (NvU8)p.action;
    NVOS54_PARAMETERS info = {.hClient = root->handle, .hObject = root->handle,
        .cmd = NV0000_CTRL_CMD_CLIENT_SET_INHERITED_SHARE_POLICY, .params = (NvP64)(uintptr_t)&q, .paramsSize = sizeof(q)};
    ++s->worker->queries;
    int rc = (int)lkl_sys_ioctl(f->fd, RK_NV_CONTROL, (uintptr_t)&info);
    out->token = info.status;
    return rc;
}
_Static_assert(sizeof(((RS_SHARE_POLICY *)0)->accessMask) == sizeof(uint32_t), "share policy");

/* The hardware numbers of the client's own channels. They name nothing here. */
static int uvm_channel_ids(Session *s, File *f, const Request *r, Reply *out)
{
    RmClient *root = *session_slot(f, (uint32_t)(r->offset >> 32));
    RmChild *device = root ? object_for(root, (uint32_t)r->offset) : NULL;
    RKUvmChannels p;
    memcpy(&p, s->worker->stage, sizeof(p));
    if (!device || device->kind != NV01_DEVICE_0 || r->length) return -LKL_EBADF;
    if (!p.count || p.count > RK_UVM_CHANNELS) return -LKL_EINVAL;
    NvHandle handles[RK_UVM_CHANNELS];
    NvU32 ids[RK_UVM_CHANNELS] = {0};
    for (unsigned i = 0; i < p.count; ++i) {
        RmChild *channel = object_for(root, p.name[i]);
        if (!channel || channel->kind != TURING_CHANNEL_GPFIFO_A) return -LKL_EACCES;
        handles[i] = channel->handle;
    }
    NV0080_CTRL_FIFO_GET_CHANNELLIST_PARAMS q = {.numChannels = p.count, .pChannelHandleList = (NvP64)(uintptr_t)handles,
                                                 .pChannelList = (NvP64)(uintptr_t)ids};
    NVOS54_PARAMETERS info = {.hClient = root->handle, .hObject = device->handle, .cmd = NV0080_CTRL_CMD_FIFO_GET_CHANNELLIST,
                              .params = (NvP64)(uintptr_t)&q, .paramsSize = sizeof(q)};
    ++s->worker->queries;
    int rc = (int)lkl_sys_ioctl(f->fd, RK_NV_CONTROL, (uintptr_t)&info);
    out->token = info.status;
    if (rc || info.status) return rc;
    memcpy(p.name, ids, p.count * sizeof(*ids));
    memcpy(s->worker->stage, &p, sizeof(p));
    return 0;
}

static int uvm_start(Session *s, File *f, const RKUvm *p, uint32_t *status)
{
    UVM_INITIALIZE_PARAMS q = {.flags = p->flags};
    if (uvm_space(s, f)) return UVM_CALL(f, UVM_INITIALIZE, &q); /* UVM compares the flags */
    UvmSpace *u = calloc(1, sizeof(*u));
    if (!u) return -LKL_ENOMEM;
    int rc = UVM_CALL(f, UVM_INITIALIZE, &q);
    if (rc || *status) { free(u); return rc; }
    u->file = f->id;
    u->next = s->uvm;
    s->uvm = u;
    return 0;
}

static int uvm_answer(Session *s, File *f, unsigned op, const RKUvm *p, uint32_t *status)
{
    UvmSpace *u = uvm_space(s, f);
    if (op == RK_UVM_START) return uvm_start(s, f, p, status);
    if (op == RK_UVM_MM) {
        File *started = *find(s, p->file);
        if (u || !started || started->node != UVM || started == f || !uvm_space(s, started)) return -LKL_EACCES;
        UVM_MM_INITIALIZE_PARAMS q = {.uvmFd = started->fd};
        return UVM_CALL(f, UVM_MM_INITIALIZE, &q);
    }
    if (!u) return -LKL_EBADF;
    File *control = NULL;
    RmClient *root = NULL;
    RmChild *object = p->file ? uvm_object(s, p, &control, &root) : NULL;
    if (p->file && !object) return -LKL_EACCES;
    RKUvm answer = {0};
    int rc;
    switch (op) {
    case RK_UVM_PAGEABLE: {
        UVM_PAGEABLE_MEM_ACCESS_PARAMS q = {0};
        rc = UVM_CALL(f, UVM_PAGEABLE_MEM_ACCESS, &q);
        answer.answer = q.pageableMemAccess;
        break;
    }
    case RK_UVM_GPU_ON: {
        UVM_REGISTER_GPU_PARAMS q = {.gpu_uuid = p->uuid, .rmCtrlFd = -1};
        rc = UVM_CALL(f, UVM_REGISTER_GPU, &q);
        answer.uuid = q.gpu_uuid;
        answer.flags = q.numaEnabled;
        answer.answer = (uint32_t)q.numaNodeId;
        break;
    }
    case RK_UVM_GPU_OFF: {
        UVM_UNREGISTER_GPU_PARAMS q = {.gpu_uuid = p->uuid};
        rc = UVM_CALL(f, UVM_UNREGISTER_GPU, &q);
        if (!rc && !*status) u->control = 0;
        break;
    }
    case RK_UVM_SPACE_ON: {
        if (object->kind != FERMI_VASPACE_A) return -LKL_EACCES;
        UVM_REGISTER_GPU_VASPACE_PARAMS q = {.gpuUuid = p->uuid, .rmCtrlFd = control->fd, .hClient = root->handle, .hVaSpace = object->handle};
        rc = UVM_CALL(f, UVM_REGISTER_GPU_VASPACE, &q);
        if (rc || *status) break;
        u->control = control->id;
        u->root = root->alias;
        u->space = object->alias;
        u->device = object->parent;
        u->uuid = p->uuid;
        break;
    }
    case RK_UVM_SPACE_OFF: {
        UVM_UNREGISTER_GPU_VASPACE_PARAMS q = {.gpuUuid = p->uuid};
        rc = UVM_CALL(f, UVM_UNREGISTER_GPU_VASPACE, &q);
        if (!rc && !*status) u->control = 0;
        break;
    }
    case RK_UVM_CHANNEL_ON: {
        if (object->kind != TURING_CHANNEL_GPFIFO_A) return -LKL_EACCES;
        UVM_REGISTER_CHANNEL_PARAMS q = {.gpuUuid = p->uuid, .rmCtrlFd = control->fd, .hClient = root->handle,
                                         .hChannel = object->handle, .base = p->base, .length = p->length};
        rc = UVM_CALL(f, UVM_REGISTER_CHANNEL, &q);
        break;
    }
    case RK_UVM_CHANNEL_OFF: {
        root = own_root(s, p->root);
        object = root ? object_for(root, p->object) : NULL;
        if (!object || object->kind != TURING_CHANNEL_GPFIFO_A) return -LKL_EACCES;
        UVM_UNREGISTER_CHANNEL_PARAMS q = {.hClient = root->handle, .hChannel = object->handle};
        rc = UVM_CALL(f, UVM_UNREGISTER_CHANNEL, &q);
        break;
    }
    case RK_UVM_RANGE: {
        UVM_CREATE_EXTERNAL_RANGE_PARAMS q = {.base = p->base, .length = p->length};
        rc = UVM_CALL(f, UVM_CREATE_EXTERNAL_RANGE, &q);
        break;
    }
    case RK_UVM_MAP:
        /* Memory only. A register page or RM's own page is none of it. */
        if (object->kind != RK_VRAM_OBJECT && object->kind != RK_PAGE_OBJECT && object->kind != NV01_MEMORY_SYSTEM) return -LKL_EACCES;
        rc = uvm_map(f, p, control, root, object->handle, status);
        break;
    case RK_UVM_UNMAP: {
        for (UvmPool *pool = u->pools; pool; pool = pool->next) if (pool->base == p->base) return -LKL_EACCES; /* free it whole */
        UVM_UNMAP_EXTERNAL_PARAMS q = {.base = p->base, .length = p->length, .gpuUuid = p->uuid};
        rc = UVM_CALL(f, UVM_UNMAP_EXTERNAL, &q);
        break;
    }
    case RK_UVM_FREE_RANGE: rc = uvm_free_range(s, f, u, p, status); break;
    case RK_UVM_CHECK: {
        UVM_VALIDATE_VA_RANGE_PARAMS q = {.base = p->base, .length = p->length};
        rc = UVM_CALL(f, UVM_VALIDATE_VA_RANGE, &q);
        break;
    }
    case RK_UVM_PARALLEL: {
        UVM_MAP_DYNAMIC_PARALLELISM_REGION_PARAMS q = {.base = p->base, .length = p->length, .gpuUuid = p->uuid};
        rc = UVM_CALL(f, UVM_MAP_DYNAMIC_PARALLELISM_REGION, &q);
        break;
    }
    case RK_UVM_POOL: return uvm_pool(s, f, u, p, status);
    default: return -LKL_EOPNOTSUPP;
    }
    memcpy(s->worker->stage, &answer, sizeof(answer));
    return rc;
}
#undef UVM_CALL

static int uvm_request(Session *s, File *f, const Request *r, Reply *out)
{
    if (r->op == RK_UVM_BLOCK_SIZE) return block_size(s, f, r, out);
    if (r->op >= RK_UVM_REVOKES) return managed_request(s, f, r, out);
    if (r->op >= RK_UVM_BUILD) {
        if (f->node != CONTROL) return -LKL_EACCES;
        return r->op == RK_UVM_BUILD ? uvm_build(s, f, r, out) : r->op == RK_UVM_SHARE ? uvm_share(s, f, r, out) :
               r->op == RK_UVM_CHANNEL_IDS ? uvm_channel_ids(s, f, r, out) : -LKL_EOPNOTSUPP;
    }
    RKUvm p;
    memcpy(&p, s->worker->stage, sizeof(p));
    uint32_t status = 0;
    int rc = f->node != UVM || r->offset || r->length || !rk_uvm_plain(r->op, &p) ? -LKL_EACCES :
             uvm_answer(s, f, r->op, &p, &status);
    out->token = status;
    if (r->op == RK_UVM_POOL && (rc || status)) rk_grants_flush(s->worker->grants);
    if (rc || (status && status != NV_WARN_NOTHING_TO_DO)) fprintf(stderr, "RK_UVM_REFUSED op=%u status=%d rm_status=%u\n", r->op - RK_UVM_START, rc, status);
    return rc;
}

/* The file is about to close. The kernel gives back everything behind it. */
static void uvm_forget(Session *s, const File *f)
{
    managed_forget(s, f);
    for (UvmSpace **cur = &s->uvm; *cur; cur = &(*cur)->next) {
        UvmSpace *u = *cur;
        if (u->file != f->id) continue;
        *cur = u->next;
        while (u->pools) {
            UvmPool *pool = u->pools;
            u->pools = pool->next;
            free(pool);
        }
        free(u);
        return;
    }
}

/* UVM holds the channels and memory of the client with references of its own.
 * Its release stops the channels first (uvm_va_space_destroy), so these files
 * end before RM's, whatever state the client left them in. */
static int file_close(Session *s, File **cursor);
static int uvm_end(Session *s)
{
    int result = 0;
    managed_end(s); /* its task holds copies of these files */
    for (File **cur = &s->files; *cur; ) {
        if ((*cur)->node != UVM) { cur = &(*cur)->next; continue; }
        if (file_close(s, cur)) result = -LKL_EIO;
    }
    return result;
}

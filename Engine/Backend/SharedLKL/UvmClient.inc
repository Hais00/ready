/* SPDX-License-Identifier: GPL-3.0-only
 * The client's side of NVUvm.h: libcuda's calls on /dev/nvidia-uvm, and the few
 * calls on RM's files that only CUDA makes. Included by ControlClient.inc. */

/* A semaphore pool whose CPU view waits for the mmap that places it. */
typedef struct UvmView {
    uint64_t base, bytes;
    void *view;
    struct UvmView *next;
} UvmView;
static UvmView *uvm_views;
static UvmView *uvm_placed; /* pools at their address: CPU and GPU see them at the same one */
static bool uvm_opened; /* this process has a unified address space */

#include "ManagedClient.inc"

static int uvm_call(LocalObject *obj, unsigned op, RKUvm *p, uint32_t *status)
{
    uint64_t out = 0;
    memcpy(service->stage, p, sizeof(*p));
    int rc = rk_call(service, op, obj->id, 0, 0, &out);
    *status = (uint32_t)out;
    if (!rc) memcpy(p, service->stage, sizeof(*p));
    if (rc || (*status && *status != NV_WARN_NOTHING_TO_DO)) printf("RK_UVM op=%u status=%d rm_status=%u\n", op - RK_UVM_START, rc, *status);
    return rc;
}

static int uvm_pool_view(LocalObject *obj, RKUvm *p, uint32_t *status)
{
    mach_port_t reply = MACH_PORT_NULL;
    UvmView *pool = calloc(1, sizeof(*pool));
    if (!pool) return -LKL_ENOMEM;
    do { arc4random_buf(&p->nonce, sizeof(p->nonce)); } while (!p->nonce);
    *pool = (UvmView){.base = p->base, .bytes = p->length};
    const uint64_t nonce = p->nonce, bytes = p->length, base = p->base;
    int rc = rk_view_request(service->grants, nonce, &reply) ? -LKL_EIO : uvm_call(obj, RK_UVM_POOL, p, status);
    if (!rc && !*status && rk_view_receive(&reply, nonce, bytes, true, &pool->view)) {
        RKUvm undo = {.base = base};
        uint32_t ignored;
        (void)uvm_call(obj, RK_UVM_FREE_RANGE, &undo, &ignored);
        rc = -LKL_EIO;
    }
    if (reply) (void)mach_port_mod_refs(mach_task_self(), reply, MACH_PORT_RIGHT_RECEIVE, -1);
    if (rc || *status) { free(pool); return rc; }
    memset(pool->view, 0, bytes); /* as UVM hands it out */
    pool->next = uvm_views;
    uvm_views = pool;
    return 0;
}

/* Linux maps a pool at its GPU address, through the UVM file. Any other mapping
 * of that file would be managed memory, which needs the faults of one process
 * answered in another. There is none, and the caller gets an error. */
static bool uvm_place(void *address, uint64_t bytes, int64_t offset)
{
    for (UvmView **cur = &uvm_views; *cur; cur = &(*cur)->next) {
        UvmView *pool = *cur;
        if (pool->base != (uint64_t)(uintptr_t)address || pool->bytes != bytes || (uint64_t)offset != pool->base) continue;
        const bool ok = put_in_place(pool->view, pool->base, bytes);
        (void)rk_view_drop(pool->view, pool->bytes);
        *cur = pool->next;
        if (ok) { pool->view = NULL; pool->next = uvm_placed; uvm_placed = pool; }
        else free(pool);
        return ok;
    }
    return false;
}

static void uvm_drop_views(uint64_t base)
{
    for (UvmView **cur = &uvm_placed; *cur; ) {
        UvmView *pool = *cur;
        if (base && pool->base != base) { cur = &pool->next; continue; }
        *cur = pool->next;
        free(pool);
    }
    for (UvmView **cur = &uvm_views; *cur; ) {
        UvmView *pool = *cur;
        if (base && pool->base != base) { cur = &pool->next; continue; }
        (void)rk_view_drop(pool->view, pool->bytes);
        *cur = pool->next;
        free(pool);
    }
}

static int uvm_attributes(RKUvm *p, const UvmGpuMappingAttributes *a, uint64_t count)
{
    if (count != 1) return -LKL_EOPNOTSUPP; /* there is one card */
    p->uuid = a->gpuUuid;
    p->mapping = a->gpuMappingType;
    p->caching = a->gpuCachingType;
    p->format = a->gpuFormatType;
    p->element = a->gpuElementBits;
    p->compression = a->gpuCompressionType;
    return 0;
}

/* Both records hold room for every card there could be. Only one is used. */
static int uvm_wide(LocalObject *obj, unsigned long request, void *argument)
{
    const bool pool = request == UVM_ALLOC_SEMAPHORE_POOL;
    union { UVM_MAP_EXTERNAL_ALLOCATION_PARAMS map; UVM_ALLOC_SEMAPHORE_POOL_PARAMS pool; } *q = malloc(sizeof(*q));
    if (!q) return -LKL_ENOMEM;
    int rc = load_data(q, argument, pool ? sizeof(q->pool) : sizeof(q->map));
    uint32_t status = 0;
    RKUvm p = {0};
    if (!rc && pool) {
        p = (RKUvm){.base = q->pool.base, .length = q->pool.length};
        rc = uvm_attributes(&p, q->pool.perGpuAttributes, q->pool.gpuAttributesCount);
        /* These two say how the memory is cached and laid out elsewhere. */
        if (!rc && (p.format || p.element || p.compression)) rc = -LKL_EOPNOTSUPP;
        if (!rc) rc = uvm_pool_view(obj, &p, &status);
        if (!rc) rc = store_data((char *)argument + offsetof(UVM_ALLOC_SEMAPHORE_POOL_PARAMS, rmStatus), &status, sizeof(status));
    } else if (!rc) {
        LocalObject *control = *lookup(-1, q->map.rmCtrlFd);
        p = (RKUvm){.base = q->map.base, .length = q->map.length, .offset = q->map.offset, .file = control ? control->id : 0,
                    .root = q->map.hClient, .object = q->map.hMemory};
        rc = control ? uvm_attributes(&p, q->map.perGpuAttributes, q->map.gpuAttributesCount) : -LKL_EBADF;
        if (!rc) rc = uvm_call(obj, RK_UVM_MAP, &p, &status);
        if (!rc) rc = store_data((char *)argument + offsetof(UVM_MAP_EXTERNAL_ALLOCATION_PARAMS, rmStatus), &status, sizeof(status));
    }
    free(q);
    return rc;
}

static bool uvm_command(unsigned long request)
{
    return request == UVM_INITIALIZE || request == UVM_DEINITIALIZE || (request && request < 4096);
}

/* Runs one request with the fields that `fill` takes from its record and gives
 * back what `keep` puts into it. */
#define UVM_ONE(cmd, code, fill, keep) case cmd: { \
        cmd##_PARAMS q; \
        if (load_data(&q, argument, sizeof(q))) return -LKL_EFAULT; \
        fill; \
        rc = uvm_call(obj, code, &p, &status); \
        if (rc) return rc; \
        keep; \
        q.rmStatus = status; \
        return store_data(argument, &q, sizeof(q)); \
    }
/* The same for the calls of managed memory (ManagedClient.inc). */
#define MANAGED_ONE(cmd, code, fill, keep) case cmd: { \
        cmd##_PARAMS q; \
        RKManaged m = {.command = code}; \
        if (load_data(&q, argument, sizeof(q))) return -LKL_EFAULT; \
        fill; \
        rc = managed_call(obj, &m, &status); \
        if (rc) return rc; \
        keep; \
        q.rmStatus = status; \
        return store_data(argument, &q, sizeof(q)); \
    }
static int uvm_ioctl(LocalObject *obj, unsigned long request, void *argument)
{
    RKUvm p = {0};
    uint32_t status = 0;
    LocalObject *file;
    int rc;
    switch (request) {
    case UVM_DEINITIALIZE: return 0; /* the driver does nothing either */
    case UVM_MAP_EXTERNAL_ALLOCATION: case UVM_ALLOC_SEMAPHORE_POOL: return uvm_wide(obj, request, argument);
    UVM_ONE(UVM_INITIALIZE, RK_UVM_START, if (q.flags > UINT32_MAX) return -LKL_EINVAL; p.flags = (uint32_t)q.flags,
            if (!status) uvm_opened = true)
    UVM_ONE(UVM_MM_INITIALIZE, RK_UVM_MM, file = *lookup(-1, q.uvmFd); if (!file) return -LKL_EBADF; p.file = file->id, )
    UVM_ONE(UVM_PAGEABLE_MEM_ACCESS, RK_UVM_PAGEABLE, , q.pageableMemAccess = p.answer != 0)
    UVM_ONE(UVM_REGISTER_GPU, RK_UVM_GPU_ON, p.uuid = q.gpu_uuid; if (q.hClient || q.hSmcPartRef) return -LKL_EOPNOTSUPP,
            if (!status) { q.gpu_uuid = p.uuid; q.numaEnabled = p.flags != 0; q.numaNodeId = (NvS32)p.answer; })
    UVM_ONE(UVM_UNREGISTER_GPU, RK_UVM_GPU_OFF, p.uuid = q.gpu_uuid, )
    UVM_ONE(UVM_REGISTER_GPU_VASPACE, RK_UVM_SPACE_ON, file = *lookup(-1, q.rmCtrlFd); if (!file) return -LKL_EBADF; p.file = file->id;
            p.uuid = q.gpuUuid; p.root = q.hClient; p.object = q.hVaSpace, )
    UVM_ONE(UVM_UNREGISTER_GPU_VASPACE, RK_UVM_SPACE_OFF, p.uuid = q.gpuUuid, )
    UVM_ONE(UVM_REGISTER_CHANNEL, RK_UVM_CHANNEL_ON, file = *lookup(-1, q.rmCtrlFd); if (!file) return -LKL_EBADF; p.file = file->id;
            p.uuid = q.gpuUuid; p.root = q.hClient; p.object = q.hChannel; p.base = q.base; p.length = q.length, )
    UVM_ONE(UVM_UNREGISTER_CHANNEL, RK_UVM_CHANNEL_OFF, p.root = q.hClient; p.object = q.hChannel, )
    UVM_ONE(UVM_CREATE_EXTERNAL_RANGE, RK_UVM_RANGE, p.base = q.base; p.length = q.length, )
    UVM_ONE(UVM_UNMAP_EXTERNAL, RK_UVM_UNMAP, p.base = q.base; p.length = q.length; p.uuid = q.gpuUuid, )
    UVM_ONE(UVM_FREE, RK_UVM_FREE_RANGE, p.base = q.base, if (!status && q.base) uvm_drop_views(q.base))
    UVM_ONE(UVM_VALIDATE_VA_RANGE, RK_UVM_CHECK, p.base = q.base; p.length = q.length, )
    UVM_ONE(UVM_MAP_DYNAMIC_PARALLELISM_REGION, RK_UVM_PARALLEL, p.base = q.base; p.length = q.length; p.uuid = q.gpuUuid, )
    MANAGED_ONE(UVM_MIGRATE, RK_MANAGED_MIGRATE, m.base = q.base; m.length = q.length; m.flags = q.flags; m.semaphore = q.semaphoreAddress;
                m.payload = q.semaphorePayload; m.numa = q.cpuNumaNode; memcpy(m.uuid, &q.destinationUuid, 16),
                q.userSpaceStart = m.start; q.userSpaceLength = m.extent)
    MANAGED_ONE(UVM_SET_PREFERRED_LOCATION, RK_MANAGED_PREFER, m.base = q.requestedBase; m.length = q.length; m.numa = q.preferredCpuNumaNode;
                memcpy(m.uuid, &q.preferredLocation, 16), )
    MANAGED_ONE(UVM_UNSET_PREFERRED_LOCATION, RK_MANAGED_UNPREFER, m.base = q.requestedBase; m.length = q.length, )
    MANAGED_ONE(UVM_SET_ACCESSED_BY, RK_MANAGED_ACCESSED_BY, m.base = q.requestedBase; m.length = q.length; memcpy(m.uuid, &q.accessedByUuid, 16), )
    MANAGED_ONE(UVM_UNSET_ACCESSED_BY, RK_MANAGED_NOT_ACCESSED_BY, m.base = q.requestedBase; m.length = q.length; memcpy(m.uuid, &q.accessedByUuid, 16), )
    MANAGED_ONE(UVM_ENABLE_READ_DUPLICATION, RK_MANAGED_DUPLICATE, m.base = q.requestedBase; m.length = q.length, )
    MANAGED_ONE(UVM_DISABLE_READ_DUPLICATION, RK_MANAGED_NOT_DUPLICATE, m.base = q.requestedBase; m.length = q.length, )
    MANAGED_ONE(UVM_POPULATE_PAGEABLE, RK_MANAGED_POPULATE, m.base = q.base; m.length = q.length; m.flags = q.flags, )
    MANAGED_ONE(UVM_DISCARD, RK_MANAGED_DISCARD, m.base = q.base; m.length = q.length; m.flags = q.flags, )
    default: {
        /* Known and not offered: the driver's own answer for that, in its place. */
        const unsigned at = rk_uvm_refused(request);
        const uint32_t answer = NV_ERR_NOT_SUPPORTED;
        printf("RK_UVM_NOT_OFFERED command=%lu\n", request);
        return at ? store_data((char *)argument + at, &answer, sizeof(answer)) : -LKL_EINVAL;
    }
    }
}
#undef UVM_ONE
#undef MANAGED_ONE

/* CUDA allocates memory through its classes. The heap request makes the same
 * objects from the same fields (rmapi/deprecated/rmapi_deprecated_vidheapctrl.c),
 * so the typed form of that request serves both. */
static int cuda_memory(LocalObject *obj, NVOS64_PARAMETERS *a, void *argument)
{
    NV_MEMORY_ALLOCATION_PARAMS m;
    if (load_data(&m, (const void *)(uintptr_t)a->pAllocParms, sizeof(m))) return -LKL_EFAULT;
    const bool range = a->hClass == NV50_MEMORY_VIRTUAL, video = a->hClass == NV01_MEMORY_LOCAL_USER;
    RKReserve p = {.va = m.hVASpace, .owner = 1, .handle = a->hObjectNew, .type = m.type, .flags = m.flags, .attr = m.attr, .attr2 = m.attr2,
                   .format = m.format, .compression = m.comprCovg, .stride = (uint32_t)m.pitch, .size = m.size, .alignment = m.alignment,
                   .width = m.width, .height = m.height, .numa = m.numaNode, .offset = m.offset, .begin = m.rangeLo, .end = m.rangeHi,
                   .tags = m.ctagOffset};
    /* A handle goes into the request only together with its flag. */
    p.flags = a->hObjectNew ? p.flags | NVOS32_ALLOC_FLAGS_MEMORY_HANDLE_PROVIDED : p.flags & ~NVOS32_ALLOC_FLAGS_MEMORY_HANDLE_PROVIDED;
    const bool place = DRF_VAL(OS32, _ATTR, _LOCATION, m.attr) == NVOS32_ATTR_LOCATION_VIDMEM;
    if (m.internalflags || m.address || !rk_heap_request(&p) || range != !!(m.flags & NVOS32_ALLOC_FLAGS_VIRTUAL) ||
        (!range && place != video)) {
        printf("RK_CUDA_MEMORY_REFUSED class=%u type=%u flags=%u attr=%u attr2=%u bytes=%llu internal=%u\n", a->hClass, m.type,
               m.flags, m.attr, m.attr2, m.size, m.internalflags);
        return -LKL_EOPNOTSUPP;
    }
    uint64_t out = 0;
    memcpy(service->stage, &p, sizeof(p));
    int rc = rk_call(service, RK_NV_HEAP_ALLOC, obj->id, ((uint64_t)a->hRoot << 32) | a->hObjectParent, 0, &out);
    printf("RK_CUDA_MEMORY class=%u bytes=%llu status=%d rm_status=%u\n", a->hClass, m.size, rc, (unsigned)(out >> 32));
    if (rc) return rc;
    a->status = (NvU32)(out >> 32);
    if (!a->status) {
        memcpy(&p, service->stage, sizeof(p));
        a->hObjectNew = (NvHandle)out;
        m.size = p.size;
        m.limit = p.limit;
        m.alignment = p.alignment;
        m.offset = p.offset;
        m.attr = p.attr;
        m.attr2 = p.attr2;
        m.format = p.format;
        m.comprCovg = p.compression;
        m.zcullCovg = p.zcull;
        m.pitch = (NvS32)p.stride;
        if (store_data((void *)(uintptr_t)a->pAllocParms, &m, sizeof(m))) return -LKL_EFAULT;
    }
    return store_data(argument, a, sizeof(*a));
}

/* Memory of this process registered by address, through the older request. */
static int cuda_pages(LocalObject *obj, nv_ioctl_nvos02_parameters_with_fd *v, void *argument)
{
    NVOS02_PARAMETERS *p = &v->params;
    const unsigned caching = DRF_VAL(OS02, _FLAGS, _COHERENCY, p->flags);
    const unsigned known = DRF_SHIFTMASK(NVOS02_FLAGS_PHYSICALITY) | DRF_SHIFTMASK(NVOS02_FLAGS_COHERENCY) | DRF_SHIFTMASK(NVOS02_FLAGS_MAPPING) |
                           DRF_SHIFTMASK(NVOS02_FLAGS_GPU_CACHEABLE); /* a wish, register_pages() says no */
    if ((p->flags & ~known) || DRF_VAL(OS02, _FLAGS, _MAPPING, p->flags) != NVOS02_FLAGS_MAPPING_NO_MAP || v->fd != -1 ||
        (caching != NVOS02_FLAGS_COHERENCY_CACHED && caching != NVOS02_FLAGS_COHERENCY_WRITE_BACK)) {
        printf("RK_CUDA_PAGES_REFUSED flags=%u fd=%d\n", p->flags, v->fd >= 0);
        return -LKL_EOPNOTSUPP;
    }
    NVOS32_PARAMETERS query = {.hRoot = p->hRoot, .hObjectParent = p->hObjectParent, .function = NVOS32_FUNCTION_ALLOC_OS_DESCRIPTOR};
    __typeof__(query.data.AllocOsDesc) *d = &query.data.AllocOsDesc;
    d->hMemory = p->hObjectNew;
    d->type = NVOS32_TYPE_IMAGE;
    d->flags = NVOS32_ALLOC_FLAGS_MAP_NOT_REQUIRED | (p->hObjectNew ? NVOS32_ALLOC_FLAGS_MEMORY_HANDLE_PROVIDED : 0);
    d->descriptor = p->pMemory;
    d->limit = p->limit;
    d->descriptorType = NVOS32_DESCRIPTOR_TYPE_VIRTUAL_ADDRESS;
    /* Linux takes this request on the card's file. The heap form belongs to the
     * control file behind it. */
    LocalObject *control = objects;
    while (control && (control->on >= 0 || control->id != obj->control)) control = control->next;
    int rc = register_pages(obj->control && control ? control : obj, &query);
    if (rc) return rc;
    p->status = query.status;
    if (!p->status) p->hObjectNew = d->hMemory;
    return store_data(argument, v, sizeof(*v));
}

static int cuda_control(LocalObject *obj, NVOS54_PARAMETERS *info, void *argument)
{
    void *payload = (void *)(uintptr_t)info->params;
    const uint64_t target = ((uint64_t)info->hClient << 32) | info->hObject;
    uint64_t out = 0;
    int rc;
    if (info->cmd == NV0000_CTRL_CMD_SYSTEM_GET_BUILD_VERSION) {
        NV0000_CTRL_SYSTEM_GET_BUILD_VERSION_PARAMS q;
        static RKUvmBuild b; /* under the table lock */
        if (info->paramsSize != sizeof(q) || load_data(&q, payload, sizeof(q))) return -LKL_EINVAL;
        rc = rk_call(service, RK_UVM_BUILD, obj->id, info->hClient, 0, &out);
        if (rc) return rc;
        memcpy(&b, service->stage, sizeof(b));
        const struct { NvP64 to; const char *text; } texts[] = {
            {q.pDriverVersionBuffer, b.driver}, {q.pVersionBuffer, b.version}, {q.pTitleBuffer, b.title}};
        for (unsigned i = 0; !out && i < 3; ++i) {
            const size_t bytes = strnlen(texts[i].text, RK_UVM_STRINGS - 1) + 1;
            if (!texts[i].to) continue;
            if (bytes > q.sizeOfStrings) out = NV_ERR_BUFFER_TOO_SMALL;
            else if (store_data((void *)(uintptr_t)texts[i].to, texts[i].text, bytes)) return -LKL_EFAULT;
        }
        q.changelistNumber = b.change;
        q.officialChangelistNumber = b.official;
        if (!out && store_data(payload, &q, sizeof(q))) return -LKL_EFAULT;
    } else if (info->cmd == NV0000_CTRL_CMD_CLIENT_SET_INHERITED_SHARE_POLICY) {
        NV0000_CTRL_CLIENT_SET_INHERITED_SHARE_POLICY_PARAMS q;
        if (info->paramsSize != sizeof(q) || load_data(&q, payload, sizeof(q))) return -LKL_EINVAL;
        RKUvmShare p = {.target = q.sharePolicy.target, .type = q.sharePolicy.type, .action = q.sharePolicy.action};
        memcpy(&p.mask, &q.sharePolicy.accessMask, sizeof(p.mask));
        memcpy(service->stage, &p, sizeof(p));
        rc = rk_call(service, RK_UVM_SHARE, obj->id, info->hClient, 0, &out);
        if (rc) return rc;
    } else {
        NV0080_CTRL_FIFO_GET_CHANNELLIST_PARAMS q;
        RKUvmChannels p = {0};
        if (info->paramsSize != sizeof(q) || load_data(&q, payload, sizeof(q)) || !q.numChannels || q.numChannels > RK_UVM_CHANNELS ||
            !q.pChannelList || load_data(p.name, (const void *)(uintptr_t)q.pChannelHandleList, q.numChannels * sizeof(*p.name)))
            return -LKL_EINVAL;
        p.count = q.numChannels;
        memcpy(service->stage, &p, sizeof(p));
        rc = rk_call(service, RK_UVM_CHANNEL_IDS, obj->id, target, 0, &out);
        if (rc) return rc;
        memcpy(&p, service->stage, sizeof(p));
        if (!out && store_data((void *)(uintptr_t)q.pChannelList, p.name, q.numChannels * sizeof(*p.name))) return -LKL_EFAULT;
    }
    info->status = (NvU32)out;
    return store_data(argument, info, sizeof(*info));
}

/* True when the call is one of CUDA's and has its answer in *rc. */
static bool cuda_ioctl(LocalObject *obj, unsigned long request, void *argument, int *rc)
{
    if (uvm_command(request)) { *rc = uvm_ioctl(obj, request, argument); return true; }
    if (request == RK_NV_CONTROL) {
        NVOS54_PARAMETERS info;
        if (load_data(&info, argument, sizeof(info)) || info.flags || !info.hClient || !info.params) return false;
        const bool on_root = info.hClient == info.hObject;
        if (on_root ? info.cmd != NV0000_CTRL_CMD_SYSTEM_GET_BUILD_VERSION && info.cmd != NV0000_CTRL_CMD_CLIENT_SET_INHERITED_SHARE_POLICY :
                      info.cmd != NV0080_CTRL_CMD_FIFO_GET_CHANNELLIST) return false;
        *rc = cuda_control(obj, &info, argument);
        printf("RK_CUDA_QUERY command=%u status=%d rm_status=%u\n", info.cmd, *rc, info.status);
        return true;
    }
    if (request == RK_NV_OPEN64) {
        NVOS64_PARAMETERS a;
        if (load_data(&a, argument, sizeof(a)) || !a.hRoot || !a.hObjectParent || !a.pAllocParms || a.pRightsRequested || a.flags ||
            (a.paramsSize && a.paramsSize != sizeof(NV_MEMORY_ALLOCATION_PARAMS)) ||
            (a.hClass != NV01_MEMORY_SYSTEM && a.hClass != NV01_MEMORY_LOCAL_USER && a.hClass != NV50_MEMORY_VIRTUAL)) return false;
        *rc = cuda_memory(obj, &a, argument);
        return true;
    }
    if (request == RK_NV_SYSTEM) {
        nv_ioctl_nvos02_parameters_with_fd v;
        if (load_data(&v, argument, sizeof(v)) || v.params.hClass != NV01_MEMORY_SYSTEM_OS_DESCRIPTOR || !v.params.pMemory) return false;
        *rc = cuda_pages(obj, &v, argument);
        return true;
    }
    return false;
}

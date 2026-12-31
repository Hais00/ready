/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * The client-side name is scoped by (open file, RM root). Only the
 * observed device, subdevice and identification tree is admitted here.
 * No cross-process handle namespace, channels or BAR mappings. */
static RmChild *object_for(RmClient *root, uint32_t alias)
{
    for (RmChild *c = root->children; c; c = c->next) if (c->alias == alias) return c;
    return NULL;
}

static void orphan_window(Session *s, RmChild *object);

/* What the client asked RM for. RM's own buffers are nobody's in particular. */
static void charge(Session *s, RmChild *object, uint64_t bytes)
{
    RKControl *w = s->worker;
    object->system = (bytes + 65535) & ~UINT64_C(65535);
    const uint64_t now = w->dma_bytes += object->system;
    if (now > w->dma_peak) w->dma_peak = now;
}

/* Linux RM destroys descendants with the parent. Forget the corresponding
 * aliases only when the matching free has been acknowledged. */
static void discard_children(Session *s, RmClient *root, uint32_t parent)
{
    /* A user-mode identification object is below its subdevice. Remove
     * descendants first so no alias can outlive a recycled parent name. */
    if (parent != root->alias) {
        for (;;) {
            RmChild *child = root->children;
            while (child && child->parent != parent) child = child->next;
            if (!child) break;
            discard_children(s, root, child->alias);
        }
    }
    RmChild **cur = &root->children;
    while (*cur) {
        RmChild *item = *cur;
        if (parent == root->alias || item->alias == parent) {
            *cur = item->next;
            orphan_window(s, item);
            s->worker->dma_bytes -= item->system;
            free(item);
            ++s->worker->freed;
        } else cur = &item->next;
    }
}

/* Only memory made here can be lent to the client, so only this request takes
 * it from the exportable reserve. What RM allocates for itself at any other
 * time, a page table or a channel's private state, never shares a page that the
 * client has seen. Without a reserve no view is lent. */
static int buffer_request(Session *s, int fd, unsigned long request, void *argument)
{
    const bool scoped = s->worker->reserve;
    if (scoped && lkl_sys_pwrite64((unsigned)s->scope_fd, s->scope, (size_t)s->scope_bytes, 0) != s->scope_bytes)
        return -LKL_EIO;
    const int rc = (int)lkl_sys_ioctl((unsigned)fd, (unsigned)request, (uintptr_t)argument);
    /* Outside its own requests RM must not get such pages: lend nothing more. */
    if (scoped && lkl_sys_pwrite64((unsigned)s->scope_fd, "0", 1, 0) != 1) s->sealed = true;
    return rc;
}

static int allocate_child(Session *s, File *file, RmClient *root, uint32_t parent,
                          unsigned layout, Reply *out)
{
    RKCreate p;
    memcpy(&p, s->worker->stage, sizeof(p));
    bool caps = rk_bare_class(p.kind);
    if ((!caps && !p.bytes) || p.bytes != rk_object_size(p.kind) || (p.declared && p.declared != p.bytes) ||
        (layout != sizeof(NVOS21_PARAMETERS) && layout != sizeof(NVOS64_PARAMETERS)) ||
        p.alias == root->alias || p.alias == UINT32_MAX || object_for(root, p.alias)) return -LKL_EINVAL;
    NvHandle parent_handle = root->handle;
    uint64_t domain = 0;
    if (p.kind == NV01_DEVICE_0) {
        if (parent != root->alias || !private_share(s, root, &p.data.device, &domain)) return -LKL_EACCES;
    } else {
        RmChild *device = object_for(root, parent);
        if (!device || (device->kind != NV01_DEVICE_0 &&
            !(rk_below_subdevice(p.kind) && device->kind == NV20_SUBDEVICE_0)))
            return -LKL_EACCES;
        parent_handle = device->handle;
        domain = device->domain;
        if (p.kind == NV20_SUBDEVICE_0 && p.data.subdevice.subDeviceId != s->subdevice_instance)
            return -LKL_EACCES;
        if (p.kind == FERMI_VASPACE_A && !rk_private_va(&p.data.va) && !(s->uvm && rk_uvm_va(&p.data.va))) return -LKL_EACCES;
        if (p.kind == NV01_MEMORY_VIRTUAL) {
            NV_MEMORY_VIRTUAL_ALLOCATION_PARAMS *space = &p.data.address_space;
            RmChild *named = object_for(root, space->hVASpace);
            fprintf(stderr, "RK_VIRTUAL offset=%d limit_bits=%d space=%u dynamic=%d same_parent=%d\n", !!space->offset,
                    space->limit ? 64 - __builtin_clzll(space->limit) : 0, named ? named->kind : 0,
                    space->hVASpace == NV_MEMORY_VIRTUAL_SYSMEM_DYNAMIC_HVASPACE, named && named->parent == parent);
            if (space->offset >= (1ULL << 49) || space->limit >= (1ULL << 49) ||
                (space->limit && space->offset > space->limit) ||
                space->hVASpace == NV_MEMORY_VIRTUAL_SYSMEM_DYNAMIC_HVASPACE) return -LKL_EACCES;
            if (space->hVASpace) {
                RmChild *va = object_for(root, space->hVASpace);
                if (!va || va->kind != FERMI_VASPACE_A || va->parent != parent) return -LKL_EACCES;
                space->hVASpace = va->handle;
            }
        }
    }
    RmChild *child = calloc(1, sizeof(*child));
    if (!child) return -LKL_ENOMEM;
    int rc;
    uint32_t status;
    if (layout == sizeof(NVOS64_PARAMETERS)) {
        NVOS64_PARAMETERS args = {.hRoot = root->handle, .hObjectParent = parent_handle,
            .hClass = p.kind, .pAllocParms = caps ? (NvP64)0 : (NvP64)(uintptr_t)&p.data, .paramsSize = p.declared};
        rc = (int)lkl_sys_ioctl(file->fd, RK_NV_OPEN64, (uintptr_t)&args);
        status = args.status;
        child->handle = args.hObjectNew;
    } else {
        NVOS21_PARAMETERS args = {.hRoot = root->handle, .hObjectParent = parent_handle,
            .hClass = p.kind, .pAllocParms = caps ? (NvP64)0 : (NvP64)(uintptr_t)&p.data, .paramsSize = p.declared};
        rc = (int)lkl_sys_ioctl(file->fd, RK_NV_OPEN21, (uintptr_t)&args);
        status = args.status;
        child->handle = args.hObjectNew;
    }
    out->token = (uint64_t)status << 32;
    if (rc || status || !child->handle) {
        free(child);
        return (rc || status) ? rc : -LKL_EIO;
    }
    /* RM maps one and the same page for every such class (usermode_api.c). */
    child->kind = rk_family(p.kind);
    child->domain = domain;
    child->parent = parent;
    child->alias = p.alias;
    if (!child->alias) {
        do { child->alias = arc4random(); }
        while (!child->alias || child->alias == UINT32_MAX || child->alias == root->alias ||
               child->alias == child->handle || object_for(root, child->alias));
    }
    child->next = root->children;
    root->children = child;
    ++s->worker->objects;
    if (child->kind == FERMI_VASPACE_A) ++s->worker->private_va;
    if (child->kind == NV01_MEMORY_VIRTUAL) {
        uint64_t limit = p.data.address_space.limit;
        if (limit >= (1ULL << 49)) return -LKL_EOVERFLOW;
        memcpy(s->worker->stage, &limit, sizeof(limit));
    }
    if (child->kind == FERMI_VASPACE_A) memcpy(s->worker->stage, &p.data.va, sizeof(p.data.va)); /* base and size */
    out->token |= child->alias;
    return 0;
}

static int inspect_heap(Session *s, File *file, RmClient *root, RmChild *device, Reply *out)
{
    if (device->kind != NV01_DEVICE_0) return -LKL_EACCES;
    RKHeap heap;
    memcpy(&heap, s->worker->stage, sizeof(heap));
    RmChild *va = heap.va ? object_for(root, heap.va) : NULL;
    if (heap.va && (!va || va->kind != FERMI_VASPACE_A || va->parent != device->alias))
        return -LKL_EACCES;
    NVOS32_PARAMETERS query = {.hRoot = root->handle, .hObjectParent = device->handle,
                              .function = NVOS32_FUNCTION_INFO, .hVASpace = va ? va->handle : 0};
    query.data.Info.attr = heap.attr;
    int rc = (int)lkl_sys_ioctl(file->fd, RK_NV_HEAP, (uintptr_t)&query);
    out->token = query.status;
    if (!rc && !query.status) {
        /* Only scalar capacity. The address/base data never leave the owner. */
        heap.size = query.data.Info.size;
        heap.available = query.free;
        heap.total = query.total;
        heap.attr = query.data.Info.attr;
        memcpy(s->worker->stage, &heap, sizeof(heap));
    }
    return rc;
}

static int allocate_range(Session *s, File *file, RmClient *root, RmChild *device, Reply *out, bool page)
{
    RKReserve p;
    memcpy(&p, s->worker->stage, sizeof(p));
    if (!(page ? rk_control_page(&p) : rk_virtual_only(&p)) ||
        device->kind != NV01_DEVICE_0 || p.handle == root->alias ||
        object_for(root, p.handle)) return -LKL_EACCES;
    RmChild *va = object_for(root, p.va);
    if (!page && (!va || va->kind != FERMI_VASPACE_A || va->parent != device->alias))
        return -LKL_EACCES;
    RmChild *memory = calloc(1, sizeof(*memory));
    if (!memory) return -LKL_ENOMEM;
    NVOS32_PARAMETERS query = {.hRoot = root->handle, .hObjectParent = device->handle,
                              .function = NVOS32_FUNCTION_ALLOC_SIZE, .hVASpace = va ? va->handle : 0};
    __typeof__(query.data.AllocSize) *a = &query.data.AllocSize;
    a->owner = p.owner;
    a->type = p.type;
    a->flags = p.flags & ~NVOS32_ALLOC_FLAGS_MEMORY_HANDLE_PROVIDED;
    a->attr = p.attr;
    a->format = p.format;
    a->comprCovg = p.compression;
    a->partitionStride = p.stride;
    a->width = p.width;
    a->height = p.height;
    a->size = p.size;
    a->alignment = p.alignment;
    a->attr2 = p.attr2;
    a->numaNode = p.numa;
    int rc = buffer_request(s, file->fd, RK_NV_HEAP, &query);
    out->token = (uint64_t)query.status << 32;
    if (rc || query.status || !a->hMemory) {
        free(memory);
        return rc || query.status ? rc : -LKL_EIO;
    }
    memory->alias = p.handle;
    if (!memory->alias) {
        do { memory->alias = arc4random(); }
        while (!memory->alias || memory->alias == UINT32_MAX || memory->alias == root->alias ||
               memory->alias == a->hMemory || object_for(root, memory->alias));
    }
    memory->handle = a->hMemory;
    memory->domain = device->domain;
    memory->parent = device->alias;
    memory->kind = page ? RK_PAGE_OBJECT : RK_VA_OBJECT;
    memory->next = root->children;
    root->children = memory;
    ++s->worker->objects;
    if (page) charge(s, memory, a->size);
    /* A nested address or a non-zero base would require a separately
     * authorized mapping. Leave teardown to the owning RM parent. */
    if (a->address || a->offset || !a->size || a->size > (page ? 65536 : (1ULL << 49)) || a->limit >= a->size)
        return -LKL_EOPNOTSUPP;
    out->token |= memory->alias;
    p.size = a->size;
    p.limit = a->limit;
    p.total = query.total;
    p.available = query.free;
    p.attr = a->attr;
    p.attr2 = a->attr2;
    p.format = a->format;
    p.compression = a->comprCovg;
    p.zcull = a->zcullCovg;
    p.stride = a->partitionStride;
    memcpy(s->worker->stage, &p, sizeof(p));
    return 0;
}

static int export_page(Session *s, File *file, RmClient *root, RmChild *device, Reply *out)
{
    RKExport op;
    memcpy(&op, s->worker->stage, sizeof(op));
    File *target = *find(s, op.file);
    RmChild *memory = object_for(root, op.object);
    if (device->kind != NV01_DEVICE_0 || op.device != device->alias || op.parent != device->alias ||
        !memory || (memory->kind != RK_PAGE_OBJECT && memory->kind != RK_VRAM_OBJECT) || memory->parent != device->alias ||
        !target || target->node != CONTROL || (memory->kind == RK_PAGE_OBJECT && !target->pinned_gpu) || target == file ||
        target->exported || target->roots || op.list > 1) return -LKL_EACCES;
    /* A file in the same Linux task only. The driver receives the
     * translated Linux fd. No Mach or Darwin file is ever exported. */
    NV0000_CTRL_OS_UNIX_EXPORT_OBJECT_TO_FD_PARAMS payload = {.fd = target->fd};
    payload.object.type = NV0000_CTRL_OS_UNIX_EXPORT_OBJECT_TYPE_RM;
    payload.object.data.rmObject.hDevice = device->handle;
    payload.object.data.rmObject.hParent = device->handle;
    payload.object.data.rmObject.hObject = memory->handle;
    NVOS54_PARAMETERS info = {.hClient = root->handle, .hObject = root->handle,
        .cmd = NV0000_CTRL_CMD_OS_UNIX_EXPORT_OBJECT_TO_FD, .params = (NvP64)(uintptr_t)&payload,
        .paramsSize = sizeof(payload)};
    NV0000_CTRL_OS_UNIX_EXPORT_OBJECTS_TO_FD_PARAMS list = {.fd = target->fd, .hDevice = device->handle, .maxObjects = 1,
        .objects = {memory->handle}, .numObjects = 1};
    if (op.list) {
        memcpy(list.metadata, op.note, sizeof(list.metadata));
        info.cmd = NV0000_CTRL_CMD_OS_UNIX_EXPORT_OBJECTS_TO_FD;
        info.params = (NvP64)(uintptr_t)&list;
        info.paramsSize = sizeof(list);
    }
    ++s->worker->queries;
    int rc = (int)lkl_sys_ioctl(file->fd, RK_NV_CONTROL, (uintptr_t)&info);
    out->token = info.status;
    if (!rc && !info.status) {
        target->exported = true;
        target->origin = memory->origin;
    }
    return rc;
}

static int duplicate_object(Session *s, File *file, RmClient *root, RmChild *device, Reply *out)
{
    RKDup op;
    memcpy(&op, s->worker->stage, sizeof(op));
    RmClient *from = own_root(s, op.src);
    RmChild *source = from ? object_for(from, op.object) : NULL;
    fprintf(stderr, "RK_NV_DUP_CLASS source=%u destination=%u same_device=%d\n",
            source ? source->kind : 0, device->kind, source && source->parent == device->alias);
    if (!source || device->kind != NV01_DEVICE_0 || op.dst_name == root->alias || op.dst_name == UINT32_MAX ||
        object_for(root, op.dst_name) || (op.flags & ~NV04_DUP_HANDLE_FLAGS_REJECT_KERNEL_DUP_PRIVILEGE))
        return -LKL_EACCES;
    /* own_root() only finds roots of this client. RM itself decides whether an
     * address space may serve two of them, as it does within a Linux process.
     * The client's own memory may also serve a device of another of its address
     * spaces, as RM allows between the clients of one Linux process: libnvcuvid
     * puts VRAM of one of its roots under a device of another. The kind, and with
     * it read-only use and custody, goes to the copy unchanged. Memory lent by
     * another process and a virtual range stay in the space they came from. */
    const bool own_memory = source->kind == RK_PAGE_OBJECT || source->kind == RK_VRAM_OBJECT ||
                            source->kind == NV01_MEMORY_SYSTEM;
    if (!source->domain || (source->domain != device->domain && source->kind != FERMI_VASPACE_A && !own_memory))
        return -LKL_EACCES;
    if (source->kind != RK_PAGE_OBJECT && source->kind != RK_VRAM_OBJECT && source->kind != NV01_MEMORY_SYSTEM &&
        source->kind != RK_LENT_OBJECT &&
        source->kind != NV01_MEMORY_VIRTUAL &&
        source->kind != FERMI_VASPACE_A &&
        !(from == root && source->kind == NV20_SUBDEVICE_0 && source->parent == device->alias))
        return -LKL_EACCES;
    RmChild *copy = calloc(1, sizeof(*copy));
    if (!copy) return -LKL_ENOMEM;
    NVOS55_PARAMETERS dup = {.hClient = root->handle, .hParent = device->handle,
        .hClientSrc = from->handle, .hObjectSrc = source->handle, .flags = op.flags};
    int rc = (int)lkl_sys_ioctl(file->fd, RK_NV_DUP, (uintptr_t)&dup);
    out->token = (uint64_t)dup.status << 32;
    if (rc || dup.status || !dup.hObject) {
        free(copy);
        return rc || dup.status ? rc : -LKL_EIO;
    }
    copy->alias = op.dst_name;
    while (!copy->alias || copy->alias == UINT32_MAX || copy->alias == root->alias ||
           object_for(root, copy->alias)) copy->alias = arc4random();
    copy->kind = source->kind;
    copy->domain = own_memory ? device->domain : source->domain;
    copy->origin = source->origin;
    copy->parent = device->alias;
    copy->handle = dup.hObject;
    copy->next = root->children;
    root->children = copy;
    out->token |= copy->alias;
    ++s->worker->objects;
    return 0;
}

#include "NVUvm.h"
#include "NVQueries.inc"
#include "NVCustody.inc"
#include "NVRegisters.inc"
#include "NVGraph.inc"
#include "NVEvents.inc"

static int child_request(Session *s, File *file, const Request *r, Reply *out)
{
    uint32_t id = (uint32_t)(r->offset >> 32);
    uint32_t target = (uint32_t)r->offset;
    uint32_t wanted = 0;
    if (r->op == RK_NV_ALLOC_CHILD) memcpy(&wanted, s->worker->stage + offsetof(RKCreate, kind), sizeof(wanted));
    /* Linux creates an event on the file of the card as well. */
    const bool event = file->node == GPU && (wanted == NV01_EVENT || wanted == NV01_EVENT_OS_EVENT);
    if ((file->node != CONTROL && !event) || r->length > UINT32_MAX || !s->identified) return -LKL_EINVAL;
    RmClient *root = event ? own_root(s, id) : *session_slot(file, id);
    if (!root || !target) return -LKL_EBADF;
    if (r->op == RK_NV_ALLOC_CHILD) {
        uint32_t kind;
        memcpy(&kind, s->worker->stage + offsetof(RKCreate, kind), sizeof(kind));
        return (rk_shape(kind).kind ? allocate_shape : allocate_child)(s, file, root, target, (unsigned)r->length, out);
    }
    if (r->op == RK_NV_CONTEXT) return r->length ? -LKL_EINVAL : make_context(s, file, root, NULL, out);
    RmChild *obj = object_for(root, target);
    if (!obj && r->op == RK_NV_FREE_CHILD) {
        /* A name this root does not have: libcuda frees one at every cuInit.
         * RM answers NV_OK for it: the open module is built with RS_COMPATABILITY_MODE=1
         * (src/nvidia/Makefile), where serverFreeResourceTree finds no such resource in a
         * client it knows and returns what it has, success. The name is the client's, not one
         * of RM's, so nothing is sent: RM would look for another object under that number. */
        out->token = NV_OK;
        return 0;
    }
    if (!obj) return -LKL_EBADF;
    if (r->op == RK_NV_LEND_REGISTERS) {
        int rc = lend_registers(s, file, root, obj, r->length, out);
        if (rc || out->token >> 32) rk_grants_flush(s->worker->grants);
        return rc;
    }
    if (r->op == RK_NV_RETURN_REGISTERS) return return_registers(s, file, root, obj, (uint32_t)r->length, out);
    if (r->op == RK_NV_SPACE_TYPE) {
        /* Identify what a client may ask to map. Asking maps nothing. */
        if (obj->kind != VOLTA_USERMODE_A && obj->kind != RM_USER_SHARED_DATA && obj->kind != NV01_MEMORY_SYSTEM &&
            obj->kind != RK_PAGE_OBJECT && obj->kind != RK_VRAM_OBJECT && obj->kind != RK_LENT_OBJECT) return -LKL_EACCES;
        NV0000_CTRL_CLIENT_GET_ADDR_SPACE_TYPE_PARAMS params = {
            .hObject = obj->handle, .mapFlags = (NvU32)r->length,
        };
        NVOS54_PARAMETERS info = {.hClient = root->handle, .hObject = root->handle,
            .cmd = NV0000_CTRL_CMD_CLIENT_GET_ADDR_SPACE_TYPE,
            .params = (NvP64)(uintptr_t)&params, .paramsSize = sizeof(params)};
        int rc = (int)lkl_sys_ioctl(file->fd, RK_NV_CONTROL, (uintptr_t)&info);
        ++s->worker->queries;
        out->token = ((uint64_t)info.status << 32) | params.addrSpaceType;
        return rc;
    }
    if (r->op == RK_NV_FREE_CHILD) {
        /* RM frees by root and name alone and never reads the parent (_nv01FreeWithSecInfo in
         * entry_points.c): a parent this root does not have is no reason to refuse, it is left out. */
        NvHandle parent = 0;
        if (r->length == root->alias) parent = root->handle;
        else if (r->length) {
            const RmChild *item = object_for(root, (uint32_t)r->length);
            parent = item ? item->handle : 0;
        }
        NVOS00_PARAMETERS drop = {.hRoot = root->handle, .hObjectOld = obj->handle, .hObjectParent = parent};
        int rc = (int)lkl_sys_ioctl(file->fd, RK_NV_CLOSE, (uintptr_t)&drop);
        if (!rc && !drop.status) discard_children(s, root, target);
        out->token = drop.status;
        return rc;
    }
    if (r->op == RK_NV_HEAP_INFO && !r->length) return inspect_heap(s, file, root, obj, out);
    if (r->op == RK_NV_EXPORT_PAGE && !r->length) return export_page(s, file, root, obj, out);
    if (r->op == RK_NV_DUP_OBJECT && !r->length) return duplicate_object(s, file, root, obj, out);
    if ((r->op == RK_NV_RESERVE_VA || r->op == RK_NV_ALLOC_PAGE) && !r->length)
        return allocate_range(s, file, root, obj, out, r->op == RK_NV_ALLOC_PAGE);
    if (r->op == RK_NV_HEAP_ALLOC && !r->length) return allocate_heap(s, file, root, obj, out);
    if ((r->op == RK_NV_BIND || r->op == RK_NV_UNBIND) && !r->length)
        return bind_memory(s, file, root, obj, r->op == RK_NV_UNBIND, out);
    if (r->op == RK_NV_RENAME_VIEW) return rename_view(s, file, root, obj, (uint32_t)r->length, out);
    if (r->op != RK_NV_QUERY_CHILD) return -LKL_EINVAL;
    if (rk_order((unsigned)r->length).size || rk_bare_order((unsigned)r->length))
        return run_order(s, file, root, obj, (unsigned)r->length, out);
    if (!rk_read_form((unsigned)r->length).size && rk_rm_unknown((unsigned)r->length) &&
        (obj->kind == NV01_DEVICE_0 || obj->kind == NV20_SUBDEVICE_0)) {
        /* A command that is in no table of RM and that RM would not hand to the firmware, on the
         * client's own device or subdevice: both classes look it up in their table
         * (resControl_IMPL, resControlLookup) and answer that they do not have it. Nothing goes to RM. */
        out->token = NV_ERR_NOT_SUPPORTED;
        return 0;
    }
    return read_info(s, file, root, obj, (unsigned)r->length, out);
}

static int lend_run(Session *s, RmChild *object, File *map, uint64_t nonce, uint64_t length, bool writable);

static int system_memory(Session *s, File *gpu, const Request *r, Reply *out)
{
    if (gpu->node != GPU || !gpu->linked || !gpu->control || r->length) return -LKL_EACCES;
    File *ctl = *find(s, gpu->control);
    if (!ctl || ctl->node != CONTROL) return -LKL_EBADF;
    RmClient *root = *session_slot(ctl, r->offset >> 32);
    if (!root) return -LKL_EBADF;
    RmChild *device = object_for(root, (uint32_t)r->offset);
    if (!device || device->kind != NV01_DEVICE_0) return -LKL_EBADF;
    RKSystem input;
    memcpy(&input, s->worker->stage, sizeof(input));
    bool extent = rk_extent_only(&input);
    const bool view = !extent && input.bytes && rk_sysmem_view(input.flags, input.bytes - 1);
    if ((!extent && (input.kind != NV01_MEMORY_SYSTEM || !input.bytes ||
        !(view ? input.nonce && input.mapping_file : rk_sysmem_policy(input.flags, input.bytes - 1)))) ||
        input.alias == UINT32_MAX || input.alias == root->alias || object_for(root, input.alias))
        return -LKL_EINVAL;
    File *mapping = input.mapping_file ? *find(s, input.mapping_file) : NULL;
    /* Linux maps system memory through the control node, device memory
     * through the GPU node. The file only carries this one mapping. */
    if (input.mapping_file && (!mapping || (view ? mapping->node != CONTROL || mapping == ctl || mapping->roots :
                                            mapping->node != GPU || mapping->control != ctl->id)))
        return -LKL_EACCES;
    RmChild *memory = calloc(1, sizeof(*memory));
    if (!memory) return -LKL_ENOMEM;
    /* rmapi_deprecated_allocmemory.c receives hObjectNew by value.
     * Unlike NVOS64, an auto-selected handle would never be returned. */
    NvHandle reserved = next_memory_name(root, input.alias);
    if (!reserved) { free(memory); return -LKL_ENOSPC; }
    nv_ioctl_nvos02_parameters_with_fd request = {
        .params = {.hRoot = root->handle, .hObjectParent = device->handle, .hClass = input.kind,
                   .hObjectNew = reserved, .flags = input.flags, .limit = extent ? 0 : input.bytes - 1},
        .fd = mapping ? mapping->fd : -1,
    };
    int rc = buffer_request(s, gpu->fd, RK_NV_SYSTEM, &request);
    NVOS02_PARAMETERS *p = &request.params;
    out->token = (uint64_t)p->status << 32;
    if (rc || p->status || p->hObjectNew != reserved) {
        free(memory);
        return (rc || p->status) ? rc : -LKL_EIO;
    }
    memory->alias = input.alias;
    while (!memory->alias || memory->alias == UINT32_MAX || memory->alias == root->alias ||
           object_for(root, memory->alias)) memory->alias = arc4random();
    memory->handle = p->hObjectNew;
    memory->kind = input.kind;
    memory->parent = device->alias;
    memory->domain = device->domain;
    memory->next = root->children;
    root->children = memory;
    ++s->worker->objects;
    if (!extent) charge(s, memory, p->limit + 1);
    if ((!view && p->pMemory) || p->limit == UINT64_MAX || (extent ? p->flags != input.flags :
        view ? !rk_sysmem_view(p->flags, p->limit) : !rk_sysmem_policy(p->flags, p->limit))) return -LKL_EOPNOTSUPP;
    input.view = 0;
    if (view) {
        memory->linear = (uint64_t)(uintptr_t)p->pMemory;
        memory->view_device = device->handle;
        rc = lend_run(s, memory, mapping, input.nonce, p->limit + 1, true);
        if (rc) {
            NVOS00_PARAMETERS drop = {.hRoot = root->handle, .hObjectParent = device->handle, .hObjectOld = memory->handle};
            if (!lkl_sys_ioctl(ctl->fd, RK_NV_CLOSE, (uintptr_t)&drop) && !drop.status)
                discard_children(s, root, memory->alias);
            return rc;
        }
        input.view = memory->view;
    }
    input.bytes = p->limit + 1;
    input.flags = p->flags;
    memcpy(s->worker->stage, &input, sizeof(input));
    out->token |= memory->alias;
    return 0;
}

#include "NVUvm.inc"

static int allocate_system(Session *s, File *gpu, const Request *r, Reply *out)
{
    int rc = system_memory(s, gpu, r, out);
    if (rc || out->token >> 32) rk_grants_flush(s->worker->grants);
    return rc;
}

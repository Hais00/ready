/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * Every name in a request is looked up in the client's own root. */
#include "NVGraph.h"

static bool own_name(RmClient *root, uint32_t *name)
{
    if (!*name) return true;
    RmChild *object = object_for(root, *name);
    if (!object || object->kind == RK_LENT_OBJECT) return false; /* the card would write there */
    *name = object->handle;
    return true;
}

static RmChild *adopt_object(Session *s, RmClient *root, uint32_t wanted, uint32_t parent, uint32_t kind,
                             uint64_t domain, NvHandle handle)
{
    RmChild *child = calloc(1, sizeof(*child));
    if (!child) return NULL;
    child->alias = wanted;
    while (!child->alias || child->alias == UINT32_MAX || child->alias == root->alias || object_for(root, child->alias))
        child->alias = arc4random();
    child->handle = handle;
    child->parent = parent;
    child->kind = kind;
    child->domain = domain;
    child->next = root->children;
    root->children = child;
    ++s->worker->objects;
    return child;
}

static int allocate_shape(Session *s, File *file, RmClient *root, uint32_t parent, unsigned layout, Reply *out)
{
    RKCreate p;
    memcpy(&p, s->worker->stage, sizeof(p));
    const RKShape shape = rk_shape(p.kind);
    unsigned char original[sizeof(p.data)];
    memcpy(original, &p.data, sizeof(original));
    if (p.bytes != shape.size && !(shape.optional && !p.bytes)) return -LKL_EINVAL;
    if ((p.declared && p.declared != p.bytes) || (layout != sizeof(NVOS21_PARAMETERS) && layout != sizeof(NVOS64_PARAMETERS)) ||
        p.alias == UINT32_MAX || p.alias == root->alias || object_for(root, p.alias)) {
        fprintf(stderr, "RK_SHAPE_DENIED kind=%u bytes=%u declared=%u expected=%u taken=%d\n", p.kind, p.bytes, p.declared,
                shape.size, object_for(root, p.alias) != NULL);
        return -LKL_EINVAL;
    }
    RmChild *above = parent == root->alias ? NULL : object_for(root, parent);
    const unsigned place = !above ? RK_IN_ANY | RK_IN_ROOT : above->kind == NV01_DEVICE_0 ? RK_IN_DEVICE | RK_IN_ANY :
        above->kind == NV20_SUBDEVICE_0 ? RK_IN_SUBDEVICE | RK_IN_ANY :
        above->kind == KEPLER_CHANNEL_GROUP_A ? RK_IN_GROUP | RK_IN_ANY :
        above->kind == TURING_CHANNEL_GPFIFO_A ? RK_IN_CHANNEL | RK_IN_ANY : RK_IN_ANY;
    if ((!above && parent != root->alias) || !(place & shape.parents) || (p.bytes && !rk_shape_plain(p.kind, &p.data))) {
        fprintf(stderr, "RK_SHAPE_REFUSED kind=%u place=%u parents=%u plain=%d first=%u\n", p.kind, place, shape.parents,
                !p.bytes || rk_shape_plain(p.kind, &p.data), p.bytes ? (unsigned)p.data.raw[0] | (unsigned)p.data.raw[1] << 8 : 0);
        return -LKL_EACCES;
    }
    const bool event = p.kind == NV01_EVENT || p.kind == NV01_EVENT_OS_EVENT;
    NVA0BC_ALLOC_PARAMETERS session = {0};
    if (p.kind == NVENC_SW_SESSION) memcpy(&session, &p.data, sizeof(session));
    if (session.version == NVA0BC_ALLOC_PARAMS_VER_1) {
        /* RM maps the first 12 KiB of this memory for itself, to read: it has to be memory the
         * client allocated, and large enough. RM checks the size as well (memdescMap). */
        const RmChild *stamps = object_for(root, session.hMem);
        if (!stamps || (stamps->kind != RK_PAGE_OBJECT && stamps->kind != RK_VRAM_OBJECT && stamps->kind != NV01_MEMORY_SYSTEM) ||
            (stamps->bytes > stamps->system ? stamps->bytes : stamps->system) < NVENC_SESSION_INFO_SIZE_V1) {
            fprintf(stderr, "RK_NAME_DENIED kind=%u field=%u\n", p.kind, (unsigned)offsetof(NVA0BC_ALLOC_PARAMETERS, hMem));
            return -LKL_EACCES;
        }
    }
    for (unsigned i = 0; p.bytes && i < shape.count; ++i) {
        uint32_t *name = (void *)(p.data.raw + shape.name[i]);
        if (rk_shape_of_root(p.kind) && *name == root->alias) *name = root->handle;
        else if (!own_name(root, name)) {
            fprintf(stderr, "RK_NAME_DENIED kind=%u field=%u\n", p.kind, shape.name[i]);
            return -LKL_EACCES;
        }
    }
    if (event) {
        File *target = *find(s, (uint64_t)(uintptr_t)p.data.event.data);
        if ((p.data.event.hParentClient && p.data.event.hParentClient != root->alias) || !target ||
            (target->node != GPU && target->node != CONTROL)) return -LKL_EACCES;
        p.data.event.hParentClient = p.data.event.hParentClient ? root->handle : 0;
        p.data.event.data = (NvP64)(uintptr_t)target->fd;
    }
    const NvHandle above_handle = above ? above->handle : root->handle;
    const NvP64 params = p.bytes ? (NvP64)(uintptr_t)&p.data : (NvP64)0;
    int rc;
    uint32_t status;
    NvHandle handle;
    if (layout == sizeof(NVOS64_PARAMETERS)) {
        NVOS64_PARAMETERS a = {.hRoot = root->handle, .hObjectParent = above_handle, .hClass = p.kind,
                               .pAllocParms = params, .paramsSize = p.declared};
        rc = (int)lkl_sys_ioctl(file->fd, RK_NV_OPEN64, (uintptr_t)&a);
        status = a.status;
        handle = a.hObjectNew;
    } else {
        NVOS21_PARAMETERS a = {.hRoot = root->handle, .hObjectParent = above_handle, .hClass = p.kind,
                               .pAllocParms = params, .paramsSize = p.declared};
        rc = (int)lkl_sys_ioctl(file->fd, RK_NV_OPEN21, (uintptr_t)&a);
        status = a.status;
        handle = a.hObjectNew;
    }
    out->token = (uint64_t)status << 32;
    if (rc || status) return rc;
    if (!handle) return -LKL_EIO;
    /* Channels of every generation and the register page by their family name. */
    RmChild *child = adopt_object(s, root, p.alias, parent, rk_family(p.kind), above ? above->domain : 0, handle);
    if (!child) return -LKL_ENOMEM;
    /* Answers in the record go back with the client's own names in place. */
    for (unsigned i = 0; p.bytes && i < shape.count; ++i)
        memcpy(p.data.raw + shape.name[i], original + shape.name[i], sizeof(uint32_t));
    if (event) memcpy(&p.data, original, sizeof(p.data.event));
    memcpy(s->worker->stage, &p.data, p.bytes);
    if (rk_channel_class(p.kind)) ++s->worker->channels;
    out->token |= child->alias;
    return 0;
}

static int run_order(Session *s, File *file, RmClient *root, RmChild *object, unsigned cmd, Reply *out)
{
    const RKOrder order = rk_order(cmd);
    const bool bare = rk_bare_order(cmd);
    if (!order.size && !bare) return -LKL_EACCES;
    if (bare ? object->kind != NV20_SUBDEVICE_0 : order.target ? object->kind != order.target :
        object->kind != TURING_CHANNEL_GPFIFO_A && object->kind != KEPLER_CHANNEL_GROUP_A) return -LKL_EACCES;
    unsigned char local[1024], original[1024];
    if (order.size > sizeof(local)) return -LKL_EINVAL;
    memcpy(local, s->worker->stage, order.size);
    memcpy(original, local, order.size);
    if (!rk_uvm_order(cmd, local)) return -LKL_EACCES;
    if (order.root >= 0) {
        uint32_t client;
        memcpy(&client, local + order.root, sizeof(client));
        if (client != root->alias) return -LKL_EACCES;
        memcpy(local + order.root, &root->handle, sizeof(client));
    }
    if (order.name >= 0) {
        uint32_t name;
        memcpy(&name, local + order.name, sizeof(name));
        if (!own_name(root, &name)) return -LKL_EACCES;
        memcpy(local + order.name, &name, sizeof(name));
    }
    NVOS54_PARAMETERS info = {.hClient = root->handle, .hObject = object->handle, .cmd = cmd,
                             .params = bare ? (NvP64)0 : (NvP64)(uintptr_t)local, .paramsSize = order.size};
    ++s->worker->queries;
    int rc = (int)lkl_sys_ioctl(file->fd, RK_NV_CONTROL, (uintptr_t)&info);
    out->token = info.status;
    if (rc || info.status) return rc;
    if (order.root >= 0) memcpy(local + order.root, original + order.root, sizeof(uint32_t));
    if (order.name >= 0) memcpy(local + order.name, original + order.name, sizeof(uint32_t));
    memcpy(s->worker->stage, local, order.size);
    return 0;
}

static int allocate_heap(Session *s, File *file, RmClient *root, RmChild *device, Reply *out)
{
    RKReserve p;
    memcpy(&p, s->worker->stage, sizeof(p));
    RmChild *space = p.va ? object_for(root, p.va) : NULL;
    if (!rk_heap_request(&p) || device->kind != NV01_DEVICE_0 || p.handle == root->alias || object_for(root, p.handle) ||
        (p.va && (!space || space->kind != FERMI_VASPACE_A))) return -LKL_EACCES;
    if (!(p.flags & NVOS32_ALLOC_FLAGS_VIRTUAL)) p.begin = p.end = 0;
    /* A CPU view of video memory is made of whole 64 KiB pages of the BAR (lend_window), and RM
     * maps no more than the buffer holds. So every buffer in video memory gets whole pages:
     * then a view of it, rounded up, is still all its own. RM rounds sizes to its own pages
     * too; libnvcuvid's decoder asks for 512 bytes and maps them. */
    if (!(p.flags & NVOS32_ALLOC_FLAGS_VIRTUAL) && ((p.attr >> 25) & 3) == NVOS32_ATTR_LOCATION_VIDMEM)
        p.size = (p.size + 65535) & ~UINT64_C(65535);
    NVOS32_PARAMETERS q = {.hRoot = root->handle, .hObjectParent = device->handle,
                           .function = NVOS32_FUNCTION_ALLOC_SIZE, .hVASpace = space ? space->handle : 0};
    __typeof__(q.data.AllocSize) *a = &q.data.AllocSize;
    *a = (__typeof__(*a)){.owner = p.owner, .type = p.type, .flags = p.flags & ~NVOS32_ALLOC_FLAGS_MEMORY_HANDLE_PROVIDED,
        .attr = p.attr, .format = p.format, .comprCovg = p.compression, .zcullCovg = p.zcull,
        .partitionStride = p.stride, .width = p.width, .height = p.height, .size = p.size, .alignment = p.alignment,
        .offset = p.offset, .limit = p.limit, .rangeBegin = p.begin, .rangeEnd = p.end, .attr2 = p.attr2,
        .ctagOffset = p.tags, .numaNode = p.numa};
    const NVOS32_PARAMETERS asked = q;
    int rc = buffer_request(s, file->fd, RK_NV_HEAP, &q);
    /* Windows that wait for their proof keep video memory of buffers long freed. */
    if (!rc && (q.status == NV_ERR_NO_MEMORY || q.status == NV_ERR_INSUFFICIENT_RESOURCES) && !(p.flags & NVOS32_ALLOC_FLAGS_VIRTUAL) &&
        ((p.attr >> 25) & 3) == NVOS32_ATTR_LOCATION_VIDMEM && press(s)) {
        q = asked;
        rc = buffer_request(s, file->fd, RK_NV_HEAP, &q);
    }
    out->token = (uint64_t)q.status << 32;
    if (rc || q.status) return rc;
    if (!a->hMemory) return -LKL_EIO;
    const bool range = p.flags & NVOS32_ALLOC_FLAGS_VIRTUAL;
    const unsigned location = (a->attr >> 25) & 3;
    const uint32_t kind = range ? RK_VA_OBJECT : location == NVOS32_ATTR_LOCATION_VIDMEM ? RK_VRAM_OBJECT : RK_PAGE_OBJECT;
    RmChild *memory = adopt_object(s, root, p.handle, device->alias, kind, device->domain, a->hMemory);
    if (!memory) return -LKL_ENOMEM;
    memory->bytes = a->size;
    memory->origin = token();
    if (kind == RK_PAGE_OBJECT) charge(s, memory, a->size);
    fprintf(stderr, "RK_HEAP kind=%u bytes=%llu type=%u attr=%u\n", kind & 15, a->size, a->type, a->attr);
    out->token |= memory->alias;
    p.size = a->size;
    p.limit = a->limit;
    p.alignment = a->alignment;
    /* An offset is an address in the private GPU VA, or a place in VRAM that
     * the client has no use for. */
    p.offset = range ? a->offset : 0;
    p.total = q.total;
    p.available = q.free;
    p.attr = a->attr;
    p.attr2 = a->attr2;
    p.format = a->format;
    p.compression = a->comprCovg;
    p.zcull = a->zcullCovg;
    p.stride = a->partitionStride;
    memcpy(s->worker->stage, &p, sizeof(p));
    return 0;
}

static bool gpu_memory(const RmChild *m)
{
    return m && (m->kind == RK_PAGE_OBJECT || m->kind == RK_VRAM_OBJECT || m->kind == NV01_MEMORY_SYSTEM ||
                 m->kind == RM_USER_SHARED_DATA || rk_shape(m->kind).parents == RK_IN_CHANNEL);
}

/* Map the client's memory into the client's private GPU address space. */
static int bind_memory(Session *s, File *file, RmClient *root, RmChild *device, bool remove, Reply *out)
{
    RKBind p;
    memcpy(&p, s->worker->stage, sizeof(p));
    RmChild *dma = object_for(root, p.dma), *memory = object_for(root, p.memory);
    if ((device->kind != NV01_DEVICE_0 && device->kind != NV20_SUBDEVICE_0) || !dma ||
        (dma->kind != NV01_MEMORY_VIRTUAL && dma->kind != RK_VA_OBJECT && dma->kind != RK_CTXDMA_OBJECT) ||
        (!gpu_memory(memory) && !(memory && memory->kind == RK_LENT_OBJECT) && !(remove && !p.memory))) {
        fprintf(stderr, "RK_BIND_DENIED dma=%u memory=%u remove=%d\n", dma ? dma->kind : 0, memory ? memory->kind : 0, remove);
        return -LKL_EACCES;
    }
    int rc;
    if (remove) {
        NVOS47_PARAMETERS q = {.hClient = root->handle, .hDevice = device->handle, .hDma = dma->handle,
                               .hMemory = memory ? memory->handle : 0, .flags = p.flags, .dmaOffset = p.address,
                               .size = p.length};
        rc = (int)lkl_sys_ioctl(file->fd, RK_NV_UNBIND_DMA, (uintptr_t)&q);
        out->token = q.status;
    } else {
        /* A game's picture. This is the only way to it, so the page tables of the card
         * themselves refuse a write, whatever the client asked for. */
        if (memory->kind == RK_LENT_OBJECT)
            p.flags = (p.flags & ~(DRF_SHIFTMASK(NVOS46_FLAGS_ACCESS) | DRF_SHIFTMASK(NVOS46_FLAGS_SHADER_ACCESS) |
                                   DRF_SHIFTMASK(NVOS46_FLAGS_KERNEL_MAPPING))) | DRF_DEF(OS46, _FLAGS, _ACCESS, _READ_ONLY);
        NVOS46_PARAMETERS q = {.hClient = root->handle, .hDevice = device->handle, .hDma = dma->handle,
                               .hMemory = memory->handle, .offset = p.offset, .length = p.length, .flags = p.flags,
                               .flags2 = p.flags2, .kindOverride = p.kind, .dmaOffset = p.address};
        rc = (int)lkl_sys_ioctl(file->fd, RK_NV_BIND_DMA, (uintptr_t)&q);
        out->token = q.status;
        p.address = q.dmaOffset;
        p.length = q.length;
        if (!rc && !q.status) ++s->worker->binds;
    }
    memcpy(s->worker->stage, &p, sizeof(p));
    return rc;
}

static int make_context(Session *s, File *file, RmClient *root, RmChild *unused, Reply *out)
{
    (void)unused;
    RKContext p;
    memcpy(&p, s->worker->stage, sizeof(p));
    RmChild *memory = object_for(root, p.memory), *sub = p.subdevice ? object_for(root, p.subdevice) : NULL;
    if (!memory || (!gpu_memory(memory) && memory->kind != NV01_MEMORY_VIRTUAL && memory->kind != RK_VA_OBJECT) ||
        (p.subdevice && (!sub || (sub->kind != NV20_SUBDEVICE_0 && sub->kind != NV01_DEVICE_0))) ||
        p.alias == UINT32_MAX || p.alias == root->alias || object_for(root, p.alias)) return -LKL_EACCES;
    /* Like NVOS02, this call takes the new name by value. */
    const NvHandle name = next_memory_name(root, p.alias);
    if (!name) return -LKL_ENOSPC;
    NVOS39_PARAMETERS q = {.hObjectParent = root->handle, .hSubDevice = sub ? sub->handle : 0, .hObjectNew = name,
                           .hClass = p.kind, .flags = p.flags, .selector = p.selector, .hMemory = memory->handle,
                           .offset = p.offset, .limit = p.limit};
    int rc = (int)lkl_sys_ioctl(file->fd, RK_NV_CONTEXT_DMA, (uintptr_t)&q);
    out->token = (uint64_t)q.status << 32;
    if (rc || q.status) return rc;
    RmChild *made = adopt_object(s, root, p.alias, memory->parent, RK_CTXDMA_OBJECT, memory->domain, name);
    if (!made) return -LKL_ENOMEM;
    out->token |= made->alias;
    p.limit = q.limit;
    memcpy(s->worker->stage, &p, sizeof(p));
    return 0;
}

/* Ties an event queue to one of the client's own files. length 1 removes it. */
static int event_file(Session *s, File *file, RmClient *root, RmChild *device, bool remove, Reply *out)
{
    uint64_t id;
    memcpy(&id, s->worker->stage, sizeof(id));
    File *target = *find(s, id);
    if (!target || (target->node != GPU && target->node != CONTROL)) return -LKL_EACCES;
    if (remove) {
        nv_ioctl_free_os_event_t q = {.hClient = root->handle, .hDevice = device->handle, .fd = (NvU32)target->fd};
        int rc = (int)lkl_sys_ioctl(file->fd, RK_NV_EVENT_OFF, (uintptr_t)&q);
        out->token = q.Status;
        return rc;
    }
    nv_ioctl_alloc_os_event_t q = {.hClient = root->handle, .hDevice = device->handle, .fd = (NvU32)target->fd};
    int rc = (int)lkl_sys_ioctl(file->fd, RK_NV_EVENT_ON, (uintptr_t)&q);
    out->token = q.Status;
    return rc;
}

/* The client tells RM where it put a view. RM only uses that as the key of the
 * mapping, so it gets a fresh key and the client's address stays with it. */
static int rename_view(Session *s, File *file, RmClient *root, RmChild *device, uint32_t view, Reply *out)
{
    uint32_t name;
    memcpy(&name, s->worker->stage, sizeof(name));
    RmChild *object = object_for(root, name);
    if (!object || !object->view || object->view != view) return -LKL_EACCES;
    if (object->custody) { out->token = 0; return 0; }
    const uint64_t key = (UINT64_C(0x6000000000) | ((uint64_t)arc4random() << 12)) + (object->linear & 4095);
    NVOS56_PARAMETERS q = {.hClient = root->handle, .hDevice = device->handle, .hMemory = object->handle,
                           .pOldCpuAddress = (NvP64)(uintptr_t)object->linear, .pNewCpuAddress = (NvP64)(uintptr_t)key};
    int rc = (int)lkl_sys_ioctl(file->fd, RK_NV_MOVE_VIEW, (uintptr_t)&q);
    out->token = q.status;
    if (!rc && !q.status) object->linear = key;
    return rc;
}

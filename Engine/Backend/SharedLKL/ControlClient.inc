/* SPDX-License-Identifier: GPL-3.0-only
 * The client decodes Linux ARM64 calls. The kernel service receives a
 * small operation and typed values, never a syscall number or path. */
extern bool rk_amd_client;
enum { AMD_RENDER = 1, AMD_PATH, AMD_OTHER }; /* LocalObject.amd */
static bool amd_syscall(long nr, const long *a, long *out);
static bool amd_mmap(LocalObject *obj, void *address, size_t bytes, int prot, int flags, int64_t offset, void **out);

static unsigned exact_path(long address)
{
    char name[96];
    for (size_t i = 0; i < sizeof(name); ++i) {
        if ((uintptr_t)address > UINTPTR_MAX - i ||
            load_data(name + i, (void *)((uintptr_t)address + i), 1)) return NO_NODE;
        if (name[i]) continue;
        for (unsigned j = 1; j < RK_END_PATH; ++j) if (!strcmp(rk_path(j), name)) return j;
        break;
    }
    return NO_NODE;
}

static int control_open(unsigned node, int flags)
{
    uint64_t id = 0;
    int rc = rk_call(service, RK_FS_OPEN, node, (unsigned)flags, 0, &id);
    if (!rc) {
        rc = publish(-1, id, false);
        if (rc < 0) (void)rk_call(service, RK_FS_CLOSE, id, 0, 0, NULL);
        else ++opened;
    }
    return rc;
}

static bool control_call(long nr, const long *a, long *out)
{
    int rc;
    if (rk_amd_client && amd_syscall(nr, a, out)) return true;
    if (view_change(nr, a, out) || view_listing(nr, a, out)) return true; /* FilesClient.inc */
    if (nr == __lkl__NR_openat || nr == __lkl__NR_mkdirat ||
        nr == __lkl__NR_faccessat || nr == __lkl__NR_newfstatat) {
        if ((int)a[0] != LKL_AT_FDCWD) return false;
        unsigned node = exact_path(a[1]);
        if (!node) return view_query(nr, a, out);
        if (nr == __lkl__NR_openat) {
            rc = control_open(node, (int)a[2]);
            /* A file the owner opens for no client: Linux says so only if the file is there. */
            if (rc == -LKL_EACCES && rk_call(service, RK_FS_STAT, node, 0, 0, NULL) == -LKL_ENOENT) rc = -LKL_ENOENT;
        } else if (nr == __lkl__NR_mkdirat) rc = rk_call(service, RK_FS_CREATE_DIR, node, 0, 0, NULL);
        else if (nr == __lkl__NR_faccessat) rc = rk_call(service, RK_FS_ACCESS, node, a[2], 0, NULL);
        else {
            rc = rk_call(service, RK_FS_STAT, node, (unsigned)a[3], 0, NULL);
            if (!rc) rc = store_data((void *)a[2], service->stage, sizeof(struct lkl_stat));
        }
        if (node < NODE_COUNT)
            printf("RK_VFS node=%u call=%ld status=%d\n", node, nr, rc < 0 ? rc : 0);
    } else if (nr == __lkl__NR_dup) rc = copy_file((int)a[0]);
    else if (nr == __lkl__NR_uname || nr == __lkl__NR_sysinfo) rc = describe_system(nr, (void *)a[0]);
    else {
        if (nr != __lkl__NR_close && nr != __lkl__NR_fstat && nr != __lkl__NR_read &&
            nr != __lkl__NR_write && nr != __lkl__NR_lseek && nr != __lkl__NR_fcntl) return false;
        LocalObject **f = lookup(-1, (int)a[0]);
        if (!*f) { *out = -LKL_EBADF; return true; }
        uint64_t id = (*f)->id;
        if ((*f)->pipe) {
            rc = 0;
            if (nr == __lkl__NR_close) rc = close_local(f);
            else if (nr != __lkl__NR_fcntl) rc = -LKL_EINVAL;
            else if (a[1] == LKL_F_SETFL) (*f)->nonblock = a[2] & LKL_O_NONBLOCK;
            else if (a[1] == LKL_F_GETFL) rc = ((*f)->writer ? LKL_O_WRONLY : 0) | ((*f)->nonblock ? LKL_O_NONBLOCK : 0);
            else if (a[1] == LKL_F_GETFD) rc = LKL_FD_CLOEXEC;
            else if (a[1] != LKL_F_SETFD) rc = -LKL_EINVAL;
            *out = rc;
            return true;
        }
        if (nr == __lkl__NR_fcntl) {
            uint64_t bits = 0;
            switch ((int)a[1]) {
            case LKL_F_SETFD: rc = rk_call(service, RK_FS_SETFD, id, a[2], 0, NULL); break;
            case LKL_F_SETFL: rc = rk_call(service, RK_FS_SET_NONBLOCK, id, a[2], 0, NULL); break;
            case LKL_F_GETFD: case LKL_F_GETFL:
                rc = rk_call(service, a[1] == LKL_F_GETFD ? RK_FS_GETFD : RK_FS_GETFL, id, 0, 0, &bits);
                if (!rc) rc = bits <= INT_MAX ? (int)bits : -LKL_EIO;
                break;
            default: rc = -LKL_EOPNOTSUPP; break;
            }
        } else if (nr == __lkl__NR_close) rc = close_local(f);
        else if (nr == __lkl__NR_fstat) {
            rc = rk_call(service, RK_FS_FSTAT, id, 0, 0, NULL);
            if (!rc) rc = store_data((void *)a[1], service->stage, sizeof(struct lkl_stat));
        } else if (nr == __lkl__NR_lseek) {
            // RADV queries the allocation size when importing a borrowed
            // dma-buf. Preserve the full off_t in the reply token.
            if (rk_amd_client && !a[1] && a[2] == LKL_SEEK_END) {
                uint64_t bytes = 0;
                rc = rk_call(service, RK_FS_SEEK, id, LKL_SEEK_END, 0, &bytes);
                *out = rc ? rc : bytes <= LONG_MAX ? (long)bytes : -LKL_EOVERFLOW;
                return true;
            }
            rc = a[1] || a[2] ? -LKL_EINVAL : rk_call(service, RK_FS_SEEK, id, 0, 0, NULL);
        } else if (!a[2]) rc = 0;
        else {
            bool writing = nr == __lkl__NR_write;
            uint64_t n = (uint64_t)a[2] < RK_LENGTH ? (uint64_t)a[2] : RK_LENGTH;
            uint64_t done = 0;
            rc = writing ? load_data(service->stage, (void *)a[1], n) : 0;
            if (!rc) rc = rk_call(service, writing ? RK_FS_WRITE : RK_FS_READ, id, 0, n, &done);
            if (!rc && done > n) rc = -LKL_EIO;
            if (!rc && !writing) rc = store_data((void *)a[1], service->stage, done);
            if (!rc) rc = (int)done;
        }
    }
    *out = rc;
    return true;
}

/* Where the ICD put a view, if it told RM. The owner only knows the name. */
typedef struct LocalView {
    uint64_t address;
    uint32_t name, memory;
    struct LocalView *next;
} LocalView;
static LocalView *views;

/* Memory the ICD allocated itself and then registers by address (RM's OS
 * descriptor, its cached system memory). A kernel in another task must not pin
 * these pages. The owner allocates the same amount of cached system memory from
 * this client's reserve instead and lends it like any other view. It takes the
 * place of the pages at the same address, with their contents. */
enum { HOST_PIECE = 16384 };
typedef struct HostPages {
    uint32_t root, memory;
    uint64_t address, bytes;
    struct HostPages *next;
    uint64_t object[]; /* what backs every piece, to recognize it later */
} HostPages;
static HostPages *host_pages;

static bool put_in_place(void *from, uint64_t address, uint64_t bytes)
{
    mach_vm_address_t at = address;
    vm_prot_t now, most;
    return !mach_vm_remap(mach_task_self(), &at, bytes, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, mach_task_self(),
                          (uintptr_t)from, FALSE, &now, &most, VM_INHERIT_NONE);
}

static int register_pages(LocalObject *obj, NVOS32_PARAMETERS *query)
{
    __typeof__(query->data.AllocOsDesc) *d = &query->data.AllocOsDesc;
    const uint64_t address = (uint64_t)(uintptr_t)d->descriptor, bytes = d->limit + 1;
    if (d->descriptorType != NVOS32_DESCRIPTOR_TYPE_VIRTUAL_ADDRESS || !address || !bytes ||
        ((address | bytes) & (HOST_PIECE - 1)) || !rk_view_bytes(bytes) || address > UINT64_MAX - bytes ||
        !query->hRoot || !query->hObjectParent) return -LKL_EOPNOTSUPP;
    const uint32_t fields = DRF_SHIFTMASK(NVOS32_ATTR_LOCATION) | DRF_SHIFTMASK(NVOS32_ATTR_PHYSICALITY) |
                            DRF_SHIFTMASK(NVOS32_ATTR_COHERENCY);
    RKReserve form = {.owner = 1, .handle = d->hMemory, .type = d->type, .flags = d->flags, .size = bytes,
                      /* RM has no direct CPU view of system memory that the GPU caches. */
                      .attr2 = (d->attr2 & ~DRF_SHIFTMASK(NVOS32_ATTR2_GPU_CACHEABLE)) | DRF_DEF(OS32, _ATTR2, _GPU_CACHEABLE, _NO),
                      .attr = (d->attr & ~fields) | DRF_DEF(OS32, _ATTR, _LOCATION, _PCI) |
                              DRF_DEF(OS32, _ATTR, _PHYSICALITY, _NONCONTIGUOUS) | DRF_DEF(OS32, _ATTR, _COHERENCY, _CACHED)};
    if (!rk_heap_request(&form)) return -LKL_EOPNOTSUPP;
    HostPages *pages = calloc(1, sizeof(*pages) + bytes / HOST_PIECE * sizeof(uint64_t));
    if (!pages) return -LKL_ENOMEM;
    const uint64_t parent = ((uint64_t)query->hRoot << 32) | query->hObjectParent;
    uint64_t out = 0, file = 0;
    memcpy(service->stage, &form, sizeof(form));
    unsigned step = 1;
    int rc = rk_call(service, RK_NV_HEAP_ALLOC, obj->id, parent, 0, &out);
    query->status = (NvU32)(out >> 32);
    if (rc || query->status) { free(pages); return rc; }
    const uint32_t memory = (uint32_t)out;
    memcpy(&form, service->stage, sizeof(form));
    RKMap op = {.object = memory};
    mach_port_t reply = MACH_PORT_NULL;
    void *view = NULL;
    const uint64_t whole = rk_view_bytes(bytes);
    do { arc4random_buf(&op.nonce, sizeof(op.nonce)); } while (!op.nonce);
    rc = rk_call(service, RK_FS_OPEN, CONTROL, LKL_O_RDWR | LKL_O_CLOEXEC, 0, &file);
    if (!rc) {
        step = 2;
        op.file = file;
        rc = rk_view_request(service->grants, op.nonce, &reply) ? -LKL_EIO : 0;
    }
    if (!rc) {
        step = 3;
        memcpy(service->stage, &op, sizeof(op));
        out = 0;
        rc = rk_call(service, RK_NV_LEND_REGISTERS, obj->id, parent, bytes, &out);
        if (!rc && out >> 32) rc = -LKL_EIO;
    }
    if (!rc) {
        step = 4;
        if (rk_view_receive(&reply, op.nonce, whole, true, &view)) rc = -LKL_EIO;
    }
    if (reply) (void)mach_port_mod_refs(mach_task_self(), reply, MACH_PORT_RIGHT_RECEIVE, -1);
    if (!rc) {
        step = 5;
        memcpy(view, (const void *)(uintptr_t)address, bytes);
        if (!put_in_place(view, address, bytes)) rc = -LKL_ENOMEM;
        uint64_t offset;
        for (uint64_t i = 0; !rc && i < bytes / HOST_PIECE; ++i)
            if (!rk_object_at(address + i * HOST_PIECE, HOST_PIECE, &pages->object[i], &offset)) rc = -LKL_EIO;
    }
    if (view) (void)rk_view_drop(view, whole);
    if (file) (void)rk_call(service, RK_FS_CLOSE, file, 0, 0, NULL);
    printf("RK_NV_HOST_PAGES bytes=%llu attr=%u flags=%u step=%u rm_status=%u status=%d\n", bytes, d->attr, d->flags, step,
           step == 3 ? (unsigned)(out >> 32) : 0, rc);
    if (rc) {
        (void)rk_call(service, RK_NV_FREE_CHILD, obj->id, ((uint64_t)query->hRoot << 32) | memory, query->hObjectParent, &out);
        free(pages);
        return rc;
    }
    pages->root = query->hRoot;
    pages->memory = memory;
    pages->address = address;
    pages->bytes = bytes;
    pages->next = host_pages;
    host_pages = pages;
    d->hMemory = memory;
    d->limit = bytes - 1;
    return 0;
}

/* The object goes away, the address range stays the ICD's until it unmaps it.
 * Give it private pages with the same contents, wherever it is still ours. */
static void forget_pages(uint32_t root, uint32_t memory)
{
    HostPages **link = &host_pages;
    while (*link && ((*link)->root != root || (memory && (*link)->memory != memory))) link = &(*link)->next;
    HostPages *p = *link;
    if (!p) return;
    *link = p->next;
    mach_vm_address_t copy = 0;
    if (!mach_vm_allocate(mach_task_self(), &copy, HOST_PIECE, VM_FLAGS_ANYWHERE)) {
        for (uint64_t i = 0; i < p->bytes / HOST_PIECE; ++i) {
            const uint64_t at = p->address + i * HOST_PIECE;
            uint64_t object, offset;
            if (!rk_object_at(at, HOST_PIECE, &object, &offset) || object != p->object[i]) continue;
            memcpy((void *)copy, (const void *)(uintptr_t)at, HOST_PIECE);
            mach_vm_address_t target = at;
            vm_prot_t now, most;
            (void)mach_vm_remap(mach_task_self(), &target, HOST_PIECE, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE,
                                mach_task_self(), copy, TRUE, &now, &most, VM_INHERIT_COPY);
        }
        (void)mach_vm_deallocate(mach_task_self(), copy, HOST_PIECE);
    }
    free(p);
    if (!memory) forget_pages(root, 0);
}

#include "ScanoutClient.inc"
#include "UvmClient.inc"

static int heap_info(LocalObject *obj, void *argument)
{
    const bool watch = watched.active;
    NVOS32_PARAMETERS query;
    if (load_data(&query, argument, sizeof(query))) return -LKL_EFAULT;
    printf("RK_NV_HEAP function=%u\n", query.function);
    if (query.function == NVOS32_FUNCTION_ALLOC_OS_DESCRIPTOR) {
        const int rc = query.ivcHeapNumber ? -LKL_EOPNOTSUPP : register_pages(obj, &query);
        return rc ? rc : store_data(argument, &query, sizeof(query));
    }
    if (query.function == NVOS32_FUNCTION_ALLOC_SIZE) {
        __typeof__(query.data.AllocSize) *a = &query.data.AllocSize;
        RKReserve reserve = {.va = query.hVASpace, .owner = a->owner, .handle = a->hMemory,
            .type = a->type, .flags = a->flags, .attr = a->attr, .format = a->format, .compression = a->comprCovg,
            .stride = a->partitionStride, .attr2 = a->attr2, .size = a->size, .alignment = a->alignment,
            .width = a->width, .height = a->height, .numa = a->numaNode};
        bool page = rk_control_page(&reserve);
        bool allowed = (page || rk_virtual_only(&reserve)) && query.hRoot && query.hObjectParent &&
                       !query.ivcHeapNumber && !a->address && !a->rangeBegin && !a->rangeEnd &&
                       !a->ctagOffset && !a->offset;
        printf("RK_NV_RESERVE type=%u flags=%u attr=%u attr2=%u bytes=%llu alignment=%llu va=%d "
               "range=%d fixed=%d admitted=%d\n", a->type, a->flags, a->attr, a->attr2, reserve.size,
               reserve.alignment, !!query.hVASpace, !!(a->rangeBegin || a->rangeEnd), !!a->offset, allowed);
        const bool wide = !allowed;
        if (wide) {
            reserve.offset = a->offset;
            reserve.limit = a->limit;
            reserve.begin = a->rangeBegin;
            reserve.end = a->rangeEnd;
            reserve.tags = a->ctagOffset;
            reserve.zcull = a->zcullCovg;
            if (!rk_heap_request(&reserve) || !query.hRoot || !query.hObjectParent || query.ivcHeapNumber)
                return -LKL_EOPNOTSUPP;
        }
        if (watch) rk_request_scanout(&reserve, watched.scanout_bytes);
        memcpy(service->stage, &reserve, sizeof(reserve));
        uint64_t out = 0;
        int rc = rk_call(service, wide ? RK_NV_HEAP_ALLOC : page ? RK_NV_ALLOC_PAGE : RK_NV_RESERVE_VA, obj->id,
                         ((uint64_t)query.hRoot << 32) | query.hObjectParent, 0, &out);
        printf("RK_NV_MEMORY page=%d status=%d rm_status=%u\n", page, rc, (unsigned)(out >> 32));
        if (rc) return rc;
        query.status = (NvU32)(out >> 32);
        if (!query.status) {
            memcpy(&reserve, service->stage, sizeof(reserve));
            a->hMemory = (NvHandle)out;
            if (watch) name_memory(query.hRoot, &reserve, (uint32_t)out);
            a->size = reserve.size;
            a->limit = reserve.limit;
            query.total = reserve.total;
            query.free = reserve.available;
            a->attr = reserve.attr;
            a->attr2 = reserve.attr2;
            a->format = reserve.format;
            a->comprCovg = reserve.compression;
            a->zcullCovg = reserve.zcull;
            a->partitionStride = reserve.stride;
            if (wide) {
                a->offset = reserve.offset;
                a->alignment = reserve.alignment;
                a->address = (NvP64)0;
            }
        }
        return store_data(argument, &query, sizeof(query));
    }
    if (query.function != NVOS32_FUNCTION_INFO || query.ivcHeapNumber || !query.hRoot ||
        !query.hObjectParent) return -LKL_EOPNOTSUPP;
    RKHeap form = {.va = query.hVASpace, .attr = query.data.Info.attr};
    memcpy(service->stage, &form, sizeof(form));
    uint64_t out = 0, target = ((uint64_t)query.hRoot << 32) | query.hObjectParent;
    int rc = rk_call(service, RK_NV_HEAP_INFO, obj->id, target, 0, &out);
    if (rc) return rc;
    query.status = (NvU32)out;
    if (!out) {
        memcpy(&form, service->stage, sizeof(form));
        query.total = form.total;
        query.free = form.available;
        query.data.Info.attr = form.attr;
        query.data.Info.size = form.size;
        query.data.Info.base = query.data.Info.offset = 0;
    }
    return store_data(argument, &query, sizeof(query));
}

/* The client's own NV2081_BINAPI objects. RM forwards every control sent to one of them to
 * the GSP firmware, whatever its number (binapiControl_IMPL, binary_api.c): the control
 * tables of root, device and subdevice say nothing about what the answer would be. */
enum { RK_BINAPI_MOST = 32 };
static struct { uint32_t root, name; } binapi_names[RK_BINAPI_MOST];
static pthread_mutex_t binapi_lock = PTHREAD_MUTEX_INITIALIZER;
/* name 0: every object of the root. made: this name is a BINAPI now, else it is not any more. */
static void binapi_note(uint32_t root, uint32_t name, bool made)
{
    pthread_mutex_lock(&binapi_lock);
    unsigned spare = RK_BINAPI_MOST;
    for (unsigned i = 0; i < RK_BINAPI_MOST; ++i) {
        if (binapi_names[i].root == root && (!name || binapi_names[i].name == name)) binapi_names[i].root = binapi_names[i].name = 0;
        if (!binapi_names[i].root && spare == RK_BINAPI_MOST) spare = i;
    }
    if (made && name && spare < RK_BINAPI_MOST) { binapi_names[spare].root = root; binapi_names[spare].name = name; }
    pthread_mutex_unlock(&binapi_lock);
}
static bool binapi_object(uint32_t root, uint32_t name)
{
    bool found = false;
    pthread_mutex_lock(&binapi_lock);
    for (unsigned i = 0; i < RK_BINAPI_MOST && !found; ++i) found = binapi_names[i].root == root && binapi_names[i].name == name;
    pthread_mutex_unlock(&binapi_lock);
    return found;
}

/* The client's own RM roots, by the names the owner gave them. */
enum { RK_ROOTS_MOST = 64 };
static uint32_t root_names[RK_ROOTS_MOST];
static void root_note(uint32_t name, bool made)
{
    pthread_mutex_lock(&binapi_lock);
    unsigned spare = RK_ROOTS_MOST;
    for (unsigned i = 0; i < RK_ROOTS_MOST; ++i) {
        if (root_names[i] == name) root_names[i] = 0;
        if (!root_names[i] && spare == RK_ROOTS_MOST) spare = i;
    }
    if (made && name && spare < RK_ROOTS_MOST) root_names[spare] = name;
    pthread_mutex_unlock(&binapi_lock);
}
static bool root_known(uint32_t name)
{
    bool found = false;
    pthread_mutex_lock(&binapi_lock);
    for (unsigned i = 0; name && i < RK_ROOTS_MOST && !found; ++i) found = root_names[i] == name;
    pthread_mutex_unlock(&binapi_lock);
    return found;
}

/* Whether RM could copy the record in. Its bytes stay here. */
static bool record_readable(const void *address, size_t bytes)
{
    unsigned char part[4096];
    for (size_t done = 0; done < bytes; done += sizeof(part)) {
        const size_t n = bytes - done < sizeof(part) ? bytes - done : sizeof(part);
        if (load_data(part, (const char *)address + done, n)) return false;
    }
    return true;
}

static int root_operation(LocalObject *obj, unsigned long request, void *argument)
{
    uint64_t out = 0;
    if (request == RK_NV_OPEN21 || request == RK_NV_OPEN64) {
        NVOS64_PARAMETERS root = {0};
        NVOS21_PARAMETERS v21 = {0};
        bool modern = request == RK_NV_OPEN64;
        if (modern) {
            if (load_data(&root, argument, sizeof(root))) return -LKL_EFAULT;
        } else {
            if (load_data(&v21, argument, sizeof(v21))) return -LKL_EFAULT;
            root.hRoot = v21.hRoot;
            root.hObjectParent = v21.hObjectParent;
            root.hObjectNew = v21.hObjectNew;
            root.hClass = v21.hClass;
            root.pAllocParms = v21.pAllocParms;
            root.paramsSize = v21.paramsSize;
        }
        uint32_t reserved = 1; /* the only field of this optional record */
        if (root.hClass == NV2081_BINAPI && root.pAllocParms && (!root.paramsSize || root.paramsSize == sizeof(reserved)) &&
            !load_data(&reserved, (const void *)(uintptr_t)root.pAllocParms, sizeof(reserved)) && !reserved) {
            root.pAllocParms = (NvP64)0;
            root.paramsSize = 0;
        }
        unsigned size = rk_object_size(root.hClass);
        bool caps = rk_bare_class(root.hClass) &&
                    !root.pAllocParms && !root.paramsSize;
        bool child = ((size && root.pAllocParms) || caps) && root.hRoot && root.hObjectParent &&
                     !root.pRightsRequested && !root.flags && (!root.paramsSize || root.paramsSize == size);
        const RKShape shape = rk_shape(root.hClass);
        if (shape.kind) {
            size = root.pAllocParms ? shape.size : 0;
            child = root.hRoot && root.hObjectParent && !root.pRightsRequested && !root.flags &&
                    (size || shape.optional) && (!root.paramsSize || root.paramsSize == size);
        }
        /* A context DMA through the generic allocation (libnvcuvid): RM makes the same object
         * as with NV_ESC_RM_ALLOC_CONTEXT_DMA2, so it takes that request and its checks
         * (the client's own memory and subdevice, make_context). The new name is the caller's. */
        if (root.hClass == NV01_CONTEXT_DMA && root.pAllocParms &&
            (!root.paramsSize || root.paramsSize == sizeof(NV_CONTEXT_DMA_ALLOCATION_PARAMS)) && /* NVOS21: 0 is the class's record */
            root.hRoot && root.hObjectParent && root.hObjectNew && !root.pRightsRequested && !root.flags) {
            NV_CONTEXT_DMA_ALLOCATION_PARAMS c;
            if (load_data(&c, (const void *)(uintptr_t)root.pAllocParms, sizeof(c))) return -LKL_EFAULT;
            RKContext op = {.alias = root.hObjectNew, .kind = NV01_CONTEXT_DMA, .flags = c.flags, .memory = c.hMemory,
                            .subdevice = c.hSubDevice, .offset = c.offset, .limit = c.limit};
            memcpy(service->stage, &op, sizeof(op));
            int rc = rk_call(service, RK_NV_CONTEXT, obj->id, ((uint64_t)root.hRoot << 32) | root.hRoot, 0, &out);
            printf("RK_NV_CONTEXT class=%u generic=1 parent_is_root=%d status=%d rm_status=%u\n", root.hClass,
                   root.hObjectParent == root.hRoot, rc, (unsigned)(out >> 32));
            if (rc) return rc;
            if (modern) {
                root.status = (NvU32)(out >> 32);
                return store_data(argument, &root, sizeof(root));
            }
            v21.status = (NvU32)(out >> 32);
            return store_data(argument, &v21, sizeof(v21));
        }
        const bool event = root.hClass == NV01_EVENT || root.hClass == NV01_EVENT_OS_EVENT;
        bool allowed = rk_plain_root(&root) || child;
        printf("RK_RM_ALLOC kind=%u bytes=%u flags=%u arguments=%d rights=%d root=%d parent=%d new=%d admitted=%d\n",
               root.hClass, root.paramsSize, root.flags, !!root.pAllocParms, !!root.pRightsRequested,
               !!root.hRoot, !!root.hObjectParent, !!root.hObjectNew, allowed);
        if (!allowed) return -LKL_EOPNOTSUPP;
        uint64_t metadata = root.hClass;
        if (child) {
            RKCreate object = {.kind = root.hClass, .alias = root.hObjectNew, .bytes = size,
                               .declared = root.paramsSize};
            if (size && load_data(&object.data, (const void *)(uintptr_t)root.pAllocParms, size))
                return -LKL_EFAULT;
            metadata = ((uint64_t)root.hRoot << 32) | root.hObjectParent;
            if (event) {
                LocalObject *file = *lookup(-1, (int)(uintptr_t)object.data.event.data);
                printf("RK_NV_EVENT class=%u index=%u file=%d\n", object.data.event.hClass, object.data.event.notifyIndex, file != NULL);
                if (!file) return -LKL_EBADF;
                object.data.event.data = (NvP64)(uintptr_t)file->id;
            }
            if (object.kind == NV01_DEVICE_0) {
                const NV0080_ALLOC_PARAMETERS *p = &object.data.device;
                printf("RK_NV_DEVICE flags=%u mode=%u share=%u targets=%d internal=%d\n", p->flags,
                       p->vaMode, !p->hClientShare ? 0u : p->hClientShare == root.hRoot ? 1u : 2u,
                       !!(p->hTargetClient || p->hTargetDevice), !!(p->vaStartInternal || p->vaLimitInternal));
            } else if (object.kind == FERMI_VASPACE_A) {
                const NV_VASPACE_ALLOCATION_PARAMETERS *p = &object.data.va;
                printf("RK_NV_VA flags=%u index=%u page=%u fixed=%d pasid=%d\n", p->flags, p->index,
                       p->bigPageSize, !!(p->vaBase || p->vaStartInternal || p->vaLimitInternal), !!p->pasid);
            }
            memcpy(service->stage, &object, sizeof(object));
        }
        int rc = rk_call(service, child ? RK_NV_ALLOC_CHILD : RK_NV_NEW_SESSION, obj->id, metadata,
                         modern ? sizeof(root) : sizeof(v21), &out);
        printf("RK_NV_OBJECT kind=%u status=%d rm_status=%u\n", root.hClass, rc, (unsigned)(out >> 32));
        if (rc) return rc;
        root.hObjectNew = (NvHandle)out;
        root.status = (NvU32)(out >> 32);
        if (child && !root.status) binapi_note(root.hRoot, root.hObjectNew, root.hClass == NV2081_BINAPI);
        if (!child && !root.status) root_note(root.hObjectNew, true);
        if (!root.status && root.hClass == NV01_MEMORY_VIRTUAL) {
            uintptr_t target = (uintptr_t)root.pAllocParms;
            size_t at = offsetof(NV_MEMORY_VIRTUAL_ALLOCATION_PARAMS, limit);
            if (target > UINTPTR_MAX - at || store_data((void *)(target + at), service->stage, sizeof(uint64_t)))
                return -LKL_EFAULT;
        }
        if (!root.status && root.hClass == FERMI_VASPACE_A && uvm_opened &&
            store_data((void *)(uintptr_t)root.pAllocParms, service->stage, sizeof(NV_VASPACE_ALLOCATION_PARAMETERS))) return -LKL_EFAULT;
        if (!root.status && shape.kind && size && !event &&
            store_data((void *)(uintptr_t)root.pAllocParms, service->stage, size)) return -LKL_EFAULT;
        if (!child) root.hClass = NV01_ROOT_CLIENT;
        if (modern) return store_data(argument, &root, sizeof(root));
        v21.hObjectNew = root.hObjectNew;
        v21.status = root.status;
        v21.hClass = root.hClass;
        return store_data(argument, &v21, sizeof(v21));
    }
    if (request == RK_NV_CLOSE) {
        NVOS00_PARAMETERS drop;
        if (load_data(&drop, argument, sizeof(drop))) return -LKL_EFAULT;
        if (!drop.hRoot || !drop.hObjectOld) return -LKL_EINVAL;
        bool child = drop.hRoot != drop.hObjectOld;
        if (!child && drop.hObjectParent && drop.hObjectParent != drop.hRoot) return -LKL_EINVAL;
        uint64_t key = child ? ((uint64_t)drop.hRoot << 32) | drop.hObjectOld : drop.hRoot;
        forget_pages(drop.hRoot, child ? drop.hObjectOld : 0);
        int rc = rk_call(service, child ? RK_NV_FREE_CHILD : RK_NV_END_SESSION, obj->id,
                         key, child ? drop.hObjectParent : !!drop.hObjectParent, &out);
        if (rc) printf("RK_NV_FREE_REFUSED child=%d parent=%d own_root=%d status=%d\n", child, !!drop.hObjectParent,
                       root_known(drop.hRoot), rc);
        if (rc) return rc;
        drop.status = (NvU32)out;
        if (!drop.status) binapi_note(drop.hRoot, child ? drop.hObjectOld : 0, false);
        if (!drop.status && !child) root_note(drop.hRoot, false);
        return store_data(argument, &drop, sizeof(drop));
    }
    NVOS54_PARAMETERS info;
    if (request != RK_NV_CONTROL) return -LKL_ENOTTY;
    if (load_data(&info, argument, sizeof(info))) return -LKL_EFAULT;
    if (info.cmd == NV0000_CTRL_CMD_CLIENT_GET_ADDR_SPACE_TYPE) {
        NV0000_CTRL_CLIENT_GET_ADDR_SPACE_TYPE_PARAMS type;
        if (info.flags || !info.hClient || info.hClient != info.hObject || info.paramsSize != sizeof(type) ||
            load_data(&type, (void *)(uintptr_t)info.params, sizeof(type))) return -LKL_EINVAL;
        int rc = rk_call(service, RK_NV_SPACE_TYPE, obj->id, ((uint64_t)info.hClient << 32) | type.hObject,
                         type.mapFlags, &out);
        printf("RK_NV_SPACE status=%d rm_status=%u type=%u\n", rc, (unsigned)(out >> 32), (unsigned)out);
        if (rc) return rc;
        info.status = (NvU32)(out >> 32);
        type.addrSpaceType = (NvU32)out;
        if (!info.status && store_data((void *)(uintptr_t)info.params, &type, sizeof(type))) return -LKL_EFAULT;
        return store_data(argument, &info, sizeof(info));
    }
    if (shares_memory(info.cmd)) {
        const int rc = share_memory(obj, &info);
        return rc ? rc : store_data(argument, &info, sizeof(info));
    }
    bool child = info.hClient != info.hObject;
    const unsigned ordered = child ? rk_order(info.cmd).size : 0;
    const bool bare = child && rk_bare_order(info.cmd);
    const unsigned size = ordered ? ordered : child ? rk_child_info_size(info.cmd) : rk_info_size(info.cmd);
    bool allowed = info.hClient && info.hObject && (info.params || bare) &&
                   !info.flags && (size || bare) && info.paramsSize == size && size <= RK_LENGTH;
    printf("RK_RM_QUERY command=%u bytes=%u flags=%u on_root=%d admitted=%d\n",
           info.cmd, info.paramsSize, info.flags, info.hClient == info.hObject, allowed);
    /* Every control of such an object goes to the firmware, whatever its number (binapi_object
     * above): only the ones the owner forwards have an answer. */
    const bool binapi = child && binapi_object(info.hClient, info.hObject);
    /* RM takes a record with its size, or neither. */
    const bool sound = info.hClient && info.hObject && !info.flags && !info.params == !info.paramsSize;
    if (!allowed && sound && rk_rm_wrong_size(info.cmd, info.paramsSize) && root_known(info.hClient)) {
        /* RM knows the control but not this record size: it says so in the status before it looks
         * at anything else (rk_rm_wrong_size). libnvcuvid goes on when RM says so. */
        info.status = NV_ERR_INVALID_ARGUMENT;
        printf("RK_RM_WRONG_SIZE command=%u bytes=%u\n", info.cmd, info.paramsSize);
        return store_data(argument, &info, sizeof(info));
    }
    if (!allowed && sound && !binapi && rk_rm_unknown(info.cmd) && info.paramsSize <= RK_LENGTH) {
        /* Neither RM's tables nor the firmware get this command (rk_rm_unknown): on a root, a device or
         * a subdevice RM's lookup fails and it answers NV_ERR_NOT_SUPPORTED. The owner gives that
         * answer if the object is one of those of this client, and refuses otherwise; the record
         * stays here. A command with bit 15 is the firmware's and never comes this way. */
        if (info.paramsSize && !record_readable((const void *)(uintptr_t)info.params, info.paramsSize)) return -LKL_EFAULT;
        const uint64_t which = child ? ((uint64_t)info.hClient << 32) | info.hObject : info.hClient;
        const int rc = rk_call(service, child ? RK_NV_QUERY_CHILD : RK_NV_QUERY, obj->id, which, info.cmd, &out);
        printf("RK_RM_UNKNOWN command=%u status=%d rm_status=%u\n", info.cmd, rc, (unsigned)out);
        if (rc) return rc;
        info.status = (NvU32)out;
        return store_data(argument, &info, sizeof(info));
    }
    if (!allowed) {
        if (binapi) printf("RK_RM_BINAPI command=%u bytes=%u\n", info.cmd, info.paramsSize);
        return -LKL_EOPNOTSUPP;
    }
    void *payload = (void *)(uintptr_t)info.params;
    void *name = NULL;
    RKRead form = rk_read_form(info.cmd);
    uint64_t list = 0;
    size_t tail = 0;
    if (child && form.stride) {
        unsigned char header[sizeof(NV2080_CTRL_GR_GET_INFO_PARAMS)];
        if (size > sizeof(header) || load_data(header, payload, size)) return -LKL_EFAULT;
        uint32_t count;
        memcpy(&count, header, sizeof(count));
        memcpy(&list, header + 8, sizeof(list));
        memset(header + 8, 0, sizeof(list));
        tail = rk_list_bytes(form, count);
        if (rk_counts_only(info.cmd, count)) list = tail = 0;
        else if (!tail || !list) return -LKL_EINVAL;
        memcpy(service->stage, header, size);
        if (tail && form.stride > 1 && load_data(service->stage + size, (void *)(uintptr_t)list, tail))
            return -LKL_EFAULT;
    } else if (info.cmd == NV0000_CTRL_CMD_GPU_GET_ID_INFO) {
        NV0000_CTRL_GPU_GET_ID_INFO_PARAMS local;
        if (load_data(&local, payload, sizeof(local))) return -LKL_EFAULT;
        name = (void *)(uintptr_t)local.szName;
        /* No client address goes to the owner, even transiently. */
        memcpy(service->stage, &local.gpuId, sizeof(local.gpuId));
        service->stage[sizeof(local.gpuId)] = name != NULL;
    } else if (ordered) {
        /* The owner refuses an order outside its narrow form. Refused here, such a record,
         * which may hold an address, does not leave this process at all. */
        unsigned char record[1024];
        if (size > sizeof(record)) return -LKL_EOPNOTSUPP;
        if (load_data(record, payload, size)) return -LKL_EFAULT;
        if (!rk_uvm_order(info.cmd, record)) {
            printf("RK_RM_ORDER_REFUSED command=%u\n", info.cmd);
            return -LKL_EACCES;
        }
        memcpy(service->stage, record, size);
    } else if (size && load_data(service->stage, payload, size)) return -LKL_EFAULT;
    uint64_t key = child ? ((uint64_t)info.hClient << 32) | info.hObject : info.hClient;
    int rc = rk_call(service, child ? RK_NV_QUERY_CHILD : RK_NV_QUERY, obj->id, key, info.cmd, &out);
    printf("RK_RM_STATUS command=%u status=%d rm_status=%u\n", info.cmd, rc, (unsigned)out);
    if (rc) return rc;
    info.status = (NvU32)out;
    if (!info.status && child && form.stride) {
        unsigned char header[sizeof(NV2080_CTRL_GR_GET_INFO_PARAMS)];
        memcpy(header, service->stage, size);
        memcpy(header + 8, &list, sizeof(list));
        if ((tail && store_data((void *)(uintptr_t)list, service->stage + size, tail)) ||
            store_data(payload, header, size)) return -LKL_EFAULT;
    } else if (!info.status && info.cmd == NV0000_CTRL_CMD_GPU_GET_ID_INFO) {
        NV0000_CTRL_GPU_GET_ID_INFO_PARAMS local;
        memcpy(&local, service->stage, sizeof(local));
        local.szName = (NvP64)(uintptr_t)name;
        if (name && store_data(name, service->stage + size, NV0000_CTRL_GPU_MAX_SZNAME)) return -LKL_EFAULT;
        if (store_data(payload, &local, sizeof(local))) return -LKL_EFAULT;
    } else if (!info.status && size && store_data(payload, service->stage, size)) return -LKL_EFAULT;
    return store_data(argument, &info, sizeof(info));
}

static int control_ioctl(int fd, unsigned long request, void *argument)
{
    LocalObject *obj = *lookup(-1, fd);
    int cuda;
    if (obj && cuda_ioctl(obj, request, argument, &cuda)) return cuda;
    if (obj && request == RK_NV_MAP) {
        nv_ioctl_nvos33_parameters_with_fd v;
        if (load_data(&v, argument, sizeof(v))) return -LKL_EFAULT;
        NVOS33_PARAMETERS *p = &v.params;
        LocalObject *map = *lookup(-1, v.fd);
        RKMap op = {.file = map ? map->id : 0, .object = p->hMemory,
                    /* Where the mmap goes and what stays after it is this process's affair. */
                    .flags = p->flags & ~(uint32_t)(DRF_SHIFTMASK(NVOS33_FLAGS_MAP_FIXED) | DRF_SHIFTMASK(NVOS33_FLAGS_RESERVE_ON_UNMAP))};
        mach_port_t reply = MACH_PORT_NULL;
        uint64_t out = 0;
        int rc = -LKL_EACCES;
        /* The owner decides from its own record of the object's class. */
        if (map && map != obj && !map->view && !p->offset && rk_view_bytes(p->length)) {
            do { arc4random_buf(&op.nonce, sizeof(op.nonce)); } while (!op.nonce);
            if (!rk_view_request(service->grants, op.nonce, &reply)) {
                memcpy(service->stage, &op, sizeof(op));
                rc = rk_call(service, RK_NV_LEND_REGISTERS, obj->id,
                             ((uint64_t)p->hClient << 32) | p->hDevice, p->length, &out);
            }
        }
        const uint64_t bytes = rk_view_bytes(p->length);
        void *view = NULL;
        if (!rc && !(out >> 32)) {
            memcpy(&op, service->stage, sizeof(op));
            if (rk_view_receive(&reply, op.nonce, bytes, op.writable, &view)) rc = -LKL_EIO;
        }
        if (reply) (void)mach_port_mod_refs(mach_task_self(), reply, MACH_PORT_RIGHT_RECEIVE, -1);
        printf("RK_NV_MAPPED bytes=%llu flags=%u status=%d rm_status=%u client_mapping=%d\n",
               (unsigned long long)p->length, p->flags, rc, (unsigned)(out >> 32), view != NULL);
        if (rc) return rc;
        p->status = (NvU32)(out >> 32);
        if (!p->status) {
            p->pLinearAddress = (NvP64)(uintptr_t)(uint32_t)out;
            map->view = view;
            map->view_bytes = bytes;
            map->view_writable = op.writable;
        }
        return store_data(argument, &v, sizeof(v));
    }
    if (obj && request == RK_NV_MOVE_VIEW) {
        NVOS56_PARAMETERS v;
        if (load_data(&v, argument, sizeof(v))) return -LKL_EFAULT;
        const uint64_t name = (uint64_t)(uintptr_t)v.pOldCpuAddress;
        LocalView *moved = calloc(1, sizeof(*moved));
        if (!moved) return -LKL_ENOMEM;
        uint64_t out = 0;
        memcpy(service->stage, &v.hMemory, sizeof(v.hMemory));
        int rc = name && name <= UINT32_MAX ? rk_call(service, RK_NV_RENAME_VIEW, obj->id,
            ((uint64_t)v.hClient << 32) | v.hDevice, name, &out) : -LKL_EINVAL;
        printf("RK_NV_MOVED status=%d rm_status=%u\n", rc, (unsigned)out);
        if (rc || out) free(moved);
        else {
            *moved = (LocalView){(uint64_t)(uintptr_t)v.pNewCpuAddress, (uint32_t)name, v.hMemory, views};
            views = moved;
        }
        if (rc) return rc;
        v.status = (NvU32)out;
        return store_data(argument, &v, sizeof(v));
    }
    if (obj && (request == RK_NV_BIND_DMA || request == RK_NV_UNBIND_DMA)) {
        const bool remove = request == RK_NV_UNBIND_DMA;
        NVOS46_PARAMETERS on = {0};
        NVOS47_PARAMETERS off = {0};
        if (remove ? load_data(&off, argument, sizeof(off)) : load_data(&on, argument, sizeof(on))) return -LKL_EFAULT;
        RKBind op = remove ? (RKBind){.dma = off.hDma, .memory = off.hMemory, .flags = off.flags, .length = off.size,
                                      .address = off.dmaOffset} :
                    (RKBind){.dma = on.hDma, .memory = on.hMemory, .flags = on.flags, .flags2 = on.flags2,
                             .kind = on.kindOverride, .offset = on.offset, .length = on.length, .address = on.dmaOffset};
        memcpy(service->stage, &op, sizeof(op));
        uint64_t out = 0;
        int rc = rk_call(service, remove ? RK_NV_UNBIND : RK_NV_BIND, obj->id, remove ?
                         ((uint64_t)off.hClient << 32) | off.hDevice : ((uint64_t)on.hClient << 32) | on.hDevice, 0, &out);
        if (rc || out) printf("RK_NV_BOUND remove=%d status=%d rm_status=%u\n", remove, rc, (unsigned)out);
        if (rc) return rc;
        memcpy(&op, service->stage, sizeof(op));
        if (remove) {
            off.status = (NvU32)out;
            return store_data(argument, &off, sizeof(off));
        }
        on.status = (NvU32)out;
        if (!out) { on.dmaOffset = op.address; on.length = op.length; }
        return store_data(argument, &on, sizeof(on));
    }
    if (obj && request == RK_NV_CONTEXT_DMA) {
        NVOS39_PARAMETERS v;
        if (load_data(&v, argument, sizeof(v))) return -LKL_EFAULT;
        RKContext op = {.alias = v.hObjectNew, .kind = v.hClass, .flags = v.flags, .selector = v.selector,
                        .memory = v.hMemory, .subdevice = v.hSubDevice, .offset = v.offset, .limit = v.limit};
        memcpy(service->stage, &op, sizeof(op));
        uint64_t out = 0;
        int rc = rk_call(service, RK_NV_CONTEXT, obj->id, ((uint64_t)v.hObjectParent << 32) | v.hObjectParent, 0, &out);
        printf("RK_NV_CONTEXT class=%u status=%d rm_status=%u\n", v.hClass, rc, (unsigned)(out >> 32));
        if (rc) return rc;
        v.status = (NvU32)(out >> 32);
        if (!v.status) v.hObjectNew = (NvHandle)out;
        return store_data(argument, &v, sizeof(v));
    }
    if (obj && (request == RK_NV_EVENT_ON || request == RK_NV_EVENT_OFF)) {
        nv_ioctl_alloc_os_event_t v; /* both records have this layout */
        if (load_data(&v, argument, sizeof(v))) return -LKL_EFAULT;
        LocalObject *file = *lookup(-1, (int)v.fd);
        uint64_t out = 0, id = file ? file->id : 0;
        if (request == RK_NV_EVENT_ON) {
            int ready = need_events();
            if (ready) return ready;
        }
        memcpy(service->stage, &id, sizeof(id));
        int rc = file ? rk_call(service, RK_NV_EVENT_FILE, obj->id, ((uint64_t)v.hClient << 32) | v.hDevice,
                                request == RK_NV_EVENT_OFF, &out) : -LKL_EBADF;
        printf("RK_NV_EVENT_FD off=%d status=%d rm_status=%u\n", request == RK_NV_EVENT_OFF, rc, (unsigned)out);
        if (rc) return rc;
        if (request == RK_NV_EVENT_ON && out >> 32) {
            file->slot = (uint32_t)(out >> 32) % RK_EVENT_FILES;
            file->seen = atomic_load(&events->pending[file->slot]);
        }
        v.Status = (NvU32)out;
        return store_data(argument, &v, sizeof(v));
    }
    if (obj && request == RK_NV_UNMAP) {
        NVOS34_PARAMETERS v;
        if (load_data(&v, argument, sizeof(v))) return -LKL_EFAULT;
        uint64_t out = 0, name = (uint64_t)(uintptr_t)v.pLinearAddress;
        for (LocalView **cur = &views; *cur; cur = &(*cur)->next) {
            LocalView *seen = *cur;
            if (seen->address != name || seen->memory != v.hMemory) continue;
            name = seen->name;
            *cur = seen->next;
            free(seen);
            break;
        }
        int rc = name && name <= UINT32_MAX ? rk_call(service, RK_NV_RETURN_REGISTERS, obj->id,
            ((uint64_t)v.hClient << 32) | v.hMemory, name, &out) : -LKL_EINVAL;
        printf("RK_NV_UNMAPPED status=%d rm_status=%u\n", rc, (unsigned)out);
        if (rc) return rc;
        v.status = (NvU32)out;
        return store_data(argument, &v, sizeof(v));
    }
    if (obj && request == RK_NV_SYSTEM) {
        nv_ioctl_nvos02_parameters_with_fd v;
        if (load_data(&v, argument, sizeof(v))) return -LKL_EFAULT;
        NVOS02_PARAMETERS *p = &v.params;
        LocalObject *mapping = v.fd >= 0 ? *lookup(-1, v.fd) : NULL;
        bool limits = p->hClass == NV01_MEMORY_LOCAL_PRIVILEGED || p->hClass == NV01_MEMORY_LOCAL_USER;
        RKSystem op = {.mapping_file = mapping ? mapping->id : 0, .bytes = limits ? 0 : p->limit + 1,
                       .alias = p->hObjectNew, .flags = p->flags, .kind = p->hClass};
        const bool wants = p->hClass == NV01_MEMORY_SYSTEM && mapping && !mapping->view && mapping != obj &&
                           rk_sysmem_view(p->flags, p->limit);
        mach_port_t reply = MACH_PORT_NULL;
        /* The two legacy ALLOC_NONE handlers assign *pLimit without
         * reading it. The caller may reuse the prior output. Discard
         * that field locally, always sending zero requested bytes. */
        bool allowed = wants || (!p->pMemory && ((limits && v.fd < 0 && rk_extent_only(&op)) ||
                       (p->hClass == NV01_MEMORY_SYSTEM && (v.fd == -1 || mapping) &&
                        rk_sysmem_policy(p->flags, p->limit))));
        printf("RK_NV_SYSTEM kind=%u flags=%u bytes=%llu pointer=%d mapping=%d admitted=%d\n",
               p->hClass, p->flags, op.bytes, !!p->pMemory, v.fd >= 0, allowed);
        if (!allowed) return -LKL_EOPNOTSUPP;
        if (wants) {
            do { arc4random_buf(&op.nonce, sizeof(op.nonce)); } while (!op.nonce);
            if (rk_view_request(service->grants, op.nonce, &reply)) return -LKL_EIO;
        }
        memcpy(service->stage, &op, sizeof(op));
        uint64_t out = 0;
        int rc = rk_call(service, RK_NV_SYSTEM_ALLOC, obj->id, ((uint64_t)p->hRoot << 32) | p->hObjectParent,
                         0, &out);
        void *view = NULL;
        if (wants && !rc && !(out >> 32)) {
            RKSystem got;
            memcpy(&got, service->stage, sizeof(got));
            const uint64_t bytes = rk_view_bytes(got.bytes);
            if (!got.view || rk_view_receive(&reply, op.nonce, bytes, true, &view)) rc = -LKL_EIO;
            else {
                mapping->view = view;
                mapping->view_bytes = bytes;
                mapping->view_writable = true;
                p->pMemory = (NvP64)(uintptr_t)got.view;
            }
        }
        if (reply) (void)mach_port_mod_refs(mach_task_self(), reply, MACH_PORT_RIGHT_RECEIVE, -1);
        printf("RK_NV_SYSTEM_RESULT status=%d rm_status=%u client_mapping=%d\n", rc, (unsigned)(out >> 32), view != NULL);
        if (rc) return rc;
        /* NVOS02 takes the object name by value. For an anonymous
         * request only the parent will retire the owner-private name. */
        p->status = out >> 32;
        if (!p->status) {
            memcpy(&op, service->stage, sizeof(op));
            if (!op.bytes || (!limits && op.bytes > (wants ? RK_SYSMEM_VIEW_MOST : 65536))) return -LKL_EIO;
            p->limit = op.bytes - 1;
            p->flags = op.flags;
        }
        return store_data(argument, &v, sizeof(v));
    }
    if (obj && request == RK_NV_ATTACH) {
        NV0000_CTRL_GPU_GET_ATTACHED_IDS_PARAMS ids;
        if (load_data(&ids, argument, sizeof(ids))) return -LKL_EFAULT;
        memcpy(service->stage, &ids, sizeof(ids));
        int rc = rk_call(service, RK_NV_ATTACH_FD, obj->id, 0, 0, NULL);
        printf("RK_NV_ATTACH status=%d\n", rc);
        return rc;
    }
    if (obj && request == RK_NV_DUP) {
        NVOS55_PARAMETERS dup;
        if (load_data(&dup, argument, sizeof(dup))) return -LKL_EFAULT;
        RKDup form = {dup.hClientSrc, dup.hObjectSrc, dup.hObject, dup.flags};
        memcpy(service->stage, &form, sizeof(form));
        uint64_t out = 0;
        int rc = rk_call(service, RK_NV_DUP_OBJECT, obj->id,
                         ((uint64_t)dup.hClient << 32) | dup.hParent, 0, &out);
        printf("RK_NV_DUPLICATE flags=%u same_root=%d status=%d rm_status=%u\n",
               dup.flags, dup.hClientSrc == dup.hClient, rc, (unsigned)(out >> 32));
        if (rc) return rc;
        dup.status = (NvU32)(out >> 32);
        dup.hObject = (NvHandle)out;
        return store_data(argument, &dup, sizeof(dup));
    }
    if (obj && request == RK_NV_HEAP) return heap_info(obj, argument);
    if (obj && request == RK_NV_REGISTER) {
        nv_ioctl_register_fd_t arg;
        if (load_data(&arg, argument, sizeof(arg))) return -LKL_EFAULT;
        LocalObject *ctl = *lookup(-1, arg.ctl_fd);
        if (!ctl || ctl == obj) return -LKL_EBADF;
        int rc = rk_call(service, RK_NV_LINK_FD, obj->id, ctl->id, 0, NULL);
        if (!rc) obj->control = ctl->id;
        return rc;
    }
    if (obj && (request == RK_NV_GET_NUMA || request == RK_NV_OPEN_DONE)) {
        bool numa = request == RK_NV_GET_NUMA;
        int rc = rk_call(service, numa ? RK_NV_NUMA : RK_NV_WAIT_OPEN, obj->id, 0, 0, NULL);
        return rc ? rc : store_data(argument, service->stage, numa ? sizeof(nv_ioctl_numa_info_t) :
                                    sizeof(nv_ioctl_wait_open_complete_t));
    }
    if (obj && request == RK_NV_SHARE) {
        /* A share policy for one of the client's own objects (rk_share_policy): RM's answer, in the
         * record's status. */
        NVOS57_PARAMETERS v;
        if (load_data(&v, argument, sizeof(v))) return -LKL_EFAULT;
        RKUvmShare policy = {.target = v.sharePolicy.target, .type = v.sharePolicy.type, .action = v.sharePolicy.action};
        memcpy(&policy.mask, &v.sharePolicy.accessMask, sizeof(policy.mask));
        memcpy(service->stage, &policy, sizeof(policy));
        uint64_t out = 0;
        const int rc = v.hClient && v.hObject ? rk_call(service, RK_UVM_SHARE, obj->id, v.hClient, v.hObject, &out) : -LKL_EINVAL;
        printf("RK_NV_SHARE type=%u action=%u rights=%u target=%u on_root=%d status=%d rm_status=%u\n", policy.type, policy.action, policy.mask,
               !policy.target ? 0u : policy.target == v.hClient ? 1u : 2u, v.hObject == v.hClient, rc, (unsigned)out);
        if (rc) return rc;
        v.status = (NvU32)out;
        return store_data(argument, &v, sizeof(v));
    }
    if (obj && request == RK_NV_SYS_PARAMS) {
        /* The size of a memory block for the driver, which keeps one for all processes as on Linux
         * (block_size() in NVUvm.inc). The libraries read it from a file this kernel does not have,
         * so on a card they do not ask. The answer is the driver's. */
        nv_ioctl_sys_params_t v;
        if (load_data(&v, argument, sizeof(v))) return -LKL_EFAULT;
        memcpy(service->stage, &v.memblock_size, sizeof(v.memblock_size));
        const int rc = rk_call(service, RK_UVM_BLOCK_SIZE, obj->id, 0, 0, NULL);
        printf("RK_NV_SYS_PARAMS status=%d\n", rc);
        return rc;
    }
    if (obj && (request == RK_NV_OPEN21 || request == RK_NV_OPEN64 || request == RK_NV_CLOSE ||
                request == RK_NV_CONTROL)) return root_operation(obj, request, argument);
    unsigned long bytes = (request >> 16) & 16383;
    if (obj && bytes && request == rk_nv_cards_request(bytes)) {
        int rc = rk_call(service, RK_NV_CARDS, obj->id, 0, bytes, NULL);
        printf("RK_NV_CARDS bytes=%lu status=%d\n", bytes, rc);
        return rc ? rc : store_data(argument, service->stage, bytes);
    }
    if (!obj || request != RK_CHECK_VERSION) {
        if (refused < 32) printf("RK_REFUSED_IOCTL type=%lu nr=%lu bytes=%lu direction=%lu\n",
                             (request >> 8) & 255, request & 255, (request >> 16) & 16383, request >> 30);
        return -LKL_ENOTTY;
    }
    size_t size = sizeof(nv_ioctl_rm_api_version_t);
    if (load_data(service->stage, argument, size)) return -LKL_EFAULT;
    ++versions;
    int status = rk_call(service, RK_NV_VERSION, obj->id, 0, size, NULL);
    printf("RK_NV_VERSION status=%d\n", status);
    if (store_data(argument, service->stage, size)) return -LKL_EFAULT;
    return status;
}

/* A device file maps only the range already lent for it, once. The caller has
 * checked that a fixed address is inside memory these libraries hold. Any other
 * file mapping is still refused. */
bool rk_elf_mmap(void *address, int fd, size_t bytes, int prot, int flags, int64_t offset, void **out)
{
    const bool fixed = flags & 0x10;
    bool ok = false;
    pthread_mutex_lock(&lock);
    LocalObject *obj = service && getpid() == service->pid ? *lookup(-1, fd) : NULL;
    if (obj && obj->amd == AMD_RENDER) {
        ok = amd_mmap(obj, address, bytes, prot, flags, offset, out);
        pthread_mutex_unlock(&lock);
        return ok;
    }
    if (obj && obj->view && rk_view_bytes(bytes) == obj->view_bytes && !offset && (flags & 15) == 1 /* MAP_SHARED */ &&
        !(flags & 0x20) && prot && !(prot & ~3) && (!(prot & 2) || obj->view_writable) &&
        !mprotect(obj->view, obj->view_bytes, prot)) {
        const uint64_t held = (bytes + HOST_PIECE - 1) & ~(uint64_t)(HOST_PIECE - 1);
        ok = !fixed || put_in_place(obj->view, (uintptr_t)address, held);
        *out = fixed ? address : obj->view;
        if (fixed) (void)rk_view_drop(obj->view, obj->view_bytes);
        obj->view = NULL;
    } else if (obj && fixed && prot == 3 && (flags & 15) == 1) {
        /* A semaphore pool, or else managed memory (ManagedClient.inc). */
        ok = uvm_place(address, bytes, offset) || managed_place(obj, address, bytes, offset);
        *out = address;
    }
    const bool waiting = obj && obj->view;
    pthread_mutex_unlock(&lock);
    if (ok) printf("RK_NV_VIEW bytes=%zu prot=%d\n", bytes, prot);
    else printf("RK_NV_VIEW_REFUSED bytes=%zu prot=%d flags=%d offset=%d waiting=%d\n", bytes, prot, flags,
                offset != 0, waiting);
    return ok;
}

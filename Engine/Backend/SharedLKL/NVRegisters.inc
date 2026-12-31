/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only */
#include "ExportReserve.h"
#include <lkl/linux/mman.h>
#include <mach/mach_vm.h>

/* RM takes a device or one of its subdevices here. */
static bool same_device(const RmChild *device, const RmChild *object)
{
    return (device->kind == NV01_DEVICE_0 || device->kind == NV20_SUBDEVICE_0) &&
           (device->alias == object->parent || device->kind == NV01_DEVICE_0 || device->parent == object->parent);
}

/* Keep one owner alias of the range RM selected. LKL's temporary VMA goes
 * away before the baseline is read, so it never looks like a client. */
static int adopt_registers(RKRegisters *r, long vma, uint64_t bytes)
{
    uint64_t object, offset;
    if (!rk_object_at((uint64_t)vma, bytes, &object, &offset)) return -LKL_EIO;
    if (r->alias) return object == r->range.object && offset == r->object_offset ? 0 : -LKL_EACCES;
    mach_vm_address_t view = 0;
    vm_prot_t current = 0, maximum = 0;
    if (mach_vm_remap(mach_task_self(), &view, bytes, 0, VM_FLAGS_ANYWHERE, mach_task_self(), (uint64_t)vma,
                      FALSE, &current, &maximum, VM_INHERIT_NONE)) return -LKL_ENOMEM;
    r->alias = (void *)(uintptr_t)view;
    r->object_offset = offset;
    r->range.object = object;
    return 0;
}

/* RM has validated this mapping and left it on the file. Take the owner's view
 * only long enough to find the memory, then lend exactly that. */
/* Every page of the largest system-memory view fits in one grant, even scattered. */
_Static_assert(RK_SYSMEM_VIEW_MOST / 65536 <= RK_RUNS, "view runs");
static int lend_run(Session *s, RmChild *object, File *map, uint64_t nonce, uint64_t length, bool writable)
{
    const uint64_t bytes = rk_view_bytes(length);
    const bool common = object->kind == RM_USER_SHARED_DATA;
    int rc = 0;
    /* Linux pages of one buffer can lie anywhere in the reserve. Let Linux
     * resolve them, and take the addresses without mapping the pages here. */
    RKRun runs[RK_RUNS];
    RKCapture seen = {.runs = runs, .most = RK_RUNS};
    const bool capture = s->worker->reserve;
    if (!capture || s->sealed) return -LKL_EACCES;
    rk_export_capture(&seen);
    long vma = lkl_sys_mmap_pgoff(0, bytes, writable ? LKL_PROT_READ | LKL_PROT_WRITE : LKL_PROT_READ,
                                  LKL_MAP_SHARED | LKL_MAP_POPULATE, map->fd, 0);
    if (vma < 0 && vma >= -4095) rc = (int)vma;
    if (vma > 0 && lkl_sys_munmap(vma, bytes)) rc = -LKL_EIO;
    rk_export_capture(NULL);
    unsigned count = seen.count;
    bool reserve = !rc && !common;
    uint64_t total = 0;
    for (unsigned i = 0; i < count; ++i) {
        total += runs[i].bytes;
        for (uint64_t at = 0; !common && at < runs[i].bytes; at += 65536)
            if (!rk_export_contains(runs[i].address + at, 65536)) reserve = false;
    }
    if (!rc && (seen.failed || total != bytes)) rc = seen.failed ? -LKL_E2BIG : -LKL_EIO;
    if (!rc && !reserve && !common) rc = -LKL_EACCES;
    /* The page offset is all the client may learn of RM's address. */
    if (!rc && (object->linear & 4095)) rc = -LKL_EACCES;
    if (!rc && rk_runs_lend(runs, count, s->worker->grants, &s->worker->peer, nonce, writable)) rc = -LKL_EACCES;
    fprintf(stderr, "RK_MEMORY_LENT kind=%u bytes=%llu writable=%d reserve=%d runs=%u offset=%llu status=%d\n",
            object->kind, bytes, writable, reserve, count, object->linear & 65535, rc);
    if (rc) return rc;
    ++s->worker->shared_views;
    do { object->view = (arc4random() & ~65535u); } while (!object->view);
    object->view |= (uint32_t)(object->linear & 65535);
    return 0;
}

/* One run of system memory. RM_USER_SHARED_DATA is RM's own page, read by
 * every client for as long as the GPU is up, so nobody gets it writable.
 * Any other page has to come from the exportable reserve. */
static int lend_memory(Session *s, File *file, RmClient *root, RmChild *device, RmChild *object, File *map,
                       RKMap op, uint64_t length, Reply *out)
{
    const bool writable = object->kind != RM_USER_SHARED_DATA && (op.flags & 3) != NVOS33_FLAGS_ACCESS_READ_ONLY;
    nv_ioctl_nvos33_parameters_with_fd request = {
        .params = {.hClient = root->handle, .hDevice = device->handle, .hMemory = object->handle,
                   .length = length, .flags = op.flags},
        .fd = map->fd,
    };
    int rc = (int)lkl_sys_ioctl(file->fd, RK_NV_MAP, (uintptr_t)&request);
    out->token = (uint64_t)request.params.status << 32;
    if (rc || request.params.status) return rc;
    object->linear = (uint64_t)(uintptr_t)request.params.pLinearAddress;
    object->view_device = device->handle;
    rc = lend_run(s, object, map, op.nonce, length, writable);
    if (rc) {
        NVOS34_PARAMETERS undo = {.hClient = root->handle, .hDevice = device->handle, .hMemory = object->handle,
                                  .pLinearAddress = (NvP64)(uintptr_t)object->linear};
        (void)lkl_sys_ioctl(file->fd, RK_NV_UNMAP, (uintptr_t)&undo);
        return rc;
    }
    op.writable = writable;
    memcpy(s->worker->stage, &op, sizeof(op));
    out->token |= object->view;
    return 0;
}

static int lend_registers(Session *s, File *file, RmClient *root, RmChild *device, uint64_t bytes, Reply *out)
{
    RKRegisters *shared = s->worker->registers;
    RKMap op;
    memcpy(&op, s->worker->stage, sizeof(op));
    RmChild *object = object_for(root, op.object);
    File *map = *find(s, op.file);
    if (object && map && op.nonce && map != file && map->node == CONTROL && !map->roots && !object->view &&
        object->domain == device->domain && rk_memory_map(object->kind, bytes, op.flags) &&
        same_device(device, object))
        return lend_memory(s, file, root, device, object, map, op, bytes, out);
    if (object && map && op.nonce && map->node == GPU && !object->view && object->kind == RK_VRAM_OBJECT &&
        object->domain == device->domain && same_device(device, object) &&
        !(op.flags & ~(3u | (3u << 15))) && ((op.flags >> 15) & 3) <= NVOS33_FLAGS_MAPPING_DIRECT)
        return lend_window(s, root, object, op, bytes, out);
    /* find() only sees this client's files. As on Linux the device file does
     * not need REGISTER_FD, but one tied to another control file is refused. */
    const int refused = !shared || !op.nonce ? 1 : !object ? 2 : !map || map->node != GPU ? 3 :
        map->linked && map->control != file->id ? 4 : !rk_register_map(object->kind, 0, bytes, op.flags) ? 5 :
        object->domain != device->domain ? 6 :
        !same_device(device, object) ? 7 : object->view ? 8 : 0;
    if (refused) {
        fprintf(stderr, "RK_REGISTERS_DENIED reason=%d kind=%u device=%u\n", refused,
                object ? object->kind : 0, device->kind);
        return -LKL_EACCES;
    }
    const unsigned access = op.flags & 3;
    const int protection = access == NVOS33_FLAGS_ACCESS_READ_ONLY ? LKL_PROT_READ :
        access == NVOS33_FLAGS_ACCESS_WRITE_ONLY ? LKL_PROT_WRITE : LKL_PROT_READ | LKL_PROT_WRITE;
    nv_ioctl_nvos33_parameters_with_fd request = {
        .params = {.hClient = root->handle, .hDevice = device->handle, .hMemory = object->handle,
                   .length = bytes, .flags = op.flags},
        .fd = map->fd,
    };
    mach_port_t reply;
    if (rk_request_take(s->worker->grants, &s->worker->peer, op.nonce, &reply)) return -LKL_EACCES;
    int rc = (int)lkl_sys_ioctl(file->fd, RK_NV_MAP, (uintptr_t)&request);
    out->token = (uint64_t)request.params.status << 32;
    if (rc || request.params.status) { rk_request_refuse(&reply); return rc; }
    /* Under the lock from here: another program's own temporary view of the same registers,
     * coming while the first one counts the references, would be in only one of the two sums. */
    pthread_mutex_lock(&shared->lock);
    long vma = lkl_sys_mmap_pgoff(0, bytes, protection, LKL_MAP_SHARED | LKL_MAP_POPULATE, map->fd, 0);
    if (vma < 0 && vma >= -4095) rc = (int)vma;
    bool first = !shared->alias;
    if (!rc) rc = adopt_registers(shared, vma, bytes);
    if (vma > 0 && lkl_sys_munmap(vma, bytes) && !rc) rc = -LKL_EIO;
    if (!rc && first) {
        const uint64_t expected = shared->range.object;
        rc = rk_range_open(&shared->range, shared->alias, bytes);
        shared->range.common = true;
        if (!rc && !rk_outside_references(shared->alias, expected, &shared->constant)) rc = EIO;
        fprintf(stderr, "RK_REGISTERS_OPEN status=%d same=%d baseline=%u\n", rc,
                shared->range.object == expected, shared->range.baseline);
        if (rc || shared->range.object != expected) {
            /* Without the number of the start nothing could be proved at the end. The next program tries again. */
            (void)mach_vm_deallocate(mach_task_self(), (uintptr_t)shared->alias, bytes);
            shared->alias = NULL;
            shared->range = (RKRange){0};
            rc = -LKL_EIO;
        }
    }
    if (!rc) {
        int status = rk_range_answer(&shared->range, &reply, op.nonce, access != NVOS33_FLAGS_ACCESS_READ_ONLY);
        fprintf(stderr, "RK_REGISTERS_LENT bytes=%llu writable=%d status=%d baseline=%u references=%u outstanding=%u\n",
                bytes, access != NVOS33_FLAGS_ACCESS_READ_ONLY, status, shared->range.baseline,
                rk_range_references(&shared->range), shared->range.outstanding);
        if (status) rc = -LKL_EACCES;
        else ++s->worker->lent;
    }
    pthread_mutex_unlock(&shared->lock);
    rk_request_refuse(&reply);
    object->linear = (uint64_t)(uintptr_t)request.params.pLinearAddress;
    object->view_device = device->handle;
    if (!rc && (object->linear & (bytes - 1))) rc = -LKL_EOPNOTSUPP;
    if (rc) {
        NVOS34_PARAMETERS undo = {.hClient = root->handle, .hDevice = device->handle, .hMemory = object->handle,
                                  .pLinearAddress = (NvP64)(uintptr_t)object->linear};
        (void)lkl_sys_ioctl(file->fd, RK_NV_UNMAP, (uintptr_t)&undo);
        return rc;
    }
    /* RM answers with the bus address. The client only needs its offset in the
     * page, zero here, and adds it to the mmap result. Give it a name with the
     * same low bits, never the address. */
    do { object->view = arc4random() & ~(uint32_t)(bytes - 1); } while (!object->view);
    op.writable = access != NVOS33_FLAGS_ACCESS_READ_ONLY;
    memcpy(s->worker->stage, &op, sizeof(op));
    out->token |= object->view;
    return 0;
}

/* Ends RM's record. The Darwin loan stays outstanding until the process is
 * gone, whatever the client claims about its own address space. */
static int return_registers(Session *s, File *file, RmClient *root, RmChild *object, uint32_t view, Reply *out)
{
    (void)s;
    if (!object->view || object->view != view) return -LKL_EACCES;
    if (object->custody) {
        /* RM's mapping belongs to the owner and stays until no view can be left. */
        object->view = 0;
        hold_window(s, object->custody, RK_HELD_IDLE);
        out->token = 0;
        return 0;
    }
    NVOS34_PARAMETERS op = {.hClient = root->handle, .hDevice = object->view_device, .hMemory = object->handle,
                            .pLinearAddress = (NvP64)(uintptr_t)object->linear};
    int rc = (int)lkl_sys_ioctl(file->fd, RK_NV_UNMAP, (uintptr_t)&op);
    out->token = op.status;
    if (!rc && !op.status) object->view = 0;
    return rc;
}

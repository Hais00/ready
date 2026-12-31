/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * The owner's service with its real request code, over a Linux kernel and an NVIDIA
 * resource manager that exist only here. No LKL, no PCI, no GPU, so it runs under the
 * sanitizers. What it keeps from the real one is the danger: a window of the video
 * memory BAR serves the next buffer the moment RM hears that it is free, and the
 * lowest free one first. Every BAR is one VM object, as on the card. */
#include "Control.h"
#include "ExportReserve.h"
#include "Join.h"
#include "NVSession.h"
#include "Service.h"
#include "service_sim.h"
#include "ready_host_format.h"
#include <lkl.h>
#include <lkl/linux/fcntl.h>
#include <mach/mach_vm.h>
#include <signal.h>

enum { FILES = 4096, OBJECTS = 8192, WINDOWS = 2048, PAGE = 65536, BAR = 32 << 20, VIDEO = 48 << 20 };
typedef struct { bool used; unsigned node; uint64_t at, bytes; char *bar; } SimFile;
typedef struct { NvHandle root, handle; unsigned kind; int memory; } SimObject;
typedef struct { bool used; NvHandle root, memory; uint64_t at, bytes; } SimWindow;
typedef struct { uint64_t bytes; unsigned references; bool video; char *content; } SimMemory;

static pthread_mutex_t rm = PTHREAD_MUTEX_INITIALIZER;
static SimFile files[FILES];
static SimObject objects[OBJECTS];
static SimWindow windows[WINDOWS];
static SimMemory memories[OBJECTS];
static bool taken[BAR / PAGE];
static uint64_t video, video_peak, machine;
static char *bar0, *bar1;
static NvHandle handles = 0x1000;
static unsigned reused, unmap_failures;
static _Atomic int tasks = 100;
static _Thread_local int task, user;

static int file_new(unsigned node)
{
    for (int i = 3; i < FILES; ++i) if (!files[i].used) { files[i] = (SimFile){.used = true, .node = node}; return i; }
    return -LKL_EMFILE;
}

static SimObject *object(NvHandle root, NvHandle handle)
{
    for (unsigned i = 0; handle && i < OBJECTS; ++i)
        if (objects[i].handle == handle && objects[i].root == root) return &objects[i];
    return NULL;
}

static SimObject *object_new(NvHandle root, unsigned kind, int memory)
{
    for (unsigned i = 0; i < OBJECTS; ++i) {
        if (objects[i].handle) continue;
        const NvHandle handle = ++handles;
        objects[i] = (SimObject){root ? root : handle, handle, kind, memory};
        if (memory >= 0) ++memories[memory].references;
        return &objects[i];
    }
    return NULL;
}

/* The bytes are the memory's. They are in the window while it shows them. */
static void window_drop(SimWindow *w)
{
    const SimObject *o = object(w->root, w->memory);
    memcpy(memories[o->memory].content, bar1 + w->at, w->bytes);
    for (uint64_t at = w->at; at < w->at + w->bytes; at += PAGE) taken[at / PAGE] = false;
    *w = (SimWindow){0};
}

static void object_drop(SimObject *o)
{
    for (unsigned i = 0; i < WINDOWS; ++i)
        if (windows[i].used && windows[i].root == o->root && windows[i].memory == o->handle) window_drop(&windows[i]);
    if (o->memory >= 0 && !--memories[o->memory].references) {
        *(memories[o->memory].video ? &video : &machine) -= memories[o->memory].bytes;
        free(memories[o->memory].content);
        memories[o->memory] = (SimMemory){0};
    }
    *o = (SimObject){0};
}

static unsigned allocate(NVOS32_PARAMETERS *q)
{
    __typeof__(q->data.AllocSize) *a = &q->data.AllocSize;
    const bool on_card = ((a->attr >> 25) & 3) == NVOS32_ATTR_LOCATION_VIDMEM;
    a->size = (a->size + PAGE - 1) & ~(uint64_t)(PAGE - 1);
    if (on_card && video + a->size > VIDEO) return NV_ERR_NO_MEMORY;
    int m = 0;
    while (m < OBJECTS && memories[m].references) ++m;
    SimObject *o = m < OBJECTS ? object_new(q->hRoot, 1, m) : NULL;
    if (!o) return NV_ERR_INSUFFICIENT_RESOURCES;
    memories[m] = (SimMemory){a->size, 1, on_card, on_card ? calloc(1, a->size) : NULL};
    *(on_card ? &video : &machine) += a->size;
    if (video > video_peak) video_peak = video;
    a->hMemory = o->handle;
    a->limit = a->size - 1;
    return NV_OK;
}

/* First fit, like a BAR allocator with little room: the last window freed goes first. */
static unsigned window_map(nv_ioctl_nvos33_parameters_with_fd *map)
{
    SimObject *o = object(map->params.hClient, map->params.hMemory);
    SimFile *f = map->fd > 0 && map->fd < FILES ? &files[map->fd] : NULL;
    if (!o || !f || !f->used) return NV_ERR_INVALID_OBJECT_HANDLE;
    if (o->kind == VOLTA_USERMODE_A) {
        *f = (SimFile){.used = true, .node = f->node, .at = PAGE, .bytes = PAGE, .bar = bar0};
        map->params.pLinearAddress = (NvP64)(uintptr_t)0x90010000;
        return NV_OK;
    }
    if (o->memory < 0 || map->params.length > memories[o->memory].bytes) return NV_ERR_INVALID_LIMIT;
    const uint64_t pages = (map->params.length + PAGE - 1) / PAGE;
    unsigned slot = 0;
    while (slot < WINDOWS && windows[slot].used) ++slot;
    for (uint64_t at = 0, run = 0; at < BAR / PAGE && slot < WINDOWS; ++at) {
        run = taken[at] ? 0 : run + 1;
        if (run < pages) continue;
        const uint64_t first = at + 1 - pages;
        static uint64_t highest;
        if (first < highest) ++reused;
        else highest = at + 1;
        for (uint64_t i = first; i <= at; ++i) taken[i] = true;
        const char *content = memories[o->memory].content;
        for (unsigned i = 0; i < WINDOWS; ++i) /* one memory in two windows is one memory */
            if (windows[i].used && object(windows[i].root, windows[i].memory)->memory == o->memory) content = bar1 + windows[i].at;
        memcpy(bar1 + first * PAGE, content, pages * PAGE);
        windows[slot] = (SimWindow){true, o->root, o->handle, first * PAGE, pages * PAGE};
        *f = (SimFile){.used = true, .node = f->node, .at = first * PAGE, .bytes = pages * PAGE, .bar = bar1};
        map->params.pLinearAddress = (NvP64)(uintptr_t)(0x100000000ull + first * PAGE);
        return NV_OK;
    }
    return NV_ERR_INSUFFICIENT_RESOURCES;
}

static long nvidia(int fd, unsigned long request, void *argument)
{
    if (fd < 3 || fd >= FILES || !files[fd].used) return -LKL_EBADF;
    if (request == RK_NV_OPEN64) {
        NVOS64_PARAMETERS *p = argument;
        SimObject *o = object_new(p->hRoot, p->hClass, -1);
        p->status = o ? NV_OK : NV_ERR_INSUFFICIENT_RESOURCES;
        if (o) p->hObjectNew = o->handle;
        return 0;
    }
    if (request == RK_NV_CLOSE) {
        NVOS00_PARAMETERS *p = argument;
        SimObject *o = object(p->hRoot, p->hObjectOld);
        if (p->hRoot == p->hObjectOld) {
            for (unsigned i = 0; i < OBJECTS; ++i) if (objects[i].handle && objects[i].root == p->hRoot) object_drop(&objects[i]);
        } else if (o) object_drop(o);
        p->status = o ? NV_OK : NV_ERR_INVALID_OBJECT_HANDLE;
        return 0;
    }
    if (request == RK_NV_HEAP) {
        NVOS32_PARAMETERS *p = argument;
        p->status = allocate(p);
        return 0;
    }
    if (request == RK_NV_DUP) {
        NVOS55_PARAMETERS *p = argument;
        SimObject *from = object(p->hClientSrc, p->hObjectSrc), *o = from ? object_new(p->hClient, from->kind, from->memory) : NULL;
        p->status = o ? NV_OK : NV_ERR_INVALID_OBJECT_HANDLE;
        if (o) p->hObject = o->handle;
        return 0;
    }
    if (request == RK_NV_MAP) {
        nv_ioctl_nvos33_parameters_with_fd *p = argument;
        p->params.status = window_map(p);
        return 0;
    }
    if (request == RK_NV_UNMAP) {
        NVOS34_PARAMETERS *p = argument;
        const uint64_t linear = (uint64_t)(uintptr_t)p->pLinearAddress;
        p->status = linear == 0x90010000 ? NV_OK : NV_ERR_INVALID_OBJECT_HANDLE;
        if (unmap_failures && linear != 0x90010000) { --unmap_failures; return 0; }
        for (unsigned i = 0; i < WINDOWS; ++i) {
            SimWindow *w = &windows[i];
            if (!w->used || w->root != p->hClient || w->memory != p->hMemory || linear != 0x100000000ull + w->at) continue;
            window_drop(w);
            p->status = NV_OK;
        }
        return 0;
    }
    if (request == RK_NV_CONTROL) { ((NVOS54_PARAMETERS *)argument)->status = NV_OK; return 0; }
    if (((request >> 8) & 255) == NV_IOCTL_MAGIC && (request & 255) == NV_ESC_CARD_INFO) {
        nv_ioctl_card_info_t *card = argument;
        card->valid = 1;
        card->pci_info.vendor_id = 0x10de;
        card->gpu_id = SIM_GPU;
        return 0;
    }
    return -LKL_EINVAL;
}

long lkl_syscall(long number, long *p)
{
    long result = 0;
    if (number == __lkl__NR_mmap || number == __lkl__NR_munmap) {
        mach_vm_address_t view = 0;
        vm_prot_t now, most;
        if (number == __lkl__NR_munmap) {
#if __has_feature(thread_sanitizer)
            /* Its mach_vm_deallocate() takes the shadow of a large range away and puts it back in two steps, and
             * any other thread that needs that shadow in between crashes. The view ends all the same: no access,
             * and its address is not used again. */
            return mach_vm_protect(mach_task_self(), (uintptr_t)p[0], (uint64_t)p[1], FALSE, VM_PROT_NONE) ? -LKL_EINVAL : 0;
#else
            return mach_vm_deallocate(mach_task_self(), (uintptr_t)p[0], (uint64_t)p[1]) ? -LKL_EINVAL : 0;
#endif
        }
        pthread_mutex_lock(&rm);
        const SimFile f = files[p[4]];
        pthread_mutex_unlock(&rm);
        if (!f.bar || f.bytes < (uint64_t)p[1] ||
            mach_vm_remap(mach_task_self(), &view, (uint64_t)p[1], PAGE - 1, VM_FLAGS_ANYWHERE, mach_task_self(),
                          (uintptr_t)f.bar + f.at, FALSE, &now, &most, VM_INHERIT_NONE)) return -LKL_ENOMEM;
        return (long)view;
    }
    switch (number) {
    case __lkl__NR_new_thread_group_leader: task = ++tasks; user = 0; return 0;
    case __lkl__NR_getpid: case __lkl__NR_gettid: return task;
    case __lkl__NR_getuid: case __lkl__NR_geteuid: return user;
    case __lkl__NR_setresuid: if (p[1] >= 0) user = (int)p[1]; return 0;
    }
    pthread_mutex_lock(&rm);
    if (number == __lkl__NR_openat) {
        const char *path = (const char *)p[1];
        result = !strcmp(path, "/dev/nvidiactl") ? file_new(CONTROL) : !strcmp(path, "/dev/nvidia0") ? file_new(GPU) :
            !strncmp(path, "/rk-", 4) ? file_new(PARAMS) : -LKL_ENOENT;
    } else if (number == __lkl__NR_close) {
        if (p[0] < 3 || p[0] >= FILES || !files[p[0]].used) result = -LKL_EBADF;
        else files[p[0]] = (SimFile){0};
    } else if (number == __lkl__NR_eventfd2 || number == __lkl__NR_fcntl) result = file_new(UVM);
    else if (number == __lkl__NR_ioctl) result = nvidia((int)p[0], (unsigned long)(uint32_t)p[1], (void *)p[2]);
    pthread_mutex_unlock(&rm);
    return result;
}
const char *lkl_strerror(int error) { return "simulated"; }
void rk_export_capture(RKCapture *capture) {}
void rk_export_scope(uint32_t scope) {}
bool rk_export_contains(uint64_t address, uint64_t bytes) { return false; }
int rk_client_hooks(RKClientRevoke revoke, RKClientLate late) { return -1; } /* no managed memory here */

static char *one_object(uint64_t bytes)
{
    memory_object_size_t size = bytes;
    mach_port_t entry = MACH_PORT_NULL;
    mach_vm_address_t at = 0;
    if (mach_make_memory_entry_64(mach_task_self(), &size, 0, MAP_MEM_NAMED_CREATE | VM_PROT_READ | VM_PROT_WRITE, &entry,
                                  MACH_PORT_NULL) ||
        mach_vm_map(mach_task_self(), &at, bytes, 0, VM_FLAGS_ANYWHERE, entry, 0, FALSE, VM_PROT_READ | VM_PROT_WRITE,
                    VM_PROT_READ | VM_PROT_WRITE, VM_INHERIT_NONE)) abort();
    return (char *)at; /* the entry stays: a constant reference outside, as the PCI driver has */
}

/* What a long life would pile up in this process. */
static int descriptors(void)
{
    int open = 0;
    for (int fd = 0; fd < 1024; ++fd) open += fcntl(fd, F_GETFD) >= 0;
    return open;
}
static int ports(void)
{
    mach_port_name_array_t name;
    mach_port_type_array_t type;
    mach_msg_type_number_t count = 0, types = 0;
    if (mach_port_names(mach_task_self(), &name, &count, &type, &types)) return 0;
    (void)mach_vm_deallocate(mach_task_self(), (uintptr_t)name, count * sizeof(*name));
    (void)mach_vm_deallocate(mach_task_self(), (uintptr_t)type, types * sizeof(*type));
    return (int)count;
}

static bool dma(uint64_t *charged, uint64_t *limit, uint64_t *peak)
{
    pthread_mutex_lock(&rm);
    *charged = *peak = machine;
    pthread_mutex_unlock(&rm);
    *limit = 2047 * UINT64_C(1048576);
    return true;
}

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "--join")) return rk_join_service(argc, argv);
    if (argc != 3 || strcmp(argv[1], "--service")) return 64;
    const char *failures = getenv("SIM_UNMAP_FAILURES");
    unmap_failures = failures ? (unsigned)atoi(failures) : 0;
    const int listener = rk_service_listen(argv[2]);
    char self[PATH_MAX];
    if (listener < 0 || !realpath(argv[0], self)) return 64;
    setenv("READY_SHARED_OWNER", self, 1);
    setenv("READY_SHARED_GPU", "10de:1e07", 1);
    bar0 = one_object(4 * PAGE);
    bar1 = one_object(BAR);
    *(uint64_t *)(bar0 + PAGE) = SIM_REGISTER;
    const int files_before = descriptors(), ports_before = ports();
    const int rc = rk_service_run(&(RKServiceOptions){.listener = listener, .path = argv[2], .serve = ready_lkl_control_v1,
                                                      .dma = dma});
    unsigned left_files = 0, left_objects = 0, left_windows = 0;
    for (unsigned i = 0; i < FILES; ++i) left_files += files[i].used;
    for (unsigned i = 0; i < OBJECTS; ++i) left_objects += objects[i].handle != 0;
    for (unsigned i = 0; i < WINDOWS; ++i) left_windows += windows[i].used;
    rk_service_say("SIM_LEFT files=%u objects=%u windows=%u video=%llu machine=%llu video_peak=%llu reused=%u descriptors=%d ports=%d status=%d",
                   left_files, left_objects, left_windows, video, machine, video_peak, reused,
                   descriptors() - files_before + 1 /* the listener */, ports() - ports_before, rc);
    return rc || left_files || left_objects || left_windows || video || machine;
}

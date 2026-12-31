/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * A made-up NVIDIA card behind the system calls of Control.c: enough of the
 * resource manager and of nvidia-uvm for libcuda to create a context, and a GPU
 * that only copies memory and writes semaphores. It reaches memory through what
 * was mapped with UVM and through nothing else.
 *
 * Unlike the real ones, they take any RM object that is named, whoever owns it.
 * The owner has to keep foreign names out by itself, so each one is counted. */
#pragma once
#include "Control.h"
#include "NVUvm.h"
#include "ExportReserve.h"
#include "Managed.h"
#include "Task.h"
#include <lkl/linux/stat.h>
#include <mach/mach_vm.h>

enum { SIM_FD = 4096, SIM_SCOPE = 77, SIM_GPU_ID = 0x100, SIM_LINEAR = 0x40000000 };
#define SIM_BAR_PLACE 0xba5ebabe0000ull
typedef struct SimObject {
    uint32_t client, handle, kind, parent;
    const void *owner; /* the worker that made the client */
    char *cpu;
    uint64_t bytes;
    uint64_t va; /* where a range of GPU addresses (heap, VIRTUAL) begins */
    bool video, reserve;
    struct SimObject *next;
} SimObject;
typedef struct SimRange { uint64_t base, bytes; bool open; struct SimRange *next; } SimRange;
typedef struct SimMap { uint64_t base, bytes; char *cpu; struct SimMap *next; } SimMap;
typedef struct SimChannel {
    uint32_t client, handle;
    volatile uint32_t *userd;
    uint64_t fifo, line;
    uint32_t entries, get, at;
    struct { uint32_t kind, sub, address, done, left; } open; /* a method whose data go on, into the next segment too */
    uint64_t methods; /* done */
    FILE *stream;     /* all of them, with SIM_STREAMS: method and value, 32 bits each */
    struct SimUvm *space;
    bool stopped; /* a channel of RM's address space that faulted */
    uint32_t method[8][4096];
    struct SimChannel *next;
} SimChannel;
struct SimManaged;
typedef struct SimUvm {
    const void *owner;
    bool started, gpu, mm;
    uint64_t flags;
    uint32_t space_client, space;
    SimRange *ranges;
    SimMap *maps;
    struct SimManaged *managed; /* ranges of managed memory, in the client mm that mapped them */
    unsigned refs;              /* files that hold it: the client's, and the managed task's copy */
    struct SimUvm *next;
} SimUvm;
typedef struct { unsigned node; SimObject *view; SimUvm *uvm; } SimFile;
/* A file that becomes readable when the GPU raises an interrupt: the worker's, and the GPU thread's copy of it. */
typedef struct SimEvent { int task, fd, copy; bool gone; struct SimEvent *next; } SimEvent;

static struct {
    pthread_mutex_t lock;
    pthread_t thread;
    bool running;
    SimObject *objects;
    SimChannel *channels;
    SimUvm *spaces;
    SimEvent *events;
    char *video;
    uint64_t video_used;
    char *registers, *shared;
    uint32_t next_client, next_handle;
    /* What a test looks at. */
    unsigned foreign, leaked_names, scoped_by_uvm, faults, late_uvm, controls, copies, releases, jobs, unknown, encoder_asked;
    unsigned firmware_asked, hints; /* controls that went to the firmware, and how many of them were RK_FW_PERF_HINT */
    unsigned shares;                /* share policies RM took */
    uint64_t block_bytes;           /* nv_ctl_device.numa_memblock_size */
    RS_SHARE_POLICY last_share;
    uint32_t clock_kinds;           /* what the firmware says in word 1 of RK_FW_CLOCK_KINDS (SIM_CLOCK_KINDS) */
    bool many_bars;
    unsigned uvm_files, live_uvm;
    unsigned streams; /* the number of the next channel's file, 0: none is written */
    unsigned fail_uvm; /* this UVM command fails once */
    uint32_t last_control;
    uint64_t next_dma; /* the next GPU address RM_MAP_MEMORY_DMA hands out */
    unsigned binds;
    uint64_t asked_size; /* the size of the last heap request, as it reached RM */
    /* What RM_MAP_MEMORY_DMA put in a client's GPU address space, by client: a channel
     * that UVM does not know (libnvcuvid's decoder) reaches memory through these. */
    struct SimRmSpace { uint32_t client; struct SimMap *maps; struct SimRmSpace *next; } *rm_spaces;
} sim = {.lock = PTHREAD_MUTEX_INITIALIZER, .next_client = 0xc1d00010, .next_handle = 0xcaf00001};
static struct SimRmSpace *sim_rm_space(uint32_t client, bool make);
static _Thread_local SimFile sim_files[SIM_FD];
static _Thread_local char sim_worker; /* its address names the worker */
static _Thread_local unsigned sim_scope;
static _Thread_local RKCapture *sim_capture;
enum { SIM_VIDEO = 2047 << 20 };
static const NvProcessorUuid sim_uuid = {{0x45, 0xdd, 0x57, 0x14, 0xde, 0x4f, 0xf1, 0x37, 0x71, 0xcb, 0x53, 0x5d, 0xcc, 0xd1, 0xe9, 0xb0}};

/* The card libcuda sees. SIM_CHIP=ga102|ad102|gb202 picks another generation
 * than the RTX 2080 Ti: its class list from g_gpu_class_list.c of the pinned
 * driver plus the generic classes, its architecture and the sizes of one
 * retail board (RTX 3090, 4090, 5090). Nothing here is a measurement. */
typedef struct {
    const char *name;
    uint32_t architecture, device, sm_version, sms, tpcs, gpcs, compute, cores, rt, tensor, warps, sp, fb_mib, bus;
    const uint32_t *classes;
    unsigned count;
} SimChip;
static const uint32_t sim_tu102[] = {
    0xf, 0x906f, 0x90cc, 0x83de, 0x90, 0xb1cc, 0xb2cc, 0x900e, 0x20, 0x92, 0x90ce, 0xb1, 0x82, 0x83, 0xc2, 0x3f,
    0x4, 0x2081, 0x2082, 0x208f, 0x30f1, 0xdb, 0x402c, 0x9010, 0xa0bc, 0xa0bd, 0x50, 0x90cd, 0xe0, 0xfe, 0x90d0, 0xda, 0xb0ce, 0xb0cd,
    0xc574, 0xc365, 0x9067, 0x902d, 0x90f1, 0x844c, 0x9072, 0x90ec, 0x90e7, 0x90e6, 0x9074, 0x9096, 0xc076, 0xf2, 0xa06c, 0xa080, 0xa140,
    0x8f, 0xb0cc, 0xc369, 0x60, 0x40, 0x70, 0x73, 0x7d, 0x506f, 0x5080, 0x50a0, 0x503b, 0x503c, 0xa081, 0xa083, 0xa084, 0xc371, 0xc372,
    0xc4b0, 0xc4b7, 0xc570, 0xc573, 0xc57a, 0xc57b, 0xc57d, 0xc57e, 0xde, 0xc597, 0xc46f, 0xc5c0, 0xc5b5, 0xc461, 0xc36f, 0xc361, 0x100,
    0x101, 0x2, 0x80, 0x5, 0x76, 0x81, 0x3e, 0x71, 0x0, 0x1, 0x2080
};
static const uint32_t sim_ga102[] = {
    0x0, 0x1, 0x2, 0x5, 0x3e, 0x71, 0x76, 0x80, 0x81, 0x100, 0x101, 0x2080,
    0x4, 0xf, 0x20, 0x3f, 0x40, 0x50, 0x60, 0x70, 0x73, 0x7d, 0x82, 0x83, 0x8f, 0x90, 0x92, 0xb1, 0xc2, 0xda, 0xdb,
    0xde, 0xe0, 0xf1, 0xf2, 0xf8, 0xf9, 0xfb, 0xfc, 0xfe, 0x2081, 0x2082, 0x208f, 0x30f1, 0x402c, 0x503b, 0x503c,
    0x506f, 0x5080, 0x50a0, 0x83de, 0x844c, 0x900e, 0x9010, 0x902d, 0x9067, 0x906f, 0x9072, 0x9074, 0x9096, 0x90cc,
    0x90cd, 0x90ce, 0x90d0, 0x90e6, 0x90e7, 0x90ec, 0x90f1, 0xa06c, 0xa080, 0xa081, 0xa083, 0xa084, 0xa0bc, 0xa0bd,
    0xa140, 0xb0cc, 0xb0cd, 0xb0ce, 0xb1cc, 0xb2cc, 0xc076, 0xc361, 0xc365, 0xc369, 0xc36f, 0xc372, 0xc461, 0xc46f,
    0xc561, 0xc56f, 0xc574, 0xc637, 0xc638, 0xc639, 0xc640, 0xc670, 0xc671, 0xc673, 0xc67a, 0xc67b, 0xc67d, 0xc67e,
    0xc763, 0xc77f, 0xc797, 0xc7b0, 0xc7b5, 0xc7b7, 0xc7c0, 0xc7fa, 0xcb33,
};
static const uint32_t sim_ad102[] = {
    0x0, 0x1, 0x2, 0x5, 0x3e, 0x71, 0x76, 0x80, 0x81, 0x100, 0x101, 0x2080,
    0x4, 0xf, 0x20, 0x3f, 0x40, 0x50, 0x60, 0x70, 0x73, 0x7d, 0x82, 0x83, 0x8f, 0x90, 0x92, 0xb1, 0xc2, 0xda, 0xdb,
    0xde, 0xe0, 0xf1, 0xf2, 0xf8, 0xf9, 0xfb, 0xfc, 0xfe, 0x2081, 0x2082, 0x208f, 0x30f1, 0x402c, 0x503b, 0x503c,
    0x506f, 0x5080, 0x50a0, 0x83de, 0x844c, 0x900e, 0x9010, 0x902d, 0x9067, 0x906f, 0x9072, 0x9074, 0x9096, 0x90cc,
    0x90cd, 0x90ce, 0x90d0, 0x90e6, 0x90e7, 0x90ec, 0x90f1, 0xa06c, 0xa080, 0xa081, 0xa083, 0xa084, 0xa0bc, 0xa0bd,
    0xa140, 0xb0cc, 0xb0cd, 0xb0ce, 0xb1cc, 0xb2cc, 0xc076, 0xc361, 0xc365, 0xc369, 0xc36f, 0xc372, 0xc461, 0xc46f,
    0xc561, 0xc56f, 0xc574, 0xc637, 0xc638, 0xc639, 0xc640, 0xc67a, 0xc67b, 0xc67e, 0xc763, 0xc770, 0xc771, 0xc773,
    0xc77d, 0xc77f, 0xc7b5, 0xc997, 0xc9b0, 0xc9b7, 0xc9c0, 0xc9d1, 0xc9fa, 0xcb33,
};
static const uint32_t sim_gb202[] = {
    0x0, 0x1, 0x2, 0x5, 0x3e, 0x71, 0x76, 0x80, 0x81, 0x100, 0x101, 0x2080,
    0x4, 0xf, 0x20, 0x3f, 0x40, 0x50, 0x60, 0x70, 0x73, 0x7d, 0x82, 0x83, 0x8f, 0x90, 0x92, 0xb1, 0xc2, 0xda, 0xdb,
    0xde, 0xe0, 0xf1, 0xf2, 0xf8, 0xf9, 0xfb, 0xfc, 0xfd, 0xfe, 0x2081, 0x2082, 0x208f, 0x30f1, 0x402c, 0x503b, 0x503c,
    0x506f, 0x5080, 0x50a0, 0x77cc, 0x83de, 0x844c, 0x900e, 0x9010, 0x902d, 0x9067, 0x906f, 0x9072, 0x9074, 0x9096,
    0x90cc, 0x90cd, 0x90ce, 0x90d0, 0x90e6, 0x90e7, 0x90ec, 0x90f1, 0xa06c, 0xa080, 0xa081, 0xa083, 0xa084, 0xa0bc,
    0xa0bd, 0xb0cc, 0xb0cd, 0xb0ce, 0xb1cc, 0xb2cc, 0xc076, 0xc361, 0xc365, 0xc369, 0xc36f, 0xc372, 0xc461, 0xc46f,
    0xc561, 0xc56f, 0xc574, 0xc637, 0xc638, 0xc639, 0xc640, 0xc661, 0xc761, 0xc763, 0xc77f, 0xc863, 0xc86f, 0xc96f,
    0xca6f, 0xca70, 0xca71, 0xca73, 0xca7a, 0xca7b, 0xca7d, 0xca7e, 0xcab5, 0xcb33, 0xcba2, 0xcbca, 0xcd40, 0xcdcd,
    0xce97, 0xcec0, 0xcfb0, 0xcfb7, 0xcfd1, 0xcffa, 0xd0cd,
};
#define SIM_LIST(x) x, sizeof(x) / sizeof(*x)
static const SimChip sim_chips[] = {
    {"tu102", 0x160, 0x1e07, 0x705, 68, 34, 6, 0xc5c0, 4352, 68, 544, 32, 64, 11264, 352, SIM_LIST(sim_tu102)},
    {"ga102", 0x170, 0x2204, 0x806, 82, 41, 7, 0xc7c0, 10496, 82, 328, 48, 128, 24576, 384, SIM_LIST(sim_ga102)},
    {"ad102", 0x190, 0x2684, 0x809, 128, 64, 11, 0xc9c0, 16384, 128, 512, 48, 128, 24576, 384, SIM_LIST(sim_ad102)},
    {"gb202", 0x1b0, 0x2b85, 0xc00, 170, 85, 11, 0xcec0, 21760, 170, 680, 48, 128, 32768, 512, SIM_LIST(sim_gb202)},
};
static const SimChip *sim_chip = &sim_chips[0];

static void sim_done(SimChannel *c);
static SimObject *sim_find(uint32_t client, uint32_t handle)
{
    for (SimObject *o = sim.objects; o; o = o->next) if (o->client == client && o->handle == handle) return o;
    return NULL;
}

/* One VM object, as a BAR or a chunk of the reserve is. */
static char *sim_pages(uint64_t bytes)
{
    const vm_prot_t rw = VM_PROT_READ | VM_PROT_WRITE;
    mach_vm_address_t at = 0;
    memory_object_size_t size = (bytes + 65535) & ~65535ull;
    mach_port_t entry = MACH_PORT_NULL;
    if (mach_make_memory_entry_64(mach_task_self(), &size, 0, rw | MAP_MEM_NAMED_CREATE, &entry, MACH_PORT_NULL)) return NULL;
    const kern_return_t kr = mach_vm_map(mach_task_self(), &at, size, 65535, VM_FLAGS_ANYWHERE, entry, 0, FALSE, rw, rw, VM_INHERIT_NONE);
    (void)mach_port_deallocate(mach_task_self(), entry);
    if (kr) return NULL;
    *(volatile char *)at = 0;
    return (char *)at;
}

static SimObject *sim_make(uint32_t client, uint32_t wanted, uint32_t kind, uint32_t parent)
{
    SimObject *o = calloc(1, sizeof(*o));
    o->client = client;
    o->handle = wanted ? wanted : sim.next_handle++;
    o->kind = kind;
    o->parent = parent;
    o->owner = &sim_worker;
    o->next = sim.objects;
    sim.objects = o;
    return o;
}

static void sim_free(uint32_t client, uint32_t handle)
{
    for (SimChannel **c = &sim.channels; *c; ) {
        SimChannel *gone = *c;
        if (gone->client != client || (gone->handle != handle && handle != client)) { c = &gone->next; continue; }
        *c = gone->next;
        sim_done(gone);
        free(gone);
    }
    if (handle == client) for (SimUvm *u = sim.spaces; u; u = u->next) if (u->space_client == client) ++sim.late_uvm;
    for (bool again = true; again; ) {
        again = false;
        for (SimObject **o = &sim.objects; *o; o = &(*o)->next) {
            SimObject *gone = *o;
            if (gone->client != client || (handle != client && gone->handle != handle && gone->parent != handle)) continue;
            /* Memory stays: views and GPU mappings hold it, as references do. */
            const uint32_t child = gone->handle;
            *o = gone->next;
            free(gone);
            if (handle != client && child != handle) sim_free(client, child);
            again = true;
            break;
        }
    }
}

/* Names in a record must be handles of the same client by now. */
static bool sim_named(uint32_t client, uint32_t handle)
{
    if (!handle || handle == client || sim_find(client, handle)) return true;
    ++sim.leaked_names;
    fprintf(stderr, "SIM_NAME client=%u handle=%u\n", client, handle);
    return false;
}

static uint32_t sim_bus_info(uint32_t index)
{
    switch (index) {
    case NV2080_CTRL_BUS_INFO_INDEX_TYPE: case NV2080_CTRL_BUS_INFO_INDEX_INTERFACE_TYPE: return NV2080_CTRL_BUS_INFO_TYPE_PCI_EXPRESS;
    case NV2080_CTRL_BUS_INFO_INDEX_COHERENT_DMA_FLAGS: case NV2080_CTRL_BUS_INFO_INDEX_NONCOHERENT_DMA_FLAGS: return 5;
    case NV2080_CTRL_BUS_INFO_INDEX_GPU_GART_SIZE: return 128 << 10; /* MiB of system memory it can reach: made up. The Vulkan driver's second heap */
    default: return 0;
    }
}

static void sim_answer(uint32_t cmd, uint32_t client, unsigned char *p, uint32_t n)
{
    uint32_t *w = (uint32_t *)p;
    switch (cmd) {
    case NV0000_CTRL_CMD_GPU_GET_PROBED_IDS: case NV0000_CTRL_CMD_GPU_GET_ATTACHED_IDS: memset(p, 0xff, n); w[0] = SIM_GPU_ID; break;
    case NV0000_CTRL_CMD_GPU_GET_DEVICE_IDS: w[0] = 1; break; /* a mask: device 0 */
    case NV0000_CTRL_CMD_GSYNC_GET_ATTACHED_IDS: memset(p, 0xff, n); break; /* no sync board */
    case NV0000_CTRL_CMD_GPU_GET_ID_INFO: ((NV0000_CTRL_GPU_GET_ID_INFO_PARAMS *)p)->numaId = -1; break;
    case NV0000_CTRL_CMD_GPU_GET_ID_INFO_V2: ((NV0000_CTRL_GPU_GET_ID_INFO_V2_PARAMS *)p)->numaId = -1; break;
    case NV0000_CTRL_CMD_GPU_GET_PCI_INFO: ((NV0000_CTRL_GPU_GET_PCI_INFO_PARAMS *)p)->bus = 1; break;
    case NV0000_CTRL_CMD_GPU_GET_ACTIVE_DEVICE_IDS: {
        NV0000_CTRL_GPU_GET_ACTIVE_DEVICE_IDS_PARAMS *q = (void *)p;
        q->numDevices = 1;
        q->devices[0] = (NV0000_CTRL_GPU_ACTIVE_DEVICE){SIM_GPU_ID, UINT32_MAX, UINT32_MAX};
        break;
    }
    case NV0000_CTRL_CMD_SYSTEM_GET_BUILD_VERSION: {
        NV0000_CTRL_SYSTEM_GET_BUILD_VERSION_PARAMS *q = (void *)p;
        memcpy((void *)(uintptr_t)q->pDriverVersionBuffer, "620.85.02", 10);
        memcpy((void *)(uintptr_t)q->pVersionBuffer, "made up", 8);
        memcpy((void *)(uintptr_t)q->pTitleBuffer, "made up", 8);
        break;
    }
    case NV0080_CTRL_CMD_GPU_GET_NUM_SUBDEVICES: w[0] = 1; break;
    case NV0000_CTRL_CMD_SYSTEM_GET_FABRIC_STATUS: w[0] = NV0000_CTRL_GET_SYSTEM_FABRIC_STATUS_SKIP; break;
    case NV0080_CTRL_CMD_GPU_GET_CLASSLIST_V2: {
        /* All those of the chip, from g_gpu_class_list.c. */
        w[0] = sim_chip->count;
        memcpy(w + 1, sim_chip->classes, sim_chip->count * sizeof(uint32_t));
        break;
    }
    case NV0080_CTRL_CMD_GPU_GET_CLASSLIST: {
        /* The old form, as gpuGetClassList: the count without a buffer, else the list if it fits. */
        NV0080_CTRL_GPU_GET_CLASSLIST_PARAMS *q = (void *)p;
        uint32_t *list = (uint32_t *)(uintptr_t)q->classList;
        if (list && q->numClasses < sim_chip->count) break;
        if (list) memcpy(list, sim_chip->classes, sim_chip->count * sizeof(uint32_t));
        q->numClasses = sim_chip->count;
        break;
    }
    case NV2080_CTRL_CMD_TIMER_GET_GPU_CPU_TIME_CORRELATION_INFO: {
        /* GPU time in ns and CPU time in µs (OSTIME), sample after sample. */
        NV2080_CTRL_TIMER_GET_GPU_CPU_TIME_CORRELATION_INFO_PARAMS *q = (void *)p;
        for (unsigned i = 0; i < q->sampleCount && i < NV2080_CTRL_TIMER_GPU_CPU_TIME_MAX_SAMPLES; ++i) {
            const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            q->samples[i].gpuTime = now;
            q->samples[i].cpuTime = now / 1000;
        }
        break;
    }
    case NV0080_CTRL_CMD_FIFO_GET_CHANNELLIST: {
        NV0080_CTRL_FIFO_GET_CHANNELLIST_PARAMS *q = (void *)p;
        for (unsigned i = 0; i < q->numChannels; ++i) {
            (void)sim_named(client, ((NvHandle *)(uintptr_t)q->pChannelHandleList)[i]);
            ((NvU32 *)(uintptr_t)q->pChannelList)[i] = 8 + i;
        }
        break;
    }
    case NV2080_CTRL_CMD_MC_GET_ARCH_INFO: { /* xx102 */
        NV2080_CTRL_MC_GET_ARCH_INFO_PARAMS *q = (void *)p;
        q->architecture = sim_chip->architecture;
        q->implementation = 2;
        q->revision = 0xa1;
        break;
    }
    case NV2080_CTRL_CMD_GPU_GET_NAME_STRING: memcpy(p + 4, "Simulated", 10); break;
    case NV2080_CTRL_CMD_GPU_GET_SHORT_NAME_STRING: memcpy(p, "SIM", 4); break;
    case NV2080_CTRL_CMD_GPU_GET_GID_INFO: w[2] = sizeof(sim_uuid); memcpy(w + 3, &sim_uuid, sizeof(sim_uuid)); break;
    case NV2080_CTRL_CMD_GPU_GET_ID: w[0] = SIM_GPU_ID; break;
    case NV2080_CTRL_CMD_FB_GET_INFO_V2: case NV2080_CTRL_CMD_FB_GET_INFO: { /* the old form names a list, the new one has it */
        NV2080_CTRL_FB_INFO *list = cmd == NV2080_CTRL_CMD_FB_GET_INFO ? (void *)(uintptr_t)((NV2080_CTRL_FB_GET_INFO_PARAMS *)p)->fbInfoList :
                                                                        ((NV2080_CTRL_FB_GET_INFO_V2_PARAMS *)p)->fbInfoList;
        for (unsigned i = 0; list && i < w[0]; ++i) {
            const uint32_t x = list[i].index;
            uint32_t v = 0; /* KiB where it is a size */
            if (x == NV2080_CTRL_FB_INFO_INDEX_RAM_SIZE || x == NV2080_CTRL_FB_INFO_INDEX_TOTAL_RAM_SIZE ||
                x == NV2080_CTRL_FB_INFO_INDEX_HEAP_SIZE || x == NV2080_CTRL_FB_INFO_INDEX_HEAP_FREE ||
                x == NV2080_CTRL_FB_INFO_INDEX_USABLE_RAM_SIZE) v = sim_chip->fb_mib << 10;
            if (x == NV2080_CTRL_FB_INFO_INDEX_BAR1_SIZE || x == NV2080_CTRL_FB_INFO_INDEX_BAR1_AVAIL_SIZE || x == NV2080_CTRL_FB_INFO_INDEX_FB_TAX_SIZE_KB) v = 256 << 10;
            if (x == NV2080_CTRL_FB_INFO_INDEX_BUS_WIDTH) v = sim_chip->bus;
            if (x == NV2080_CTRL_FB_INFO_INDEX_FBP_COUNT || x == NV2080_CTRL_FB_INFO_INDEX_LTC_COUNT || x == NV2080_CTRL_FB_INFO_INDEX_PARTITION_COUNT) v = 11;
            if (x == NV2080_CTRL_FB_INFO_INDEX_FBP_MASK) v = 0x7ff;
            if (x == NV2080_CTRL_FB_INFO_INDEX_LTS_COUNT) v = 44;
            if (x == NV2080_CTRL_FB_INFO_INDEX_L2CACHE_SIZE) v = 5632 << 10;
            if (x == NV2080_CTRL_FB_INFO_INDEX_RAM_TYPE) v = 13;
            if (x == NV2080_CTRL_FB_INFO_INDEX_NUMA_NODE_ID) v = UINT32_MAX;
            list[i].data = v;
        }
        break;
    }
    case NV2080_CTRL_CMD_GPU_GET_INFO_V2: {
        NV2080_CTRL_GPU_GET_INFO_V2_PARAMS *q = (void *)p;
        for (unsigned i = 0; i < q->gpuInfoListSize; ++i)
            q->gpuInfoList[i].data = q->gpuInfoList[i].index == NV2080_CTRL_GPU_INFO_INDEX_GPU_DEBUGGING_CAPABILITY ||
                                     q->gpuInfoList[i].index == NV2080_CTRL_GPU_INFO_INDEX_DMABUF_CAPABILITY;
        break;
    }
    case NV2080_CTRL_CMD_BUS_GET_INFO_V2: { /* a PCIe card: CUDA then asks for its BARs */
        NV2080_CTRL_BUS_GET_INFO_V2_PARAMS *q = (void *)p;
        for (unsigned i = 0; i < q->busInfoListSize; ++i) {
            const uint32_t x = q->busInfoList[i].index;
            q->busInfoList[i].data = sim_bus_info(x);
        }
        break;
    }
    case NV2080_CTRL_CMD_BUS_GET_INFO: { /* the old form, converted by RM to V2: the same answers */
        NV2080_CTRL_BUS_GET_INFO_PARAMS *q = (void *)p;
        NV2080_CTRL_BUS_INFO *list = (NV2080_CTRL_BUS_INFO *)(uintptr_t)q->busInfoList;
        for (unsigned i = 0; list && i < q->busInfoListSize; ++i) {
            const uint32_t x = list[i].index;
            list[i].data = sim_bus_info(x);
        }
        break;
    }
    case NV2080_CTRL_CMD_BUS_GET_PCI_INFO: w[0] = sim_chip->device << 16 | 0x10de; w[2] = 0xa1; w[3] = sim_chip->device; break;
    case NV2080_CTRL_CMD_BUS_GET_PCI_BAR_INFO: { /* BAR0, BAR1 and BAR2, each with a place that no client may read */
        NV2080_CTRL_BUS_GET_PCI_BAR_INFO_PARAMS *q = (void *)p;
        static const uint32_t mib[] = {16, 256, 32};
        if (w[0] || q->pciBarInfo[0].barOffset) ++sim.foreign; /* nothing of the client's arrives here */
        q->pciBarCount = sim.many_bars ? NV2080_CTRL_BUS_MAX_PCI_BARS + 1 : 3;
        for (unsigned i = 0; i < 3; ++i)
            q->pciBarInfo[i] = (NV2080_CTRL_BUS_PCI_BAR_INFO){.barSize = mib[i], .barSizeBytes = (NvU64)mib[i] << 20, .barOffset = SIM_BAR_PLACE + i};
        break;
    }
    case NV2080_CTRL_CMD_GR_GET_INFO: case NV0080_CTRL_CMD_GR_GET_INFO: { /* the device's form is the same, with the same numbers */
        NV2080_CTRL_GR_INFO *list = (void *)(uintptr_t)((NV2080_CTRL_GR_GET_INFO_PARAMS *)p)->grInfoList;
        for (unsigned i = 0; i < w[0]; ++i) {
            const SimChip *c = sim_chip;
            const uint32_t per_gpc = (c->tpcs + c->gpcs - 1) / c->gpcs;
            const uint32_t turing[] = { /* the chip's board, the rest 1 */
                [NV2080_CTRL_GR_INFO_INDEX_MAXCLIPS] = 8, [NV2080_CTRL_GR_INFO_INDEX_SHADER_PIPE_COUNT] = c->gpcs,
                [NV2080_CTRL_GR_INFO_INDEX_SHADER_PIPE_SUB_COUNT] = c->tpcs, [NV2080_CTRL_GR_INFO_INDEX_SM_VERSION] = c->sm_version,
                [NV2080_CTRL_GR_INFO_INDEX_MAX_WARPS_PER_SM] = c->warps, [NV2080_CTRL_GR_INFO_INDEX_MAX_THREADS_PER_WARP] = 32,
                [NV2080_CTRL_GR_INFO_INDEX_MAX_SP_PER_SM] = c->sp, [NV2080_CTRL_GR_INFO_INDEX_LITTER_NUM_GPCS] = c->gpcs,
                [NV2080_CTRL_GR_INFO_INDEX_LITTER_NUM_FBPS] = 6, [NV2080_CTRL_GR_INFO_INDEX_LITTER_NUM_TPC_PER_GPC] = per_gpc,
                [NV2080_CTRL_GR_INFO_INDEX_LITTER_NUM_FBPAS] = 12, [NV2080_CTRL_GR_INFO_INDEX_LITTER_NUM_PES_PER_GPC] = 3,
                [NV2080_CTRL_GR_INFO_INDEX_GPU_CORE_COUNT] = c->cores, [NV2080_CTRL_GR_INFO_INDEX_LITTER_NUM_TPCS_PER_PES] = 2,
                [NV2080_CTRL_GR_INFO_INDEX_LITTER_NUM_SM_PER_TPC] = 2, [NV2080_CTRL_GR_INFO_INDEX_RT_CORE_COUNT] = c->rt,
                [NV2080_CTRL_GR_INFO_INDEX_TENSOR_CORE_COUNT] = c->tensor, [NV2080_CTRL_GR_INFO_INDEX_LITTER_NUM_LTCS] = 12,
                [NV2080_CTRL_GR_INFO_INDEX_LITTER_NUM_LTC_SLICES] = 4, [NV2080_CTRL_GR_INFO_INDEX_FAMILY_MAX_TPC_PER_GPC] = per_gpc,
                [NV2080_CTRL_GR_INFO_INDEX_MAX_SUBCONTEXT_COUNT] = 64};
            const uint32_t x = list[i].index;
            list[i].data = x < sizeof(turing) / sizeof(*turing) && turing[x] ? turing[x] : 1;
        }
        break;
    }
    case NV2080_CTRL_CMD_GR_GET_GLOBAL_SM_ORDER: {
        NV2080_CTRL_GR_GET_GLOBAL_SM_ORDER_PARAMS *q = (void *)p;
        const uint32_t per_gpc = 2 * ((sim_chip->tpcs + sim_chip->gpcs - 1) / sim_chip->gpcs);
        q->numSm = (NvU16)sim_chip->sms;
        q->numTpc = (NvU16)sim_chip->tpcs;
        for (unsigned i = 0; i < sim_chip->sms; ++i) {
            q->globalSmId[i].gpcId = (NvU16)(i / per_gpc);
            q->globalSmId[i].localTpcId = (NvU16)(i % per_gpc / 2);
            q->globalSmId[i].localSmId = (NvU16)(i % 2);
            q->globalSmId[i].globalTpcId = (NvU16)(i / 2);
        }
        break;
    }
    case NV2080_CTRL_CMD_GPU_GET_ENGINES_V2: case NV2080_CTRL_CMD_GPU_GET_ENGINES: {
        /* Graphics, five copy engines, and one video decoder and encoder: every chip simulated here has them. */
        static const uint32_t list[] = {1, 9, 10, 11, 12, 13, NV2080_ENGINE_TYPE_NVDEC0, NV2080_ENGINE_TYPE_NVENC0};
        uint32_t *to = w + 1;
        if (cmd == NV2080_CTRL_CMD_GPU_GET_ENGINES) to = (uint32_t *)(uintptr_t)((NV2080_CTRL_GPU_GET_ENGINES_PARAMS *)p)->engineList; /* NULL: only the count */
        w[0] = sizeof(list) / sizeof(*list);
        if (to) memcpy(to, list, sizeof(list));
        break;
    }
    case NV2080_CTRL_CMD_GPU_GET_ENGINE_PARTNERLIST: { /* beside graphics in a channel: the copy engine of its own run queue */
        NV2080_CTRL_GPU_GET_ENGINE_PARTNERLIST_PARAMS *q = (void *)p;
        if (q->engineType != NV2080_ENGINE_TYPE_GRAPHICS || q->runqueue > 1) break;
        q->numPartners = 1;
        q->partnerList[0] = NV2080_ENGINE_TYPE_COPY(q->runqueue);
        break;
    }
    case NV0080_CTRL_CMD_FIFO_GET_ENGINE_CONTEXT_PROPERTIES: { /* a buffer of the graphics context the client gives: made up sizes */
        NV0080_CTRL_FIFO_GET_ENGINE_CONTEXT_PROPERTIES_PARAMS *q = (void *)p;
        q->alignment = 4096;
        q->size = 256 << 10;
        break;
    }
    case NV2080_CTRL_CMD_GR_GET_GPC_MASK: ((NV2080_CTRL_GR_GET_GPC_MASK_PARAMS *)p)->gpcMask = (1u << sim_chip->gpcs) - 1; break;
    case NV2080_CTRL_CMD_GR_GET_TPC_MASK:
        ((NV2080_CTRL_GR_GET_TPC_MASK_PARAMS *)p)->tpcMask = (1u << ((sim_chip->tpcs + sim_chip->gpcs - 1) / sim_chip->gpcs)) - 1;
        break;
    case NV2080_CTRL_CMD_CE_GET_ALL_CAPS: { /* the first two belong to the graphics engine */
        NV2080_CTRL_CE_GET_ALL_CAPS_PARAMS *q = (void *)p;
        for (unsigned i = 0; i < 5; ++i) q->capsTbl[i][0] = i < 2 ? 0x3d : 0x3c;
        q->present = 0x1f;
        break;
    }
    case NV2080_CTRL_CMD_CE_GET_CAPS_V2: {
        NV2080_CTRL_CE_GET_CAPS_V2_PARAMS *q = (void *)p;
        if (NV2080_ENGINE_TYPE_IS_COPY(q->ceEngineType)) q->capsTbl[0] = NV2080_ENGINE_TYPE_COPY_IDX(q->ceEngineType) < 2 ? 0x3d : 0x3c;
        break;
    }
    case NV9096_CTRL_CMD_GET_ZBC_CLEAR_TABLE_SIZE: w[0] = 1; w[1] = 15; break; /* empty, but there */
    case NV0080_CTRL_CMD_DMA_ADV_SCHED_GET_VA_CAPS: { /* the tables since Pascal: 49 bits, pages of 4 KiB, 64 KiB and 2 MiB (gvaspaceGetVasInfo) */
        NV0080_CTRL_DMA_ADV_SCHED_GET_VA_CAPS_PARAMS *q = (void *)p;
        (void)sim_named(client, q->hVASpace);
        q->vaBitCount = 49;
        q->pdeCoverageBitCount = 21;
        q->num4KPageTableFormats = q->dualPageTableSupported = 1;
        q->bigPageSize = q->compressionPageSize = q->idealVRAMPageSize = 65536;
        q->pageTableBigFormat = (NV0080_CTRL_DMA_ADV_SCHED_GET_VA_CAPS_PAGE_TABLE_FORMAT){256, 2 << 20};
        q->pageTable4KFormat[0] = (NV0080_CTRL_DMA_ADV_SCHED_GET_VA_CAPS_PAGE_TABLE_FORMAT){4096, 2 << 20};
        q->vaRangeLo = 1 << 20;
        q->supportedPageSizeMask = 4096 | 65536 | 2 << 20;
        break;
    }
    case NV0080_CTRL_CMD_DMA_GET_CAPS: p[4] = 0x1c; break; /* shader access, sparse, several address spaces */
    case NV0080_CTRL_CMD_FB_GET_CAPS: case NV0080_CTRL_CMD_FIFO_GET_CAPS: {
        /* Render to and cached system memory, block linear in 512 byte GOBs, the generic kind, memory given clear. Work
         * and USERD in either memory, channels by group. */
        static const unsigned char fb[] = {0x0b, 0x81, 0x02}, fifo[] = {0x47, 0xa1};
        const NV0080_CTRL_FB_GET_CAPS_PARAMS *q = (void *)p; /* the other one is the same: a size and a list */
        const bool memory = cmd == NV0080_CTRL_CMD_FB_GET_CAPS;
        const size_t bytes = memory ? sizeof(fb) : sizeof(fifo);
        if (q->capsTbl && q->capsTblSize >= bytes) memcpy((void *)(uintptr_t)q->capsTbl, memory ? fb : fifo, bytes);
        break;
    }
    case NV2080_CTRL_CMD_TIMER_GET_TIME: ((NV2080_CTRL_TIMER_GET_TIME_PARAMS *)p)->time_nsec = clock_gettime_nsec_np(CLOCK_REALTIME); break;
    case NV2080_CTRL_CMD_GR_GET_ZCULL_INFO: /* made up, but nothing that is divided by is 0 */
        *(NV2080_CTRL_GR_GET_ZCULL_INFO_PARAMS *)p = (NV2080_CTRL_GR_GET_ZCULL_INFO_PARAMS){16 * sim_chip->tpcs, 32, 256, 16 * sim_chip->tpcs, 1, 224, 192, 16, 1024, 64};
        break;
    case NV2080_CTRL_CMD_GR_GET_CTX_BUFFER_SIZE: (void)sim_named(client, w[0]); w[2] = 2 << 20; break;
    case NV2080_CTRL_CMD_GR_SET_CTXSW_PREEMPTION_MODE:
        (void)sim_named(client, ((NV2080_CTRL_GR_SET_CTXSW_PREEMPTION_MODE_PARAMS *)p)->hChannel);
        break;
    case NV906F_CTRL_GET_CLASS_ENGINEID: { /* the class of the object, and graphics as its engine */
        const SimObject *o = sim_named(client, w[0]) ? sim_find(client, w[0]) : NULL;
        w[1] = o ? o->kind : sim_chip->compute;
        w[2] = 1;
        break;
    }
    case NVC36F_CTRL_CMD_GPFIFO_GET_WORK_SUBMIT_TOKEN: w[0] = 7; break;
    case NV0000_CTRL_CMD_CLIENT_GET_ADDR_SPACE_TYPE: {
        NV0000_CTRL_CLIENT_GET_ADDR_SPACE_TYPE_PARAMS *q = (void *)p;
        SimObject *o = sim_named(client, q->hObject) ? sim_find(client, q->hObject) : NULL;
        q->addrSpaceType = !o ? 0 : rk_family(o->kind) == VOLTA_USERMODE_A ?
            NV0000_CTRL_CMD_CLIENT_GET_ADDR_SPACE_TYPE_REGMEM : o->video ? NV0000_CTRL_CMD_CLIENT_GET_ADDR_SPACE_TYPE_VIDMEM :
            NV0000_CTRL_CMD_CLIENT_GET_ADDR_SPACE_TYPE_SYSMEM;
        break;
    }
    case NV0000_CTRL_CMD_CLIENT_SET_INHERITED_SHARE_POLICY: if (w[0] != client) ++sim.leaked_names; break;
    case NV2080_CTRL_CMD_NVLINK_GET_NVLINK_STATUS: {
        /* No port in use: the record stays zero, as it came. Only the one input may be set. */
        const NV2080_CTRL_CMD_NVLINK_GET_NVLINK_STATUS_PARAMS *q = (void *)p;
        if (q->enabledLinkMask || q->enabledNvlpwMask || q->bNvleModeEnabled) ++sim.foreign;
        break;
    }
    default: break;
    }
}

/* The controls RM does not serve itself. A command with bit 15, and every command sent to an
 * NV2081_BINAPI object, goes to the GSP firmware as it is (rk_rm_firmware). These are the entries
 * of the firmware's table that the owner forwards, with the sizes found in gsp_tu10x.bin and
 * gsp_ga10x.bin of 620.85.02. What a real card writes into these records is not known: they stay
 * as they came, zero apart from the inputs, unless said otherwise below. The owner must send
 * nothing else here: anything unlisted, of another size or on another kind of object counts as
 * unknown, with the status RM's own lookup would give. */
static uint32_t sim_firmware(const NVOS54_PARAMETERS *a, const SimObject *target)
{
    static const struct { uint32_t cmd, bytes; } table[] = {
        {RK_UVM_LIMITS, 332}, {RK_FW_GPU_FLAG, 1}, {RK_ENCODER_TAKE, 4}, {RK_ENCODER_LEAVE, 4}, {RK_ENCODER_OPEN, 1},
        {RK_FW_CLOCK_DOMAINS, 8}, {RK_FW_CLOCK_KINDS, 8}, {RK_FW_CLOCK_FIXED, 520}, {RK_FW_CLOCK_STATE, 520},
        {RK_FW_PERF_HINT, 8}, {RK_FW_PERF_STATE, 2192},
        {RK_FW_BINAPI_FLAG, 2}, {RK_FW_BINAPI_LONG, 1376}, {RK_FW_BINAPI_SHORT, 176},
    };
    unsigned char *p = (void *)(uintptr_t)a->params;
    uint32_t w[4] = {0};
    if (p) memcpy(w, p, a->paramsSize < sizeof(w) ? a->paramsSize : sizeof(w));
    for (unsigned i = 0; i < sizeof(table) / sizeof(*table); ++i) {
        if (table[i].cmd != a->cmd) continue;
        const uint32_t wanted = a->cmd >> 16 == 0x2081 ? NV2081_BINAPI : NV20_SUBDEVICE_0;
        if (a->paramsSize != table[i].bytes || !p || target->kind != wanted) break;
        ++sim.firmware_asked;
        switch (a->cmd) {
        /* The encoder session controls. The made-up card has no encoder to give: no session. (On a real
         * card the firmware answers them through the open module: RTX 2080 Ti, 21 December 2026.) */
        case RK_ENCODER_OPEN: case RK_ENCODER_TAKE: case RK_ENCODER_LEAVE:
            ++sim.encoder_asked;
            return NV_ERR_NOT_SUPPORTED;
        case RK_FW_PERF_HINT:
            if (w[0] || (w[1] != 1 && w[1] != 2)) ++sim.foreign; /* the owner lets only these through */
            ++sim.hints;
            break;
        case RK_FW_CLOCK_DOMAINS: case RK_FW_GPU_FLAG: case RK_FW_BINAPI_FLAG:
            if (w[0] || w[1]) ++sim.foreign; /* no input */
            break;
        case RK_FW_CLOCK_KINDS:
            if (w[0] || w[1]) ++sim.foreign;
            memcpy(p + 4, &sim.clock_kinds, sizeof(sim.clock_kinds)); /* 0 unless a test asks for more */
            break;
        case RK_FW_CLOCK_FIXED: case RK_FW_CLOCK_STATE:
            if (w[1] > RK_FW_CLOCK_ENTRIES) ++sim.foreign;
            for (unsigned at = 8 + (w[1] <= RK_FW_CLOCK_ENTRIES ? w[1] : 0) * 16; at < RK_FW_CLOCK_BYTES; ++at) if (p[at]) { ++sim.foreign; break; }
            break;
        case RK_FW_PERF_STATE: {
            uint32_t last;
            memcpy(&last, p + RK_FW_PERF_COUNT, sizeof(last));
            if (w[2] > RK_FW_PERF_ENTRIES || last > RK_FW_PERF_ENTRIES) { ++sim.foreign; break; }
            for (unsigned at = RK_FW_PERF_FIRST + w[2] * 16; at < RK_FW_PERF_SECOND; ++at) if (p[at]) { ++sim.foreign; break; }
            for (unsigned at = RK_FW_PERF_SECOND + w[2] * 16; at < RK_FW_PERF_COUNT; ++at) if (p[at]) { ++sim.foreign; break; }
            for (unsigned at = RK_FW_PERF_THIRD + last * 36; at < RK_FW_PERF_BYTES; ++at) if (p[at]) { ++sim.foreign; break; }
            break;
        }
        case RK_FW_BINAPI_LONG: case RK_FW_BINAPI_SHORT: {
            const unsigned key = a->cmd == RK_FW_BINAPI_LONG ? RK_FW_BINAPI_LONG_KEY : RK_FW_BINAPI_SHORT_KEY;
            for (unsigned at = 0; at < a->paramsSize; ++at) if (p[at] && (at < key || at >= key + 8)) { ++sim.foreign; break; }
            break;
        }
        default: break; /* RK_UVM_LIMITS: checked by the owner's own tests */
        }
        return NV_OK;
    }
    ++sim.unknown;
    fprintf(stderr, "SIM_FIRMWARE_UNKNOWN command=%u bytes=%u kind=%u\n", a->cmd, a->paramsSize, target->kind);
    return NV_ERR_NOT_SUPPORTED;
}

static uint32_t sim_alloc(int fd, uint32_t root, uint32_t parent, uint32_t kind, void *params, uint32_t *made)
{
    (void)fd;
    if (!parent) {
        if (!rk_session_class(kind)) return NV_ERR_INVALID_CLASS;
        const uint32_t client = sim.next_client++;
        *made = sim_make(client, client, NV01_ROOT, 0)->handle;
        return NV_OK;
    }
    if ((parent != root && !sim_find(root, parent)) || !sim_find(root, root)) { ++sim.leaked_names; return NV_ERR_INVALID_OBJECT_PARENT; }
    const RKShape shape = rk_shape(kind);
    for (unsigned i = 0; params && i < shape.count; ++i) {
        uint32_t name;
        memcpy(&name, (char *)params + shape.name[i], sizeof(name));
        if (!sim_named(root, name)) return NV_ERR_INVALID_OBJECT_HANDLE;
    }
    if (kind == NVENC_SW_SESSION) {
        /* As nvencsessionConstruct: version 1 maps the first 12 KiB of the named memory. */
        const NVA0BC_ALLOC_PARAMETERS *q = params;
        const SimObject *stamps = q && q->version == NVA0BC_ALLOC_PARAMS_VER_1 ? sim_find(root, q->hMem) : NULL;
        if (!q) return NV_ERR_INVALID_ARGUMENT;
        if (q->version == NVA0BC_ALLOC_PARAMS_VER_1 && (!stamps || !stamps->cpu)) return NV_ERR_OBJECT_NOT_FOUND;
        if (stamps && stamps->bytes < NVENC_SESSION_INFO_SIZE_V1) { ++sim.foreign; return NV_ERR_INVALID_ARGUMENT; }
    }
    SimObject *o = sim_make(root, 0, kind, parent);
    if (rk_family(kind) == VOLTA_USERMODE_A) { o->cpu = sim.registers; o->bytes = 65536; }
    if (kind == RM_USER_SHARED_DATA) { o->cpu = sim.shared; o->bytes = 65536; }
    if (rk_channel_class(kind)) {
        const NV_CHANNEL_ALLOC_PARAMS *q = params;
        SimObject *userd = sim_find(root, q->hUserdMemory[0]);
        SimChannel *c = calloc(1, sizeof(*c));
        if (userd && q->userdOffset[0] + 512 <= userd->bytes) c->userd = (void *)(userd->cpu + q->userdOffset[0]);
        c->client = root;
        c->handle = o->handle;
        c->fifo = q->gpFifoOffset;
        c->entries = q->gpFifoEntries;
        c->next = sim.channels;
        sim.channels = c;
    }
    if (kind == FERMI_CONTEXT_SHARE_A) ((NV_CTXSHARE_ALLOCATION_PARAMETERS *)params)->subctxId = 1;
    *made = o->handle;
    return NV_OK;
}

static uint32_t sim_heap(NVOS32_PARAMETERS *q)
{
    if (q->function == NVOS32_FUNCTION_INFO) { q->total = q->free = 11ull << 30; return NV_OK; }
    if (q->function != NVOS32_FUNCTION_ALLOC_SIZE) { ++sim.unknown; return NV_ERR_NOT_SUPPORTED; } /* no client address comes here */
    __typeof__(q->data.AllocSize) *a = &q->data.AllocSize;
    if (!sim_named(q->hRoot, q->hObjectParent) || !sim_named(q->hRoot, q->hVASpace)) return NV_ERR_INVALID_OBJECT_HANDLE;
    const bool range = a->flags & NVOS32_ALLOC_FLAGS_VIRTUAL;
    SimObject *o = sim_make(q->hRoot, 0, 0x3e, q->hObjectParent);
    sim.asked_size = a->size;
    o->bytes = a->size = (a->size + 65535) & ~65535ull;
    if (!range && ((a->attr >> 25) & 3) == NVOS32_ATTR_LOCATION_VIDMEM) {
        o->video = true;
        const uint64_t step = (o->bytes + (2 << 20) - 1) & ~(uint64_t)((2 << 20) - 1);
        if (sim.video_used + step > SIM_VIDEO) { sim_free(q->hRoot, o->handle); return NV_ERR_NO_MEMORY; }
        o->cpu = sim.video + sim.video_used;
        sim.video_used += step;
        memset(o->cpu, 0, o->bytes); /* RM scrubs what it hands out */
    } else if (!range) {
        o->reserve = sim_scope != 0;
        o->cpu = sim_pages(o->bytes);
        if (!o->cpu) return NV_ERR_NO_MEMORY;
    }
    if (range && !(a->flags & NVOS32_ALLOC_FLAGS_FIXED_ADDRESS_ALLOCATE)) {
        static uint64_t next = 0x2000000000;
        a->offset = next;
        next += (a->size + (2 << 20) - 1) & ~(uint64_t)((2 << 20) - 1);
    }
    if (range) o->va = a->offset;
    a->limit = a->size - 1;
    a->hMemory = o->handle;
    q->total = q->free = 11ull << 30;
    return NV_OK;
}

/* --- Managed memory -----------------------------------------------------------------------
 * What Engine/Kernel/client-mm.patch and the patched nvidia-uvm do, made up: the client mm of
 * a managed task (CLIENT_MM), UVM's managed ranges in it, CPU faults (USER_FAULT, CLIENT_PAGE),
 * PTEs that go away with a revocation the kernel then waits for (at most RK_CLIENT_ACK_MS, a
 * budget of slow answers), pages in custody until the client answers (CLIENT_ACK), the GPU's
 * own faults when it touches a managed page, migrations and advice. CPU pages come from 2 MiB
 * chunks of the client's scope only, each chunk a VM object of its own, as in the reserve. */
enum { SIM_PAGE = RK_MANAGED_PAGE, SIM_CHUNK = 2 << 20, SIM_CHUNKS = 128, SIM_CHUNK_PAGES = SIM_CHUNK / SIM_PAGE };
typedef struct SimHeld { char *page; uint32_t sequence; struct SimHeld *next; } SimHeld;
typedef struct SimClient {
    long id;
    void *cookie;
    uint32_t scope, posted, acked;
    uint64_t limit, slow_us, longest_us;
    bool dead;
    unsigned late, custody, waits;
    SimHeld *held; /* oldest first */
    char *lending;
    struct SimClient *next;
} SimClient;
typedef struct SimManaged {
    uint64_t base, bytes;
    SimClient *client;
    SimUvm *space;
    char *gpu;       /* the card's copy */
    char **cpu;      /* per page: its CPU page, or none */
    uint8_t *mapped; /* per page: the client mm's PTE: 0, 1 read, 2 write */
    uint8_t *on_gpu; /* per page: the card's copy is the current one */
    struct SimManaged *next;
} SimManaged;
static struct {
    pthread_mutex_t lock;
    pthread_cond_t answered;
    SimClient *clients;
    long next_id;
    struct { char *cpu; uint32_t scope; uint8_t refs[SIM_CHUNK_PAGES]; } chunk[SIM_CHUNKS];
    RKClientRevoke revoke;
    RKClientLate late;
    /* What a test looks at. */
    unsigned faults, gpu_faults, gpu_reached, migrations, advice, revocations, acks, renewed, refused, reused_in_custody, foreign, lates;
    uint64_t custody_hits; /* allocations that skipped a page in custody */
} sim_mm = {.lock = PTHREAD_MUTEX_INITIALIZER, .answered = PTHREAD_COND_INITIALIZER};
static _Thread_local SimClient *sim_client; /* the client mm of the calling task */
static _Thread_local struct { SimClient *client; uint32_t sequence; } sim_pending;
static void sim_release(SimChannel *c, uint64_t address, uint64_t value, bool timed, bool wide);

int rk_client_hooks(RKClientRevoke revoke, RKClientLate late)
{
    pthread_mutex_lock(&sim_mm.lock);
    sim_mm.revoke = revoke;
    sim_mm.late = late;
    pthread_mutex_unlock(&sim_mm.lock);
    return 0;
}

/* Under sim_mm.lock. A page of the client's own reserve: one of its chunks, or a free chunk
 * that gets a new VM object first. Nothing from anywhere else; none beyond its limit. */
static char *sim_mm_alloc(SimClient *c)
{
    for (unsigned pass = 0; pass < 2; ++pass)
        for (unsigned i = 0; i < SIM_CHUNKS; ++i) {
            if (!sim_mm.chunk[i].cpu || sim_mm.chunk[i].scope != c->scope) continue;
            for (unsigned k = 0; k < SIM_CHUNK_PAGES; ++k) {
                if (sim_mm.chunk[i].refs[k]) continue;
                char *page = sim_mm.chunk[i].cpu + (uint64_t)k * SIM_PAGE;
                for (SimClient *o = sim_mm.clients; o; o = o->next)
                    for (SimHeld *h = o->held; h; h = h->next) if (h->page == page) ++sim_mm.reused_in_custody;
                sim_mm.chunk[i].refs[k] = 1;
                memset(page, 0, SIM_PAGE);
                return page;
            }
        }
    unsigned owned = 0;
    for (unsigned i = 0; i < SIM_CHUNKS; ++i) owned += sim_mm.chunk[i].cpu && sim_mm.chunk[i].scope == c->scope;
    if ((uint64_t)(owned + 1) * SIM_CHUNK > c->limit) { ++sim_mm.refused; return NULL; }
    for (unsigned i = 0; i < SIM_CHUNKS; ++i) {
        if (sim_mm.chunk[i].scope) continue;
        if (sim_mm.chunk[i].cpu) (void)mach_vm_deallocate(mach_task_self(), (uintptr_t)sim_mm.chunk[i].cpu, SIM_CHUNK);
        sim_mm.chunk[i].cpu = sim_pages(SIM_CHUNK); /* renewed: a view of the old one sees nothing new */
        if (!sim_mm.chunk[i].cpu) return NULL;
        ++sim_mm.renewed;
        sim_mm.chunk[i].scope = c->scope;
        memset(sim_mm.chunk[i].refs, 0, sizeof(sim_mm.chunk[i].refs));
        sim_mm.chunk[i].refs[0] = 1;
        return sim_mm.chunk[i].cpu;
    }
    ++sim_mm.refused;
    return NULL;
}

static bool sim_mm_chunk_of(const char *page, unsigned *i, unsigned *k)
{
    for (*i = 0; *i < SIM_CHUNKS; ++*i)
        if (sim_mm.chunk[*i].cpu && page >= sim_mm.chunk[*i].cpu && page < sim_mm.chunk[*i].cpu + SIM_CHUNK) {
            *k = (unsigned)((page - sim_mm.chunk[*i].cpu) / SIM_PAGE);
            return true;
        }
    return false;
}

/* Under sim_mm.lock: one reference less. A chunk with none left serves the next scope that
 * comes, after a new VM object. */
static void sim_mm_put(char *page)
{
    unsigned i, k;
    if (!page || !sim_mm_chunk_of(page, &i, &k) || !sim_mm.chunk[i].refs[k]) return;
    if (--sim_mm.chunk[i].refs[k]) return;
    for (unsigned j = 0; j < SIM_CHUNK_PAGES; ++j) if (sim_mm.chunk[i].refs[j]) return;
    sim_mm.chunk[i].scope = 0;
}

static uint32_t sim_mm_scope_of(const char *page)
{
    unsigned i, k;
    return sim_mm_chunk_of(page, &i, &k) && sim_mm.chunk[i].refs[k] ? sim_mm.chunk[i].scope : 0;
}

/* pte_clear() of a present PTE: custody, the revocation, a note for the wait. */
static void sim_mm_zap(SimManaged *m, uint64_t index)
{
    SimClient *c = m->client;
    if (!m->mapped[index]) return;
    m->mapped[index] = 0;
    pthread_mutex_lock(&sim_mm.lock);
    const uint32_t sequence = ++c->posted;
    char *page = m->cpu[index];
    unsigned i, k;
    if (page && sim_mm_chunk_of(page, &i, &k)) {
        ++sim_mm.chunk[i].refs[k];
        SimHeld *h = calloc(1, sizeof(*h)), **end = &c->held;
        *h = (SimHeld){page, sequence, NULL};
        while (*end) end = &(*end)->next;
        *end = h;
        ++c->custody;
    }
    ++sim_mm.revocations;
    if (c->cookie && sim_mm.revoke && !c->dead) sim_mm.revoke(c->cookie, m->base + index * SIM_PAGE, sequence);
    pthread_mutex_unlock(&sim_mm.lock);
    sim_pending.client = c;
    sim_pending.sequence = sequence;
}

/* The end of unmap_mapping_range(): asleep until the client answered, at most so long. */
static void sim_mm_sync(void)
{
    SimClient *c = sim_pending.client;
    if (!c) return;
    const uint32_t sequence = sim_pending.sequence;
    sim_pending.client = NULL;
    const uint64_t began = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    struct timespec limit;
    clock_gettime(CLOCK_REALTIME, &limit);
    limit.tv_nsec += (long)RK_CLIENT_ACK_MS * 1000000;
    limit.tv_sec += limit.tv_nsec / 1000000000;
    limit.tv_nsec %= 1000000000;
    pthread_mutex_lock(&sim_mm.lock);
    int timed = 0;
    while (!c->dead && (int32_t)(c->acked - sequence) < 0 && !timed) timed = pthread_cond_timedwait(&sim_mm.answered, &sim_mm.lock, &limit);
    const uint64_t us = (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - began) / 1000;
    ++c->waits;
    if (us > c->longest_us) c->longest_us = us;
    bool late = false;
    if (!c->dead) {
        if ((int32_t)(c->acked - sequence) < 0) late = true;
        else if (us > RK_CLIENT_SLOW_MS * 1000) late = (c->slow_us += us - RK_CLIENT_SLOW_MS * 1000) > RK_CLIENT_BUDGET_MS * 1000ull;
    }
    if (late) {
        c->dead = true;
        ++c->late;
        ++sim_mm.lates;
        if (c->cookie && sim_mm.late) sim_mm.late(c->cookie, sequence);
        pthread_cond_broadcast(&sim_mm.answered);
    }
    pthread_mutex_unlock(&sim_mm.lock);
}

static SimManaged *sim_mm_find(SimUvm *u, uint64_t address, uint64_t bytes)
{
    for (SimManaged *m = u ? u->managed : NULL; m; m = m->next)
        if (address >= m->base && address - m->base < m->bytes && bytes <= m->bytes - (address - m->base)) return m;
    return NULL;
}

/* Under sim.lock: pages to the card, as UVM does it: the CPU's PTEs go first, the copy
 * after the client said so, then the CPU pages go back (or into custody). */
static bool sim_mm_to_gpu(SimManaged *m, uint64_t first, uint64_t last)
{
    for (uint64_t i = first; i < last; ++i) if (m->cpu[i]) sim_mm_zap(m, i);
    sim_mm_sync();
    pthread_mutex_lock(&sim_mm.lock);
    for (uint64_t i = first; i < last; ++i) {
        if (m->cpu[i]) {
            memcpy(m->gpu + i * SIM_PAGE, m->cpu[i], SIM_PAGE);
            sim_mm_put(m->cpu[i]);
            m->cpu[i] = NULL;
            ++sim_mm.migrations;
        } else if (!m->on_gpu[i]) memset(m->gpu + i * SIM_PAGE, 0, SIM_PAGE);
        m->on_gpu[i] = 1;
    }
    pthread_mutex_unlock(&sim_mm.lock);
    return true;
}

/* Under sim.lock: pages to the CPU, unmapped. */
static bool sim_mm_to_cpu(SimManaged *m, uint64_t first, uint64_t last)
{
    bool fine = true;
    pthread_mutex_lock(&sim_mm.lock);
    for (uint64_t i = first; i < last && fine; ++i) {
        if (m->cpu[i]) continue;
        if (!(m->cpu[i] = sim_mm_alloc(m->client))) { fine = false; break; }
        if (m->on_gpu[i]) { memcpy(m->cpu[i], m->gpu + i * SIM_PAGE, SIM_PAGE); ++sim_mm.migrations; }
        m->on_gpu[i] = 0;
    }
    pthread_mutex_unlock(&sim_mm.lock);
    return fine;
}

/* The GPU touches managed memory: a replayable fault, serviced. */
static char *sim_mm_reach(SimUvm *u, uint64_t address, uint64_t bytes)
{
    SimManaged *m = sim_mm_find(u, address, bytes ? bytes : 1);
    if (!m) return NULL;
    ++sim_mm.gpu_reached;
    const uint64_t first = (address - m->base) / SIM_PAGE, last = (address - m->base + bytes + SIM_PAGE - 1) / SIM_PAGE;
    for (uint64_t i = first; i < last; ++i)
        if (!m->on_gpu[i] || m->cpu[i]) { ++sim_mm.gpu_faults; sim_mm_to_gpu(m, first, last); break; }
    return m->gpu + (address - m->base);
}

/* Under sim.lock: UVM's CPU fault handler, in the client mm of the calling task. */
static long sim_mm_fault(uint64_t address, bool write)
{
    SimClient *c = sim_client;
    SimManaged *m = NULL;
    /* Only the VMAs of the caller's own client mm: another's at the same address is not there. */
    for (SimUvm *u = sim.spaces; c && u && !m; u = u->next)
        for (m = u->managed; m && (m->client != c || address - m->base >= m->bytes); m = m->next) {}
    if (!c || !m) return -LKL_EFAULT; /* no VMA there: SIGSEGV */
    const uint64_t i = (address - m->base) / SIM_PAGE;
    ++sim_mm.faults;
    if (m->mapped[i] == 2 || (m->mapped[i] == 1 && !write)) return 1;
    if (m->mapped[i] == 1) { sim_mm_zap(m, i); sim_mm_sync(); } /* an upgrade unmaps first */
    if (!m->cpu[i] && !sim_mm_to_cpu(m, i, i + 1)) return -LKL_EFAULT; /* NV_ERR_NO_MEMORY: SIGBUS */
    m->mapped[i] = write ? 2 : 1;
    return 0;
}

static void sim_mm_free_range(SimManaged *m)
{
    for (uint64_t i = 0; i < m->bytes / SIM_PAGE; ++i) sim_mm_zap(m, i);
    sim_mm_sync();
    pthread_mutex_lock(&sim_mm.lock);
    for (uint64_t i = 0; i < m->bytes / SIM_PAGE; ++i) sim_mm_put(m->cpu[i]);
    pthread_mutex_unlock(&sim_mm.lock);
    free(m->gpu);
    free(m->cpu);
    free(m->mapped);
    free(m->on_gpu);
    free(m);
}

/* Under sim.lock: one holder of a VA space less (a file, or a managed range). */
static void sim_uvm_put(SimUvm *u)
{
    if (--u->refs) return;
    for (SimChannel *c = sim.channels; c; c = c->next) if (c->space == u) c->space = NULL;
    for (SimUvm **cur = &sim.spaces; *cur; cur = &(*cur)->next) if (*cur == u) { *cur = u->next; break; }
    while (u->ranges) { SimRange *r = u->ranges; u->ranges = r->next; free(r); }
    while (u->maps) { SimMap *m = u->maps; u->maps = m->next; free(m); }
    free(u);
    --sim.live_uvm;
}

/* Under sim.lock: what munmap of the client mm takes away. Ranges are cut where it says. */
static void sim_mm_unmap(SimClient *c, uint64_t address, uint64_t bytes)
{
    for (SimUvm *u = sim.spaces, *next; u; u = next) {
        next = u->next;
        unsigned gone = 0;
        for (SimManaged **cur = &u->managed; *cur; ) {
            SimManaged *m = *cur;
            if (m->client != c || address >= m->base + m->bytes || m->base >= address + bytes) { cur = &m->next; continue; }
            if (address <= m->base && address + bytes >= m->base + m->bytes) {
                *cur = m->next;
                sim_mm_free_range(m);
                ++gone;
                continue;
            }
            /* Partly: its pages there go, the range stays (enough for the probes). */
            const uint64_t first = address > m->base ? (address - m->base) / SIM_PAGE : 0;
            const uint64_t last = address + bytes < m->base + m->bytes ? (address + bytes - m->base) / SIM_PAGE : m->bytes / SIM_PAGE;
            for (uint64_t i = first; i < last; ++i) sim_mm_zap(m, i);
            sim_mm_sync();
            pthread_mutex_lock(&sim_mm.lock);
            for (uint64_t i = first; i < last; ++i) { sim_mm_put(m->cpu[i]); m->cpu[i] = NULL; m->on_gpu[i] = 0; }
            pthread_mutex_unlock(&sim_mm.lock);
            cur = &m->next;
        }
        while (gone--) sim_uvm_put(u);
    }
}

/* Under sim.lock: uvm_mmap() of the client's UVM file in its client mm. */
static long sim_mm_map(SimFile *f, uint64_t address, uint64_t bytes, unsigned long flags, unsigned long offset)
{
    SimClient *c = sim_client;
    SimUvm *u = f->uvm;
    if (!c) return -LKL_EOPNOTSUPP; /* this test never maps it in the host's mm */
    if (!(flags & LKL_MAP_SHARED) || !(flags & LKL_MAP_FIXED) || address != (uint64_t)offset * SIM_PAGE || !bytes || bytes % SIM_PAGE)
        return -LKL_EINVAL;
    for (SimManaged *m = u->managed; m; m = m->next) if (m->client != c) return -LKL_EPERM; /* one address space per VA space */
    sim_mm_unmap(c, address, bytes);
    for (SimRange *r = u->ranges; r; r = r->next)
        if (address < r->base + r->bytes && r->base < address + bytes) return -LKL_EINVAL; /* NV_ERR_UVM_ADDRESS_IN_USE */
    SimManaged *m = calloc(1, sizeof(*m));
    const uint64_t pages = bytes / SIM_PAGE;
    *m = (SimManaged){address, bytes, c, u, calloc(1, bytes), calloc(pages, sizeof(char *)), calloc(pages, 1), calloc(pages, 1), u->managed};
    if (!m->gpu || !m->cpu || !m->mapped || !m->on_gpu) { free(m->gpu); free(m->cpu); free(m->mapped); free(m->on_gpu); free(m); return -LKL_ENOMEM; }
    u->managed = m;
    ++u->refs; /* the VMA holds the file */
    return (long)address;
}

/* The client mm goes (its task ended, after the host detached): every range, and custody. */
static void sim_mm_end(SimClient *c)
{
    for (SimUvm *u = sim.spaces, *next; u; u = next) {
        next = u->next;
        unsigned held = 0;
        for (SimManaged **m = &u->managed; *m; ) {
            if ((*m)->client != c) { m = &(*m)->next; continue; }
            SimManaged *gone = *m;
            *m = gone->next;
            sim_mm_free_range(gone);
            ++held;
        }
        while (held--) sim_uvm_put(u);
    }
    pthread_mutex_lock(&sim_mm.lock);
    while (c->held) { SimHeld *h = c->held; c->held = h->next; sim_mm_put(h->page); free(h); --c->custody; }
    if (c->lending) sim_mm_put(c->lending);
    c->lending = NULL;
    for (SimClient **cur = &sim_mm.clients; *cur; cur = &(*cur)->next) if (*cur == c) { *cur = c->next; break; }
    pthread_cond_broadcast(&sim_mm.answered);
    pthread_mutex_unlock(&sim_mm.lock);
    free(c);
}

/* The kernel's calls of asm/client_mm.h. Anything else goes to LKL. */
static long sim_syscall(long no, long *p)
{
    if (no == RK_SYSCALL_USER_FAULT && sim_client) {
        pthread_mutex_lock(&sim.lock);
        const long rc = sim_mm_fault((uint64_t)p[0], p[1] != 0);
        pthread_mutex_unlock(&sim.lock);
        return rc;
    }
    if (no == RK_SYSCALL_CLIENT_MM) {
        if (sim_client || !p[0] || !p[1]) return -LKL_EINVAL;
        SimClient *c = calloc(1, sizeof(*c));
        pthread_mutex_lock(&sim_mm.lock);
        *c = (SimClient){.id = ++sim_mm.next_id, .cookie = (void *)p[1], .scope = (uint32_t)p[0], .limit = p[2] ? (uint64_t)p[2] : UINT64_MAX,
                         .next = sim_mm.clients};
        sim_mm.clients = c;
        pthread_mutex_unlock(&sim_mm.lock);
        sim_client = c;
        return c->id;
    }
    if (no == RK_SYSCALL_CLIENT_PAGE) {
        SimClient *c = sim_client;
        if (!c) return -LKL_EINVAL;
        pthread_mutex_lock(&sim.lock);
        pthread_mutex_lock(&sim_mm.lock);
        if (c->lending) sim_mm_put(c->lending);
        c->lending = NULL;
        long rc = p[0] ? -LKL_EFAULT : 0;
        SimManaged *m = NULL;
        for (SimUvm *u = sim.spaces; p[0] && u && !m; u = u->next)
            for (m = u->managed; m && (m->client != c || (uint64_t)p[0] - m->base >= m->bytes); m = m->next) {}
        const uint64_t i = m ? ((uint64_t)p[0] - m->base) / SIM_PAGE : 0;
        if (m && m->mapped[i] && m->cpu[i]) {
            unsigned chunk, k;
            if (sim_mm_scope_of(m->cpu[i]) != c->scope || !sim_mm_chunk_of(m->cpu[i], &chunk, &k)) { rc = -LKL_EACCES; ++sim_mm.foreign; }
            else {
                ++sim_mm.chunk[chunk].refs[k];
                c->lending = m->cpu[i];
                p[1] = (long)(uintptr_t)m->cpu[i];
                p[2] = m->mapped[i] == 2;
                p[3] = c->posted;
                rc = 0;
            }
        }
        pthread_mutex_unlock(&sim_mm.lock);
        pthread_mutex_unlock(&sim.lock);
        return rc;
    }
    if (no == RK_SYSCALL_CLIENT_ACK || no == RK_SYSCALL_CLIENT_STATE) {
        pthread_mutex_lock(&sim_mm.lock);
        SimClient *c = sim_mm.clients;
        while (c && c->id != p[0]) c = c->next;
        if (c && no == RK_SYSCALL_CLIENT_ACK) {
            uint32_t sequence = (uint32_t)p[1];
            if ((int32_t)(sequence - c->posted) > 0) sequence = c->posted; /* nobody answers the future */
            if ((int32_t)(sequence - c->acked) > 0) c->acked = sequence;
            while (c->held && (int32_t)(c->held->sequence - c->acked) <= 0) {
                SimHeld *h = c->held;
                c->held = h->next;
                sim_mm_put(h->page);
                free(h);
                --c->custody;
            }
            ++sim_mm.acks;
            pthread_cond_broadcast(&sim_mm.answered);
        } else if (c) {
            if (p[1]) { c->cookie = NULL; c->dead = true; pthread_cond_broadcast(&sim_mm.answered); }
            p[2] = c->posted;
            p[3] = c->acked;
            p[4] = c->custody;
            p[5] = c->late;
            p[6] = (long)c->longest_us;
            p[7] = (long)c->slow_us;
            unsigned owned = 0;
            for (unsigned i = 0; i < SIM_CHUNKS; ++i) owned += sim_mm.chunk[i].cpu && sim_mm.chunk[i].scope == c->scope;
            p[8] = (long)owned * SIM_CHUNK;
        }
        pthread_mutex_unlock(&sim_mm.lock);
        /* Detached: the task ends next, and its client mm with it. */
        if (c && no == RK_SYSCALL_CLIENT_STATE && p[1] && c == sim_client) {
            pthread_mutex_lock(&sim.lock);
            sim_mm_end(c);
            pthread_mutex_unlock(&sim.lock);
            sim_client = NULL;
        }
        return c ? 0 : -LKL_ESRCH;
    }
    return (lkl_syscall)(no, p);
}

/* The managed task copies the client's UVM file: the copy names the same made-up VA space. */
static struct SimOpened { int task, fd; SimUvm *uvm; struct SimOpened *next; } *sim_opened;
static int sim_fetch_file(int task, int file, unsigned user, int *stuck)
{
    const int fd = rk_fetch_file(task, file, user, stuck);
    if (fd < 0 || fd >= SIM_FD) return fd;
    pthread_mutex_lock(&sim.lock);
    for (struct SimOpened *o = sim_opened; o; o = o->next)
        if (o->task == task && o->fd == file) { sim_files[fd] = (SimFile){.node = UVM, .uvm = o->uvm}; ++o->uvm->refs; break; }
    pthread_mutex_unlock(&sim.lock);
    return fd;
}

/* Under sim.lock: UVM's managed calls, on the VA space of the file, in the caller's client mm. */
static uint32_t sim_mm_call(SimUvm *u, unsigned command, void *argument)
{
    const uint64_t *range = argument; /* every record starts with base and length */
    const uint64_t base = range[0], length = range[1];
    if (!length || (base | length) % SIM_PAGE) return NV_ERR_INVALID_ADDRESS;
    SimManaged *m = sim_mm_find(u, base, length);
    if (command == UVM_POPULATE_PAGEABLE) return NV_ERR_NOT_SUPPORTED; /* no pageable access here */
    if (!m || m->client != sim_client) return NV_ERR_INVALID_ADDRESS;
    const uint64_t first = (base - m->base) / SIM_PAGE, last = first + length / SIM_PAGE;
    /* NV_PROCESSOR_UUID_CPU_DEFAULT (nvCpuUuid.c): 73772a14-2c41-4750-a27b-d4d74e0f5ea6, as UVM keeps it. */
    const NvProcessorUuid cpu = {{0xa6, 0x5e, 0x0f, 0x4e, 0xd7, 0xd4, 0x7b, 0xa2, 0x50, 0x47, 0x41, 0x2c, 0x14, 0x2a, 0x77, 0x73}};
    switch (command) {
    case UVM_MIGRATE: {
        UVM_MIGRATE_PARAMS *q = argument;
        const bool to_gpu = !memcmp(&q->destinationUuid, &sim_uuid, sizeof(sim_uuid));
        if (!to_gpu && memcmp(&q->destinationUuid, &cpu, sizeof(cpu))) return NV_ERR_INVALID_DEVICE;
        fprintf(stderr, "SIM_MIGRATE to_gpu=%d flags=%u semaphore=%d payload=%u numa=%d\n", to_gpu, q->flags, q->semaphoreAddress != 0,
                q->semaphorePayload, q->cpuNumaNode);
        if (q->flags & ~UVM_MIGRATE_FLAG_ASYNC) return NV_ERR_INVALID_ARGUMENT;
        /* uvm_api_migrate() takes a semaphore only in a semaphore pool, and the owner makes
         * none (uvm_pool(): external ranges of the client's RM memory). */
        if (q->semaphoreAddress) return NV_ERR_INVALID_ADDRESS;
        if (!(to_gpu ? sim_mm_to_gpu(m, first, last) : sim_mm_to_cpu(m, first, last))) return NV_ERR_NO_MEMORY;
        if (q->semaphoreAddress) { SimChannel fake = {.space = u}; sim_release(&fake, q->semaphoreAddress, q->semaphorePayload, false, false); }
        return NV_OK;
    }
    case UVM_SET_PREFERRED_LOCATION: {
        const UVM_SET_PREFERRED_LOCATION_PARAMS *q = argument;
        ++sim_mm.advice;
        return memcmp(&q->preferredLocation, &sim_uuid, sizeof(sim_uuid)) && memcmp(&q->preferredLocation, &cpu, sizeof(cpu)) ?
               NV_ERR_INVALID_DEVICE : NV_OK;
    }
    case UVM_SET_ACCESSED_BY: case UVM_UNSET_ACCESSED_BY: {
        const UVM_SET_ACCESSED_BY_PARAMS *q = argument;
        ++sim_mm.advice;
        return memcmp(&q->accessedByUuid, &sim_uuid, sizeof(sim_uuid)) && memcmp(&q->accessedByUuid, &cpu, sizeof(cpu)) ?
               NV_ERR_INVALID_DEVICE : NV_OK;
    }
    case UVM_UNSET_PREFERRED_LOCATION: case UVM_ENABLE_READ_DUPLICATION: case UVM_DISABLE_READ_DUPLICATION:
        ++sim_mm.advice;
        return NV_OK;
    case UVM_DISCARD:
        for (uint64_t i = first; i < last; ++i) sim_mm_zap(m, i);
        sim_mm_sync();
        pthread_mutex_lock(&sim_mm.lock);
        for (uint64_t i = first; i < last; ++i) { sim_mm_put(m->cpu[i]); m->cpu[i] = NULL; m->on_gpu[i] = 0; }
        pthread_mutex_unlock(&sim_mm.lock);
        return NV_OK;
    default: return NV_ERR_NOT_SUPPORTED;
    }
}

static uint32_t sim_uvm(SimFile *f, unsigned command, void *argument)
{
    SimUvm *u = f->uvm;
    if (sim_scope) ++sim.scoped_by_uvm;
    if (sim.fail_uvm == command) { sim.fail_uvm = 0; return NV_ERR_NO_MEMORY; }
    if (command == UVM_INITIALIZE) {
        if (u && u->started) return u->flags == ((UVM_INITIALIZE_PARAMS *)argument)->flags ? NV_OK : NV_ERR_INVALID_ARGUMENT;
        u->started = true;
        u->flags = ((UVM_INITIALIZE_PARAMS *)argument)->flags;
        return NV_OK;
    }
    if (command == UVM_MM_INITIALIZE) {
        SimFile *other = &sim_files[((UVM_MM_INITIALIZE_PARAMS *)argument)->uvmFd % SIM_FD];
        return other->node == UVM && other->uvm->started ? NV_WARN_NOTHING_TO_DO : NV_ERR_INVALID_ARGUMENT;
    }
    if (!u->started) return NV_ERR_ILLEGAL_ACTION;
    switch (command) {
    case UVM_PAGEABLE_MEM_ACCESS: ((UVM_PAGEABLE_MEM_ACCESS_PARAMS *)argument)->pageableMemAccess = NV_FALSE; return NV_OK;
    case UVM_REGISTER_GPU: {
        UVM_REGISTER_GPU_PARAMS *q = argument;
        if (memcmp(&q->gpu_uuid, &sim_uuid, sizeof(sim_uuid)) || u->gpu) return NV_ERR_INVALID_DEVICE;
        q->numaNodeId = -1;
        u->gpu = true;
        return NV_OK;
    }
    case UVM_UNREGISTER_GPU: u->gpu = false; u->space = u->space_client = 0; return NV_OK;
    case UVM_REGISTER_GPU_VASPACE: {
        UVM_REGISTER_GPU_VASPACE_PARAMS *q = argument;
        SimObject *o = sim_find(q->hClient, q->hVaSpace);
        if (o && o->owner != &sim_worker) ++sim.foreign;
        if (!u->gpu || u->space || !o || o->kind != FERMI_VASPACE_A || sim_files[q->rmCtrlFd % SIM_FD].node != CONTROL) return NV_ERR_INVALID_DEVICE;
        u->space_client = q->hClient;
        u->space = q->hVaSpace;
        return NV_OK;
    }
    case UVM_UNREGISTER_GPU_VASPACE: u->space = u->space_client = 0; return NV_OK;
    case UVM_REGISTER_CHANNEL: {
        UVM_REGISTER_CHANNEL_PARAMS *q = argument;
        SimObject *o = sim_find(q->hClient, q->hChannel);
        if (o && o->owner != &sim_worker) ++sim.foreign;
        for (SimChannel *c = sim.channels; u->space && o && c; c = c->next)
            if (c->client == q->hClient && c->handle == q->hChannel && !c->space) { c->space = u; return NV_OK; }
        return NV_ERR_INVALID_CHANNEL;
    }
    case UVM_UNREGISTER_CHANNEL: {
        UVM_UNREGISTER_CHANNEL_PARAMS *q = argument;
        for (SimChannel *c = sim.channels; c; c = c->next)
            if (c->client == q->hClient && c->handle == q->hChannel && c->space == u) { c->space = NULL; return NV_OK; }
        return NV_ERR_INVALID_CHANNEL;
    }
    case UVM_CREATE_EXTERNAL_RANGE: case UVM_MAP_DYNAMIC_PARALLELISM_REGION: {
        const UVM_CREATE_EXTERNAL_RANGE_PARAMS *q = argument; /* both start with base and length */
        for (SimRange *r = u->ranges; r; r = r->next)
            if (q->base < r->base + r->bytes && r->base < q->base + q->length) return NV_ERR_UVM_ADDRESS_IN_USE;
        SimRange *r = calloc(1, sizeof(*r));
        *r = (SimRange){q->base, q->length, command == UVM_CREATE_EXTERNAL_RANGE, u->ranges};
        u->ranges = r;
        return NV_OK;
    }
    case UVM_MAP_EXTERNAL_ALLOCATION: {
        const UVM_MAP_EXTERNAL_ALLOCATION_PARAMS *q = argument;
        SimObject *o = sim_find(q->hClient, q->hMemory);
        if (o && o->owner != &sim_worker) ++sim.foreign;
        if (!u->space || !o || !o->cpu || q->gpuAttributesCount != 1 || memcmp(&q->perGpuAttributes[0].gpuUuid, &sim_uuid, sizeof(sim_uuid)) ||
            q->offset > o->bytes || q->length > o->bytes - q->offset) return NV_ERR_INVALID_ARGUMENT;
        for (SimRange *r = u->ranges; r; r = r->next) {
            if (!r->open || q->base < r->base || q->base + q->length > r->base + r->bytes) continue;
            SimMap *m = calloc(1, sizeof(*m));
            *m = (SimMap){q->base, q->length, o->cpu + q->offset, u->maps};
            u->maps = m;
            return NV_OK;
        }
        return NV_ERR_INVALID_ADDRESS;
    }
    case UVM_UNMAP_EXTERNAL: case UVM_FREE: {
        const uint64_t base = *(const uint64_t *)argument;
        uint64_t end = base + (command == UVM_UNMAP_EXTERNAL ? ((const uint64_t *)argument)[1] : 0);
        bool found = command == UVM_UNMAP_EXTERNAL;
        for (SimRange **r = &u->ranges; command == UVM_FREE && *r; r = &(*r)->next) {
            SimRange *gone = *r;
            if (gone->base != base) continue;
            end = base + gone->bytes;
            *r = gone->next;
            free(gone);
            found = true;
            break;
        }
        for (SimMap **m = &u->maps; *m; ) {
            SimMap *gone = *m;
            if (gone->base < base || gone->base >= end) { m = &gone->next; continue; }
            *m = gone->next;
            free(gone);
        }
        return found ? NV_OK : NV_ERR_INVALID_ADDRESS;
    }
    case UVM_VALIDATE_VA_RANGE: {
        const UVM_VALIDATE_VA_RANGE_PARAMS *q = argument;
        for (SimRange *r = u->ranges; r; r = r->next) if (r->base == q->base && r->bytes == q->length) return NV_OK;
        /* A managed range too: libcuda asks after its mmap, from its own file (uvm_api_validate_va_range). */
        for (SimManaged *m = u->managed; m; m = m->next) if (m->base == q->base && m->bytes == q->length) return NV_OK;
        return NV_ERR_INVALID_ADDRESS;
    }
    case UVM_MIGRATE: case UVM_SET_PREFERRED_LOCATION: case UVM_UNSET_PREFERRED_LOCATION: case UVM_SET_ACCESSED_BY:
    case UVM_UNSET_ACCESSED_BY: case UVM_ENABLE_READ_DUPLICATION: case UVM_DISABLE_READ_DUPLICATION: case UVM_POPULATE_PAGEABLE:
    case UVM_DISCARD:
        return sim_mm_call(u, command, argument);
    default: ++sim.unknown; return NV_ERR_NOT_SUPPORTED;
    }
}

static size_t sim_uvm_status(unsigned command)
{
#define AT(name) case name: return offsetof(name##_PARAMS, rmStatus)
    switch (command) {
    AT(UVM_INITIALIZE); AT(UVM_MM_INITIALIZE); AT(UVM_PAGEABLE_MEM_ACCESS); AT(UVM_REGISTER_GPU); AT(UVM_UNREGISTER_GPU);
    AT(UVM_REGISTER_GPU_VASPACE); AT(UVM_UNREGISTER_GPU_VASPACE); AT(UVM_REGISTER_CHANNEL); AT(UVM_UNREGISTER_CHANNEL);
    AT(UVM_CREATE_EXTERNAL_RANGE); AT(UVM_MAP_EXTERNAL_ALLOCATION); AT(UVM_UNMAP_EXTERNAL); AT(UVM_FREE);
    AT(UVM_VALIDATE_VA_RANGE); AT(UVM_MAP_DYNAMIC_PARALLELISM_REGION);
    AT(UVM_MIGRATE); AT(UVM_SET_PREFERRED_LOCATION); AT(UVM_UNSET_PREFERRED_LOCATION); AT(UVM_SET_ACCESSED_BY); AT(UVM_UNSET_ACCESSED_BY);
    AT(UVM_ENABLE_READ_DUPLICATION); AT(UVM_DISABLE_READ_DUPLICATION); AT(UVM_POPULATE_PAGEABLE); AT(UVM_DISCARD);
    default: return 0;
    }
#undef AT
}

/* Under sim.lock, on the worker's thread */
static void sim_no_event(int fd)
{
    const int task = (int)lkl_sys_getpid();
    for (SimEvent *e = sim.events; e; e = e->next) if (e->task == task && e->fd == fd) e->gone = true;
}
/* Under sim.lock, on the GPU's thread: its interrupt. RM wakes who waits for that engine, this one everybody. */
static void sim_interrupt(void)
{
    for (SimEvent **at = &sim.events; *at;) {
        SimEvent *e = *at;
        if (e->gone) {
            if (e->copy >= 0) (void)lkl_sys_close((unsigned)e->copy);
            *at = e->next;
            free(e);
            continue;
        }
        const long process = e->copy < 0 ? lkl_sys_pidfd_open(e->task, 0) : -1;
        if (process >= 0) { e->copy = (int)lkl_sys_pidfd_getfd((int)process, e->fd, 0); (void)lkl_sys_close((unsigned)process); }
        const uint64_t one = 1;
        if (e->copy >= 0) (void)lkl_sys_write((unsigned)e->copy, (const char *)&one, sizeof(one));
        at = &e->next;
    }
}
/* As nvidia_poll: the event is over once it was reported. The first file is the owner's own. */
static long sim_ppoll(struct lkl_pollfd *files, unsigned count, struct __lkl__kernel_timespec *limit, const lkl_sigset_t *mask, size_t bytes)
{
    const long ready = lkl_sys_ppoll(files, count, limit, mask, bytes);
    uint64_t drained;
    for (unsigned i = 1; i < count; ++i) if (files[i].fd >= 0 && files[i].revents & LKL_POLLIN) (void)lkl_sys_read((unsigned)files[i].fd, (char *)&drained, sizeof(drained));
    return ready;
}

static long sim_rm(int fd, unsigned request, void *argument)
{
    const unsigned size = (request >> 16) & 16383;
    switch (request & 255) {
    case NV_ESC_CARD_INFO: {
        nv_ioctl_card_info_t *c = argument;
        memset(c, 0, size);
        c->valid = 1;
        c->pci_info.vendor_id = 0x10de;
        c->pci_info.device_id = (uint16_t)sim_chip->device;
        c->pci_info.bus = 1;
        c->gpu_id = SIM_GPU_ID;
        return 0;
    }
    case NV_ESC_CHECK_VERSION_STR: ((nv_ioctl_rm_api_version_t *)argument)->reply = NV_RM_API_VERSION_REPLY_RECOGNIZED; return 0;
    case NV_ESC_NUMA_INFO: {
        nv_ioctl_numa_info_t *q = argument;
        q->nid = -1;
        q->status = NV_IOCTL_NUMA_STATUS_DISABLED;
        q->memblock_size = sim.block_bytes;
        return 0;
    }
    case NV_ESC_SYS_PARAMS: {
        /* As nv.c: on the control file only; one value for everybody, set by the first caller. */
        const nv_ioctl_sys_params_t *q = argument;
        if (sim_files[fd % SIM_FD].node != CONTROL) return -LKL_EINVAL;
        if (!sim.block_bytes) sim.block_bytes = q->memblock_size;
        return sim.block_bytes == q->memblock_size ? 0 : -LKL_EBUSY;
    }
    case NV_ESC_REGISTER_FD: case NV_ESC_WAIT_OPEN_COMPLETE: case NV_ESC_ATTACH_GPUS_TO_FD: return 0;
    case NV_ESC_ALLOC_OS_EVENT: case NV_ESC_FREE_OS_EVENT: {
        nv_ioctl_alloc_os_event_t *e = argument;
        e->Status = sim_named(e->hClient, e->hDevice) && sim_files[e->fd % SIM_FD].node ? NV_OK : NV_ERR_INVALID_ARGUMENT;
        if (e->Status) return 0;
        sim_no_event((int)e->fd);
        if ((request & 255) == NV_ESC_FREE_OS_EVENT) return 0;
        SimEvent *event = calloc(1, sizeof(*event));
        *event = (SimEvent){(int)lkl_sys_getpid(), (int)e->fd, -1, false, sim.events};
        sim.events = event;
        return 0;
    }
    case NV_ESC_RM_ALLOC:
        if (size == sizeof(NVOS64_PARAMETERS)) {
            NVOS64_PARAMETERS *a = argument;
            a->status = sim_alloc(fd, a->hRoot, a->hObjectParent, a->hClass, (void *)(uintptr_t)a->pAllocParms, &a->hObjectNew);
        } else {
            NVOS21_PARAMETERS *a = argument;
            a->status = sim_alloc(fd, a->hRoot, a->hObjectParent, a->hClass, (void *)(uintptr_t)a->pAllocParms, &a->hObjectNew);
        }
        return 0;
    case NV_ESC_RM_FREE: {
        /* A name the client does not have: NV_OK from RM (RS_COMPATABILITY_MODE, serverFreeResourceTree),
         * NV_ERR_INVALID_CLIENT-like for a root nobody has. The owner answers the first by itself and
         * sends neither, so each one that arrives here is counted. */
        NVOS00_PARAMETERS *a = argument;
        const bool found = sim_find(a->hRoot, a->hObjectOld) != NULL;
        a->status = found || sim_find(a->hRoot, a->hRoot) ? NV_OK : NV_ERR_INVALID_OBJECT_HANDLE;
        if (found) sim_free(a->hRoot, a->hObjectOld);
        else ++sim.leaked_names;
        return 0;
    }
    case NV_ESC_RM_CONTROL: {
        NVOS54_PARAMETERS *a = argument;
        const SimObject *target = sim_find(a->hClient, a->hObject);
        if (!target) { ++sim.leaked_names; a->status = NV_ERR_INVALID_OBJECT_HANDLE; return 0; }
        ++sim.controls;
        sim.last_control = a->cmd;
        if (rk_rm_firmware(a->cmd) || target->kind == NV2081_BINAPI) { a->status = sim_firmware(a, target); return 0; }
        if (rk_rm_unknown(a->cmd)) {
            /* RM's lookup fails. The owner answers this itself and must not ask. */
            ++sim.unknown;
            fprintf(stderr, "SIM_CONTROL_UNKNOWN command=%u\n", a->cmd);
            a->status = NV_ERR_NOT_SUPPORTED;
            return 0;
        }
        if (a->cmd == NV0000_CTRL_CMD_SYSTEM_GET_P2P_CAPS_MATRIX) {
            /* As cliresCtrlCmdSystemGetP2pCapsMatrix: the counts, then every card has to be a known one.
             * What a card can do with itself is left zero here (nothing), which is made up. */
            const NV0000_CTRL_SYSTEM_GET_P2P_CAPS_MATRIX_PARAMS *q = (void *)(uintptr_t)a->params;
            a->status = a->paramsSize != sizeof(*q) || !q->grpACount || q->grpACount > NV0000_CTRL_SYSTEM_MAX_P2P_GROUP_GPUS ||
                        q->grpBCount > NV0000_CTRL_SYSTEM_MAX_P2P_GROUP_GPUS ? NV_ERR_INVALID_ARGUMENT : NV_OK;
            for (unsigned i = 0; !a->status && i < q->grpACount; ++i) if (q->gpuIdGrpA[i] != SIM_GPU_ID) { ++sim.foreign; a->status = NV_ERR_INVALID_ARGUMENT; }
            for (unsigned i = 0; !a->status && i < q->grpBCount; ++i) if (q->gpuIdGrpB[i] != SIM_GPU_ID) { ++sim.foreign; a->status = NV_ERR_INVALID_ARGUMENT; }
            return 0;
        }
        if (a->cmd == NV0000_CTRL_OS_UNIX_CMD_MEMACCT_GET_LIMITS) {
            /* As cliresCtrlCmdOsUnixMemacctGetLimits for a process whose cgroup has no limit for any
             * card: count 0 and NV_ERR_NOT_SUPPORTED. A descriptor must never arrive. */
            NV0000_CTRL_OS_UNIX_MEMACCT_GET_LIMITS_PARAMS *q = (void *)(uintptr_t)a->params;
            if (a->paramsSize != sizeof(*q) || q->cgroupFd != NV0000_CTRL_CMD_OS_UNIX_MEMACCT_CURRENT_PROCESS) ++sim.foreign;
            else q->count = 0;
            a->status = NV_ERR_NOT_SUPPORTED;
            return 0;
        }
        if (a->cmd == NVA0BC_CTRL_CMD_NVENC_SW_SESSION_UPDATE_INFO) {
            /* An address in this record would be read by RM: none may arrive. */
            const NVA0BC_CTRL_NVENC_SW_SESSION_UPDATE_INFO_PARAMS *q = (void *)(uintptr_t)a->params;
            if (target->kind != NVENC_SW_SESSION || a->paramsSize != sizeof(*q) || q->timestampBuffer || q->timestampBufferSize) ++sim.foreign;
        }
        if (a->cmd == NVA0BC_CTRL_CMD_NVENC_SW_SESSION_UPDATE_INFO_V2) {
            const NVA0BC_CTRL_NVENC_SW_SESSION_UPDATE_INFO_V2_PARAMS *q = (void *)(uintptr_t)a->params;
            if (target->kind != NVENC_SW_SESSION || a->paramsSize != sizeof(*q)) ++sim.foreign;
            else if (q->timestampBufferSize > NVA0BC_CTRL_CMD_NVENC_MAX_BUFFER_ENTRIES) { a->status = NV_ERR_INVALID_ARGUMENT; return 0; }
        }
        sim_answer(a->cmd, a->hClient, (void *)(uintptr_t)a->params, a->paramsSize);
        a->status = a->cmd == NV2080_CTRL_CMD_GPU_QUERY_ECC_STATUS ? NV_ERR_NOT_SUPPORTED : NV_OK; /* no ECC on a GeForce */
        return 0;
    }
    case NV_ESC_RM_SHARE: {
        /* As serverShareResourceAccess: the kind of policy, for CLIENT the two clients, then the object. RM takes
         * any policy for an object of the caller. The owner sends only kinds RM knows, with names that exist:
         * anything else that arrives is counted. */
        NVOS57_PARAMETERS *a = argument;
        const RS_SHARE_POLICY *q = &a->sharePolicy;
        const SimObject *to = q->type == RS_SHARE_TYPE_CLIENT ? sim_find(q->target, q->target) : NULL;
        if (q->type >= RS_SHARE_TYPE_MAX) { ++sim.foreign; a->status = NV_ERR_INVALID_ARGUMENT; }
        else if (!sim_find(a->hClient, a->hClient) || (q->type == RS_SHARE_TYPE_CLIENT && !to)) { ++sim.leaked_names; a->status = NV_ERR_INVALID_OBJECT_HANDLE; }
        else if (!sim_find(a->hClient, a->hObject)) { ++sim.leaked_names; a->status = NV_ERR_OBJECT_NOT_FOUND; }
        else {
            if (to && to->owner != &sim_worker) ++sim.foreign; /* another worker's client */
            ++sim.shares;
            sim.last_share = *q;
            a->status = NV_OK;
        }
        return 0;
    }
    case NV_ESC_RM_VID_HEAP_CONTROL: ((NVOS32_PARAMETERS *)argument)->status = sim_heap(argument); return 0;
    case NV_ESC_RM_DUP_OBJECT: {
        NVOS55_PARAMETERS *a = argument;
        SimObject *from = sim_find(a->hClientSrc, a->hObjectSrc);
        if (!from) { a->status = NV_ERR_INVALID_OBJECT_HANDLE; return 0; }
        SimObject *o = sim_make(a->hClient, 0, from->kind, a->hParent);
        o->cpu = from->cpu;
        o->bytes = from->bytes;
        o->video = from->video;
        o->reserve = from->reserve;
        a->hObject = o->handle;
        a->status = NV_OK;
        return 0;
    }
    case NV_ESC_RM_MAP_MEMORY: {
        nv_ioctl_nvos33_parameters_with_fd *a = argument;
        SimObject *o = sim_find(a->params.hClient, a->params.hMemory);
        if (!o || !o->cpu || a->params.length > o->bytes) { a->params.status = NV_ERR_INVALID_ARGUMENT; return 0; }
        sim_files[a->fd % SIM_FD].view = o;
        a->params.pLinearAddress = (NvP64)SIM_LINEAR;
        a->params.status = NV_OK;
        return 0;
    }
    case NV_ESC_RM_UNMAP_MEMORY: ((NVOS34_PARAMETERS *)argument)->status = NV_OK; return 0;
    case NV_ESC_RM_UPDATE_DEVICE_MAPPING_INFO: ((NVOS56_PARAMETERS *)argument)->status = NV_OK; return 0;
    case NV_ESC_RM_ALLOC_CONTEXT_DMA2: {
        /* NVOS39 (rmapi_deprecated_alloc_ctxdma.c): a context DMA over memory of the same client, the name
         * by value. libnvcuvid makes one for its decoder; only names are checked here, as in RM. */
        NVOS39_PARAMETERS *q = argument;
        const uint32_t root = q->hObjectParent;
        if (q->hClass != NV01_CONTEXT_DMA || !q->hObjectNew || !sim_find(root, root) || sim_find(root, q->hObjectNew) ||
            !sim_find(root, q->hMemory) || (q->hSubDevice && !sim_find(root, q->hSubDevice))) {
            if (!sim_find(root, q->hMemory)) ++sim.leaked_names;
            q->status = NV_ERR_INVALID_ARGUMENT;
            return 0;
        }
        (void)sim_make(root, q->hObjectNew, NV01_CONTEXT_DMA, root);
        q->status = NV_OK;
        return 0;
    }
    case NV_ESC_RM_ALLOC_MEMORY: {
        /* NVOS02 for system memory (rmapi_deprecated_allocmemory.c): the name comes by value, RM gives
         * whole pages of its own (pools off) and, with the DEFAULT mapping, maps them into the file given,
         * returning the address there. Asked by libnvcuvid's decoder (176 bytes, 384 KiB). */
        nv_ioctl_nvos02_parameters_with_fd *a = argument;
        NVOS02_PARAMETERS *q = &a->params;
        const bool map = q->flags >> 30 == NVOS02_FLAGS_MAPPING_DEFAULT;
        if ((q->hClass == NV01_MEMORY_LOCAL_PRIVILEGED || q->hClass == NV01_MEMORY_LOCAL_USER) && q->flags == NVOS02_FLAGS_ALLOC_NONE << 16) {
            /* An object that names all of video memory and gives none of it (_rmAllocMemoryLocalPrivileged): the Vulkan driver. */
            if (!sim_named(q->hRoot, q->hObjectParent)) { q->status = NV_ERR_INVALID_OBJECT_HANDLE; return 0; }
            (void)sim_make(q->hRoot, q->hObjectNew, q->hClass, q->hObjectParent);
            q->limit = 0xffffffff;
            q->status = NV_OK;
            return 0;
        }
        if (q->hClass != NV01_MEMORY_SYSTEM || !q->hObjectNew || sim_find(q->hRoot, q->hObjectNew) ||
            !sim_named(q->hRoot, q->hObjectParent) || q->limit >= (256ull << 20) || (map && (a->fd < 0 || a->fd >= SIM_FD))) {
            if (q->hClass != NV01_MEMORY_SYSTEM) ++sim.unknown;
            q->status = NV_ERR_INVALID_ARGUMENT;
            return 0;
        }
        SimObject *o = sim_make(q->hRoot, q->hObjectNew, NV01_MEMORY_SYSTEM, q->hObjectParent);
        o->bytes = (q->limit + 65536) & ~65535ull;
        o->reserve = sim_scope != 0;
        o->cpu = sim_pages(o->bytes);
        if (!o->cpu) { sim_free(q->hRoot, o->handle); q->status = NV_ERR_NO_MEMORY; return 0; }
        if (map) {
            sim_files[a->fd].view = o;
            q->pMemory = (NvP64)SIM_LINEAR;
        }
        q->status = NV_OK;
        return 0;
    }
    case NV_ESC_RM_MAP_MEMORY_DMA: {
        /* Memory into a GPU address space of the same client, as dmaMapMemory: the address RM
         * chose (64 KiB aligned), or the one asked with DMA_OFFSET_FIXED. Asked by libnvcuvid. */
        NVOS46_PARAMETERS *a = argument;
        SimObject *memory = sim_find(a->hClient, a->hMemory);
        if (!sim_find(a->hClient, a->hDevice) || !sim_find(a->hClient, a->hDma) || !memory) {
            ++sim.leaked_names;
            a->status = NV_ERR_INVALID_OBJECT_HANDLE;
            return 0;
        }
        /* Sizes are known here only for heap memory and the fixed pages; the rest is taken as asked. */
        if (!a->length && memory->bytes > a->offset) a->length = memory->bytes - a->offset;
        if (!a->length || (memory->bytes && a->offset + a->length > memory->bytes)) { a->status = NV_ERR_INVALID_LIMIT; return 0; }
        /* Into a range of GPU addresses the client reserved (a heap VIRTUAL object): at the offset or the address it
         * gives; elsewhere RM picks the address. */
        SimObject *dma = sim_find(a->hClient, a->hDma);
        const bool fixed = FLD_TEST_DRF(OS46, _FLAGS, _DMA_OFFSET_FIXED, _TRUE, a->flags);
        if (dma->va) {
            if (!fixed) a->dmaOffset += dma->va; /* relative to the range (dmaAllocMap) */
            if (a->dmaOffset < dma->va || a->dmaOffset - dma->va + a->length > dma->bytes) { a->status = NV_ERR_INVALID_OFFSET; return 0; }
        } else if (!fixed) {
            if (!sim.next_dma) sim.next_dma = 1ull << 36;
            a->dmaOffset = sim.next_dma;
            sim.next_dma += (a->length + 65535) & ~65535ull;
        }
        if (getenv("SIM_TRACE_METHODS"))
            fprintf(stderr, "SIM_MAP_DMA client=%x dma=%x kind=%x memory_kind=%x offset=%llu length=%llu flags=%x address=%llx\n", a->hClient,
                a->hDma, sim_find(a->hClient, a->hDma)->kind, memory->kind, (unsigned long long)a->offset, (unsigned long long)a->length,
                a->flags, (unsigned long long)a->dmaOffset);
        if (memory->cpu && a->offset < memory->bytes) {
            struct SimRmSpace *rm = sim_rm_space(a->hClient, true);
            SimMap *m = calloc(1, sizeof(*m));
            *m = (SimMap){a->dmaOffset, a->length, memory->cpu + a->offset, rm->maps};
            rm->maps = m;
        }
        ++sim.binds;
        a->status = NV_OK;
        return 0;
    }
    case NV_ESC_RM_UNMAP_MEMORY_DMA: {
        NVOS47_PARAMETERS *a = argument;
        a->status = sim_find(a->hClient, a->hDevice) && sim_find(a->hClient, a->hDma) ? NV_OK : NV_ERR_INVALID_OBJECT_HANDLE;
        struct SimRmSpace *rm = a->status ? NULL : sim_rm_space(a->hClient, false);
        for (SimMap **m = rm ? &rm->maps : NULL; m && *m; m = &(*m)->next)
            if ((*m)->base == a->dmaOffset) { SimMap *gone = *m; *m = gone->next; free(gone); break; }
        return 0;
    }
    default: ++sim.unknown; return -LKL_EINVAL;
    }
}

static long sim_ioctl(unsigned fd, unsigned request, unsigned long argument)
{
    SimFile *f = &sim_files[fd % SIM_FD];
    if (!f->node) return -LKL_ENOTTY;
    pthread_mutex_lock(&sim.lock);
    long rc = 0;
    if (f->node == UVM) {
        const size_t at = sim_uvm_status(request);
        if (!at) { ++sim.unknown; rc = -LKL_EINVAL; }
        else {
            const uint32_t status = sim_uvm(f, request, (void *)argument);
            memcpy((char *)argument + at, &status, sizeof(status));
        }
    } else rc = sim_rm((int)fd, request, (void *)argument);
    pthread_mutex_unlock(&sim.lock);
    return rc;
}

static const char *const sim_text[][2] = {
    {"/proc/driver/nvidia/params", "ModifyDeviceFiles: 1\nDeviceFileMode: 438\nEnableStreamMemOPs: 0\nEnableUserNUMAManagement: 1\n"},
    {"/proc/driver/nvidia/version", "NVRM version: NVIDIA UNIX Open Kernel Module for aarch64  620.85.02  Release Build\n"},
    {"/sys/module/nvidia/initstate", "live\n"}, {"/sys/module/nvidia_uvm/initstate", "live\n"},
    /* The character devices as the modules register them: "nvidia" and "nvidiactl" on major 195 (nv.c), "nvidia-uvm"
     * on a major the kernel picks, 249 on the real owner (its log of 21 December 2026). The other lines are made up. */
    {"/proc/devices", "Character devices:\n  1 mem\n  5 /dev/tty\n  5 /dev/console\n 10 misc\n195 nvidia\n195 nvidiactl\n249 nvidia-uvm\n\n"
                      "Block devices:\n"},
    {"/proc/sys/kernel/modprobe", "/sbin/modprobe\n"}, /* the kernel's default; no such program exists for a client */
    {"/proc/meminfo", "MemTotal:        4194304 kB\nMemFree:         3145728 kB\nMemAvailable:    3145728 kB\n"}, /* made up */
    /* No /sys/devices/system/memory/block_size_bytes: the owner's kernel has no memory blocks, so the libraries
     * read nothing there and never send NV_ESC_SYS_PARAMS, on a card or here. */
};
_Static_assert(sizeof(sim_text) / sizeof(*sim_text) <= 10, "one digit names each file");
enum { SIM_UVM_MAJOR = 249 };

static unsigned sim_node(const char *path)
{
    return !strcmp(path, "/dev/nvidiactl") ? CONTROL : !strcmp(path, "/dev/nvidia0") ? GPU : !strcmp(path, "/dev/nvidia-uvm") ? UVM :
           !strcmp(path, "/sys/module/lkl_export/parameters/scope") ? SIM_SCOPE : 0;
}

static long sim_openat(int root, const char *path, int flags, int mode)
{
    for (unsigned i = 0; i < sizeof(sim_text) / sizeof(*sim_text); ++i) {
        if (strcmp(path, sim_text[i][0])) continue;
        const char name[] = {'/', 's', 'i', 'm', (char)('0' + i), 0};
        return lkl_sys_openat(LKL_AT_FDCWD, name, flags, mode);
    }
    const unsigned node = sim_node(path);
    if (!node) return lkl_sys_openat(root, path, flags, mode);
    /* A real descriptor, so that poll, fcntl and pidfd_getfd work on it. */
    const long raw = lkl_sys_eventfd2(0, LKL_O_CLOEXEC | LKL_O_NONBLOCK);
    const long fd = raw < 0 ? raw : lkl_sys_fcntl((unsigned)raw, LKL_F_DUPFD_CLOEXEC, 16);
    if (raw >= 0) (void)lkl_sys_close((unsigned)raw);
    if (fd < 0) return fd;
    sim_files[fd] = (SimFile){.node = node};
    if (node == UVM) {
        SimUvm *u = calloc(1, sizeof(*u));
        struct SimOpened *opened = calloc(1, sizeof(*opened));
        u->owner = &sim_worker;
        u->refs = 1;
        pthread_mutex_lock(&sim.lock);
        *opened = (struct SimOpened){(int)lkl_sys_getpid(), (int)fd, u, sim_opened};
        sim_opened = opened;
        sim_files[fd].uvm = u;
        u->next = sim.spaces;
        sim.spaces = u;
        ++sim.uvm_files;
        ++sim.live_uvm;
        pthread_mutex_unlock(&sim.lock);
    }
    return fd;
}

static long sim_close(unsigned fd)
{
    SimFile *f = fd < SIM_FD ? &sim_files[fd] : NULL;
    if (f && f->node == UVM) {
        pthread_mutex_lock(&sim.lock);
        SimUvm *u = f->uvm;
        const int task = (int)lkl_sys_getpid();
        for (struct SimOpened **o = &sim_opened; *o; o = &(*o)->next)
            if ((*o)->task == task && (*o)->fd == (int)fd) { struct SimOpened *gone = *o; *o = gone->next; free(gone); break; }
        /* The client's file and the managed task's copy, and every managed range, hold it. */
        sim_uvm_put(u);
        pthread_mutex_unlock(&sim.lock);
    }
    if (f && (f->node == GPU || f->node == CONTROL)) {
        pthread_mutex_lock(&sim.lock);
        sim_no_event((int)fd);
        pthread_mutex_unlock(&sim.lock);
    }
    if (f) *f = (SimFile){0};
    return lkl_sys_close(fd);
}

static long sim_stat(int root, const char *path, struct lkl_stat *st, int flags)
{
    const unsigned node = sim_node(path);
    for (unsigned i = 0; i < sizeof(sim_text) / sizeof(*sim_text); ++i) if (!strcmp(path, sim_text[i][0])) { st->st_mode = 0100444; return 0; }
    /* udev's links to the two nodes, as the real owner makes them (ready_linux_gpu.c): the node behind it, or the
     * link itself when asked not to follow. */
    const unsigned linked = !strcmp(path, "/dev/char/195:255") ? CONTROL : !strcmp(path, "/dev/char/195:0") ? GPU : 0;
    if (linked && (flags & LKL_AT_SYMLINK_NOFOLLOW)) { st->st_mode = 0120777; return 0; }
    if (linked) { st->st_mode = 0020666; st->st_rdev = linked == CONTROL ? 195 << 8 | 255 : 195 << 8; return 0; }
    if (!node) return lkl_sys_fstatat(root, path, st, flags);
    st->st_mode = 0020666;
    st->st_rdev = node == CONTROL ? 195 << 8 | 255 : node == GPU ? 195 << 8 : SIM_UVM_MAJOR << 8;
    return 0;
}

static long sim_access(int root, const char *path, int mode)
{
    for (unsigned i = 0; i < sizeof(sim_text) / sizeof(*sim_text); ++i) if (!strcmp(path, sim_text[i][0])) return 0;
    if (!strcmp(path, "/dev/char/195:255") || !strcmp(path, "/dev/char/195:0")) return 0;
    return sim_node(path) ? 0 : lkl_sys_faccessat(root, path, mode);
}

static long sim_mmap(unsigned long address, unsigned long bytes, unsigned long prot, unsigned long flags, unsigned long fd, unsigned long offset)
{
    (void)prot;
    if (fd < SIM_FD && sim_files[fd].node == UVM) {
        pthread_mutex_lock(&sim.lock);
        const long rc = sim_mm_map(&sim_files[fd], address, bytes, flags, offset);
        pthread_mutex_unlock(&sim.lock);
        return rc;
    }
    SimObject *o = fd < SIM_FD ? sim_files[fd].view : NULL;
    if (!o || offset || bytes > ((o->bytes + 65535) & ~65535ull)) return -LKL_EINVAL;
    if (!sim_capture) return (long)o->cpu;
    if (sim_capture->count >= sim_capture->most) sim_capture->failed = true;
    else sim_capture->runs[sim_capture->count++] = (RKRun){(uintptr_t)o->cpu, bytes};
    return SIM_LINEAR;
}

static long sim_munmap(unsigned long address, unsigned long bytes)
{
    if (!sim_client) return 0;
    pthread_mutex_lock(&sim.lock);
    sim_mm_unmap(sim_client, address, bytes);
    pthread_mutex_unlock(&sim.lock);
    return 0;
}

static long sim_pwrite(unsigned fd, const char *data, size_t bytes, long long offset)
{
    if (fd >= SIM_FD || sim_files[fd].node != SIM_SCOPE) return lkl_sys_pwrite64(fd, data, bytes, offset);
    sim_scope = *data != '0';
    return (long)bytes;
}

/* ExportReserve.c is tested by itself. Here only who asked for a page counts. */
void rk_export_capture(RKCapture *capture) { sim_capture = capture; }
void rk_export_scope(uint32_t scope) {}
bool rk_export_contains(uint64_t address, uint64_t bytes)
{
    bool inside = false;
    pthread_mutex_lock(&sim.lock);
    for (SimObject *o = sim.objects; o; o = o->next)
        inside |= o->reserve && address >= (uintptr_t)o->cpu && address + bytes <= (uintptr_t)o->cpu + ((o->bytes + 65535) & ~65535ull);
    pthread_mutex_unlock(&sim.lock);
    pthread_mutex_lock(&sim_mm.lock);
    unsigned chunk, page;
    inside |= sim_mm_chunk_of((const char *)(uintptr_t)address, &chunk, &page) && bytes <= SIM_CHUNK - (uint64_t)page * SIM_PAGE;
    pthread_mutex_unlock(&sim_mm.lock);
    return inside;
}

/* The GPU. Addresses are those of the channel's UVM space. */
static struct SimRmSpace *sim_rm_space(uint32_t client, bool make)
{
    for (struct SimRmSpace *r = sim.rm_spaces; r; r = r->next) if (r->client == client) return r;
    if (!make) return NULL;
    struct SimRmSpace *r = calloc(1, sizeof(*r));
    r->client = client;
    r->next = sim.rm_spaces;
    sim.rm_spaces = r;
    return r;
}

static char *sim_reach(const SimChannel *c, uint64_t address, uint64_t bytes)
{
    const struct SimRmSpace *rm = c->space ? NULL : sim_rm_space(c->client, false);
    for (SimMap *m = c->space ? c->space->maps : rm ? rm->maps : NULL; m; m = m->next)
        if (address >= m->base && address - m->base < m->bytes && bytes <= m->bytes - (address - m->base)) return m->cpu + (address - m->base);
    char *managed = c->space ? sim_mm_reach(c->space, address, bytes) : NULL;
    if (managed) return managed;
    ++sim.faults;
    fprintf(stderr, "SIM_FAULT address=%llu bytes=%llu\n", address, bytes);
    return NULL;
}

/* As much of `bytes` as one mapping holds: a copy goes on over the seams, the GPU sees pages. */
static char *sim_part(const SimChannel *c, uint64_t address, uint64_t *bytes)
{
    const struct SimRmSpace *rm = c->space ? NULL : sim_rm_space(c->client, false);
    for (SimMap *m = c->space ? c->space->maps : rm ? rm->maps : NULL; m; m = m->next)
        if (address >= m->base && address - m->base < m->bytes) {
            const uint64_t left = m->bytes - (address - m->base);
            if (*bytes > left) *bytes = left;
            return m->cpu + (address - m->base);
        }
    return sim_reach(c, address, *bytes);
}

static void sim_release(SimChannel *c, uint64_t address, uint64_t value, bool timed, bool wide)
{
    char *to = sim_reach(c, address, timed ? 16 : wide ? 8 : 4);
    if (!to) return;
    ++sim.releases;
    if (timed) ((volatile uint64_t *)to)[1] = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    __sync_synchronize();
    if (wide) *(volatile uint64_t *)to = value;
    else *(volatile uint32_t *)to = (uint32_t)value;
}

/* The first release semaphore of a compute job, by QMD version. Bit positions from
 * NVIDIA's public QMD headers: clc5c0qmd.h version 2 (Turing), clc7c0qmd.h version 3
 * (Ampere and Ada), clcec0qmd.h version 5 (Blackwell). `four`: with a timestamp. */
static bool sim_job_release(const uint32_t *q, uint64_t *at, uint32_t *value, bool *four, bool *add)
{
    const unsigned major = q[18] >> 4 & 15, newest = q[14] >> 20 & 15;
    *add = false;
    if (major == 2) { /* RELEASE0_ADDRESS 736..775, REDUCTION_OP 788..790 (0: add), REDUCTION_ENABLE 794, STRUCTURE_SIZE 799, PAYLOAD 800 */
        *at = (uint64_t)(q[24] & 0xff) << 32 | q[23];
        *value = q[25];
        *four = !(q[24] >> 31);
        *add = q[24] >> 26 & 1 && !(q[24] >> 20 & 7);
    } else if (major == 3) { /* ADDRESS 768..807, ENABLE 823, STRUCTURE_SIZE 830..831, PAYLOAD 832 */
        if (!(q[25] >> 23 & 1)) return false;
        *at = (uint64_t)(q[25] & 0xff) << 32 | q[24];
        *value = q[26];
        *four = !(q[25] >> 30 & 3);
    } else if (newest == 5) { /* ENABLE(0) 288, STRUCTURE_SIZE(0) 289..290, SEMAPHORE0 ADDR 480..536, PAYLOAD 544 */
        if (!(q[9] & 1)) return false;
        *at = (uint64_t)(q[16] & 0x1ffffff) << 32 | q[15];
        *value = q[17];
        *four = !(q[9] >> 1 & 3);
    } else return false;
    return *at != 0;
}

static bool sim_method(SimChannel *c, unsigned sub, unsigned a, uint32_t v);
static bool sim_do(SimChannel *c, unsigned sub, unsigned a, uint32_t v)
{
    if (!sim_method(c, sub, a, v)) return false;
    if (!c->methods++ && sim.streams) {
        char name[32];
        snprintf(name, sizeof(name), "stream-%u.bin", sim.streams++);
        c->stream = fopen(name, "wb");
    }
    const uint32_t done[2] = {sub << 16 | a, v};
    if (c->stream) (void)fwrite(done, sizeof(done), 1, c->stream);
    return true;
}
static void sim_done(SimChannel *c)
{
    if (c->stream) fclose(c->stream);
}
static bool sim_method(SimChannel *c, unsigned sub, unsigned a, uint32_t v)
{
    uint32_t *m = c->method[sub];
    m[a / 4] = v;
    if (!c->space && getenv("SIM_TRACE_METHODS")) fprintf(stderr, "SIM_METHOD channel=%x sub=%u method=%x value=%x\n", c->handle, sub, a, v);
    if (a < 0x100) { /* the host, whatever the subchannel */
        m = c->method[0];
        m[a / 4] = v;
        if (a == 0x1c) { /* the older semaphore, SEMAPHOREA to D */
            const uint64_t at = (uint64_t)(m[0x10 / 4] & 0xff) << 32 | m[0x14 / 4];
            if ((v & 31) == 2) sim_release(c, at, m[0x18 / 4], !(v >> 24 & 1), false);
            else if ((v & 31) == 1 || (v & 31) == 4) {
                const volatile uint32_t *from = (void *)sim_reach(c, at, 4);
                return !from || ((v & 31) == 1 ? *from == m[0x18 / 4] : (int32_t)(*from - m[0x18 / 4]) >= 0);
            }
        }
        if (a == 0x20) sim_interrupt();
        if (a != 0x6c) return true;
        const uint64_t at = m[0x5c / 4] | (uint64_t)m[0x60 / 4] << 32, want = m[0x64 / 4] | (uint64_t)m[0x68 / 4] << 32;
        const bool wide = v >> 24 & 1;
        if ((v & 7) == 1) sim_release(c, at, want, v >> 25 & 1, wide);
        else if ((v & 7) < 4) {
            const char *from = sim_reach(c, at, wide ? 8 : 4);
            const uint64_t now = !from ? want : wide ? *(volatile const uint64_t *)from : *(volatile const uint32_t *)from;
            return (v & 7) == 0 ? now == want : (v & 7) == 3 ? (int32_t)((uint32_t)now - (uint32_t)want) >= 0 : now >= want;
        }
        return true;
    }
    if (a == 0x1b0c && !(v & 3)) sim_release(c, (uint64_t)m[0x1b00 / 4] << 32 | m[0x1b04 / 4], m[0x1b08 / 4], !(v >> 28 & 1), false);
    if (a == 0x1b0c && v >> 20 & 1) sim_interrupt();
    if (a == 0x10c) { /* NOTIFY of 3D and compute: an NvNotification. The status says that it is done, 0 */
        char *to = sim_reach(c, (uint64_t)m[0x104 / 4] << 32 | m[0x108 / 4], 16);
        if (to) { *(uint64_t *)to = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW); __sync_synchronize(); *(volatile uint64_t *)(to + 8) = 0; }
        if (v & 1) sim_interrupt();
    }
    if (a == 0x1b0) c->line = 0;
    if (a == 0x1b4 && c->line < m[0x180 / 4]) { /* data in the method stream */
        char *to = sim_reach(c, ((uint64_t)m[0x188 / 4] << 32 | m[0x18c / 4]) + c->line, 4);
        if (to) memcpy(to, &v, 4);
        c->line += 4;
    }
    if (a == 0x300 && (v & 3) && m[0x418 / 4]) {
        const uint64_t from = (uint64_t)m[0x400 / 4] << 32 | m[0x404 / 4], to = (uint64_t)m[0x408 / 4] << 32 | m[0x40c / 4];
        const uint32_t bytes = m[0x418 / 4], lines = v >> 9 & 1 ? m[0x41c / 4] : 1;
        const unsigned unit = (m[0x708 / 4] >> 16 & 3) + 1, parts = (m[0x708 / 4] >> 24 & 3) + 1;
        for (uint32_t i = 0; i < lines; ++i) {
            if (v >> 10 & 1) { /* a fill */
                const uint64_t all = (uint64_t)bytes * unit * parts;
                for (uint64_t done = 0, part; done < all; done += part) {
                    char *dst = sim_part(c, to + (uint64_t)i * m[0x414 / 4] + done, (part = all - done, &part));
                    for (uint64_t k = 0; dst && k < part; k += unit) memcpy(dst + k, &m[0x700 / 4], unit);
                }
            } else {
                bool whole = true;
                for (uint64_t done = 0, part; done < bytes; done += part) {
                    part = bytes - done;
                    const char *src = sim_part(c, from + (uint64_t)i * m[0x410 / 4] + done, &part);
                    char *dst = sim_part(c, to + (uint64_t)i * m[0x414 / 4] + done, &part);
                    if (src && dst) memcpy(dst, src, part); else whole = false;
                }
                sim.copies += whole;
            }
        }
    }
    if (a == 0x300 && (v >> 3 & 3)) sim_release(c, (uint64_t)m[0x240 / 4] << 32 | m[0x244 / 4], m[0x248 / 4], (v >> 3 & 3) == 2, false);
    if (a == 0x300 && v >> 5 & 3) sim_interrupt();
    if (a == 0x41c || a == 0x2b4) { /* a compute job: nothing runs, its own semaphore is written */
        const uint32_t *job = a == 0x41c && sub == 1 ? &m[0x320 / 4] : a == 0x2b4 ? (void *)sim_reach(c, (uint64_t)v << 8, 256) : NULL;
        uint64_t at = 0;
        uint32_t value = 0;
        bool four = false, add = false;
        if (job && sim_job_release(job, &at, &value, &four, &add)) {
            const char *old = add ? sim_reach(c, at, 4) : NULL; /* jobs that count themselves */
            if (old) value += *(const volatile uint32_t *)old;
            ++sim.jobs;
            sim_release(c, at, value, four, false);
            sim_interrupt();
        }
    }
    return true;
}

static void sim_run(SimChannel *c)
{
    const uint32_t put = c->userd[0x8c / 4];
    while ((c->space || !c->stopped) && c->get != put && put < c->entries) {
        const uint32_t *entry = (void *)sim_reach(c, c->fifo + 8ull * c->get, 8);
        if (!entry) { if (c->space) c->space = NULL; else c->stopped = true; return; } /* the channel stops, as after a fault */
        const uint32_t words = entry[1] >> 10 & 0x1fffff;
        const uint32_t *code = words ? (void *)sim_reach(c, (entry[0] & ~3u) | (uint64_t)(entry[1] & 255) << 32, words * 4ull) : NULL;
        __sync_synchronize();
        for (; code && c->at < words; ++c->at) {
            const uint32_t word = code[c->at];
            if (c->open.left) {
                const uint32_t step = c->open.kind < 2 ? c->open.done : c->open.kind == 5 && c->open.done;
                if (!sim_do(c, c->open.sub, c->open.address + 4 * step, word)) return; /* waits for a semaphore, let the others run */
                ++c->open.done;
                --c->open.left;
                continue;
            }
            const uint32_t kind = word >> 29, sub = word >> 13 & 7; /* NVC46F_DMA_SEC_OP */
            uint32_t count = word >> 16 & 0x1fff, a = (word & 0xfff) << 2;
            if (kind == 7) break; /* the end of the segment */
            if (kind == 4) {
                if (!sim_do(c, sub, a, count)) return;
                continue;
            }
            if (kind == 0 || kind == 2) { /* the old form. TERT_OP 1 to 3 say for which cards the next ones are: this is the only one */
                count = word >> 16 & 3 ? 0 : word >> 18 & 0x7ff;
                a = word & 0x1ffc;
            }
            c->open.kind = kind; c->open.sub = sub; c->open.address = a; c->open.done = 0; c->open.left = count;
        }
        c->at = 0;
        c->get = (c->get + 1) % c->entries;
        c->userd[0x88 / 4] = c->get;
    }
}

static void *sim_gpu(void *unused)
{
    (void)unused;
    for (;;) {
        pthread_mutex_lock(&sim.lock);
        const bool running = sim.running;
        for (SimChannel *c = sim.channels; c; c = c->next)
            if (c->userd && (c->space || (!c->stopped && sim_rm_space(c->client, false)))) sim_run(c);
        pthread_mutex_unlock(&sim.lock);
        if (!running) return NULL;
        usleep(20);
    }
}

static int sim_begin(void)
{
    const char *chip = getenv("SIM_CHIP");
    sim.streams = getenv("SIM_STREAMS") != NULL;
    for (unsigned i = 0; chip && i < sizeof(sim_chips) / sizeof(*sim_chips); ++i)
        if (!strcmp(chip, sim_chips[i].name)) sim_chip = &sim_chips[i];
    if (chip && strcmp(chip, sim_chip->name)) return -1;
    /* What the firmware says of its clocks: nothing, unless a run asks for a made-up answer. */
    if (getenv("SIM_CLOCK_KINDS")) sim.clock_kinds = (uint32_t)strtoul(getenv("SIM_CLOCK_KINDS"), NULL, 0);
    printf("SIM_CHIP name=%s device=%04x architecture=%x classes=%u\n", sim_chip->name, sim_chip->device, sim_chip->architecture,
           sim_chip->count);
    for (unsigned i = 0; i < sizeof(sim_text) / sizeof(*sim_text); ++i) {
        const char name[] = {'/', 's', 'i', 'm', (char)('0' + i), 0};
        const long fd = lkl_sys_openat(LKL_AT_FDCWD, name, LKL_O_RDWR | LKL_O_CREAT, 0644);
        if (fd < 0 || lkl_sys_write((unsigned)fd, sim_text[i][1], strlen(sim_text[i][1])) < 0 || lkl_sys_close((unsigned)fd)) return -1;
    }
    sim.video = sim_pages(SIM_VIDEO);
    sim.registers = sim_pages(65536);
    sim.shared = sim_pages(65536);
    sim.running = true;
    return !sim.video || !sim.registers || !sim.shared || pthread_create(&sim.thread, NULL, sim_gpu, NULL) ? -1 : 0;
}

static void sim_end(void)
{
    pthread_mutex_lock(&sim.lock);
    sim.running = false;
    pthread_mutex_unlock(&sim.lock);
    pthread_join(sim.thread, NULL);
}

#define lkl_sys_ioctl(fd, request, argument) sim_ioctl((unsigned)(fd), (unsigned)(request), (unsigned long)(argument))
#define lkl_sys_openat(root, path, flags, mode) sim_openat(root, path, flags, mode)
#define lkl_sys_open(path, flags, mode) sim_openat(LKL_AT_FDCWD, path, flags, mode)
#define lkl_sys_close(fd) sim_close((unsigned)(fd))
#define lkl_sys_ppoll(files, count, limit, mask, bytes) sim_ppoll(files, count, limit, mask, bytes)
#undef lkl_sys_fstatat /* newfstatat */
#define lkl_sys_fstatat(root, path, st, flags) sim_stat(root, path, st, flags)
#define lkl_sys_faccessat(root, path, mode) sim_access(root, path, mode)
#define lkl_sys_mmap_pgoff(a, n, p, f, fd, o) sim_mmap((unsigned long)(a), n, p, f, (unsigned long)(fd), (unsigned long)(o))
#define lkl_sys_munmap(a, n) sim_munmap((unsigned long)(a), n)
#define lkl_sys_pwrite64(fd, data, bytes, offset) sim_pwrite(fd, data, bytes, offset)
#define lkl_syscall(no, params) sim_syscall(no, params)
#define rk_fetch_file(task, file, user, stuck) sim_fetch_file(task, file, user, stuck)

/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * The RM objects a Linux Vulkan client creates after discovery. Each shape
 * gives the class, where it may live and which fields hold object names. The
 * owner replaces every name with an object of the same client, so no handle of
 * another process can be reached, and RM then applies its own rules to a task
 * without privileges. Nothing outside these shapes is forwarded. */
#pragma once
#include "NVSession.h"
#include <alloc/alloc_channel.h>
#include <class/cl00da.h>
#include <class/cl00fe.h>
#include <class/cl83de.h>
#include <class/cl902d.h>
#include <class/cl9067.h>
#include <class/cl9072.h>
#include <class/cla06c.h>
#include <class/cla140.h>
#include <class/clc46f.h>
#include <class/clc597.h>
#include <class/clc797.h>
#include <class/clc7b5.h>
#include <class/clc7c0.h>
#include <class/clc997.h>
#include <class/clc9c0.h>
#include <class/clcab5.h>
#include <class/clcd40.h>
#include <class/clce97.h>
#include <class/clcec0.h>
#include <class/clc5b5.h>
#include <class/clb0b5sw.h>
#include <class/clc5c0.h>
#include <class/clcb33.h>
#include <class/cl0002.h>
#include <class/clb4b7.h>
#include <class/clc4b0.h>
#include <class/clc4b7.h>
#include <class/clc7b0.h>
#include <class/clc7b7.h>
#include <class/clc9b0.h>
#include <class/clc9b7.h>
#include <class/clcfb0.h>
#include <class/clcfb7.h>
#include <class/cla0bc.h>
#include <class/clc7fa.h>
#include <class/clc9d1.h>
#include <class/clc9fa.h>
#include <class/clcfd1.h>
#include <class/clcffa.h>
#include <ctrl/ctrla0bc.h>
#include <ctrl/ctrl0080/ctrl0080nvenc.h>
#include <ctrl/ctrl0080/ctrl0080perf.h>
#include <ctrl/ctrl00da.h>
#include <ctrl/ctrl2080/ctrl2080ce.h>
#include <ctrl/ctrl2080/ctrl2080event.h>
#include <ctrl/ctrl2080/ctrl2080mc.h>
#include <ctrl/ctrl2080/ctrl2080perf.h>
#include <ctrl/ctrl2080/ctrl2080rc.h>
#include <ctrl/ctrl2080/ctrl2080unix.h>
#include <ctrl/ctrl83de/ctrl83dedebug.h>
#include <ctrl/ctrl906f.h>
#include <ctrl/ctrl9096.h>
#include <ctrl/ctrla06c.h>
#include <ctrl/ctrla06f/ctrla06fgpfifo.h>
#include <ctrl/ctrlc36f.h>

#ifndef NV01_EVENT_OS_EVENT
#define NV01_EVENT_OS_EVENT 0x79
#endif

enum { RK_IN_DEVICE = 1, RK_IN_SUBDEVICE = 2, RK_IN_GROUP = 4, RK_IN_CHANNEL = 8, RK_IN_ANY = 16, RK_IN_ROOT = 32, RK_NAMES = 14 };
typedef struct {
    uint32_t kind, size;
    bool optional;
    unsigned parents, count;
    uint16_t name[RK_NAMES];
} RKShape;

#define RK_AT(type, field) (uint16_t)offsetof(type, field)
static inline RKShape rk_shape(uint32_t kind)
{
    typedef NV_CHANNEL_ALLOC_PARAMS Channel;
    typedef NV_CHANNEL_GROUP_ALLOCATION_PARAMETERS Group;
    switch (kind) {
    case KEPLER_CHANNEL_GROUP_A:
        return (RKShape){kind, sizeof(Group), false, RK_IN_DEVICE, 3,
            {RK_AT(Group, hObjectError), RK_AT(Group, hObjectEccError), RK_AT(Group, hVASpace)}};
    case FERMI_CONTEXT_SHARE_A:
        return (RKShape){kind, sizeof(NV_CTXSHARE_ALLOCATION_PARAMETERS), false, RK_IN_GROUP, 1,
            {RK_AT(NV_CTXSHARE_ALLOCATION_PARAMETERS, hVASpace)}};
    case TURING_CHANNEL_GPFIFO_A: case AMPERE_CHANNEL_GPFIFO_A: case HOPPER_CHANNEL_GPFIFO_A:
    case BLACKWELL_CHANNEL_GPFIFO_A: case BLACKWELL_CHANNEL_GPFIFO_B: {
        RKShape s = {kind, sizeof(Channel), false, RK_IN_DEVICE | RK_IN_GROUP, 14,
            {RK_AT(Channel, hObjectError), RK_AT(Channel, hObjectBuffer), RK_AT(Channel, hContextShare),
             RK_AT(Channel, hVASpace), RK_AT(Channel, hHandleVASpace), RK_AT(Channel, hObjectEccError)}};
        for (unsigned i = 0; i < NV_MAX_SUBDEVICES; ++i)
            s.name[6 + i] = (uint16_t)(offsetof(Channel, hUserdMemory) + i * sizeof(NvHandle));
        return s;
    }
    case GF100_DISP_SW: return (RKShape){kind, sizeof(NV9072_ALLOCATION_PARAMETERS), false, RK_IN_CHANNEL, 0, {0}};
    /* Copy, 3D, compute and inline engines of Turing, Ampere, Ada and Blackwell
     * cards, one record each for every generation. */
    case TURING_DMA_COPY_A: case AMPERE_DMA_COPY_B: case BLACKWELL_DMA_COPY_B:
        return (RKShape){kind, sizeof(NVB0B5_ALLOCATION_PARAMETERS), true, RK_IN_CHANNEL, 0, {0}};
    case FERMI_TWOD_A: case KEPLER_INLINE_TO_MEMORY_B: case BLACKWELL_INLINE_TO_MEMORY_A:
    case TURING_A: case TURING_COMPUTE_A: case AMPERE_B: case AMPERE_COMPUTE_B:
    case ADA_A: case ADA_COMPUTE_A: case BLACKWELL_B: case BLACKWELL_COMPUTE_B:
        return (RKShape){kind, sizeof(NV_GR_ALLOCATION_PARAMETERS), true, RK_IN_CHANNEL, 0, {0}};
    /* Video decode (NVDEC) and encode (NVENC) engines of the same cards, from
     * g_gpu_class_list.c of the pinned driver: TU10x/TU116 C4B0 and C4B7 (TU117
     * encodes with B4B7), GA10x C7B0 and C7B7, AD10x C9B0 and C9B7, GB20x CFB0
     * and CFB7. Like copy and 3D they live in a channel of the client, run in
     * its own GPU address space and go with it. No name in the record. */
    case NVC4B0_VIDEO_DECODER: case NVC7B0_VIDEO_DECODER: case NVC9B0_VIDEO_DECODER: case NVCFB0_VIDEO_DECODER:
    case NVB4B7_VIDEO_ENCODER: case NVC4B7_VIDEO_ENCODER: case NVC7B7_VIDEO_ENCODER: case NVC9B7_VIDEO_ENCODER:
    case NVCFB7_VIDEO_ENCODER:
        return (RKShape){kind, sizeof(NV_NVDEC_ALLOCATION_PARAMETERS), true, RK_IN_CHANNEL, 0, {0}};
    /* The other video engines of the same class lists, under the same rule and with a record of
     * the same layout: JPEG (NVJPG) on AD10x C9D1 and GB20x CFD1, optical flow (OFA) on GA10x
     * C7FA, AD10x C9FA and GB20x CFFA. */
    case NVC9D1_VIDEO_NVJPG: case NVCFD1_VIDEO_NVJPG: case NVC7FA_VIDEO_OFA: case NVC9FA_VIDEO_OFA: case NVCFFA_VIDEO_OFA:
        return (RKShape){kind, sizeof(NV_NVDEC_ALLOCATION_PARAMETERS), true, RK_IN_CHANNEL, 0, {0}};
    /* What an encoder tells RM about one of its sessions, for the list nvidia-smi shows: codec,
     * picture size and, in version 1, a buffer of time stamps in memory of the client that RM maps
     * for itself to read (nvencsession.c). libnvcuvid has the code to make one, with 12 KiB of its own
     * memory. The memory is named, so the owner puts the client's own object there (allocate_shape). */
    case NVENC_SW_SESSION:
        return (RKShape){kind, sizeof(NVA0BC_ALLOC_PARAMETERS), false, RK_IN_SUBDEVICE, 1, {RK_AT(NVA0BC_ALLOC_PARAMETERS, hMem)}};
    /* From Hopper on the register page takes a record. Only the BAR0 page
     * without privileges, the one of the older classes, is admitted. */
    case HOPPER_USERMODE_A: case BLACKWELL_USERMODE_A:
        return (RKShape){kind, sizeof(NV_HOPPER_USERMODE_A_PARAMS), true, RK_IN_SUBDEVICE, 0, {0}};
    case NV_SEMAPHORE_SURFACE:
        return (RKShape){kind, sizeof(NV_SEMAPHORE_SURFACE_ALLOC_PARAMETERS), false, RK_IN_SUBDEVICE, 2,
            {RK_AT(NV_SEMAPHORE_SURFACE_ALLOC_PARAMETERS, hSemaphoreMem),
             RK_AT(NV_SEMAPHORE_SURFACE_ALLOC_PARAMETERS, hMaxSubmittedMem)}};
    case NV_MEMORY_MAPPER:
        return (RKShape){kind, sizeof(NV_MEMORY_MAPPER_ALLOCATION_PARAMS), false, RK_IN_SUBDEVICE, 2,
            {RK_AT(NV_MEMORY_MAPPER_ALLOCATION_PARAMS, hSemaphoreSurface),
             RK_AT(NV_MEMORY_MAPPER_ALLOCATION_PARAMS, hNotificationMemory)}};
    case NV01_EVENT: case NV01_EVENT_OS_EVENT: /* the file and the client's root are resolved apart */
        return (RKShape){kind, sizeof(NV0005_ALLOC_PARAMETERS), false, RK_IN_ANY, 1,
            {RK_AT(NV0005_ALLOC_PARAMETERS, hSrcResource)}};
    /* CUDA asks whether memory is encrypted, and which errors stop a kernel. */
    case NV_CONFIDENTIAL_COMPUTE:
        return (RKShape){kind, sizeof(NV_CONFIDENTIAL_COMPUTE_ALLOC_PARAMS), false, RK_IN_ROOT, 1,
            {RK_AT(NV_CONFIDENTIAL_COMPUTE_ALLOC_PARAMS, hClient)}};
    case GT200_DEBUGGER:
        return (RKShape){kind, sizeof(NV83DE_ALLOC_PARAMETERS), false, RK_IN_DEVICE, 2,
            {RK_AT(NV83DE_ALLOC_PARAMETERS, hAppClient), RK_AT(NV83DE_ALLOC_PARAMETERS, hClass3dObject)}};
    default: return (RKShape){0};
    }
}
/* Classes where a name may be the client's root itself. */
static inline bool rk_shape_of_root(uint32_t kind)
{
    return kind == NV01_EVENT || kind == NV01_EVENT_OS_EVENT || kind == NV_CONFIDENTIAL_COMPUTE || kind == GT200_DEBUGGER;
}
_Static_assert(6 + NV_MAX_SUBDEVICES == RK_NAMES, "channel names");
#define RK_SAME_ENGINE_RECORD(type) (sizeof(NV_NVDEC_ALLOCATION_PARAMETERS) == sizeof(type) && \
    offsetof(NV_NVDEC_ALLOCATION_PARAMETERS, prohibitMultipleInstances) == offsetof(type, prohibitMultipleInstances) && \
    offsetof(NV_NVDEC_ALLOCATION_PARAMETERS, engineInstance) == offsetof(type, engineInstance))
_Static_assert(RK_SAME_ENGINE_RECORD(NV_NVENC_ALLOCATION_PARAMETERS) && RK_SAME_ENGINE_RECORD(NV_NVJPG_ALLOCATION_PARAMETERS) &&
               RK_SAME_ENGINE_RECORD(NV_OFA_ALLOCATION_PARAMETERS), "one record for every video engine");
#undef RK_SAME_ENGINE_RECORD

static inline bool rk_video_class(uint32_t kind)
{
    return kind == NVC4B0_VIDEO_DECODER || kind == NVC7B0_VIDEO_DECODER || kind == NVC9B0_VIDEO_DECODER ||
           kind == NVCFB0_VIDEO_DECODER || kind == NVB4B7_VIDEO_ENCODER || kind == NVC4B7_VIDEO_ENCODER ||
           kind == NVC7B7_VIDEO_ENCODER || kind == NVC9B7_VIDEO_ENCODER || kind == NVCFB7_VIDEO_ENCODER ||
           kind == NVC9D1_VIDEO_NVJPG || kind == NVCFD1_VIDEO_NVJPG || kind == NVC7FA_VIDEO_OFA ||
           kind == NVC9FA_VIDEO_OFA || kind == NVCFFA_VIDEO_OFA;
}

/* Fields that only a kernel client or a hypervisor sets. */
static inline bool rk_shape_plain(uint32_t kind, const void *data)
{
    if (kind == KEPLER_CHANNEL_GROUP_A) {
        const NV_CHANNEL_GROUP_ALLOCATION_PARAMETERS *p = data;
        return !p->bIsCallingContextVgpuPlugin && !p->internalFlags && !p->reserved2;
    }
    if (rk_channel_class(kind)) {
        static const NV_MEMORY_DESC_PARAMS none;
        const NV_CHANNEL_ALLOC_PARAMS *p = data;
        return !p->hPhysChannelGroup && !p->internalFlags && !memcmp(&p->instanceMem, &none, sizeof(none)) &&
               !memcmp(&p->userdMem, &none, sizeof(none)) && !memcmp(&p->ramfcMem, &none, sizeof(none)) &&
               !memcmp(&p->mthdbufMem, &none, sizeof(none)) && !memcmp(&p->errorNotifierMem, &none, sizeof(none)) &&
               !memcmp(&p->eccErrorNotifierMem, &none, sizeof(none));
    }
    if (kind == NV01_EVENT || kind == NV01_EVENT_OS_EVENT)
        return ((const NV0005_ALLOC_PARAMETERS *)data)->hClass == NV01_EVENT_OS_EVENT;
    if (kind == HOPPER_USERMODE_A || kind == BLACKWELL_USERMODE_A) {
        const NV_HOPPER_USERMODE_A_PARAMS *p = data;
        return !p->bBar1Mapping && !p->bPriv;
    }
    if (kind == GT200_DEBUGGER) {
        const NV83DE_ALLOC_PARAMETERS *p = data;
        return !p->hDebuggerClient_Obsolete && p->hAppClient && p->hClass3dObject;
    }
    if (kind == NV_CONFIDENTIAL_COMPUTE) return ((const NV_CONFIDENTIAL_COMPUTE_ALLOC_PARAMS *)data)->hClient != 0;
    /* A video engine shared with every other process: no client may claim it for itself. */
    if (rk_video_class(kind)) return !((const NV_NVDEC_ALLOCATION_PARAMETERS *)data)->prohibitMultipleInstances;
    /* The two versions RM knows. Only version 1 reads the named memory, so it needs one. */
    if (kind == NVENC_SW_SESSION) {
        const NVA0BC_ALLOC_PARAMETERS *p = data;
        return p->version == NVA0BC_ALLOC_PARAMS_VER_0 ? !p->hMem : p->version == NVA0BC_ALLOC_PARAMS_VER_1 && p->hMem;
    }
    return true;
}

/* Scalar controls on those objects. At most one field names an object and one
 * the client's own root. No pointer, address or list is part of these. */
typedef struct {
    uint32_t target, size;
    int name, root;
} RKOrder;
#define RK_ORDER(cmd, target, type) case cmd: return (RKOrder){target, sizeof(type), -1, -1}
static inline RKOrder rk_order(unsigned cmd)
{
    switch (cmd) {
    RK_ORDER(NV2080_CTRL_CMD_OS_UNIX_VIDMEM_PERSISTENCE_STATUS, NV20_SUBDEVICE_0, NV2080_CTRL_OS_UNIX_VIDMEM_PERSISTENCE_STATUS_PARAMS);
    RK_ORDER(NV2080_CTRL_CMD_PERF_BOOST, NV20_SUBDEVICE_0, NV2080_CTRL_PERF_BOOST_PARAMS);
    RK_ORDER(NV2080_CTRL_CMD_GPU_GET_ENGINE_PARTNERLIST, NV20_SUBDEVICE_0, NV2080_CTRL_GPU_GET_ENGINE_PARTNERLIST_PARAMS);
    RK_ORDER(NV2080_CTRL_CMD_GPU_GET_ENGINES_V2, NV20_SUBDEVICE_0, NV2080_CTRL_GPU_GET_ENGINES_V2_PARAMS);
    RK_ORDER(NV2080_CTRL_CMD_CE_GET_CAPS_V2, NV20_SUBDEVICE_0, NV2080_CTRL_CE_GET_CAPS_V2_PARAMS);
    RK_ORDER(NV2080_CTRL_CMD_CE_GET_CE_PCE_MASK, NV20_SUBDEVICE_0, NV2080_CTRL_CE_GET_CE_PCE_MASK_PARAMS);
    RK_ORDER(NV2080_CTRL_CMD_CE_GET_LCE_SHIM_INFO, NV20_SUBDEVICE_0, NV2080_CTRL_CE_GET_LCE_SHIM_INFO_PARAMS);
    RK_ORDER(NV2080_CTRL_CMD_EVENT_SET_NOTIFICATION, NV20_SUBDEVICE_0, NV2080_CTRL_EVENT_SET_NOTIFICATION_PARAMS);
    RK_ORDER(NV0080_CTRL_CMD_FIFO_GET_ENGINE_CONTEXT_PROPERTIES, NV01_DEVICE_0, NV0080_CTRL_FIFO_GET_ENGINE_CONTEXT_PROPERTIES_PARAMS);
    RK_ORDER(NVC36F_CTRL_CMD_GPFIFO_GET_WORK_SUBMIT_TOKEN, TURING_CHANNEL_GPFIFO_A, NVC36F_CTRL_CMD_GPFIFO_GET_WORK_SUBMIT_TOKEN_PARAMS);
    RK_ORDER(NVC36F_CTRL_CMD_GPFIFO_SET_WORK_SUBMIT_TOKEN_NOTIF_INDEX, TURING_CHANNEL_GPFIFO_A, NVC36F_CTRL_GPFIFO_SET_WORK_SUBMIT_TOKEN_NOTIF_INDEX_PARAMS);
    /* Both controls exist on a channel and on its group. 0: any of the two. */
    RK_ORDER(NVA06F_CTRL_CMD_BIND, 0, NVA06F_CTRL_BIND_PARAMS);
    RK_ORDER(NVA06F_CTRL_CMD_GPFIFO_SCHEDULE, 0, NVA06F_CTRL_GPFIFO_SCHEDULE_PARAMS);
    RK_ORDER(NV9096_CTRL_CMD_GET_ZBC_CLEAR_TABLE_SIZE, GF100_ZBC_CLEAR, NV9096_CTRL_GET_ZBC_CLEAR_TABLE_SIZE_PARAMS);
    RK_ORDER(NV9096_CTRL_CMD_GET_ZBC_CLEAR_TABLE_ENTRY, GF100_ZBC_CLEAR, NV9096_CTRL_GET_ZBC_CLEAR_TABLE_ENTRY_PARAMS);
    /* A fast-clear colour. The table belongs to the card, as on Linux. */
    RK_ORDER(NV9096_CTRL_CMD_SET_ZBC_COLOR_CLEAR, GF100_ZBC_CLEAR, NV9096_CTRL_SET_ZBC_COLOR_CLEAR_PARAMS);
    /* CUDA's own channel group, its error mask and its clock request. The last
     * record is checked further in rk_uvm_order(). */
    RK_ORDER(NVA06C_CTRL_CMD_GPFIFO_SCHEDULE, KEPLER_CHANNEL_GROUP_A, NVA06C_CTRL_GPFIFO_SCHEDULE_PARAMS);
    RK_ORDER(NVA06C_CTRL_CMD_SET_TIMESLICE, KEPLER_CHANNEL_GROUP_A, NVA06C_CTRL_TIMESLICE_PARAMS);
    RK_ORDER(NVA06C_CTRL_CMD_PREEMPT, KEPLER_CHANNEL_GROUP_A, NVA06C_CTRL_PREEMPT_PARAMS);
    RK_ORDER(NV83DE_CTRL_CMD_DEBUG_SET_EXCEPTION_MASK, GT200_DEBUGGER, NV83DE_CTRL_DEBUG_SET_EXCEPTION_MASK_PARAMS);
    RK_ORDER(NV0080_CTRL_CMD_PERF_CUDA_LIMIT_SET_CONTROL, NV01_DEVICE_0, NV0080_CTRL_PERF_CUDA_LIMIT_CONTROL_PARAMS);
    /* libcuda on Ampere and later asks RM to handle what is pending for the graphics
     * engine now. NON_PRIVILEGED in RM; no data goes either way. See rk_uvm_order(). */
    RK_ORDER(NV2080_CTRL_CMD_MC_SERVICE_INTERRUPTS, NV20_SUBDEVICE_0, NV2080_CTRL_MC_SERVICE_INTERRUPTS_PARAMS);
    case 0x20808159: return (RKOrder){NV20_SUBDEVICE_0, 332, -1, -1};
    /* An encoder session of this client on its own subdevice: RK_ENCODER_TAKE in NVUvm.h. Like the
     * compute mode below, RM counts it for the client that asks and takes it back when it ends. */
    case 0x20808163: case 0x20808164: return (RKOrder){NV20_SUBDEVICE_0, 4, -1, -1};
    /* RK_FW_PERF_HINT in NVUvm.h: two words to the firmware, nothing read back. */
    case 0x2080a006: return (RKOrder){NV20_SUBDEVICE_0, 8, -1, -1};
    /* The numbers of an encoder session of this client (NVENC_SW_SESSION above): picture size,
     * latency and frame rate. Both forms are checked further in rk_uvm_order(): the first one may
     * carry an address, and only without one is it admitted. */
    RK_ORDER(NVA0BC_CTRL_CMD_NVENC_SW_SESSION_UPDATE_INFO, NVENC_SW_SESSION, NVA0BC_CTRL_NVENC_SW_SESSION_UPDATE_INFO_PARAMS);
    RK_ORDER(NVA0BC_CTRL_CMD_NVENC_SW_SESSION_UPDATE_INFO_V2, NVENC_SW_SESSION, NVA0BC_CTRL_NVENC_SW_SESSION_UPDATE_INFO_V2_PARAMS);
    case NV2080_CTRL_CMD_GR_GET_CTX_BUFFER_SIZE:
        return (RKOrder){NV20_SUBDEVICE_0, sizeof(NV2080_CTRL_GR_GET_CTX_BUFFER_SIZE_PARAMS),
                         offsetof(NV2080_CTRL_GR_GET_CTX_BUFFER_SIZE_PARAMS, hChannel), -1};
    /* Wakes whoever waits for one event of this client. */
    case NV2080_CTRL_CMD_EVENT_SET_TRIGGER_FIFO:
        return (RKOrder){NV20_SUBDEVICE_0, sizeof(NV2080_CTRL_EVENT_SET_TRIGGER_FIFO_PARAMS),
                         offsetof(NV2080_CTRL_EVENT_SET_TRIGGER_FIFO_PARAMS, hEvent), -1};
    case NV906F_CTRL_GET_CLASS_ENGINEID:
        return (RKOrder){TURING_CHANNEL_GPFIFO_A, sizeof(NV906F_CTRL_GET_CLASS_ENGINEID_PARAMS),
                         offsetof(NV906F_CTRL_GET_CLASS_ENGINEID_PARAMS, hObject), -1};
    case NV2080_CTRL_CMD_GR_CTXSW_ZCULL_BIND:
        return (RKOrder){NV20_SUBDEVICE_0, sizeof(NV2080_CTRL_GR_CTXSW_ZCULL_BIND_PARAMS),
                         offsetof(NV2080_CTRL_GR_CTXSW_ZCULL_BIND_PARAMS, hChannel),
                         offsetof(NV2080_CTRL_GR_CTXSW_ZCULL_BIND_PARAMS, hClient)};
    case NV2080_CTRL_CMD_GR_SET_CTXSW_PREEMPTION_MODE:
        return (RKOrder){NV20_SUBDEVICE_0, sizeof(NV2080_CTRL_GR_SET_CTXSW_PREEMPTION_MODE_PARAMS),
                         offsetof(NV2080_CTRL_GR_SET_CTXSW_PREEMPTION_MODE_PARAMS, hChannel), -1};
    case NV_SEMAPHORE_SURFACE_CTRL_CMD_BIND_CHANNEL:
        return (RKOrder){NV_SEMAPHORE_SURFACE, sizeof(NV_SEMAPHORE_SURFACE_CTRL_BIND_CHANNEL_PARAMS),
                         offsetof(NV_SEMAPHORE_SURFACE_CTRL_BIND_CHANNEL_PARAMS, hChannel), -1};
    case NV_SEMAPHORE_SURFACE_CTRL_CMD_UNBIND_CHANNEL:
        return (RKOrder){NV_SEMAPHORE_SURFACE, sizeof(NV_SEMAPHORE_SURFACE_CTRL_UNBIND_CHANNEL_PARAMS),
                         offsetof(NV_SEMAPHORE_SURFACE_CTRL_UNBIND_CHANNEL_PARAMS, hChannel), -1};
    default: return (RKOrder){0, 0, -1, -1};
    }
}
/* Controls without any record. RM counts each of them for the client that asks
 * and takes it back when that client ends. */
enum { RK_COMPUTE_MODE_TAKE = 0x20800145, RK_COMPUTE_MODE_LEAVE = 0x20800146 }; /* g_subdevice_nvoc.c, in no public header */
static inline bool rk_bare_order(unsigned cmd)
{
    return cmd == NV2080_CTRL_CMD_RC_SOFT_DISABLE_WATCHDOG || cmd == RK_COMPUTE_MODE_TAKE || cmd == RK_COMPUTE_MODE_LEAVE ||
           cmd == NV2080_CTRL_CMD_RC_ENABLE_WATCHDOG || cmd == NV2080_CTRL_CMD_RC_RELEASE_WATCHDOG_REQUESTS;
}

/* Heap requests. Addresses exist only in the client's private GPU VA. */
static inline int rk_heap_request(const RKReserve *p)
{
    const unsigned common = NVOS32_ALLOC_FLAGS_IGNORE_BANK_PLACEMENT | NVOS32_ALLOC_FLAGS_FORCE_MEM_GROWS_UP |
        NVOS32_ALLOC_FLAGS_FORCE_MEM_GROWS_DOWN | NVOS32_ALLOC_FLAGS_FORCE_ALIGN_HOST_PAGE |
        NVOS32_ALLOC_FLAGS_ALIGNMENT_HINT | NVOS32_ALLOC_FLAGS_ALIGNMENT_FORCE | NVOS32_ALLOC_FLAGS_LAZY |
        NVOS32_ALLOC_FLAGS_NO_SCANOUT | NVOS32_ALLOC_FLAGS_PITCH_FORCE | NVOS32_ALLOC_FLAGS_MEMORY_HANDLE_PROVIDED |
        NVOS32_ALLOC_FLAGS_MAP_NOT_REQUIRED | NVOS32_ALLOC_FLAGS_FORCE_DEDICATED_PDE |
        NVOS32_ALLOC_FLAGS_PREFER_PTES_IN_SYSMEMORY | NVOS32_ALLOC_FLAGS_MAXIMIZE_ADDRESS_SPACE |
        NVOS32_ALLOC_FLAGS_PERSISTENT_VIDMEM; /* kept across a suspend, nothing more */
    const unsigned range = NVOS32_ALLOC_FLAGS_FIXED_ADDRESS_ALLOCATE | NVOS32_ALLOC_FLAGS_USE_BEGIN_END |
        NVOS32_ALLOC_FLAGS_VIRTUAL | NVOS32_ALLOC_FLAGS_SPARSE;
    const bool space = p->flags & NVOS32_ALLOC_FLAGS_VIRTUAL;
    const uint64_t top = 1ULL << 49;
    if ((p->flags & ~(common | (space ? range : 0))) || !p->size || p->size > (space ? top : 4ULL << 30) ||
        p->alignment > (1ULL << 30) || p->handle == UINT32_MAX ||
        !!(p->flags & NVOS32_ALLOC_FLAGS_MEMORY_HANDLE_PROVIDED) != !!p->handle) return 0;
    if (!space) return !p->offset; /* begin and end mean nothing without their flag */
    return p->offset < top && p->begin < top && p->end < top;
}

typedef struct {
    uint32_t dma, memory, flags, flags2, kind, sub;
    uint64_t offset, length, address;
} RKBind;
typedef struct {
    uint32_t alias, kind, flags, selector, memory, subdevice;
    uint64_t offset, limit;
} RKContext;

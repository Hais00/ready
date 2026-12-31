/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only */
#pragma once
#include "NVVersion.h"
#include <nv_escape.h>
#include <nv-unix-nvos-params-wrappers.h>
#include <class/cl003e.h>
#include <class/cl003f.h>
#include <class/cl0040.h>
#include <class/cl0071.h>
#include <class/cl0005.h>
#include <class/clc361.h>
#include <class/clc461.h>
#include <class/clc561.h>
#include <class/clc661.h>
#include <class/clc761.h>
#include <class/clc46f.h>
#include <class/clc56f.h>
#include <class/clc86f.h>
#include <class/clc96f.h>
#include <class/clca6f.h>
#include <class/cl00de.h>
#include <class/cl2081.h>
#include <class/cl9096.h>
#include <nvos.h>
#include <ctrl/ctrl0000/ctrl0000gpu.h>
#include <ctrl/ctrl0000/ctrl0000client.h>
#include <ctrl/ctrl0000/ctrl0000unix.h>
#include <ctrl/ctrl0000/ctrl0000gsync.h>
#include <ctrl/ctrl0000/ctrl0000syncgpuboost.h>
#include <ctrl/ctrl0000/ctrl0000system.h>
#include <class/cl0080.h>
#include <class/cl0073.h>
#include <ctrl/ctrl0073/ctrl0073system.h>
#include <class/cl0070.h>
#include <ctrl/ctrl0080/ctrl0080gpu.h>
#include <class/cl2080.h>
#include <class/cl90f1.h>
#include <ctrl/ctrl2080/ctrl2080mc.h>
#include <ctrl/ctrl2080/ctrl2080gpu.h>
#include "NVQueries.h"

/* Only ordinary user client creation and public scalar identity queries.
 * Never pass a vendor pointer, requested rights or an object tree. */
#define RK_NV_COMMAND(n, type) (0xc0000000UL | (sizeof(type) << 16) | (NV_IOCTL_MAGIC << 8) | (n))
#define RK_NV_OPEN21 RK_NV_COMMAND(NV_ESC_RM_ALLOC, NVOS21_PARAMETERS)
#define RK_NV_OPEN64 RK_NV_COMMAND(NV_ESC_RM_ALLOC, NVOS64_PARAMETERS)
#define RK_NV_CLOSE RK_NV_COMMAND(NV_ESC_RM_FREE, NVOS00_PARAMETERS)
#define RK_NV_CONTROL RK_NV_COMMAND(NV_ESC_RM_CONTROL, NVOS54_PARAMETERS)
#define RK_NV_REGISTER RK_NV_COMMAND(NV_ESC_REGISTER_FD, nv_ioctl_register_fd_t)
#define RK_NV_GET_NUMA RK_NV_COMMAND(NV_ESC_NUMA_INFO, nv_ioctl_numa_info_t)
#define RK_NV_OPEN_DONE RK_NV_COMMAND(NV_ESC_WAIT_OPEN_COMPLETE, nv_ioctl_wait_open_complete_t)
#define RK_NV_HEAP RK_NV_COMMAND(NV_ESC_RM_VID_HEAP_CONTROL, NVOS32_PARAMETERS)
#define RK_NV_DUP RK_NV_COMMAND(NV_ESC_RM_DUP_OBJECT, NVOS55_PARAMETERS)
#define RK_NV_SYSTEM RK_NV_COMMAND(NV_ESC_RM_ALLOC_MEMORY, nv_ioctl_nvos02_parameters_with_fd)
#define RK_NV_MAP RK_NV_COMMAND(NV_ESC_RM_MAP_MEMORY, nv_ioctl_nvos33_parameters_with_fd)
#define RK_NV_UNMAP RK_NV_COMMAND(NV_ESC_RM_UNMAP_MEMORY, NVOS34_PARAMETERS)
#define RK_NV_BIND_DMA RK_NV_COMMAND(NV_ESC_RM_MAP_MEMORY_DMA, NVOS46_PARAMETERS)
#define RK_NV_UNBIND_DMA RK_NV_COMMAND(NV_ESC_RM_UNMAP_MEMORY_DMA, NVOS47_PARAMETERS)
#define RK_NV_CONTEXT_DMA RK_NV_COMMAND(NV_ESC_RM_ALLOC_CONTEXT_DMA2, NVOS39_PARAMETERS)
#define RK_NV_MOVE_VIEW RK_NV_COMMAND(NV_ESC_RM_UPDATE_DEVICE_MAPPING_INFO, NVOS56_PARAMETERS)
#define RK_NV_EVENT_ON RK_NV_COMMAND(NV_ESC_ALLOC_OS_EVENT, nv_ioctl_alloc_os_event_t)
#define RK_NV_EVENT_OFF RK_NV_COMMAND(NV_ESC_FREE_OS_EVENT, nv_ioctl_free_os_event_t)
#define RK_NV_ATTACH RK_NV_COMMAND(NV_ESC_ATTACH_GPUS_TO_FD, NV0000_CTRL_GPU_GET_ATTACHED_IDS_PARAMS)
#define RK_NV_SHARE RK_NV_COMMAND(NV_ESC_RM_SHARE, NVOS57_PARAMETERS)
#define RK_NV_SYS_PARAMS RK_NV_COMMAND(NV_ESC_SYS_PARAMS, nv_ioctl_sys_params_t)
_Static_assert(sizeof(NVOS21_PARAMETERS) == 32 && sizeof(NVOS64_PARAMETERS) == 48 &&
               sizeof(NVOS54_PARAMETERS) == 32 && sizeof(NVOS00_PARAMETERS) == 16 && sizeof(NVOS57_PARAMETERS) == 24, "Linux ARM64 UAPI");

static inline int rk_session_class(unsigned kind)
{
    /* The open module's escape.c normalizes exactly these to ROOT_CLIENT. */
    return kind == NV01_ROOT_CLIENT || kind == NV01_ROOT_NON_PRIV || kind == NV01_ROOT;
}

static inline unsigned rk_info_size(unsigned op)
{
    switch (op) {
    case NV0000_CTRL_CMD_GPU_GET_ATTACHED_IDS: return sizeof(NV0000_CTRL_GPU_GET_ATTACHED_IDS_PARAMS);
    case NV0000_CTRL_CMD_GPU_GET_DEVICE_IDS: return sizeof(NV0000_CTRL_GPU_GET_DEVICE_IDS_PARAMS);
    case NV0000_CTRL_CMD_GSYNC_GET_ATTACHED_IDS: return sizeof(NV0000_CTRL_GSYNC_GET_ATTACHED_IDS_PARAMS);
    case NV0000_CTRL_CMD_GPU_GET_PROBED_IDS: return sizeof(NV0000_CTRL_GPU_GET_PROBED_IDS_PARAMS);
    case NV0000_CTRL_CMD_GPU_GET_ID_INFO_V2: return sizeof(NV0000_CTRL_GPU_GET_ID_INFO_V2_PARAMS);
    case NV0000_CTRL_CMD_GPU_GET_PCI_INFO: return sizeof(NV0000_CTRL_GPU_GET_PCI_INFO_PARAMS);
    case NV0000_CTRL_CMD_GPU_GET_ACTIVE_DEVICE_IDS: return sizeof(NV0000_CTRL_GPU_GET_ACTIVE_DEVICE_IDS_PARAMS);
    case NV0000_CTRL_CMD_GPU_ATTACH_IDS: return sizeof(NV0000_CTRL_GPU_ATTACH_IDS_PARAMS);
    case NV0000_CTRL_CMD_GPU_DETACH_IDS: return sizeof(NV0000_CTRL_GPU_DETACH_IDS_PARAMS);
    case NV0000_CTRL_CMD_GPU_GET_ID_INFO: return sizeof(NV0000_CTRL_GPU_GET_ID_INFO_PARAMS);
    case NV0000_CTRL_CMD_GPU_GET_UUID_FROM_GPU_ID: return sizeof(NV0000_CTRL_GPU_GET_UUID_FROM_GPU_ID_PARAMS);
    case NV0000_CTRL_CMD_SYSTEM_GET_FABRIC_STATUS: return sizeof(NV0000_CTRL_SYSTEM_GET_FABRIC_STATUS_PARAMS);
    case NV0000_CTRL_CMD_GPU_GET_MEMOP_ENABLE: return sizeof(NV0000_CTRL_GPU_GET_MEMOP_ENABLE_PARAMS);
    case NV0000_CTRL_CMD_SYNC_GPU_BOOST_GROUP_INFO: return sizeof(NV0000_SYNC_GPU_BOOST_GROUP_INFO_PARAMS);
    case NV0000_CTRL_CMD_SYSTEM_GET_CPU_INFO: return sizeof(NV0000_CTRL_SYSTEM_GET_CPU_INFO_PARAMS);
    /* Asked by libcuda at cuInit. Output only: the owner sends zeros. A feature mask
     * of the driver, and which memory accounting it has. */
    case NV0000_CTRL_CMD_SYSTEM_GET_FEATURES: return sizeof(NV0000_CTRL_SYSTEM_GET_FEATURES_PARAMS);
    case NV0000_CTRL_OS_UNIX_CMD_MEMACCT_GET_IMPL: return sizeof(NV0000_CTRL_OS_UNIX_MEMACCT_GET_IMPL_PARAMS);
    /* Also libcuda's, both NON_PRIVILEGED and API_LOCK_READONLY in RM. What two groups of cards can
     * do with each other: here both groups can only hold the client's one card (rk_p2p_groups).
     * And the memory limits of the caller's own cgroup: only for "the current process", never for a
     * descriptor (rm_request). */
    case NV0000_CTRL_CMD_SYSTEM_GET_P2P_CAPS_MATRIX: return sizeof(NV0000_CTRL_SYSTEM_GET_P2P_CAPS_MATRIX_PARAMS);
    case NV0000_CTRL_OS_UNIX_CMD_MEMACCT_GET_LIMITS: return sizeof(NV0000_CTRL_OS_UNIX_MEMACCT_GET_LIMITS_PARAMS);
    default: return 0;
    }
}

static inline int rk_info_needs_id(unsigned op)
{
    return op == NV0000_CTRL_CMD_GPU_GET_ID_INFO_V2 || op == NV0000_CTRL_CMD_GPU_GET_PCI_INFO ||
           op == NV0000_CTRL_CMD_GPU_GET_ID_INFO || op == NV0000_CTRL_CMD_GPU_GET_UUID_FROM_GPU_ID;
}

static inline int rk_membership(unsigned op)
{
    return op == NV0000_CTRL_CMD_GPU_ATTACH_IDS || op == NV0000_CTRL_CMD_GPU_DETACH_IDS;
}

/* Restrict even an "all" request to the only device seen on this
 * kernel instance. Never copy a caller's trailing ID list to RM. */
static inline int rk_own_gpu(unsigned first, unsigned second, unsigned expected)
{
    return expected != NV0000_CTRL_GPU_INVALID_ID &&
           (first == NV0000_CTRL_GPU_ATTACH_ALL_PROBED_IDS ||
            (first == expected && second == NV0000_CTRL_GPU_INVALID_ID));
}

/* The two lists of GET_P2P_CAPS_MATRIX: the first one not empty, and nothing in either but the
 * client's own card. RM itself wants at least one card and at most eight in each. */
static inline int rk_p2p_groups(const NV0000_CTRL_SYSTEM_GET_P2P_CAPS_MATRIX_PARAMS *p, unsigned expected)
{
    if (expected == NV0000_CTRL_GPU_INVALID_ID || !p->grpACount || p->grpACount > NV0000_CTRL_SYSTEM_MAX_P2P_GROUP_GPUS ||
        p->grpBCount > NV0000_CTRL_SYSTEM_MAX_P2P_GROUP_GPUS) return 0;
    for (unsigned i = 0; i < p->grpACount; ++i) if (p->gpuIdGrpA[i] != expected) return 0;
    for (unsigned i = 0; i < p->grpBCount; ++i) if (p->gpuIdGrpB[i] != expected) return 0;
    return 1;
}

static inline int rk_plain_root(const NVOS64_PARAMETERS *arg)
{
    return rk_session_class(arg->hClass) && !arg->hRoot && !arg->hObjectParent && !arg->hObjectNew &&
           !arg->pAllocParms && !arg->paramsSize && !arg->pRightsRequested && arg->flags == NVOS64_FLAGS_NONE;
}

/* Tagged scalar records. No client chooses a byte count for an RM copy,
 * even for the legacy implicit-size (paramsSize == 0) allocation form. */
typedef struct {
    uint32_t kind, alias, bytes, declared;
    union {
        NV0080_ALLOC_PARAMETERS device;
        NV2080_ALLOC_PARAMETERS subdevice;
        NV_VASPACE_ALLOCATION_PARAMETERS va;
        NV_MEMORY_VIRTUAL_ALLOCATION_PARAMS address_space;
        NV00DE_ALLOC_PARAMETERS shared_data;
        NV0005_ALLOC_PARAMETERS event;
        unsigned char raw[1024];
    } data;
} RKCreate;

typedef struct {
    uint32_t va, attr;
    uint64_t size, total, available;
} RKHeap;

static inline unsigned rk_object_size(uint32_t kind)
{
    switch (kind) {
    case NV01_DEVICE_0: return sizeof(NV0080_ALLOC_PARAMETERS);
    case NV20_SUBDEVICE_0: return sizeof(NV2080_ALLOC_PARAMETERS);
    case FERMI_VASPACE_A: return sizeof(NV_VASPACE_ALLOCATION_PARAMETERS);
    case NV01_MEMORY_VIRTUAL: return sizeof(NV_MEMORY_VIRTUAL_ALLOCATION_PARAMS);
    case RM_USER_SHARED_DATA: return sizeof(NV00DE_ALLOC_PARAMETERS);
    default: return 0;
    }
}

/* The page of doorbell and time registers. Before HOPPER_USERMODE_A every class
 * names the same BAR0 page without parameters (usermode_api.c, pRegVF). */
static inline int rk_plain_usermode(uint32_t kind)
{
    return kind == VOLTA_USERMODE_A || kind == TURING_USERMODE_A || kind == AMPERE_USERMODE_A;
}
/* Classes RM creates without parameters. */
static inline int rk_bare_class(uint32_t kind)
{
    return kind == NV04_DISPLAY_COMMON || rk_plain_usermode(kind) || kind == GF100_ZBC_CLEAR || kind == NV2081_BINAPI;
}
static inline int rk_below_subdevice(uint32_t kind)
{
    return rk_plain_usermode(kind) || kind == GF100_ZBC_CLEAR || kind == NV2081_BINAPI || kind == RM_USER_SHARED_DATA;
}

/* GPFIFO channels of the cards the open kernel modules drive, from
 * g_gpu_class_list.c of the pinned driver: TU10x, GA10x and AD10x list Turing
 * and Ampere, GB20x also Hopper and Blackwell. All take NV_CHANNEL_ALLOC_PARAMS. */
static inline int rk_channel_class(uint32_t kind)
{
    return kind == TURING_CHANNEL_GPFIFO_A || kind == AMPERE_CHANNEL_GPFIFO_A || kind == HOPPER_CHANNEL_GPFIFO_A ||
           kind == BLACKWELL_CHANNEL_GPFIFO_A || kind == BLACKWELL_CHANNEL_GPFIFO_B;
}
/* The owner keeps one name per family for its own rules: every channel class is
 * TURING_CHANNEL_GPFIFO_A, every class of the BAR0 register page is
 * VOLTA_USERMODE_A. RM always gets the class the client asked for. */
static inline uint32_t rk_family(uint32_t kind)
{
    if (rk_channel_class(kind)) return TURING_CHANNEL_GPFIFO_A;
    if (rk_plain_usermode(kind) || kind == HOPPER_USERMODE_A || kind == BLACKWELL_USERMODE_A) return VOLTA_USERMODE_A;
    return kind;
}

static inline unsigned rk_child_info_size(uint32_t cmd)
{
    return rk_read_form(cmd).size;
}

static inline int rk_private_device(const NV0080_ALLOC_PARAMETERS *p, uint32_t self)
{
    const uint32_t allowed = NV_DEVICE_ALLOCATION_FLAGS_MINIMIZE_PTETABLE_SIZE |
        NV_DEVICE_ALLOCATION_FLAGS_RETRY_PTE_ALLOC_IN_SYS | NV_DEVICE_ALLOCATION_FLAGS_VASPACE_SIZE |
        NV_DEVICE_ALLOCATION_FLAGS_VASPACE_BIG_PAGE_SIZE_64k | NV_DEVICE_ALLOCATION_FLAGS_VASPACE_BIG_PAGE_SIZE_128k |
        NV_DEVICE_ALLOCATION_FLAGS_RESTRICT_RESERVED_VALIMITS | NV_DEVICE_ALLOCATION_FLAGS_VASPACE_PTABLE_PMA_MANAGED;
    return self && (!p->hClientShare || p->hClientShare == self) && !p->hTargetClient && !p->hTargetDevice &&
        !(p->flags & ~allowed) && p->vaMode <= NV_DEVICE_ALLOCATION_VAMODE_MULTIPLE_VASPACES &&
        !p->vaStartInternal && !p->vaLimitInternal && p->vaSpaceSize <= (1ULL << 49);
}

static inline int rk_private_va(const NV_VASPACE_ALLOCATION_PARAMETERS *p)
{
    const uint32_t allowed = NV_VASPACE_ALLOCATION_FLAGS_MINIMIZE_PTETABLE_SIZE |
        NV_VASPACE_ALLOCATION_FLAGS_RETRY_PTE_ALLOC_IN_SYS |
        NV_VASPACE_ALLOCATION_FLAGS_OPTIMIZE_PTETABLE_MEMPOOL_USAGE |
        NV_VASPACE_ALLOCATION_FLAGS_PTETABLE_HEAP_MANAGED;
    return p->index == NV_VASPACE_ALLOCATION_INDEX_GPU_NEW && !p->pasid && !(p->flags & ~allowed) &&
           (!p->bigPageSize || p->bigPageSize == NV_VASPACE_BIG_PAGE_SIZE_64K ||
            p->bigPageSize == NV_VASPACE_BIG_PAGE_SIZE_128K) &&
           !p->vaBase && !p->vaStartInternal && !p->vaLimitInternal && p->vaSize <= (1ULL << 49);
}

/* The spaces CUDA makes once it has a UVM file. UVM can own the page tables of
 * one: RM then maps nothing in it by itself, and only a space registered with a
 * UVM file of this same client gets any. The base is an address in that space. */
static inline int rk_uvm_va(const NV_VASPACE_ALLOCATION_PARAMETERS *p)
{
    NV_VASPACE_ALLOCATION_PARAMETERS plain = *p;
    plain.flags &= ~(uint32_t)(NV_VASPACE_ALLOCATION_FLAGS_IS_EXTERNALLY_OWNED | NV_VASPACE_ALLOCATION_FLAGS_ENABLE_PAGE_FAULTING);
    plain.vaBase = 0;
    return rk_private_va(&plain) && p->vaBase < (1ULL << 49) && p->vaSize <= (1ULL << 49) - p->vaBase;
}

/* Virtual reservations only. An allocation descriptor, physical mapping,
 * CPU address, foreign heap, callback or page-table pointer is not part
 * of this interface. The limits here refer to private GPU VA, not DMA. */
typedef struct {
    uint32_t va, owner, handle, type, flags, attr, format, compression, stride, attr2;
    uint64_t size, alignment, limit, total, available;
    uint32_t width, height, zcull;
    int32_t numa;
    uint64_t offset, begin, end;
    uint32_t tags;
} RKReserve;

/* Only for dedicated NVIDIA scanout images. The display engine must be
 * able to read past every physical allocation boundary, including the
 * padded block-linear rows. A successful framebuffer import alone does
 * not check which pixels the monitor will fetch. */
static inline int rk_scanout_backing(const RKReserve *p, uint64_t bytes)
{
    return bytes && p->size >= bytes && !(p->flags & NVOS32_ALLOC_FLAGS_VIRTUAL) &&
           DRF_VAL(OS32, _ATTR, _LOCATION, p->attr) == NVOS32_ATTR_LOCATION_VIDMEM;
}

static inline void rk_request_scanout(RKReserve *p, uint64_t bytes)
{
    if (!rk_scanout_backing(p, bytes)) return;
    p->flags &= ~NVOS32_ALLOC_FLAGS_NO_SCANOUT;
    p->attr = (p->attr & ~DRF_SHIFTMASK(NVOS32_ATTR_PHYSICALITY)) |
              DRF_DEF(OS32, _ATTR, _PHYSICALITY, _CONTIGUOUS);
}

static inline int rk_scanout_contiguous(const RKReserve *p)
{
    return !(p->flags & NVOS32_ALLOC_FLAGS_NO_SCANOUT) &&
           DRF_VAL(OS32, _ATTR, _PHYSICALITY, p->attr) == NVOS32_ATTR_PHYSICALITY_CONTIGUOUS;
}

static inline int rk_virtual_only(const RKReserve *p)
{
    const unsigned allowed = NVOS32_ALLOC_FLAGS_VIRTUAL | NVOS32_ALLOC_FLAGS_LAZY |
        NVOS32_ALLOC_FLAGS_NO_SCANOUT | NVOS32_ALLOC_FLAGS_MEMORY_HANDLE_PROVIDED |
        NVOS32_ALLOC_FLAGS_SPARSE | NVOS32_ALLOC_FLAGS_MAP_NOT_REQUIRED |
        NVOS32_ALLOC_FLAGS_ALIGNMENT_HINT | NVOS32_ALLOC_FLAGS_ALIGNMENT_FORCE |
        NVOS32_ALLOC_FLAGS_FORCE_ALIGN_HOST_PAGE | NVOS32_ALLOC_FLAGS_FORCE_DEDICATED_PDE |
        NVOS32_ALLOC_FLAGS_PREFER_PTES_IN_SYSMEMORY;
    if (!p->va || !(p->flags & NVOS32_ALLOC_FLAGS_VIRTUAL) || (p->flags & ~allowed) ||
        !p->size || p->size > (1ULL << 49) || p->alignment > (1ULL << 30) ||
        (p->alignment && (p->alignment & (p->alignment - 1))) ||
        p->width > 65536 || p->height > 65536 || p->handle == UINT32_MAX ||
        !!(p->flags & NVOS32_ALLOC_FLAGS_MEMORY_HANDLE_PROVIDED) != !!p->handle) return 0;
    /* Only documented format/cache/page-size preferences. */
    if (p->attr2 & ~0x0030384fu) return 0;
    return p->type == NVOS32_TYPE_IMAGE || p->type == NVOS32_TYPE_DMA ||
           p->type == NVOS32_TYPE_TEXTURE || p->type == NVOS32_TYPE_SHADER_PROGRAM;
}

/* A Linux system-memory page with no map request. This is a separate
 * operation from a private GPU VA reservation. The real NVIDIA kernel
 * still allocates through the owner and the existing DMA accounting. */
#define RK_PAGE_OBJECT 0xfffe0001U
#define RK_VRAM_OBJECT 0xfffe0003U
#define RK_CTXDMA_OBJECT 0xfffe0004U
#define RK_VA_OBJECT   0xfffe0002U
/* Video memory of a game, which the owner lent to the library. Not one of the
 * classes above on purpose: whatever does not name it refuses it. */
#define RK_LENT_OBJECT 0xfffe0005U
#define RK_LENT_FILE   0xfffe0006U /* File.node: neither a control file nor a card */
enum { RK_LENT_OBJECTS = 48 }; /* alive at once, every name counted */
static inline int rk_control_page(const RKReserve *p)
{
    const unsigned system = (NVOS32_ATTR_LOCATION_PCI << 25) |
                            (NVOS32_ATTR_PHYSICALITY_NONCONTIGUOUS << 27);
    return p->flags == NVOS32_ALLOC_FLAGS_MAP_NOT_REQUIRED && p->type == NVOS32_TYPE_IMAGE &&
           p->attr == system && !p->attr2 && !p->va && p->size && p->size <= 65536 &&
           !p->alignment && !p->width && !p->height && !p->stride && !p->format && !p->compression;
}

static inline int rk_attach_list(const NV0000_CTRL_GPU_GET_ATTACHED_IDS_PARAMS *ids, uint32_t gpu)
{
    unsigned matches = 0;
    for (unsigned i = 0; i < NV0000_CTRL_GPU_MAX_ATTACHED_GPUS; ++i) {
        if (!ids->gpuIds[i]) continue;
        if (ids->gpuIds[i] != gpu) return -1;
        ++matches;
    }
    /* nv.c ignores zero entries, including an empty device file, and
     * retains a separate reference for each nonzero slot until close. */
    return (int)matches;
}

/* RM has two forms: one object, or a list with a note of the driver to its other
 * half in the importing process. Only a list of one is accepted. */
typedef struct {
    uint64_t file;
    uint32_t device, parent, object, list;
    uint8_t note[NV0000_OS_UNIX_EXPORT_OBJECT_FD_BUFFER_SIZE];
} RKExport;
typedef struct {
    uint64_t file;
    uint32_t alias, list;
} RKImport;
typedef struct {
    uint32_t src, object, dst_name, flags;
} RKDup;

typedef struct {
    uint64_t mapping_file, bytes, nonce;
    uint32_t alias, flags, kind, view;
} RKSystem;

/* ALLOC_NONE asks RM for an extent. No pages, descriptor, CPU address
 * or client-selected offset is accepted. The owner exposes only a size
 * and a release-only alias if requested. A returned limit is not DMA. */
static inline int rk_extent_only(const RKSystem *query)
{
    return (query->kind == NV01_MEMORY_LOCAL_PRIVILEGED || query->kind == NV01_MEMORY_LOCAL_USER) &&
           query->flags == (NVOS02_FLAGS_ALLOC_NONE << 16) && !query->mapping_file && !query->bytes;
}

/* System memory a client asks RM for directly (NVOS02): the flags it may choose.
 * Treat the two mapping flags as a field, not as independent bits. */
static inline int rk_sysmem_flags(unsigned flags)
{
    const unsigned mapping = flags >> 30, caching = (flags >> 12) & 15;
    const unsigned allowed = (3u << 30) | (1u << 18) | (15u << 12) | (1u << 4);
    return (mapping == NVOS02_FLAGS_MAPPING_NO_MAP || mapping == NVOS02_FLAGS_MAPPING_NEVER_MAP) &&
           !(flags & ~allowed) && caching <= NVOS02_FLAGS_COHERENCY_WRITE_BACK;
}
/* Only system memory without any CPU mapping or caller-supplied pages. Any size up
 * to one kernel page: RM rounds it up itself, and with its page pools off
 * (NVreg_EnableSystemMemoryPools=0) every allocation gets whole 64 KiB pages of
 * its own. charge() counts those, a view covers only them. libnvcuvid asks for 176 bytes. */
static inline int rk_sysmem_policy(unsigned flags, uint64_t limit)
{
    return rk_sysmem_flags(flags) && limit < 65536;
}
/* The same memory with a CPU view for the client that allocates it, as RM maps it
 * into the client's file on Linux (MAPPING_DEFAULT). Several 64 KiB pages are
 * possible: the view is made of the pages RM gave this allocation (pools off), each
 * from the exportable reserve, and lend_run() refuses it otherwise. The bound keeps
 * a view within the runs one grant carries even when no two pages are adjacent
 * (RK_RUNS, checked in NVRegisters.inc). libnvcuvid's decoder asks for 384 KiB. */
enum { RK_SYSMEM_VIEW_MOST = 8u << 20 };
static inline int rk_sysmem_view(unsigned flags, uint64_t limit)
{
    return flags >> 30 == NVOS02_FLAGS_MAPPING_DEFAULT && rk_sysmem_flags(flags | (NVOS02_FLAGS_MAPPING_NO_MAP << 30)) &&
           limit < RK_SYSMEM_VIEW_MOST;
}

/* Access mode and the DEFAULT/DIRECT mapping kind are the only choices a
 * client makes. Fixed addresses, kernel mappings, OS descriptors, size-check
 * bypass, FIFO and persistent mappings are never forwarded. */
static inline int rk_register_map(uint32_t kind, uint64_t offset, uint64_t bytes, uint32_t flags)
{
    const uint32_t access = flags & 3, mapping = (flags >> 15) & 3;
    return kind == VOLTA_USERMODE_A && !offset && bytes == NVC361_NV_USERMODE__SIZE &&
           !(flags & ~(3u | (3u << 15))) && access <= NVOS33_FLAGS_ACCESS_WRITE_ONLY &&
           mapping <= NVOS33_FLAGS_MAPPING_DIRECT;
}

/* System memory with a CPU view. A view covers whole 64 KiB kernel pages. */
static inline uint64_t rk_view_bytes(uint64_t length)
{
    return length && length <= 256u << 20 ? (length + 65535) & ~UINT64_C(65535) : 0;
}
static inline int rk_memory_map(uint32_t kind, uint64_t length, uint32_t flags)
{
    const uint32_t mapping = (flags >> 15) & 3;
    return (kind == RM_USER_SHARED_DATA || kind == NV01_MEMORY_SYSTEM || kind == RK_PAGE_OBJECT) &&
           rk_view_bytes(length) && !(flags & ~(3u | (3u << 15))) && (flags & 3) <= NVOS33_FLAGS_ACCESS_WRITE_ONLY &&
           mapping <= NVOS33_FLAGS_MAPPING_DIRECT;
}

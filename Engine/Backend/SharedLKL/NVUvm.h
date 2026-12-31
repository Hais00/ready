/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * What CUDA asks of nvidia-uvm, as typed requests of one client. A client names
 * its own control file, RM objects and GPU addresses. It never names a Linux
 * descriptor, an RM handle or an address of the owner. Tools, peers and dma-buf
 * are not part of this: the driver's own error answers them.
 *
 * The Linux tasks of all clients share one mm, so nothing here depends on it:
 * the owner never maps /dev/nvidia-uvm in it. Managed memory lives in a second
 * address space of each client, its client mm (Managed.h, NVManaged.inc). */
#pragma once
#include "NVGraph.h"
#include <uvm_linux_ioctl.h>
#include <class/cl50a0.h>
#include <class/cl83de.h>
#include <class/clc461.h>
#include <class/clcb33.h>
#include <ctrl/ctrl83de/ctrl83dedebug.h>
#include <ctrl/ctrla06c.h>

/* Each carries one RKUvm to the owner and one NV_STATUS back in the reply's word. */
enum RKUvmOp {
    RK_UVM_START = RK_UVM_FIRST, RK_UVM_PAGEABLE, RK_UVM_GPU_ON, RK_UVM_GPU_OFF, RK_UVM_SPACE_ON, RK_UVM_SPACE_OFF,
    RK_UVM_CHANNEL_ON, RK_UVM_CHANNEL_OFF, RK_UVM_RANGE, RK_UVM_MAP, RK_UVM_UNMAP, RK_UVM_FREE_RANGE, RK_UVM_CHECK,
    RK_UVM_PARALLEL, RK_UVM_POOL, RK_UVM_MM,
    /* Requests on RM's control file that only CUDA makes. */
    RK_UVM_BUILD, RK_UVM_SHARE, RK_UVM_CHANNEL_IDS,
    /* NV_ESC_SYS_PARAMS: one number, the size of a memory block, for the driver (block_size() in NVUvm.inc). */
    RK_UVM_BLOCK_SIZE,
    /* Managed memory (Managed.h, NVManaged.inc): the page of revocations and the client's own
     * address space; a managed range of a UVM file mapped or unmapped there (offset and length);
     * one CPU fault (RKManagedFault); one UVM call of managed memory (RKManaged). */
    RK_UVM_REVOKES, RK_UVM_MANAGED, RK_UVM_MANAGED_OFF, RK_UVM_FAULT, RK_UVM_MANAGED_CALL,
};

typedef struct {
    uint64_t base, length, offset;
    uint64_t file;         /* the control file that holds the root */
    uint64_t nonce;        /* of a pool's CPU view */
    uint32_t root, object; /* the client's names */
    uint32_t flags, mapping, caching, format, element, compression;
    NvProcessorUuid uuid;
    uint32_t answer, zero; /* one scalar of the driver */
} RKUvm;

enum { RK_UVM_STRINGS = 256, RK_UVM_CHANNELS = 64, RK_UVM_POOL_LIMIT = 32 << 20 };
typedef struct {
    uint32_t change, official;
    char driver[RK_UVM_STRINGS], version[RK_UVM_STRINGS], title[RK_UVM_STRINGS];
} RKUvmBuild;
typedef struct { uint32_t target, mask, type, action; } RKUvmShare;
typedef struct { uint32_t count, name[RK_UVM_CHANNELS]; } RKUvmChannels;

/* GPU addresses of the client's own space. UVM checks them again. */
static inline bool rk_uvm_span(uint64_t base, uint64_t length, uint64_t unit)
{
    return base && length && !((base | length) & (unit - 1)) && base < 1ull << 49 && length <= (1ull << 49) - base;
}

/* Which fields each request may use. Anything else has to be zero. */
static inline bool rk_uvm_plain(unsigned op, const RKUvm *p)
{
    RKUvm rest = *p;
    const NvProcessorUuid none = {{0}};
    const bool gpu = memcmp(&p->uuid, &none, sizeof(none)) != 0;
    const bool names = p->file && p->root && p->object;
    bool good = false;
    switch (op) {
    case RK_UVM_START:
        /* Not the mode that detaches a space from its process for others to use. */
        good = !(p->flags & ~(uint32_t)(UVM_INIT_FLAGS_DISABLE_PAGEABLE_MIGRATIONS | UVM_INIT_FLAGS_DISABLE_PAGEABLE_ACCESS));
        rest.flags = 0;
        break;
    case RK_UVM_PAGEABLE: good = true; break;
    case RK_UVM_MM: good = p->file != 0; rest.file = 0; break; /* the started file, asked on another one */
    case RK_UVM_GPU_ON: case RK_UVM_GPU_OFF: case RK_UVM_SPACE_OFF: good = gpu; rest.uuid = none; break;
    case RK_UVM_SPACE_ON: case RK_UVM_CHANNEL_ON:
        good = gpu && names;
        if (op == RK_UVM_CHANNEL_ON) {
            /* Zero, or a place for the channel's own buffers. */
            good = good && ((!p->base && !p->length) || rk_uvm_span(p->base, p->length, 4096));
            rest.base = rest.length = 0;
        }
        rest.file = rest.root = rest.object = 0;
        rest.uuid = none;
        break;
    case RK_UVM_CHANNEL_OFF: good = p->root && p->object; rest.root = rest.object = 0; break;
    case RK_UVM_RANGE: case RK_UVM_CHECK: good = rk_uvm_span(p->base, p->length, 4096); rest.base = rest.length = 0; break;
    case RK_UVM_FREE_RANGE: good = p->base && p->base < 1ull << 49; rest.base = 0; break;
    case RK_UVM_UNMAP: case RK_UVM_PARALLEL:
        good = gpu && rk_uvm_span(p->base, p->length, 4096) &&
               (op == RK_UVM_UNMAP || !(p->length & (p->length - 1)));
        rest.base = rest.length = 0;
        rest.uuid = none;
        break;
    case RK_UVM_MAP: case RK_UVM_POOL:
        good = gpu && rk_uvm_span(p->base, p->length, op == RK_UVM_POOL ? 65536 : 4096) &&
               p->mapping <= UvmGpuMappingTypeReadOnly && p->caching <= UvmGpuCachingTypeForceCached;
        if (op == RK_UVM_MAP) {
            good = good && names && !(p->offset & 4095) && p->offset <= 1ull << 40 && p->format < UvmGpuFormatTypeCount &&
                   p->element < UvmGpuFormatElementBitsCount && p->compression < UvmGpuCompressionTypeCount;
            rest.file = rest.offset = rest.root = rest.object = rest.format = rest.element = rest.compression = 0;
        } else {
            /* No GPU cache: RM has no direct CPU view of memory that has one. */
            good = good && p->nonce && p->length <= RK_UVM_POOL_LIMIT && p->caching != UvmGpuCachingTypeForceCached;
            rest.nonce = 0;
        }
        rest.base = rest.length = rest.mapping = rest.caching = 0;
        rest.uuid = none;
        break;
    default: return false;
    }
    static const RKUvm empty;
    return good && !memcmp(&rest, &empty, sizeof(rest));
}

/* CUDA lets every client of its own process use its objects. On this kernel a
 * process is one client's task, so the policy reaches nobody else. */
static inline bool rk_uvm_share(const RKUvmShare *p, uint32_t root)
{
    return p->target == root && p->type == RS_SHARE_TYPE_PID && (p->action == 0 || p->action == RS_SHARE_ACTION_FLAG_COMPOSE) &&
           p->mask && !(p->mask & ~5u);
}

/* A share policy for one object of the client (NV_ESC_RM_SHARE). RM lets any process set any policy on
 * its own objects, and so does the owner: every kind RM knows is forwarded, with RM's names in place of
 * the client's. What a policy opens is decided later, when another RM client uses the object, by RM's
 * share callbacks (resShareCallback, cliresShareCallback, rmresShareCallback): PID and
 * OS_SECURITY_TOKEN admit the same process or user, CLIENT the client named, ALL everybody, GPU,
 * SMC_PARTITION and FM_CLIENT whoever is on the same card or partition or manages the fabric.
 *
 * None of that decides anything between two clients of this owner, because the use never gets to RM:
 * to use another client's object a process has to name that client's root or object, and every name a
 * client sends is looked up in its own tables. Duplication takes the source root from own_root(); a
 * device shares an address space only with a root of the same client (private_share); the names in
 * allocation records, orders and reads go through own_name() or object_for(); a UVM request names a
 * control file, a root and an object of the same session (uvm_object); memory goes into a file only
 * from the client's own object into its own file, and comes out of a file only if the owner itself lent
 * that file (RK_LENT_FILE). A number of RM's that a client puts in any of these places is not found.
 * The scalar orders of NVGraph.h hand RM the client's record, but those are public records with no
 * field that names an object. The records the firmware gets as they are (RK_FW_* in NVQueries.h) are
 * the one place where bytes a client chose reach RM's side and nobody here knows what they mean: clock
 * and performance entries and one 64-bit number, as far as the libraries' call sites show, none a handle.
 * A client that narrows a policy can only lose the owner's own views of its video memory, which are
 * duplicates made in the client's Linux task (make_window): the view is then refused. */
static inline bool rk_share_policy(const RKUvmShare *p)
{
    return p->type < RS_SHARE_TYPE_MAX; /* else RM: NV_ERR_INVALID_ARGUMENT */
}

/* Controls whose record needs more than a size, once the names are resolved. */
#define RK_UVM_LIMITS 0x20808159u
/* The encoder sessions of a card, three more controls of the same unnamed group. NVENC and
 * Vulkan Video encode ask the first and, when it says no, take a session before they open one
 * and leave it when they close. The GSP firmware's control table lists all three for a
 * subdevice as NON_PRIVILEGED: 1 byte out, 4 bytes in, 4 bytes in (Docs/SHARED_LKL.md). */
#define RK_ENCODER_OPEN  0x20808165u /* out: whether any number of sessions may be opened */
#define RK_ENCODER_TAKE  0x20808163u /* in: the kind of session, 0 to 2 */
#define RK_ENCODER_LEAVE 0x20808164u
/* One more control of the firmware's own table (NON_PRIVILEGED, 8 bytes). libnvcuvid sends it
 * from two small functions beside the one that sends PERF_NOTIFY_VIDEOEVENT: a zero and then 1 or
 * 2, once when a decoder shows its first picture, and reads nothing back. What the two numbers
 * mean is not known; only they are admitted. */
#define RK_FW_PERF_HINT 0x2080a006u
static inline bool rk_uvm_order(unsigned cmd, const void *record)
{
    switch (cmd) {
    case NVA06C_CTRL_CMD_GPFIFO_SCHEDULE: {
        const NVA06C_CTRL_GPFIFO_SCHEDULE_PARAMS *p = record;
        return !p->bSkipSubmit && !p->bSkipEnable;
    }
    case NVA06C_CTRL_CMD_SET_TIMESLICE: {
        const NVA06C_CTRL_TIMESLICE_PARAMS *p = record;
        return p->timesliceUs && p->timesliceUs <= 10000;
    }
    case NVA06C_CTRL_CMD_PREEMPT: {
        const NVA06C_CTRL_PREEMPT_PARAMS *p = record;
        return !p->bManualTimeout && !p->timeoutUs;
    }
    case NV2080_CTRL_CMD_MC_SERVICE_INTERRUPTS: {
        const NV2080_CTRL_MC_SERVICE_INTERRUPTS_PARAMS *p = record;
        return p->engines == NV2080_CTRL_MC_ENGINE_ID_GRAPHICS || p->engines == NV2080_CTRL_MC_ENGINE_ID_ALL;
    }
    /* The public headers do not name this one. cuInit stops without it. It is a
     * list of index and value like FB_GET_INFO_V2. CUDA and the Vulkan driver both
     * ask the same two entries; the firmware's table marks it a read it may cache. */
    case RK_UVM_LIMITS: {
        uint32_t word[83];
        memcpy(word, record, sizeof(word));
        if (!word[0] || word[0] > 2) return false;
        for (unsigned i = 1; i < 83; ++i)
            if (i % 2 && i < 1 + 2 * word[0] ? word[i] != 0x0c && word[i] != 0x25 : word[i]) return false;
        return true;
    }
    /* Only the kind of session. RM counts sessions per card against its own limit and takes
     * them back with the subdevice, so with the client. */
    case RK_ENCODER_TAKE: case RK_ENCODER_LEAVE: {
        uint32_t kind;
        memcpy(&kind, record, sizeof(kind));
        return kind <= 2;
    }
    case RK_FW_PERF_HINT: {
        uint32_t word[2];
        memcpy(word, record, sizeof(word));
        return !word[0] && (word[1] == 1 || word[1] == 2);
    }
    /* The old form holds the address of a list of time stamps. libnvcuvid sends none (count 0,
     * no address), and only so is it admitted: with a list RM would read through the address. The
     * second form holds the list itself, at most 60 entries as RM wants. */
    case NVA0BC_CTRL_CMD_NVENC_SW_SESSION_UPDATE_INFO: {
        const NVA0BC_CTRL_NVENC_SW_SESSION_UPDATE_INFO_PARAMS *p = record;
        return !p->timestampBufferSize && !p->timestampBuffer;
    }
    case NVA0BC_CTRL_CMD_NVENC_SW_SESSION_UPDATE_INFO_V2: {
        const NVA0BC_CTRL_NVENC_SW_SESSION_UPDATE_INFO_V2_PARAMS *p = record;
        return p->timestampBufferSize <= NVA0BC_CTRL_CMD_NVENC_MAX_BUFFER_ENTRIES;
    }
    default: return true;
    }
}

/* Where the driver's own answer lies in the records that stay refused. */
static inline unsigned rk_uvm_refused(unsigned long cmd)
{
#define RK_REFUSED(name) case name: return offsetof(name##_PARAMS, rmStatus)
    switch (cmd) {
    /* Managed memory's own calls go to the owner (RKManaged) once the process has a managed range. */
    RK_REFUSED(UVM_SET_PREFERRED_LOCATION); RK_REFUSED(UVM_UNSET_PREFERRED_LOCATION);
    RK_REFUSED(UVM_ENABLE_READ_DUPLICATION); RK_REFUSED(UVM_DISABLE_READ_DUPLICATION);
    RK_REFUSED(UVM_SET_ACCESSED_BY); RK_REFUSED(UVM_UNSET_ACCESSED_BY);
    RK_REFUSED(UVM_MIGRATE); RK_REFUSED(UVM_POPULATE_PAGEABLE); RK_REFUSED(UVM_DISCARD); RK_REFUSED(UVM_QUERY_RESIDENCY);
    RK_REFUSED(UVM_ENABLE_PEER_ACCESS); RK_REFUSED(UVM_DISABLE_PEER_ACCESS); RK_REFUSED(UVM_ALLOC_DEVICE_P2P);
    RK_REFUSED(UVM_MAP_EXTERNAL_SPARSE); RK_REFUSED(UVM_IS_DMA_BUF_IMPORT_SUPPORTED); RK_REFUSED(UVM_IMPORT_DMA_BUF);
    RK_REFUSED(UVM_MAP_DMA_BUF); RK_REFUSED(UVM_UNMAP_DMA_BUF); RK_REFUSED(UVM_CLEAN_UP_ZOMBIE_RESOURCES);
    RK_REFUSED(UVM_CLEAR_ALL_ACCESS_COUNTERS); RK_REFUSED(UVM_TOOLS_READ_PROCESS_MEMORY);
    RK_REFUSED(UVM_TOOLS_WRITE_PROCESS_MEMORY); RK_REFUSED(UVM_TOOLS_GET_PROCESSOR_UUID_TABLE);
    RK_REFUSED(UVM_TOOLS_GET_PROCESSOR_UUID_TABLE_V2); RK_REFUSED(UVM_TOOLS_FLUSH_EVENTS);
    RK_REFUSED(UVM_PAGEABLE_MEM_ACCESS_ON_GPU);
    default: return 0;
    }
#undef RK_REFUSED
}

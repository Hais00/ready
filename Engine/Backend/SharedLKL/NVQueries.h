/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only */
#pragma once
#include <ctrl/ctrl0000/ctrl0000gpu.h>
#include <ctrl/ctrl0080/ctrl0080dma.h>
#include <ctrl/ctrl0080/ctrl0080fifo.h>
#include <ctrl/ctrl0080/ctrl0080fb.h>
#include <ctrl/ctrl0080/ctrl0080gpu.h>
#include <ctrl/ctrl0080/ctrl0080gr.h>
#include <ctrl/ctrl0080/ctrl0080host.h>
#include <ctrl/ctrl0080/ctrl0080nvdec.h>
#include <ctrl/ctrl0080/ctrl0080nvenc.h>
#include <ctrl/ctrl2080/ctrl2080fb.h>
#include <ctrl/ctrl2080/ctrl2080bus.h>
#include <ctrl/ctrl2080/ctrl2080ce.h>
#include <ctrl/ctrl2080/ctrl2080gpu.h>
#include <ctrl/ctrl2080/ctrl2080gr.h>
#include <ctrl/ctrl2080/ctrl2080grmgr.h>
#include <ctrl/ctrl2080/ctrl2080gsp.h>
#include <ctrl/ctrl2080/ctrl2080nvlink.h>
#include <ctrl/ctrl2080/ctrl2080tmr.h>
#include <class/cl2081.h>
#include <class/clcb33.h>
#include <ctrl/ctrlcb33.h>
#include "NVExports.h"

/* Controls of the card's firmware. A command with bit 15 set (the LEGACY categories 0x80 to 0xff
 * of ctrlxxxx.h) never reaches the kernel module's tables: RM copies the record as it is, sends it
 * to the GSP and copies the answer back (RmGssLegacyRpcCmd, rmapi_gss_legacy_control.c), and so it
 * does with every control of an NV2081_BINAPI object (binapiControl_IMPL). The firmware's own
 * table gives each one its size and flags; the copy is flat, so no pointer in it is ever followed.
 * No public header names these. What each record holds was read from what the driver's libraries
 * write before the call and read after it (Docs/SHARED_LKL.md, "Comandi che RM non conosce"). */
enum {
    RK_FW_CLOCK_DOMAINS = 0x20809001, /* 8 bytes out: word 0 a mask of clock domains */
    RK_FW_CLOCK_KINDS = 0x20809009,   /* 8 bytes out: word 1 a mask (bits 0, 2 and 3 are read) */
    RK_FW_CLOCK_FIXED = 0x20809063,   /* as RK_FW_CLOCK_STATE; the firmware caches it for good */
    RK_FW_CLOCK_STATE = 0x20809064,   /* flags, count, then count entries of 16 bytes: a domain in, numbers out */
    RK_FW_PERF_STATE = 0x2080a028,    /* three words, two lists of 16-byte entries, a count, a list of 36-byte entries */
    RK_FW_GPU_FLAG = 0x20808162,      /* 1 byte out */
    RK_FW_BINAPI_FLAG = 0x20810107,   /* 2 bytes out, the second one read as a yes or no */
    RK_FW_BINAPI_LONG = 0x20810108,   /* 1376 bytes out; in: 8 bytes at 0x550, or nothing */
    RK_FW_BINAPI_SHORT = 0x20810109,  /* 176 bytes out; in: 8 bytes at 0xa0, or nothing */
    RK_FW_CLOCK_ENTRIES = 32, RK_FW_CLOCK_BYTES = 8 + RK_FW_CLOCK_ENTRIES * 16,
    RK_FW_PERF_ENTRIES = 32, RK_FW_PERF_BYTES = 2192, RK_FW_PERF_FIRST = 12, RK_FW_PERF_SECOND = 0x20c,
    RK_FW_PERF_COUNT = 0x40c, RK_FW_PERF_THIRD = 0x410,
    RK_FW_BINAPI_LONG_BYTES = 1376, RK_FW_BINAPI_LONG_KEY = 0x550, RK_FW_BINAPI_SHORT_BYTES = 176, RK_FW_BINAPI_SHORT_KEY = 0xa0,
};
_Static_assert(RK_FW_PERF_SECOND == RK_FW_PERF_FIRST + RK_FW_PERF_ENTRIES * 16 && RK_FW_PERF_COUNT == RK_FW_PERF_SECOND + RK_FW_PERF_ENTRIES * 16 &&
               RK_FW_PERF_BYTES == RK_FW_PERF_THIRD + RK_FW_PERF_ENTRIES * 36 && RK_FW_CLOCK_BYTES == 520, "firmware records");

/* Fixed public identification requests. Scope, record size, nested
 * element count and direction are defined here, not by the client. */
typedef struct {
    uint32_t target, size;
    unsigned capacity, stride;
} RKRead;

#define RK_FORM(cls, command, cap, unit) \
    case NV##cls##_CTRL_CMD_##command: return (RKRead){NV##cls##_ALLOC_PARAMETERS_MESSAGE_ID, \
        sizeof(NV##cls##_CTRL_##command##_PARAMS), cap, unit}
#define RK_PLAIN(cls, command) RK_FORM(cls,command,0,0)
static inline RKRead rk_read_form(unsigned command)
{
    switch (command) {
    /* A read-only two-byte capabilities table. No output, head, modeset,
     * connector or display state operation is admitted. */
    case NV0073_CTRL_CMD_SYSTEM_GET_CAPS_V2:
        return (RKRead){NV04_DISPLAY_COMMON, sizeof(NV0073_CTRL_SYSTEM_GET_CAPS_V2_PARAMS), 0, 0};
    RK_PLAIN(0080, GPU_GET_NUM_SUBDEVICES);
    RK_PLAIN(0080, GPU_GET_CLASSLIST_V2);
    RK_PLAIN(0080, GPU_GET_VIRTUALIZATION_MODE);
    RK_PLAIN(0080, DMA_GET_CAPS);
    RK_PLAIN(0080, DMA_ADV_SCHED_GET_VA_CAPS);
    RK_PLAIN(2080, GPU_GET_ID);
    RK_PLAIN(2080, GPU_GET_SIMULATION_INFO);
    RK_PLAIN(2080, GPU_GET_INFO_V2);
    RK_PLAIN(2080, GPU_QUERY_ECC_STATUS);
    RK_PLAIN(2080, MC_GET_ARCH_INFO);
    RK_PLAIN(2080, GPU_GET_NAME_STRING);
    RK_PLAIN(2080, BUS_GET_INFO_V2);
    RK_PLAIN(2080, BUS_GET_PCI_INFO);
    RK_PLAIN(2080, FB_GET_GPU_CACHE_INFO);
    RK_PLAIN(2080, FB_GET_SEMAPHORE_SURFACE_LAYOUT);
    RK_PLAIN(2080, GR_GET_ZCULL_INFO);
    RK_PLAIN(2080, GR_GET_GLOBAL_SM_ORDER);
    RK_PLAIN(2080, TIMER_GET_TIME);
    /* Asked by libnvcuvid. RM marks it NON_PRIVILEGED and API_LOCK_READONLY. In: the clock and a
     * sample count (checked in prepare_info, as RM does); out: pairs of GPU and CPU time of this
     * subdevice. No pointer, no handle. */
    RK_PLAIN(2080, TIMER_GET_GPU_CPU_TIME_CORRELATION_INFO);
    /* Read by CUDA. */
    RK_PLAIN(0080, FB_GET_CAPS_V2);
    RK_PLAIN(0080, HOST_GET_CAPS_V2);
    RK_PLAIN(2080, BUS_GET_PCI_BAR_INFO); /* sizes only, see read_info() */
    RK_PLAIN(2080, GPU_GET_SHORT_NAME_STRING);
    RK_PLAIN(2080, GPU_QUERY_COMPUTE_MODE_RULES);
    RK_PLAIN(2080, GPU_GET_GID_INFO);
    RK_PLAIN(2080, FB_GET_INFO_V2);
    RK_PLAIN(2080, GR_GET_CAPS_V2);
    /* The same table on the device, asked by libnvcuvid (NON_PRIVILEGED, NO_GPUS_ACCESS). The record
     * sent to RM stays zero: the default GR route, nothing populated. */
    RK_PLAIN(0080, GR_GET_CAPS_V2);
    RK_PLAIN(2080, GR_GET_GPC_MASK);
    RK_PLAIN(2080, GR_GET_TPC_MASK);
    RK_PLAIN(2080, CE_GET_ALL_CAPS);
    RK_PLAIN(2080, GSP_GET_FEATURES);
    RK_PLAIN(2080, GRMGR_GET_GR_FS_INFO);
    RK_PLAIN(2080, GPU_GET_SKYLINE_INFO); /* the partitions this GPU could have, output only */
    /* Asked by libcuda on Ampere and later. RM marks all three NON_PRIVILEGED. Output only;
     * the routing record of the second must be empty (prepare_info), that is the GPU's own. */
    case NV2080_CTRL_CMD_BUS_GET_C2C_INFO:
        return (RKRead){NV20_SUBDEVICE_0, sizeof(NV2080_CTRL_CMD_BUS_GET_C2C_INFO_PARAMS), 0, 0};
    case NV2080_CTRL_CMD_GR_GET_SM_ISSUE_RATE_MODIFIER:
        return (RKRead){NV20_SUBDEVICE_0, sizeof(NV2080_CTRL_GR_GET_SM_ISSUE_RATE_MODIFIER_PARAMS), 0, 0};
    case NV2080_CTRL_CMD_BUS_GET_PCIE_SUPPORTED_GPU_ATOMICS:
        return (RKRead){NV20_SUBDEVICE_0, sizeof(NV2080_CTRL_CMD_BUS_GET_PCIE_SUPPORTED_GPU_ATOMICS_PARAMS), 0, 0};
    /* Whether the GPU is in an NVLink fabric, asked by libcuda on Blackwell. Output only. */
    case NV2080_CTRL_CMD_GET_GPU_FABRIC_PROBE_INFO:
        return (RKRead){NV20_SUBDEVICE_0, sizeof(NV2080_CTRL_CMD_GET_GPU_FABRIC_PROBE_INFO_PARAMS), 0, 0};
    case NV_CONF_COMPUTE_CTRL_CMD_SYSTEM_GET_CAPABILITIES:
        return (RKRead){NV_CONFIDENTIAL_COMPUTE, sizeof(NV_CONF_COMPUTE_CTRL_CMD_SYSTEM_GET_CAPABILITIES_PARAMS), 0, 0};
    /* RK_ENCODER_OPEN (NVUvm.h): one byte, output only, of the client's own subdevice. */
    case 0x20808165: return (RKRead){NV20_SUBDEVICE_0, 1, 0, 0};
    /* Reads the firmware serves (see RK_FW_* above), asked by libcuda and libnvcuvid when they open a
     * card and by the Vulkan driver at start. The firmware marks each NON_PRIVILEGED. The first three
     * and the BINAPI flag take no input: the owner sends zeros, as the libraries do. The others take
     * the few fields prepare_info() copies. Sizes are those of the firmware's table. */
    case RK_FW_CLOCK_DOMAINS: case RK_FW_CLOCK_KINDS: return (RKRead){NV20_SUBDEVICE_0, 8, 0, 0};
    case RK_FW_GPU_FLAG: return (RKRead){NV20_SUBDEVICE_0, 1, 0, 0};
    case RK_FW_CLOCK_FIXED: case RK_FW_CLOCK_STATE: return (RKRead){NV20_SUBDEVICE_0, RK_FW_CLOCK_BYTES, 0, 0};
    case RK_FW_PERF_STATE: return (RKRead){NV20_SUBDEVICE_0, RK_FW_PERF_BYTES, 0, 0};
    /* Only on an NV2081_BINAPI object of the client: read_info() compares the object's class. */
    case RK_FW_BINAPI_FLAG: return (RKRead){NV2081_BINAPI, 2, 0, 0};
    case RK_FW_BINAPI_LONG: return (RKRead){NV2081_BINAPI, RK_FW_BINAPI_LONG_BYTES, 0, 0};
    case RK_FW_BINAPI_SHORT: return (RKRead){NV2081_BINAPI, RK_FW_BINAPI_SHORT_BYTES, 0, 0};
    /* The NVLink ports of this card and what is plugged into them, asked by libcuda. RM marks it
     * NON_PRIVILEGED and API_LOCK_READONLY. One input, whether the port state is read anew. */
    case NV2080_CTRL_CMD_NVLINK_GET_NVLINK_STATUS:
        return (RKRead){NV20_SUBDEVICE_0, sizeof(NV2080_CTRL_CMD_NVLINK_GET_NVLINK_STATUS_PARAMS), 0, 0};
    RK_FORM(2080, GPU_GET_ENGINES, NV2080_GPU_MAX_ENGINES_LIST_SIZE, sizeof(NvU32));
    /* The old form of GET_CLASSLIST_V2, asked by libnvcuvid before every decoder query: the same
     * class list of this device (NON_PRIVILEGED, NO_GPUS_ACCESS), its count first. Output only. */
    RK_FORM(0080, GPU_GET_CLASSLIST, NV0080_CTRL_GPU_CLASSLIST_MAX_SIZE, sizeof(NvU32));
    /* The old form of BUS_GET_INFO_V2 (admitted above), asked by libnvcuvid before it creates a
     * decoder. RM converts it to V2 itself (rmDeprecatedControlTable): the same entries, the same bound. */
    RK_FORM(2080, BUS_GET_INFO, NV2080_CTRL_BUS_INFO_MAX_LIST_SIZE, sizeof(NV2080_CTRL_BUS_INFO));
    RK_FORM(0080, NVENC_GET_CAPS, NV0080_CTRL_NVENC_CAPS_TBL_SIZE, 1);
    case NV0080_CTRL_CMD_NVDEC_GET_CAPS_V2:
        return (RKRead){NV01_DEVICE_0, sizeof(NV0080_CTRL_NVDEC_GET_CAPS_PARAMS_V2), 0, 0};
    RK_FORM(0080, FB_GET_CAPS, NV0080_CTRL_FB_CAPS_TBL_SIZE, 1);
    RK_FORM(0080, FIFO_GET_CAPS, NV0080_CTRL_FIFO_CAPS_TBL_SIZE, 1);
    RK_FORM(0080, GR_GET_CAPS, NV0080_CTRL_GR_CAPS_TBL_SIZE, 1);
    RK_FORM(0080, GR_GET_INFO, NV0080_CTRL_GR_INFO_MAX_SIZE, sizeof(NV0080_CTRL_GR_INFO));
    RK_FORM(2080, GR_GET_INFO, NV2080_CTRL_GR_INFO_MAX_SIZE, sizeof(NV2080_CTRL_GR_INFO));
    RK_FORM(2080, FB_GET_INFO, NV2080_CTRL_FB_INFO_MAX_LIST_SIZE, sizeof(NV2080_CTRL_FB_INFO));
    default: return (RKRead){0};
    }
}
#undef RK_FORM
#undef RK_PLAIN

/* The legacy list forms above have a 32-bit count followed by an
 * aligned 64-bit pointer. Only the checked array is present on the wire. */
#define RK_ASSERT_LIST(type, field) _Static_assert(offsetof(type, field) == 8 && sizeof(((type *)0)->field) == 8, "list ABI")
RK_ASSERT_LIST(NV0080_CTRL_FB_GET_CAPS_PARAMS, capsTbl);
RK_ASSERT_LIST(NV0080_CTRL_GR_GET_CAPS_PARAMS, capsTbl);
RK_ASSERT_LIST(NV0080_CTRL_FIFO_GET_CAPS_PARAMS, capsTbl);
RK_ASSERT_LIST(NV0080_CTRL_GR_GET_INFO_PARAMS, grInfoList);
RK_ASSERT_LIST(NV2080_CTRL_GR_GET_INFO_PARAMS, grInfoList);
RK_ASSERT_LIST(NV2080_CTRL_FB_GET_INFO_PARAMS, fbInfoList);
RK_ASSERT_LIST(NV2080_CTRL_GPU_GET_ENGINES_PARAMS, engineList);
RK_ASSERT_LIST(NV0080_CTRL_GPU_GET_CLASSLIST_PARAMS, classList);
RK_ASSERT_LIST(NV2080_CTRL_BUS_GET_INFO_PARAMS, busInfoList);
RK_ASSERT_LIST(NV0080_CTRL_NVENC_GET_CAPS_PARAMS, capsTbl);
#undef RK_ASSERT_LIST

/* Controls of the kernel module's tables whose record the client sent with another size. RM
 * compares the size with its table before it looks at the object or does anything else
 * (_rmapiRmControl in rmapi/control.c, after it found the client) and answers
 * NV_ERR_INVALID_ARGUMENT in the status. So the client gives that answer for one of its own
 * roots, and nothing goes to the owner. libnvcuvid sends GPU_ATTACH_IDS with the 128 bytes of
 * an older record. Any other command keeps the refusal. */
static inline bool rk_rm_wrong_size(unsigned command, unsigned bytes)
{
    if (command == NV0000_CTRL_CMD_GPU_ATTACH_IDS) return bytes != sizeof(NV0000_CTRL_GPU_ATTACH_IDS_PARAMS);
    if (command == NV0000_CTRL_CMD_GPU_DETACH_IDS) return bytes != sizeof(NV0000_CTRL_GPU_DETACH_IDS_PARAMS);
    return false;
}

/* The lists whose length can be asked first, with no buffer. */
static inline bool rk_counts_only(unsigned command, unsigned count)
{
    return (command == NV2080_CTRL_CMD_GPU_GET_ENGINES || command == NV0080_CTRL_CMD_GPU_GET_CLASSLIST) && !count;
}

static inline size_t rk_list_bytes(RKRead form, unsigned count)
{
    if (!form.stride || !count || count > form.capacity || form.size > 65536 ||
        count > (65536u - form.size) / form.stride) return 0;
    return (size_t)form.stride * count;
}

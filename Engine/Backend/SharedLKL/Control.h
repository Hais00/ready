/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only */
#pragma once
#include "Channel.h"
#include "Registers.h"

/* Closed VFS namespace. Only identity files use a task-private base.
 * The selected GPU has typed discovery and resource operations. No
 * general ioctl, host address or register mapping is accepted. */
enum RKVirtualFile {
    RK_RUN = NODE_COUNT, RK_ID, RK_CMDLINE, RK_COMM, RK_CPUINFO, RK_PROC_VERSION,
    RK_CHAR_CTL, RK_BLOCK_SIZE, RK_MODESET_STATE,
    /* What the NVIDIA libraries read before they open a device: the card's node by number, the state of
     * nvidia-uvm, the device numbers, the program that loads modules; and the memory of this kernel. */
    RK_CHAR_GPU, RK_UVM_STATE, RK_PROC_DEVICES, RK_PROC_MODPROBE, RK_PROC_MEMINFO,
    RK_UVM_TOOLS, /* seen and never opened: it looks into the UVM state of other processes */
    RK_END_PATH
};
/* Text of the owner's kernel that every Linux user may read. Nothing in it belongs to a client. */
static inline bool rk_readable_text(unsigned node)
{
    return node == PARAMS || node == INITSTATE || node == RK_PROC_VERSION || node == RK_BLOCK_SIZE || node == RK_MODESET_STATE ||
           node == RK_UVM_STATE || node == RK_PROC_DEVICES || node == RK_PROC_MODPROBE || node == RK_PROC_MEMINFO;
}

static inline const char *rk_path(unsigned index)
{
    static const char *const paths[RK_END_PATH] = {
        NULL, "/dev/nvidiactl", "/dev/nvidia0", "/dev/nvidia-uvm", "/dev/nvidia-modeset",
        "/dev/dri/renderD128", "/dev/dri/card0", "/dev/mods", "/proc/driver/nvidia/params",
        "/sys/module/nvidia/initstate", "/run", "/run/ready-identity", "/run/ready-identity/cmdline",
        "/run/ready-identity/comm", "/run/ready-identity/cpuinfo", "/proc/driver/nvidia/version",
        "/dev/char/195:255", "/sys/devices/system/memory/block_size_bytes", "/sys/module/nvidia_modeset/initstate",
        "/dev/char/195:0", "/sys/module/nvidia_uvm/initstate", "/proc/devices", "/proc/sys/kernel/modprobe", "/proc/meminfo",
        "/dev/nvidia-uvm-tools",
    };
    return index > 0 && index < RK_END_PATH ? paths[index] : NULL;
}

typedef struct {
    uint32_t size;
    int socket;
    RKJoin join;
    unsigned char *stage; /* local to the authenticated owner, never sent */
    int result, task;
    /* Absent in the offline control, which has no register object. */
    RKRegisters *registers;
    mach_port_t grants;
    audit_token_t peer;
    uint64_t lent, shared_views;
    RKWindow *window;
    bool ended; /* under window->lock: the client's session is closed */
    uint64_t channels, binds, wakeups;
    unsigned user; /* Linux identity of this client */
    bool reserve;
    uint64_t requests, denied, opened, closed, version_checks, fd_updates, card_queries;
    uint64_t sessions, retired, queries;
    uint64_t objects, freed, private_va, recycled;
    _Atomic uint64_t dma_bytes, dma_peak; /* the Mac's memory that this client made for the card */
    struct RKScanout *scanout; /* the card's monitor, if this client may use it */
    unsigned scanout_rank;
} RKControl;

typedef void *(*RKServeControl)(void *);
void *ready_lkl_control_v1(void *context);

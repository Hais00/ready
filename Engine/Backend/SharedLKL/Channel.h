/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only */
#pragma once
#if !defined(READY_SHARED_LKL_LAB) && !defined(READY_LKL_CONTROL_LAB)
#error This private session is a development fixture
#endif
#include "lab_service.h"
#include <lkl/asm-generic/errno.h>
#include <time.h>

/* All participants are native arm64 executables. No fd, task, pointer,
 * driver handle, ioctl number or Vulkan command exists on this channel.
 * Descriptors 3 and 4 are Darwin bootstrap resources, closed after join. */
enum { RK_VERSION = 0x524b0003, RK_LENGTH = 65536, RK_STAGE = 65536 + 16384, RK_IMAGE = 16384, RK_OFFSET = 4096 };
enum RKRole { RK_PRODUCER, RK_READER, RK_SOLO, RK_REPLACEMENT };
enum RKOp {
    RK_CREATE = 101, RK_DROP, RK_WRITE_BEGIN, RK_OFFER, RK_OBSERVE, RK_ACCEPT,
    RK_POST, RK_EVENT, RK_WRITE_END, RK_POLL, RK_WAIT, RK_READ,
    RK_TEST_START, RK_TEST_EXITED, RK_TEST_READY,
    RK_QUERY_NODE, RK_BYE,
    RK_DRM_OPEN, RK_DRM_VERSION, RK_DRM_CAP_PRIME, RK_DRM_STAT,
    RK_PRIME_IMPORT, RK_PRIME_EXPORT, RK_GEM_CLOSE, RK_FILE_CLOSE,
    RK_FS_CREATE_DIR, RK_FS_OPEN, RK_FS_CLOSE, RK_FS_READ, RK_FS_WRITE,
    RK_FS_STAT, RK_FS_FSTAT, RK_FS_ACCESS, RK_FS_SEEK, RK_NV_VERSION,
    RK_FS_GETFD, RK_FS_SETFD, RK_FS_GETFL, RK_FS_SET_NONBLOCK, RK_NV_CARDS,
    RK_NV_NEW_SESSION, RK_NV_END_SESSION, RK_NV_QUERY,
    RK_NV_LINK_FD, RK_NV_NUMA, RK_NV_WAIT_OPEN,
    RK_NV_ALLOC_CHILD, RK_NV_FREE_CHILD, RK_NV_QUERY_CHILD, RK_NV_HEAP_INFO,
    RK_NV_RESERVE_VA, RK_NV_ALLOC_PAGE, RK_NV_ATTACH_FD, RK_NV_EXPORT_PAGE, RK_NV_DUP_OBJECT,
    RK_NV_SYSTEM_ALLOC, RK_NV_SPACE_TYPE, RK_NV_LEND_REGISTERS, RK_NV_RETURN_REGISTERS,
    RK_NV_HEAP_ALLOC, RK_NV_BIND, RK_NV_UNBIND,
    RK_NV_CONTEXT, RK_NV_EVENT_FILE, RK_NV_EVENT_PAGE, RK_NV_RENAME_VIEW, /* every one carries a record to the owner */
    RK_SCANOUT_OPEN, RK_SCANOUT_ADD, RK_SCANOUT_SHOW, RK_SCANOUT_END,
    RK_SCANOUT_COMPOSE, RK_SCANOUT_TAKE, RK_SCANOUT_LEND, RK_SCANOUT_CONFIGURE, /* the library's own */
    RK_SCANOUT_WATCH, RK_SCANOUT_RELEASE, /* the recorder's own */
    RK_LENT_INFO, RK_LENT_IMPORT, /* on a file that RK_SCANOUT_LEND or RK_PAGE_LEND gave */
    RK_PAGE_OPEN, RK_PAGE_ADD, RK_PAGE_SHOW, RK_PAGE_CLOSE, /* pictures for the library, Pages.h */
    RK_PAGE_TAKE, RK_PAGE_LEND, RK_PAGE_LEAVE, /* the library's own */
    RK_AMD_CALL, RK_AMD_PUT, RK_AMD_MAP, RK_AMD_ARM, RK_AMD_DISARM, /* AMDRequests.h */
    RK_FS_OPEN_PATH, RK_FS_STAT_PATH, RK_FS_LINK_PATH, RK_FS_FD_PATH, RK_FS_LIST, /* an AMD client's names */
};
static inline bool rk_amd_op(unsigned op) { return op >= RK_AMD_CALL && op <= RK_FS_LIST; }
static inline bool rk_amd_input(unsigned op)
{
    return op == RK_AMD_CALL || op == RK_AMD_PUT || op == RK_AMD_MAP || op == RK_AMD_ARM ||
           op == RK_FS_OPEN_PATH || op == RK_FS_STAT_PATH || op == RK_FS_LINK_PATH;
}
static inline bool rk_scanout_input(unsigned op)
{
    return op == RK_SCANOUT_OPEN || op == RK_SCANOUT_ADD || op == RK_SCANOUT_CONFIGURE || op == RK_LENT_IMPORT ||
           op == RK_PAGE_ADD;
}
/* NVUvm.h. Each of these carries a record to the owner too. */
enum { RK_UVM_FIRST = 4097, RK_UVM_LAST = 4160 };
static inline bool rk_uvm_op(unsigned op) { return op >= RK_UVM_FIRST && op <= RK_UVM_LAST; }
enum RKFlags { RK_DROP_TEST = 1, RK_RESTART = 2, RK_ALIGN = 4, RK_DISCOVER = 8 };
typedef struct {
    Hello hello;
    uint32_t flags, revision;
    unsigned char address_tag[32];
} RKJoin;

static inline bool rk_deadline(int fd, int seconds)
{
    struct timeval limit = {seconds, 0};
    return fcntl(fd, F_SETFD, FD_CLOEXEC) == 0 &&
           setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit)) == 0 &&
           setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof(limit)) == 0;
}
static inline uint64_t rk_now(void)
{
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

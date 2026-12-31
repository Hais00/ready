/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * Offline check of the AMD client's closed list of kinds (SharedLKL/AMDRequests.h)
 * against the DRM and amdgpu UAPI headers that RADV is built with (Mesa's
 * include/drm-uapi). No kernel, no card.
 *
 *   clang -std=gnu11 -Wall -Wextra -Werror -I"$MESA/include/drm-uapi" -IEngine/Backend/SharedLKL \
 *         Engine/Backend/tests/amd_requests_test.c -o amd_requests_test && ./amd_requests_test */
#include "drm.h"
#include "amdgpu_drm.h"
#include "AMDRequests.h"
#include "sync_file.h"
#include <stdio.h>
#include <string.h>

static int failures;
#define CHECK(c) do { if (!(c)) { ++failures; printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

/* drm.h on Darwin takes <sys/ioccom.h>, where the write bit is Linux's read bit: RADV,
 * a Linux library, sends Linux numbers. Both bits set (_IOWR) read the same. */
static unsigned long linux_number(unsigned long bsd)
{
    const unsigned long write = (bsd >> 31) & 1, read = (bsd >> 30) & 1;
    return (bsd & 0x3fffffffUL) | (write << 30) | (read << 31);
}

static void kind(unsigned long bsd, unsigned expected, const char *name)
{
    const unsigned long request = linux_number(bsd);
    const unsigned got = rka_kind_of(request);
    if (got != expected) { ++failures; printf("FAIL %s: kind %u, expected %u (size %u)\n", name, got, expected, RKA_SIZE(request)); }
}

int main(void)
{
    /* Every request RADV and libdrm make on a render node, with Mesa's sizes. */
    /* As Mesa 26.3.1 really sends it: ac_drm_bo_va_op_raw() uses drm_ioctl_write_read(). */
    if (rka_kind_of(RKA_IOC(3, 0x48, sizeof(struct drm_amdgpu_gem_va))) != RKA_GEM_VA) { ++failures; printf("FAIL GEM_VA as write-read\n"); }
    /* A read-only request with a write-only number stays refused. */
    if (rka_kind_of(RKA_IOC(2, 0x48, sizeof(struct drm_amdgpu_gem_va)))) { ++failures; printf("FAIL GEM_VA as read\n"); }
    kind(DRM_IOCTL_VERSION, RKA_VERSION, "VERSION");
    kind(DRM_IOCTL_GET_CAP, RKA_GET_CAP, "GET_CAP");
    kind(DRM_IOCTL_GEM_CLOSE, RKA_GEM_CLOSE, "GEM_CLOSE");
    kind(DRM_IOCTL_PRIME_HANDLE_TO_FD, RKA_PRIME_TO_FD, "PRIME_HANDLE_TO_FD");
    kind(DRM_IOCTL_PRIME_FD_TO_HANDLE, RKA_PRIME_TO_HANDLE, "PRIME_FD_TO_HANDLE");
    kind(DRM_IOCTL_SYNCOBJ_CREATE, RKA_SYNCOBJ_CREATE, "SYNCOBJ_CREATE");
    kind(DRM_IOCTL_SYNCOBJ_DESTROY, RKA_SYNCOBJ_DESTROY, "SYNCOBJ_DESTROY");
    kind(DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, RKA_SYNCOBJ_TO_FD, "SYNCOBJ_HANDLE_TO_FD");
    kind(DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE, RKA_SYNCOBJ_TO_HANDLE, "SYNCOBJ_FD_TO_HANDLE");
    kind(DRM_IOCTL_SYNCOBJ_WAIT, RKA_SYNCOBJ_WAIT, "SYNCOBJ_WAIT");
    kind(DRM_IOCTL_SYNCOBJ_RESET, RKA_SYNCOBJ_RESET, "SYNCOBJ_RESET");
    kind(DRM_IOCTL_SYNCOBJ_SIGNAL, RKA_SYNCOBJ_SIGNAL, "SYNCOBJ_SIGNAL");
    kind(DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT, RKA_SYNCOBJ_TIMELINE_WAIT, "SYNCOBJ_TIMELINE_WAIT");
    kind(DRM_IOCTL_SYNCOBJ_QUERY, RKA_SYNCOBJ_QUERY, "SYNCOBJ_QUERY");
    kind(DRM_IOCTL_SYNCOBJ_TRANSFER, RKA_SYNCOBJ_TRANSFER, "SYNCOBJ_TRANSFER");
    kind(DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL, RKA_SYNCOBJ_TIMELINE_SIGNAL, "SYNCOBJ_TIMELINE_SIGNAL");
    kind(DRM_IOCTL_AMDGPU_GEM_CREATE, RKA_GEM_CREATE, "GEM_CREATE");
    kind(DRM_IOCTL_AMDGPU_GEM_MMAP, RKA_GEM_MMAP, "GEM_MMAP");
    kind(DRM_IOCTL_AMDGPU_CTX, RKA_CTX, "CTX");
    kind(DRM_IOCTL_AMDGPU_BO_LIST, RKA_BO_LIST, "BO_LIST");
    kind(DRM_IOCTL_AMDGPU_CS, RKA_CS, "CS");
    kind(DRM_IOCTL_AMDGPU_INFO, RKA_INFO, "INFO");
    kind(DRM_IOCTL_AMDGPU_GEM_METADATA, RKA_GEM_METADATA, "GEM_METADATA");
    kind(DRM_IOCTL_AMDGPU_GEM_WAIT_IDLE, RKA_GEM_WAIT_IDLE, "GEM_WAIT_IDLE");
    kind(DRM_IOCTL_AMDGPU_GEM_VA, RKA_GEM_VA, "GEM_VA");
    kind(DRM_IOCTL_AMDGPU_WAIT_CS, RKA_WAIT_CS, "WAIT_CS");
    kind(DRM_IOCTL_AMDGPU_GEM_OP, RKA_GEM_OP, "GEM_OP");
    kind(DRM_IOCTL_AMDGPU_WAIT_FENCES, RKA_WAIT_FENCES, "WAIT_FENCES");
    kind(DRM_IOCTL_AMDGPU_FENCE_TO_HANDLE, RKA_FENCE_TO_HANDLE, "FENCE_TO_HANDLE");
    /* The one call on a sync file. RADV drops a wait when it fails. */
    kind(SYNC_IOC_MERGE, RKA_SYNC_MERGE, "SYNC_IOC_MERGE");
    kind(SYNC_IOC_FILE_INFO, 0, "SYNC_IOC_FILE_INFO");
    CHECK(!rka_kind_of((RKA_IOCTL_SYNC_MERGE & ~0xff00UL) | 0x6400UL)); /* the same number on the render node */
    CHECK(sizeof(struct rka_sync_merge) == sizeof(struct sync_merge_data));
    CHECK(offsetof(struct rka_sync_merge, fence) == offsetof(struct sync_merge_data, fence));
    /* What stays refused: a mode setting node's calls, a pointer to the caller's own memory,
     * scheduling for others, user queues, debugging lists. */
    kind(DRM_IOCTL_AMDGPU_GEM_USERPTR, 0, "GEM_USERPTR");
    kind(DRM_IOCTL_AMDGPU_SCHED, 0, "SCHED");
    kind(DRM_IOCTL_AMDGPU_VM, 0, "VM");
    kind(DRM_IOCTL_AMDGPU_USERQ, 0, "USERQ");
    kind(DRM_IOCTL_SET_CLIENT_CAP, 0, "SET_CLIENT_CAP");
    kind(DRM_IOCTL_GEM_FLINK, 0, "GEM_FLINK");
    kind(DRM_IOCTL_GEM_OPEN, 0, "GEM_OPEN");
    kind(DRM_IOCTL_MODE_GETRESOURCES, 0, "MODE_GETRESOURCES");
    kind(DRM_IOCTL_SYNCOBJ_EVENTFD, 0, "SYNCOBJ_EVENTFD");
    /* A larger argument than the owner's kernel knows, or a wrong direction. */
    CHECK(!rka_kind_of(RKA_IOC(1, RKA_NR(DRM_IOCTL_AMDGPU_GEM_VA), sizeof(struct drm_amdgpu_gem_va) + 8)));
    CHECK(!rka_kind_of(RKA_IOC(1, RKA_NR(DRM_IOCTL_AMDGPU_CS), sizeof(union drm_amdgpu_cs))));
    CHECK(rka_kind_of(RKA_IOC(1, RKA_NR(DRM_IOCTL_AMDGPU_GEM_VA), 40)) == RKA_GEM_VA); /* before the timeline fields */

    /* The owner's layout of the structures is Mesa's. */
    CHECK(sizeof(struct rka_gem_va) == sizeof(struct drm_amdgpu_gem_va));
    CHECK(sizeof(struct rka_info) == sizeof(struct drm_amdgpu_info));
    CHECK(sizeof(struct rka_gem_metadata) == sizeof(struct drm_amdgpu_gem_metadata));
    CHECK(sizeof(struct rka_memory_info) == sizeof(struct drm_amdgpu_memory_info));
    CHECK(offsetof(struct rka_memory_info, cpu_accessible_vram) == offsetof(struct drm_amdgpu_memory_info, cpu_accessible_vram));
    CHECK(offsetof(struct rka_info_vram_gtt, vram_cpu_accessible_size) ==
          offsetof(struct drm_amdgpu_info_vram_gtt, vram_cpu_accessible_size));
    CHECK(offsetof(struct rka_gem_va, input_fence_syncobj_handles) == offsetof(struct drm_amdgpu_gem_va, input_fence_syncobj_handles));
    CHECK(offsetof(struct rka_syncobj_timeline_wait, deadline_nsec) == offsetof(struct drm_syncobj_timeline_wait, deadline_nsec));
    CHECK(sizeof(struct rka_cs_chunk_ib) == sizeof(struct drm_amdgpu_cs_chunk_ib));
    CHECK(sizeof(struct rka_bo_list_in) == sizeof(struct drm_amdgpu_bo_list_in));

    /* Arrays come only from the argument, and are bounded. */
    RKARegion r[RKA_REGIONS];
    struct drm_syncobj_timeline_wait w = {.count_handles = 3, .points = 1};
    CHECK(rka_regions(RKA_SYNCOBJ_TIMELINE_WAIT, &w, r) == 2 && r[0].bytes == 12 && r[1].bytes == 24 && r[0].in && !r[0].out);
    w.points = 0;
    CHECK(rka_regions(RKA_SYNCOBJ_TIMELINE_WAIT, &w, r) == 2 && r[1].bytes == 0);
    w.count_handles = RKA_HANDLES_MOST + 1;
    CHECK(rka_regions(RKA_SYNCOBJ_TIMELINE_WAIT, &w, r) < 0);
    struct drm_amdgpu_info q = {.return_size = RKA_INFO_MOST + 1};
    CHECK(rka_regions(RKA_INFO, &q, r) < 0);
    q.return_size = 0;
    CHECK(rka_regions(RKA_INFO, &q, r) < 0);
    struct drm_amdgpu_gem_op op = {.op = AMDGPU_GEM_OP_SET_PLACEMENT};
    CHECK(rka_regions(RKA_GEM_OP, &op, r) < 0);
    union drm_amdgpu_bo_list list = {.in = {.operation = AMDGPU_BO_LIST_OP_CREATE, .bo_number = 2, .bo_info_size = 65}};
    CHECK(rka_regions(RKA_BO_LIST, &list, r) < 0);
    CHECK(rka_regions(RKA_CS, &list, r) < 0);
    CHECK(rka_chunk_allowed(AMDGPU_CHUNK_ID_IB, sizeof(struct drm_amdgpu_cs_chunk_ib) / 4));
    CHECK(!rka_chunk_allowed(AMDGPU_CHUNK_ID_IB, 1));
    CHECK(rka_chunk_allowed(AMDGPU_CHUNK_ID_BO_HANDLES, sizeof(struct drm_amdgpu_bo_list_in) / 4));
    CHECK(!rka_chunk_allowed(0x7f, 1));
    printf("AMD_REQUESTS failures=%d\n", failures);
    return failures != 0;
}

/* SPDX-License-Identifier: MIT
 * The part of the Linux 7.3.8 DRM and amdgpu UAPI (include/uapi/drm/drm.h and
 * amdgpu_drm.h) that RADV uses on a render node. Same layout, own names, so that
 * it can sit next to any other header on Darwin and in the owner.
 *
 * Copyright 1999 Precision Insight, Inc., Cedar Park, Texas.
 * Copyright 2000 VA Linux Systems, Inc., Sunnyvale, California.
 * Copyright 2000 VA Linux Systems, Inc., Fremont, California.
 * Copyright 2002 Tungsten Graphics, Inc., Cedar Park, Texas.
 * Copyright 2014 Advanced Micro Devices, Inc.
 * Copyright 2015 Advanced Micro Devices, Inc.
 * Copyright 2016 Advanced Micro Devices, Inc.
 * All Rights Reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS
 * IN THE SOFTWARE.
 */
#pragma once
#include <stdint.h>

#define RKA_IOC(dir, nr, size) (((unsigned long)(dir) << 30) | ((unsigned long)(size) << 16) | 0x6400UL | (nr))
#define RKA_IOWR(nr, type) RKA_IOC(3, nr, sizeof(type))
#define RKA_IOW(nr, type) RKA_IOC(1, nr, sizeof(type))
#define RKA_NR(request) ((unsigned)((request) & 0xff))
#define RKA_SIZE(request) ((unsigned)(((request) >> 16) & 0x3fff))
#define RKA_DIR(request) ((unsigned)((request) >> 30))
#define RKA_TYPE(request) ((unsigned)(((request) >> 8) & 0xff))
enum { RKA_COMMAND_BASE = 0x40 };

/* drm.h */
struct rka_version {
    int32_t major, minor, patch;
    uint64_t name_len, name, date_len, date, desc_len, desc;
};
struct rka_get_cap { uint64_t capability, value; };
struct rka_gem_close { uint32_t handle, pad; };
struct rka_prime_handle { uint32_t handle, flags; int32_t fd; };
struct rka_syncobj_create { uint32_t handle, flags; };
struct rka_syncobj_destroy { uint32_t handle, pad; };
struct rka_syncobj_handle { uint32_t handle, flags; int32_t fd; uint32_t pad; uint64_t point; };
struct rka_syncobj_transfer { uint32_t src_handle, dst_handle; uint64_t src_point, dst_point; uint32_t flags, pad; };
struct rka_syncobj_wait {
    uint64_t handles;
    int64_t timeout_nsec;
    uint32_t count_handles, flags, first_signaled, pad;
    uint64_t deadline_nsec;
};
struct rka_syncobj_timeline_wait {
    uint64_t handles, points;
    int64_t timeout_nsec;
    uint32_t count_handles, flags, first_signaled, pad;
    uint64_t deadline_nsec;
};
struct rka_syncobj_eventfd { uint32_t handle, flags; uint64_t point; int32_t fd; uint32_t pad; };
struct rka_syncobj_array { uint64_t handles; uint32_t count_handles, pad; };
struct rka_syncobj_timeline_array { uint64_t handles, points; uint32_t count_handles, flags; };

#define RKA_CAP_PRIME 0x5
#define RKA_CAP_SYNCOBJ 0x13
#define RKA_CAP_SYNCOBJ_TIMELINE 0x14
#define RKA_CLOEXEC 02000000
#define RKA_RDWR 02
#define RKA_SYNCOBJ_CREATE_SIGNALED (1u << 0)
#define RKA_SYNCOBJ_FD_TO_HANDLE_IMPORT_SYNC_FILE (1u << 0)
#define RKA_SYNCOBJ_FD_TO_HANDLE_TIMELINE (1u << 1)
#define RKA_SYNCOBJ_HANDLE_TO_FD_EXPORT_SYNC_FILE (1u << 0)
#define RKA_SYNCOBJ_HANDLE_TO_FD_TIMELINE (1u << 1)
#define RKA_SYNCOBJ_WAIT_ALL (1u << 0)
#define RKA_SYNCOBJ_WAIT_FOR_SUBMIT (1u << 1)
#define RKA_SYNCOBJ_WAIT_AVAILABLE (1u << 2)
#define RKA_SYNCOBJ_WAIT_DEADLINE (1u << 3)
#define RKA_SYNCOBJ_QUERY_LAST_SUBMITTED (1u << 0)

#define RKA_IOCTL_VERSION RKA_IOWR(0x00, struct rka_version)
#define RKA_IOCTL_GEM_CLOSE RKA_IOW(0x09, struct rka_gem_close)
#define RKA_IOCTL_GET_CAP RKA_IOWR(0x0c, struct rka_get_cap)
#define RKA_IOCTL_PRIME_HANDLE_TO_FD RKA_IOWR(0x2d, struct rka_prime_handle)
#define RKA_IOCTL_PRIME_FD_TO_HANDLE RKA_IOWR(0x2e, struct rka_prime_handle)
#define RKA_IOCTL_SYNCOBJ_CREATE RKA_IOWR(0xBF, struct rka_syncobj_create)
#define RKA_IOCTL_SYNCOBJ_DESTROY RKA_IOWR(0xC0, struct rka_syncobj_destroy)
#define RKA_IOCTL_SYNCOBJ_HANDLE_TO_FD RKA_IOWR(0xC1, struct rka_syncobj_handle)
#define RKA_IOCTL_SYNCOBJ_FD_TO_HANDLE RKA_IOWR(0xC2, struct rka_syncobj_handle)
#define RKA_IOCTL_SYNCOBJ_WAIT RKA_IOWR(0xC3, struct rka_syncobj_wait)
#define RKA_IOCTL_SYNCOBJ_RESET RKA_IOWR(0xC4, struct rka_syncobj_array)
#define RKA_IOCTL_SYNCOBJ_SIGNAL RKA_IOWR(0xC5, struct rka_syncobj_array)
#define RKA_IOCTL_SYNCOBJ_TIMELINE_WAIT RKA_IOWR(0xCA, struct rka_syncobj_timeline_wait)
#define RKA_IOCTL_SYNCOBJ_QUERY RKA_IOWR(0xCB, struct rka_syncobj_timeline_array)
#define RKA_IOCTL_SYNCOBJ_TRANSFER RKA_IOWR(0xCC, struct rka_syncobj_transfer)
#define RKA_IOCTL_SYNCOBJ_TIMELINE_SIGNAL RKA_IOWR(0xCD, struct rka_syncobj_timeline_array)
#define RKA_IOCTL_SYNCOBJ_EVENTFD RKA_IOWR(0xCF, struct rka_syncobj_eventfd)
/* linux/sync_file.h, on a sync file and not on the render node: one fence that waits for two. */
struct rka_sync_merge { char name[32]; int32_t fd2, fence; uint32_t flags, pad; };
#define RKA_IOCTL_SYNC_MERGE ((3UL << 30) | ((unsigned long)sizeof(struct rka_sync_merge) << 16) | ((unsigned long)'>' << 8) | 3)

/* amdgpu_drm.h */
#define RKA_GEM_DOMAIN_CPU 0x1
#define RKA_GEM_DOMAIN_GTT 0x2
#define RKA_GEM_DOMAIN_VRAM 0x4
#define RKA_GEM_DOMAIN_GDS 0x8
#define RKA_GEM_DOMAIN_GWS 0x10
#define RKA_GEM_DOMAIN_OA 0x20
#define RKA_GEM_CREATE_CPU_ACCESS_REQUIRED (1u << 0)
#define RKA_GEM_CREATE_NO_CPU_ACCESS (1u << 1)
#define RKA_GEM_CREATE_CPU_GTT_USWC (1u << 2)
#define RKA_GEM_CREATE_VRAM_CLEARED (1u << 3)
#define RKA_GEM_CREATE_VRAM_CONTIGUOUS (1u << 5)
#define RKA_GEM_CREATE_VM_ALWAYS_VALID (1u << 6)
#define RKA_GEM_CREATE_EXPLICIT_SYNC (1u << 7)
#define RKA_GEM_CREATE_CP_MQD_GFX9 (1u << 8)
#define RKA_GEM_CREATE_VRAM_WIPE_ON_RELEASE (1u << 9)
#define RKA_GEM_CREATE_ENCRYPTED (1u << 10)
#define RKA_GEM_CREATE_PREEMPTIBLE (1u << 11)
#define RKA_GEM_CREATE_DISCARDABLE (1u << 12)
#define RKA_GEM_CREATE_COHERENT (1u << 13)
#define RKA_GEM_CREATE_UNCACHED (1u << 14)
#define RKA_GEM_CREATE_EXT_COHERENT (1u << 15)
#define RKA_GEM_CREATE_GFX12_DCC (1u << 16)

struct rka_gem_create_in { uint64_t bo_size, alignment, domains, domain_flags; };
union rka_gem_create { struct rka_gem_create_in in; struct { uint32_t handle, pad; } out; };
struct rka_bo_list_in { uint32_t operation, list_handle, bo_number, bo_info_size; uint64_t bo_info_ptr; };
struct rka_bo_list_entry { uint32_t bo_handle, bo_priority; };
union rka_bo_list { struct rka_bo_list_in in; struct { uint32_t list_handle, pad; } out; };
#define RKA_BO_LIST_OP_CREATE 0
#define RKA_BO_LIST_OP_DESTROY 1
#define RKA_BO_LIST_OP_UPDATE 2
struct rka_ctx_in { uint32_t op, flags, ctx_id; int32_t priority; };
union rka_ctx { struct rka_ctx_in in; struct { uint64_t flags; uint32_t hangs, reset_status; } out; };
#define RKA_CTX_OP_ALLOC_CTX 1
#define RKA_CTX_OP_FREE_CTX 2
#define RKA_CTX_OP_QUERY_STATE 3
#define RKA_CTX_OP_QUERY_STATE2 4
#define RKA_CTX_OP_GET_STABLE_PSTATE 5
#define RKA_CTX_OP_SET_STABLE_PSTATE 6
#define RKA_CTX_PRIORITY_NORMAL 0
struct rka_vm_in { uint32_t op, flags; };
struct rka_gem_metadata {
    uint32_t handle, op;
    struct { uint64_t flags, tiling_info; uint32_t data_size_bytes, data[64]; } data;
};
#define RKA_GEM_METADATA_OP_SET 1
#define RKA_GEM_METADATA_OP_GET 2
union rka_gem_mmap { struct { uint32_t handle, pad; } in; struct { uint64_t addr_ptr; } out; };
union rka_gem_wait_idle { struct { uint32_t handle, flags; uint64_t timeout; } in; struct { uint32_t status, domain; } out; };
union rka_wait_cs {
    struct { uint64_t handle, timeout; uint32_t ip_type, ip_instance, ring, ctx_id; } in;
    struct { uint64_t status; } out;
};
struct rka_fence { uint32_t ctx_id, ip_type, ip_instance, ring; uint64_t seq_no; };
union rka_wait_fences {
    struct { uint64_t fences; uint32_t fence_count, wait_all; uint64_t timeout_ns; } in;
    struct { uint32_t status, first_signaled; } out;
};
struct rka_gem_op { uint32_t handle, op; uint64_t value; uint32_t num_entries, padding; };
struct rka_gem_create_info { uint64_t bo_size, alignment, domains, domain_flags; }; /* drm_amdgpu_gem_create_in */
struct rka_gem_vm_entry { uint64_t addr, size, offset, flags; };
#define RKA_GEM_OP_GET_GEM_CREATE_INFO 0
#define RKA_GEM_OP_SET_PLACEMENT 1
#define RKA_GEM_OP_GET_MAPPING_INFO 2
struct rka_gem_va {
    uint32_t handle, pad, operation, flags;
    uint64_t va_address, offset_in_bo, map_size;
    uint64_t vm_timeline_point;
    uint32_t vm_timeline_syncobj_out, num_syncobj_handles;
    uint64_t input_fence_syncobj_handles;
};
#define RKA_VA_OP_MAP 1
#define RKA_VA_OP_UNMAP 2
#define RKA_VA_OP_CLEAR 3
#define RKA_VA_OP_REPLACE 4
#define RKA_VM_DELAY_UPDATE (1u << 0)
#define RKA_VM_PAGE_READABLE (1u << 1)
#define RKA_VM_PAGE_WRITEABLE (1u << 2)
#define RKA_VM_PAGE_EXECUTABLE (1u << 3)
#define RKA_VM_PAGE_PRT (1u << 4)
#define RKA_VM_MTYPE_MASK (0xfu << 5)
#define RKA_VM_PAGE_NOALLOC (1u << 9)
struct rka_cs_chunk { uint32_t chunk_id, length_dw; uint64_t chunk_data; };
union rka_cs { struct { uint32_t ctx_id, bo_list_handle, num_chunks, flags; uint64_t chunks; } in; struct { uint64_t handle; } out; };
#define RKA_CHUNK_ID_IB 0x01
#define RKA_CHUNK_ID_FENCE 0x02
#define RKA_CHUNK_ID_DEPENDENCIES 0x03
#define RKA_CHUNK_ID_SYNCOBJ_IN 0x04
#define RKA_CHUNK_ID_SYNCOBJ_OUT 0x05
#define RKA_CHUNK_ID_BO_HANDLES 0x06
#define RKA_CHUNK_ID_SCHEDULED_DEPENDENCIES 0x07
#define RKA_CHUNK_ID_SYNCOBJ_TIMELINE_WAIT 0x08
#define RKA_CHUNK_ID_SYNCOBJ_TIMELINE_SIGNAL 0x09
#define RKA_CHUNK_ID_CP_GFX_SHADOW 0x0a
#define RKA_IB_FLAGS_SECURE (1u << 5)
struct rka_cs_chunk_ib { uint32_t pad, flags; uint64_t va_start; uint32_t ib_bytes, ip_type, ip_instance, ring; };
union rka_fence_to_handle { struct { struct rka_fence fence; uint32_t what, pad; } in; struct { uint32_t handle; } out; };
#define RKA_FENCE_TO_HANDLE_GET_SYNCOBJ 0
#define RKA_FENCE_TO_HANDLE_GET_SYNCOBJ_FD 1
#define RKA_FENCE_TO_HANDLE_GET_SYNC_FILE_FD 2
struct rka_info {
    uint64_t return_pointer;
    uint32_t return_size, query;
    uint32_t words[4]; /* the query's own fields (mode_crtc, query_hw_ip, read_mmr_reg, query_fw, ...) */
};
struct rka_info_vram_gtt { uint64_t vram_size, vram_cpu_accessible_size, gtt_size; };
struct rka_heap_info { uint64_t total_heap_size, usable_heap_size, heap_usage, max_allocation; };
struct rka_memory_info { struct rka_heap_info vram, cpu_accessible_vram, gtt; };

#define RKA_INFO_ACCEL_WORKING 0x00
#define RKA_INFO_CRTC_FROM_ID 0x01
#define RKA_INFO_HW_IP_INFO 0x02
#define RKA_INFO_HW_IP_COUNT 0x03
#define RKA_INFO_TIMESTAMP 0x05
#define RKA_INFO_FW_VERSION 0x0e
#define RKA_INFO_NUM_BYTES_MOVED 0x0f
#define RKA_INFO_VRAM_USAGE 0x10
#define RKA_INFO_GTT_USAGE 0x11
#define RKA_INFO_GDS_CONFIG 0x13
#define RKA_INFO_VRAM_GTT 0x14
#define RKA_INFO_READ_MMR_REG 0x15
#define RKA_INFO_DEV_INFO 0x16
#define RKA_INFO_VIS_VRAM_USAGE 0x17
#define RKA_INFO_NUM_EVICTIONS 0x18
#define RKA_INFO_MEMORY 0x19
#define RKA_INFO_VCE_CLOCK_TABLE 0x1A
#define RKA_INFO_VBIOS 0x1B
#define RKA_INFO_NUM_HANDLES 0x1C
#define RKA_INFO_SENSOR 0x1D
#define RKA_INFO_NUM_VRAM_CPU_PAGE_FAULTS 0x1E
#define RKA_INFO_VRAM_LOST_COUNTER 0x1F
#define RKA_INFO_RAS_ENABLED_FEATURES 0x20
#define RKA_INFO_VIDEO_CAPS 0x21
#define RKA_INFO_MAX_IBS 0x22
#define RKA_INFO_GPUVM_FAULT 0x23
#define RKA_INFO_UQ_FW_AREAS 0x24

#define RKA_IOCTL_GEM_CREATE RKA_IOWR(RKA_COMMAND_BASE + 0x00, union rka_gem_create)
#define RKA_IOCTL_GEM_MMAP RKA_IOWR(RKA_COMMAND_BASE + 0x01, union rka_gem_mmap)
#define RKA_IOCTL_CTX RKA_IOWR(RKA_COMMAND_BASE + 0x02, union rka_ctx)
#define RKA_IOCTL_BO_LIST RKA_IOWR(RKA_COMMAND_BASE + 0x03, union rka_bo_list)
#define RKA_IOCTL_CS RKA_IOWR(RKA_COMMAND_BASE + 0x04, union rka_cs)
#define RKA_IOCTL_INFO RKA_IOW(RKA_COMMAND_BASE + 0x05, struct rka_info)
#define RKA_IOCTL_GEM_METADATA RKA_IOWR(RKA_COMMAND_BASE + 0x06, struct rka_gem_metadata)
#define RKA_IOCTL_GEM_WAIT_IDLE RKA_IOWR(RKA_COMMAND_BASE + 0x07, union rka_gem_wait_idle)
#define RKA_IOCTL_GEM_VA RKA_IOW(RKA_COMMAND_BASE + 0x08, struct rka_gem_va)
#define RKA_IOCTL_WAIT_CS RKA_IOWR(RKA_COMMAND_BASE + 0x09, union rka_wait_cs)
#define RKA_IOCTL_GEM_OP RKA_IOWR(RKA_COMMAND_BASE + 0x10, struct rka_gem_op)
#define RKA_IOCTL_WAIT_FENCES RKA_IOWR(RKA_COMMAND_BASE + 0x12, union rka_wait_fences)
#define RKA_IOCTL_VM RKA_IOWR(RKA_COMMAND_BASE + 0x13, struct rka_vm_in)
#define RKA_IOCTL_FENCE_TO_HANDLE RKA_IOWR(RKA_COMMAND_BASE + 0x14, union rka_fence_to_handle)

_Static_assert(sizeof(struct rka_version) == 64 && sizeof(struct rka_get_cap) == 16 &&
               sizeof(struct rka_prime_handle) == 12 && sizeof(struct rka_syncobj_handle) == 24 &&
               sizeof(struct rka_syncobj_wait) == 40 && sizeof(struct rka_syncobj_timeline_wait) == 48 &&
               sizeof(struct rka_syncobj_eventfd) == 24 && sizeof(struct rka_syncobj_array) == 16 &&
               sizeof(struct rka_syncobj_timeline_array) == 24 && sizeof(struct rka_syncobj_transfer) == 32,
               "Linux LP64 drm.h");
_Static_assert(sizeof(union rka_gem_create) == 32 && sizeof(union rka_bo_list) == 24 && sizeof(union rka_ctx) == 16 &&
               sizeof(union rka_cs) == 24 && sizeof(struct rka_info) == 32 && sizeof(struct rka_gem_metadata) == 288 &&
               sizeof(union rka_gem_wait_idle) == 16 && sizeof(struct rka_gem_va) == 64 && sizeof(union rka_wait_cs) == 32 &&
               sizeof(struct rka_gem_op) == 24 && sizeof(union rka_wait_fences) == 24 && sizeof(struct rka_vm_in) == 8 &&
               sizeof(union rka_fence_to_handle) == 32 && sizeof(struct rka_cs_chunk) == 16 &&
               sizeof(struct rka_cs_chunk_ib) == 32 && sizeof(struct rka_fence) == 24 && sizeof(struct rka_memory_info) == 96,
               "Linux LP64 amdgpu_drm.h");

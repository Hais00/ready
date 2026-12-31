// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "ReadyLinuxResident.h"

#ifdef __cplusplus
extern "C" {
#endif

// Host ABI. No function or context pointer is ever serialized to a guest
// or another process. Normal Vulkan messages retain their v2 layout.
enum { READY_LOCAL_ABI = 1, READY_LOCAL_FRAME = 0x524c4601u };
typedef int32_t (*ReadyLocalDispatch)(void *, struct ReadyLinuxMessage *, const struct ReadyLinuxMemory *);
typedef struct ReadyLocalEndpoint {
    uint32_t version, size;
    void *context;
    ReadyLocalDispatch dispatch;
} ReadyLocalEndpoint;

typedef int (*ReadyLocalGuestRun)(int, char **, const ReadyLocalEndpoint *);
int ready_local_guest_v1(int argc, char **argv, const ReadyLocalEndpoint *endpoint);
int ready_local_darwin_bind_v1(const ReadyLocalEndpoint *endpoint);
int32_t ready_local_frame_v1(const void *rgba, uint32_t width, uint32_t height, uint32_t stride, uint64_t frame);

#ifdef __cplusplus
}
#endif

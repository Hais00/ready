// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "ReadyLinuxCuda.h"
#include "ReadyLinuxResident.h"

#ifdef __cplusplus
extern "C" {
#endif

// What the process that runs the guest gives the CUDA host.
struct ReadyLinuxCudaHost {
    int (*open)(void);                      // the driver of this process: ready_linux_cuda_open_v1, 0 when there
    void *(*symbol)(const char *name);      // libcuda's functions: ready_linux_cuda_symbol_v1
    // Shows `bytes` of driver memory at a page-aligned guest address the guest reserved (attach 1)
    // or takes them away (0). Nonzero when done. ready_linux_alias_v1 in the engine.
    int (*alias)(uint64_t guest, uint64_t bytes, void *native, int attach);
};

// One message of operation READY_LINUX_CUDA, on the guest thread that sent it. The status
// is the CUresult, READY_CUDA_NO_DRIVER without a driver, or a negative errno for a bad message.
int32_t ready_linux_cuda_dispatch_v1(const struct ReadyLinuxCudaHost *host, struct ReadyLinuxMessage *message,
                                     const struct ReadyLinuxMemory *memory);

#ifdef __cplusplus
}
#endif

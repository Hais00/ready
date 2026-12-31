// SPDX-License-Identifier: GPL-3.0-only
// The CUDA driver API of a Linux x86-64 process, carried to the libcuda that
// runs beside the NVIDIA ICD in the same Darwin process (ReadyGPU.dylib of a
// client of the card's owner). Each call is one ReadyLinuxMessage with
// operation READY_LINUX_CUDA and the command in `value`.
//
// What crosses, and how:
// - CUDA objects (context, stream, event, module, function) are numbers from
//   a table of the host. A number never becomes a native pointer without that
//   table, and its kind is checked.
// - Device addresses (CUdeviceptr) are the driver's own and pass unchanged.
// - Guest memory is read and written only through ReadyLinuxMemory, on the
//   calling guest thread. For CUDA it is pageable host memory: a copy from it
//   is staged, a copy into it ends before the call returns, as CUDA defines.
// - Memory from cuMemAllocHost lives in the driver and is shown at a guest
//   address that the guest reserved, with the same pages (alias). Copies from
//   and to it go straight to the driver, asynchronous ones included.
// - Host callbacks (cuStreamAddCallback, cuLaunchHostFunc) run on a guest
//   thread that waits for them (READY_CUDA_CALLBACK_WAIT): native code never
//   calls guest code.
#pragma once
#include <stdint.h>
#include "ReadyLinuxResident.h" /* READY_LINUX_CUDA */

enum ReadyCudaCommand {
    READY_CUDA_CALL = 1,           // args[0]: ReadyCudaFunction, the rest per function
    READY_CUDA_CALLBACK_WAIT = 2,  // -> args[0] ticket, [1] guest function, [2] guest data, [3] stream, [4] status, [5] kind
    READY_CUDA_CALLBACK_DONE = 3,  // args[0] ticket
    READY_CUDA_ERROR_TEXT = 4,     // args[0] CUresult, [1] 0 name 1 string, [2] guest buffer, [3] bytes
};

// The functions this version carries. Values are part of the wire: append only.
enum ReadyCudaFunction {
    RC_cuInit = 1, RC_cuDriverGetVersion, RC_cuDeviceGetCount, RC_cuDeviceGet, RC_cuDeviceGetName,
    RC_cuDeviceTotalMem_v2, RC_cuDeviceGetAttribute, RC_cuDeviceGetUuid_v2, RC_cuDevicePrimaryCtxRetain,
    RC_cuDevicePrimaryCtxRelease_v2, RC_cuCtxCreate_v2, RC_cuCtxDestroy_v2, RC_cuCtxSetCurrent, RC_cuCtxGetCurrent,
    RC_cuCtxGetDevice, RC_cuCtxSynchronize, RC_cuCtxPushCurrent_v2, RC_cuCtxPopCurrent_v2, RC_cuMemGetInfo_v2,
    RC_cuMemAlloc_v2, RC_cuMemFree_v2, RC_cuMemAllocHost_v2, RC_cuMemFreeHost, RC_cuMemsetD8_v2, RC_cuMemsetD32_v2,
    RC_cuMemcpyHtoD_v2, RC_cuMemcpyDtoH_v2, RC_cuMemcpyDtoD_v2, RC_cuMemcpyHtoDAsync_v2, RC_cuMemcpyDtoHAsync_v2,
    RC_cuMemcpyDtoDAsync_v2, RC_cuStreamCreate, RC_cuStreamCreateWithPriority, RC_cuStreamDestroy_v2,
    RC_cuStreamSynchronize, RC_cuStreamQuery, RC_cuStreamWaitEvent, RC_cuStreamAddCallback, RC_cuLaunchHostFunc,
    RC_cuEventCreate, RC_cuEventRecord, RC_cuEventSynchronize, RC_cuEventQuery, RC_cuEventElapsedTime,
    RC_cuEventDestroy_v2, RC_cuModuleLoadData, RC_cuModuleGetFunction, RC_cuModuleGetGlobal_v2, RC_cuModuleUnload,
    RC_cuFuncGetAttribute, RC_cuLaunchKernel, RC_cuMemAllocManaged, RC_cuCtxGetApiVersion,
    RC_COUNT
};

// CALLBACK_WAIT found no callback within READY_CUDA_CALLBACK_IDLE_MS: the guest
// asks again. The wait comes back so that a thread of an ending process is not
// held inside the host (the guest kernel takes it at its next system call).
enum { READY_CUDA_CALLBACK_IDLE = 1, READY_CUDA_CALLBACK_IDLE_MS = 500 };

// Status of the trap itself when the host has no CUDA: the guest returns
// CUDA_ERROR_NO_DEVICE (100) for cuInit and CUDA_ERROR_NOT_INITIALIZED (3) otherwise.
enum { READY_CUDA_NO_DRIVER = -100 };

// Kinds of the host's object table.
enum ReadyCudaKind { RCK_CONTEXT = 1, RCK_STREAM, RCK_EVENT, RCK_MODULE, RCK_FUNCTION };

// Special stream handles of cuda.h that are not objects.
enum { READY_CUDA_STREAM_LEGACY = 1, READY_CUDA_STREAM_PER_THREAD = 2 };

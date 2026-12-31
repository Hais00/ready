// SPDX-License-Identifier: GPL-3.0-only
// libcuda.so.1 for the Linux x86-64 processes of a Wine title: the CUDA driver API
// of the libcuda beside the NVIDIA ICD in the same process, through one fixed-size
// message per call (ReadyLinuxCuda.h). Objects are numbers of the host's table.
// Built with: zig cc -target x86_64-linux-gnu.2.36 -shared -Wl,-soname,libcuda.so.1
#include "ReadyLinuxCuda.h"
#include "ReadyLinuxResident.h"
#include <dlfcn.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define PUBLIC __attribute__((visibility("default")))
typedef int CUresult;
typedef int CUdevice;
typedef unsigned long long CUdeviceptr;
typedef struct Object *CUcontext, *CUstream, *CUevent, *CUmodule, *CUfunction;
typedef void (*CUstreamCallback)(CUstream, CUresult, void *);
typedef void (*CUhostFn)(void *);
enum { CUDA_SUCCESS = 0, CUDA_ERROR_INVALID_VALUE = 1, CUDA_ERROR_OUT_OF_MEMORY = 2, CUDA_ERROR_NOT_INITIALIZED = 3,
       CUDA_ERROR_NO_DEVICE = 100, CUDA_ERROR_NOT_FOUND = 500, CUDA_ERROR_NOT_SUPPORTED = 801 };

#ifdef READY_CUDA_NATIVE
/* The offline test: the same code on the Mac, the host called directly. */
extern void ready_cuda_native_enter(struct ReadyLinuxMessage *);
#define ready_cuda_enter ready_cuda_native_enter
#else
#include "ReadyResidentThunk.h"
_Static_assert(sizeof(void *) == 8 && sizeof(struct ReadyLinuxMessage) == 288, "Linux x86-64 wire layout");
extern void ready_cuda_enter(struct ReadyLinuxMessage *);
asm(".text\n.globl ready_cuda_enter\n.hidden ready_cuda_enter\nready_cuda_enter:\n.byte 0x0f,0x3f\n.byte " READY_RESIDENT_ASM "\n");
#endif

static int32_t send(struct ReadyLinuxMessage *m, uint32_t command)
{
    m->size = sizeof(*m);
    m->operation = READY_LINUX_CUDA;
    m->value = command;
    m->status = -1;
    ready_cuda_enter(m);
    return m->status;
}

/* Negative: no driver here, or no host that takes CUDA (another engine, a copy without its own driver). */
static CUresult answer(int32_t status, uint64_t function)
{
    if (status < 0) return function == RC_cuInit ? CUDA_ERROR_NO_DEVICE : CUDA_ERROR_NOT_INITIALIZED;
    return (CUresult)status;
}

/* One call: arguments in args[1..15], results come back in args[16..]. */
#define CALL(fn, ...) \
    struct ReadyLinuxMessage m = {.args = {RC_##fn, __VA_ARGS__}}; \
    const CUresult rc = answer(send(&m, READY_CUDA_CALL), RC_##fn)
#define OUT(i) (m.args[16 + (i)])

PUBLIC CUresult cuInit(unsigned flags) { CALL(cuInit, flags); return rc; }
PUBLIC CUresult cuDriverGetVersion(int *v)
{
    if (!v) return CUDA_ERROR_INVALID_VALUE;
    CALL(cuDriverGetVersion, 0);
    if (!rc) *v = (int)OUT(0);
    return rc;
}
PUBLIC CUresult cuDeviceGetCount(int *v)
{
    if (!v) return CUDA_ERROR_INVALID_VALUE;
    CALL(cuDeviceGetCount, 0);
    if (!rc) *v = (int)OUT(0);
    return rc;
}
PUBLIC CUresult cuDeviceGet(CUdevice *d, int ordinal)
{
    if (!d) return CUDA_ERROR_INVALID_VALUE;
    CALL(cuDeviceGet, (uint64_t)ordinal);
    if (!rc) *d = (CUdevice)OUT(0);
    return rc;
}
PUBLIC CUresult cuDeviceGetName(char *name, int length, CUdevice d)
{
    if (!name || length <= 0) return CUDA_ERROR_INVALID_VALUE;
    CALL(cuDeviceGetName, (uintptr_t)name, (uint64_t)length, (uint64_t)d);
    return rc;
}
PUBLIC CUresult cuDeviceTotalMem_v2(size_t *bytes, CUdevice d)
{
    if (!bytes) return CUDA_ERROR_INVALID_VALUE;
    CALL(cuDeviceTotalMem_v2, (uint64_t)d);
    if (!rc) *bytes = OUT(0);
    return rc;
}
PUBLIC CUresult cuDeviceGetAttribute(int *v, int attribute, CUdevice d)
{
    if (!v) return CUDA_ERROR_INVALID_VALUE;
    CALL(cuDeviceGetAttribute, (uint64_t)attribute, (uint64_t)d);
    if (!rc) *v = (int)OUT(0);
    return rc;
}
PUBLIC CUresult cuDeviceGetUuid_v2(void *uuid, CUdevice d)
{
    if (!uuid) return CUDA_ERROR_INVALID_VALUE;
    CALL(cuDeviceGetUuid_v2, (uint64_t)d);
    if (!rc) memcpy(uuid, &OUT(0), 16);
    return rc;
}
PUBLIC CUresult cuDeviceGetUuid(void *uuid, CUdevice d) { return cuDeviceGetUuid_v2(uuid, d); }
PUBLIC CUresult cuDevicePrimaryCtxRetain(CUcontext *c, CUdevice d)
{
    if (!c) return CUDA_ERROR_INVALID_VALUE;
    CALL(cuDevicePrimaryCtxRetain, (uint64_t)d);
    if (!rc) *c = (CUcontext)(uintptr_t)OUT(0);
    return rc;
}
PUBLIC CUresult cuDevicePrimaryCtxRelease_v2(CUdevice d) { CALL(cuDevicePrimaryCtxRelease_v2, (uint64_t)d); return rc; }
PUBLIC CUresult cuCtxCreate_v2(CUcontext *c, unsigned flags, CUdevice d)
{
    if (!c) return CUDA_ERROR_INVALID_VALUE;
    CALL(cuCtxCreate_v2, flags, (uint64_t)d);
    if (!rc) *c = (CUcontext)(uintptr_t)OUT(0);
    return rc;
}
PUBLIC CUresult cuCtxDestroy_v2(CUcontext c) { CALL(cuCtxDestroy_v2, (uintptr_t)c); return rc; }
PUBLIC CUresult cuCtxSetCurrent(CUcontext c) { CALL(cuCtxSetCurrent, (uintptr_t)c); return rc; }
PUBLIC CUresult cuCtxPushCurrent_v2(CUcontext c) { CALL(cuCtxPushCurrent_v2, (uintptr_t)c); return rc; }
PUBLIC CUresult cuCtxGetCurrent(CUcontext *c)
{
    if (!c) return CUDA_ERROR_INVALID_VALUE;
    CALL(cuCtxGetCurrent, 0);
    if (!rc) *c = (CUcontext)(uintptr_t)OUT(0);
    return rc;
}
PUBLIC CUresult cuCtxPopCurrent_v2(CUcontext *c)
{
    CALL(cuCtxPopCurrent_v2, 0);
    if (!rc && c) *c = (CUcontext)(uintptr_t)OUT(0);
    return rc;
}
PUBLIC CUresult cuCtxGetDevice(CUdevice *d)
{
    if (!d) return CUDA_ERROR_INVALID_VALUE;
    CALL(cuCtxGetDevice, 0);
    if (!rc) *d = (CUdevice)OUT(0);
    return rc;
}
PUBLIC CUresult cuCtxGetApiVersion(CUcontext c, unsigned *v)
{
    if (!v) return CUDA_ERROR_INVALID_VALUE;
    CALL(cuCtxGetApiVersion, (uintptr_t)c);
    if (!rc) *v = (unsigned)OUT(0);
    return rc;
}
PUBLIC CUresult cuCtxSynchronize(void) { CALL(cuCtxSynchronize, 0); return rc; }
PUBLIC CUresult cuMemGetInfo_v2(size_t *available, size_t *total)
{
    CALL(cuMemGetInfo_v2, 0);
    if (!rc && available) *available = OUT(0);
    if (!rc && total) *total = OUT(1);
    return rc;
}
PUBLIC CUresult cuMemAlloc_v2(CUdeviceptr *d, size_t bytes)
{
    if (!d) return CUDA_ERROR_INVALID_VALUE;
    CALL(cuMemAlloc_v2, bytes);
    if (!rc) *d = OUT(0);
    return rc;
}
PUBLIC CUresult cuMemFree_v2(CUdeviceptr d) { CALL(cuMemFree_v2, d); return rc; }

/* Page-locked memory: the guest reserves the place, the host puts the driver's pages there. */
PUBLIC CUresult cuMemAllocHost_v2(void **pointer, size_t bytes)
{
    if (!pointer || !bytes) return CUDA_ERROR_INVALID_VALUE;
    const size_t page = 4096, whole = (bytes + page - 1) & ~(page - 1);
    void *place = mmap(NULL, whole, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (place == MAP_FAILED) return CUDA_ERROR_OUT_OF_MEMORY;
    CALL(cuMemAllocHost_v2, whole, (uintptr_t)place);
    if (rc) munmap(place, whole);
    else *pointer = place;
    return rc;
}
PUBLIC CUresult cuMemFreeHost(void *pointer)
{
    CALL(cuMemFreeHost, (uintptr_t)pointer);
    if (!rc) munmap(pointer, OUT(0));
    return rc;
}
PUBLIC CUresult cuMemAllocManaged(CUdeviceptr *d, size_t bytes, unsigned flags)
{
    CALL(cuMemAllocManaged, bytes, flags);
    if (!rc && d) *d = OUT(0);
    return rc;
}
PUBLIC CUresult cuMemsetD8_v2(CUdeviceptr d, unsigned char v, size_t n) { CALL(cuMemsetD8_v2, d, v, n); return rc; }
PUBLIC CUresult cuMemsetD32_v2(CUdeviceptr d, unsigned v, size_t n) { CALL(cuMemsetD32_v2, d, v, n); return rc; }
PUBLIC CUresult cuMemcpyHtoD_v2(CUdeviceptr to, const void *from, size_t n) { CALL(cuMemcpyHtoD_v2, to, (uintptr_t)from, n); return rc; }
PUBLIC CUresult cuMemcpyDtoH_v2(void *to, CUdeviceptr from, size_t n) { CALL(cuMemcpyDtoH_v2, (uintptr_t)to, from, n); return rc; }
PUBLIC CUresult cuMemcpyDtoD_v2(CUdeviceptr to, CUdeviceptr from, size_t n) { CALL(cuMemcpyDtoD_v2, to, from, n); return rc; }
PUBLIC CUresult cuMemcpyHtoDAsync_v2(CUdeviceptr to, const void *from, size_t n, CUstream s)
{ CALL(cuMemcpyHtoDAsync_v2, to, (uintptr_t)from, n, (uintptr_t)s); return rc; }
PUBLIC CUresult cuMemcpyDtoHAsync_v2(void *to, CUdeviceptr from, size_t n, CUstream s)
{ CALL(cuMemcpyDtoHAsync_v2, (uintptr_t)to, from, n, (uintptr_t)s); return rc; }
PUBLIC CUresult cuMemcpyDtoDAsync_v2(CUdeviceptr to, CUdeviceptr from, size_t n, CUstream s)
{ CALL(cuMemcpyDtoDAsync_v2, to, from, n, (uintptr_t)s); return rc; }
PUBLIC CUresult cuStreamCreate(CUstream *s, unsigned flags)
{
    if (!s) return CUDA_ERROR_INVALID_VALUE;
    CALL(cuStreamCreate, flags);
    if (!rc) *s = (CUstream)(uintptr_t)OUT(0);
    return rc;
}
PUBLIC CUresult cuStreamCreateWithPriority(CUstream *s, unsigned flags, int priority)
{
    if (!s) return CUDA_ERROR_INVALID_VALUE;
    CALL(cuStreamCreateWithPriority, flags, (uint64_t)priority);
    if (!rc) *s = (CUstream)(uintptr_t)OUT(0);
    return rc;
}
PUBLIC CUresult cuStreamDestroy_v2(CUstream s) { CALL(cuStreamDestroy_v2, (uintptr_t)s); return rc; }
PUBLIC CUresult cuStreamSynchronize(CUstream s) { CALL(cuStreamSynchronize, (uintptr_t)s); return rc; }
PUBLIC CUresult cuStreamQuery(CUstream s) { CALL(cuStreamQuery, (uintptr_t)s); return rc; }
PUBLIC CUresult cuStreamWaitEvent(CUstream s, CUevent e, unsigned flags) { CALL(cuStreamWaitEvent, (uintptr_t)s, (uintptr_t)e, flags); return rc; }

/* Host functions run here, on a thread of this process that waits for them. */
static void *pump(void *unused)
{
    (void)unused;
    for (;;) {
        struct ReadyLinuxMessage m = {0};
        const int32_t status = send(&m, READY_CUDA_CALLBACK_WAIT);
        if (status == READY_CUDA_CALLBACK_IDLE) {
            /* A system call: the place where an ending process takes this thread. */
            sched_yield();
            continue;
        }
        if (status) { usleep(100000); continue; }
        const uint64_t ticket = m.args[0];
        if (m.args[5]) ((CUhostFn)(uintptr_t)m.args[1])((void *)(uintptr_t)m.args[2]);
        else ((CUstreamCallback)(uintptr_t)m.args[1])((CUstream)(uintptr_t)m.args[3], (CUresult)(int64_t)m.args[4],
                                                      (void *)(uintptr_t)m.args[2]);
        struct ReadyLinuxMessage done = {.args = {ticket}};
        (void)send(&done, READY_CUDA_CALLBACK_DONE);
    }
    return NULL;
}
static int pump_started;
static void start_pump(void)
{
    pthread_t thread;
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
    pump_started = !pthread_create(&thread, &attributes, pump, NULL);
    pthread_attr_destroy(&attributes);
}
static int have_pump(void)
{
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, start_pump);
    return pump_started;
}
PUBLIC CUresult cuStreamAddCallback(CUstream s, CUstreamCallback fn, void *data, unsigned flags)
{
    if (!fn || flags) return CUDA_ERROR_INVALID_VALUE;
    if (!have_pump()) return CUDA_ERROR_OUT_OF_MEMORY;
    CALL(cuStreamAddCallback, (uintptr_t)s, (uintptr_t)fn, (uintptr_t)data, flags);
    return rc;
}
PUBLIC CUresult cuLaunchHostFunc(CUstream s, CUhostFn fn, void *data)
{
    if (!fn) return CUDA_ERROR_INVALID_VALUE;
    if (!have_pump()) return CUDA_ERROR_OUT_OF_MEMORY;
    CALL(cuLaunchHostFunc, (uintptr_t)s, (uintptr_t)fn, (uintptr_t)data);
    return rc;
}
PUBLIC CUresult cuEventCreate(CUevent *e, unsigned flags)
{
    if (!e) return CUDA_ERROR_INVALID_VALUE;
    CALL(cuEventCreate, flags);
    if (!rc) *e = (CUevent)(uintptr_t)OUT(0);
    return rc;
}
PUBLIC CUresult cuEventRecord(CUevent e, CUstream s) { CALL(cuEventRecord, (uintptr_t)e, (uintptr_t)s); return rc; }
PUBLIC CUresult cuEventSynchronize(CUevent e) { CALL(cuEventSynchronize, (uintptr_t)e); return rc; }
PUBLIC CUresult cuEventQuery(CUevent e) { CALL(cuEventQuery, (uintptr_t)e); return rc; }
PUBLIC CUresult cuEventElapsedTime(float *ms, CUevent from, CUevent to)
{
    if (!ms) return CUDA_ERROR_INVALID_VALUE;
    CALL(cuEventElapsedTime, (uintptr_t)from, (uintptr_t)to);
    if (!rc) memcpy(ms, &OUT(0), sizeof(*ms));
    return rc;
}
PUBLIC CUresult cuEventDestroy_v2(CUevent e) { CALL(cuEventDestroy_v2, (uintptr_t)e); return rc; }
PUBLIC CUresult cuModuleLoadData(CUmodule *module, const void *image)
{
    if (!module || !image) return CUDA_ERROR_INVALID_VALUE;
    CALL(cuModuleLoadData, (uintptr_t)image);
    if (!rc) *module = (CUmodule)(uintptr_t)OUT(0);
    return rc;
}
PUBLIC CUresult cuModuleGetFunction(CUfunction *f, CUmodule module, const char *name)
{
    if (!f || !name) return CUDA_ERROR_INVALID_VALUE;
    CALL(cuModuleGetFunction, (uintptr_t)module, (uintptr_t)name);
    if (!rc) *f = (CUfunction)(uintptr_t)OUT(0);
    return rc;
}
PUBLIC CUresult cuModuleGetGlobal_v2(CUdeviceptr *d, size_t *bytes, CUmodule module, const char *name)
{
    if (!name) return CUDA_ERROR_INVALID_VALUE;
    CALL(cuModuleGetGlobal_v2, (uintptr_t)module, (uintptr_t)name);
    if (!rc && d) *d = OUT(0);
    if (!rc && bytes) *bytes = OUT(1);
    return rc;
}
PUBLIC CUresult cuModuleUnload(CUmodule module) { CALL(cuModuleUnload, (uintptr_t)module); return rc; }
PUBLIC CUresult cuFuncGetAttribute(int *v, int attribute, CUfunction f)
{
    if (!v) return CUDA_ERROR_INVALID_VALUE;
    CALL(cuFuncGetAttribute, (uint64_t)attribute, (uintptr_t)f);
    if (!rc) *v = (int)OUT(0);
    return rc;
}
PUBLIC CUresult cuLaunchKernel(CUfunction f, unsigned gx, unsigned gy, unsigned gz, unsigned bx, unsigned by, unsigned bz,
                               unsigned shared, CUstream s, void **parameters, void **extra)
{
    CALL(cuLaunchKernel, (uintptr_t)f, gx, gy, gz, bx, by, bz, shared, (uintptr_t)s, (uintptr_t)parameters, (uintptr_t)extra);
    return rc;
}

/* The texts are the host's, copied into this process once per code. */
static const char *error_text(CUresult code, int which)
{
    enum { CODES = 1024, LONGEST = 160 };
    static char texts[2][CODES][LONGEST];
    if (code < 0 || code >= CODES) return NULL;
    char *text = texts[which][code];
    if (!text[0]) {
        struct ReadyLinuxMessage m = {.args = {(uint64_t)code, (uint64_t)which, (uintptr_t)text, LONGEST - 1}};
        if (send(&m, READY_CUDA_ERROR_TEXT)) return NULL;
    }
    return text;
}
PUBLIC CUresult cuGetErrorName(CUresult code, const char **text)
{
    if (!text) return CUDA_ERROR_INVALID_VALUE;
    *text = error_text(code, 0);
    return *text ? CUDA_SUCCESS : CUDA_ERROR_INVALID_VALUE;
}
PUBLIC CUresult cuGetErrorString(CUresult code, const char **text)
{
    if (!text) return CUDA_ERROR_INVALID_VALUE;
    *text = error_text(code, 1);
    return *text ? CUDA_SUCCESS : CUDA_ERROR_INVALID_VALUE;
}

/* Entry points by name, as libcuda answers them: the newest versioned name this library has.
 * Export tables of libcuda's private interfaces are not carried (cuGetExportTable). */
PUBLIC CUresult cuGetProcAddress_v2(const char *symbol, void **pointer, int version, unsigned long long flags, int *status)
{
    (void)flags;
    if (!symbol || !pointer) return CUDA_ERROR_INVALID_VALUE;
    char name[128];
    void *found = NULL;
    if (version >= 3020 && strlen(symbol) + 4 < sizeof(name)) {
        memcpy(name, symbol, strlen(symbol));
        memcpy(name + strlen(symbol), "_v2", 4);
        found = dlsym(RTLD_DEFAULT, name);
    }
    if (!found) found = dlsym(RTLD_DEFAULT, symbol);
    *pointer = found;
    if (status) *status = found ? 0 : 1; /* CU_GET_PROC_ADDRESS_SUCCESS, _SYMBOL_NOT_FOUND */
    return found ? CUDA_SUCCESS : CUDA_ERROR_NOT_FOUND;
}
PUBLIC CUresult cuGetExportTable(const void **table, const void *id)
{
    (void)id;
    if (table) *table = NULL;
    return CUDA_ERROR_NOT_SUPPORTED;
}

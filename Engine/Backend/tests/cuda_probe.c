/* SPDX-License-Identifier: GPL-3.0-only
 * CUDA in a process that does not own the card. Started by the card's owner, as
 * Wine would be:
 *
 *   ReadyGPUOwner --program LIBVULKAN ReadyGPUOwner.dylib /path/cuda-probe ReadyGPUClient.dylib
 *
 * It loads the client's driver library, then uses the libcuda beside the ICD the
 * way Wine's nvcuda does. Every step prints one line, so a log ends at the first
 * call that failed. The refused kernel calls are in the same log (RK_*). */
#include <dlfcn.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "ReadyDirectVulkanLibraryProbe.h"

static const char code[] =
    ".version 6.0\n.target sm_50\n.address_size 64\n"
    ".visible .entry add(.param .u64 a, .param .u64 b, .param .u64 c, .param .u32 n)\n{\n"
    "  .reg .pred p; .reg .b32 r<6>; .reg .f32 f<4>; .reg .b64 d<11>;\n"
    "  ld.param.u64 d1, [a]; ld.param.u64 d2, [b]; ld.param.u64 d3, [c]; ld.param.u32 r1, [n];\n"
    "  mov.u32 r2, %ctaid.x; mov.u32 r3, %ntid.x; mov.u32 r4, %tid.x; mad.lo.s32 r5, r2, r3, r4;\n"
    "  setp.ge.s32 p, r5, r1; @p bra done;\n"
    "  cvta.to.global.u64 d4, d1; cvta.to.global.u64 d5, d2; cvta.to.global.u64 d6, d3;\n"
    "  mul.wide.s32 d7, r5, 4; add.s64 d8, d4, d7; add.s64 d9, d5, d7; add.s64 d10, d6, d7;\n"
    "  ld.global.f32 f1, [d8]; ld.global.f32 f2, [d9]; add.f32 f3, f1, f2; st.global.f32 [d10], f3;\n"
    "done:\n  ret;\n}\n";

static void *(*find)(const char *);
static uint64_t began;

static int step(const char *name, int result)
{
    const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    printf("CUDA_PROBE call=%s result=%d us=%llu\n", name, result, (now - began) / 1000);
    fflush(stdout);
    began = now;
    return result;
}
#define GET(name, proto) int (*name) proto = (int (*) proto)find(#name); \
    if (!name) { printf("CUDA_PROBE missing=%s\n", #name); return 10; }
#define DO(name, ...) do { if (step(#name, name(__VA_ARGS__))) return 11; } while (0)

static volatile int called;
static void on_stream(void *stream, int status, void *value) { (void)stream; called = (int)(intptr_t)value + status; }

static int work(void)
{
    enum { N = 1 << 20, BYTES = N * 4 };
    GET(cuInit, (unsigned))
    GET(cuDriverGetVersion, (int *))
    GET(cuDeviceGetCount, (int *))
    GET(cuDeviceGet, (int *, int))
    GET(cuDeviceGetName, (char *, int, int))
    GET(cuCtxCreate_v2, (void **, unsigned, int))
    GET(cuCtxDestroy_v2, (void *))
    GET(cuCtxSynchronize, (void))
    GET(cuDeviceTotalMem_v2, (size_t *, int))
    GET(cuDeviceGetAttribute, (int *, int, int))
    GET(cuMemGetInfo_v2, (size_t *, size_t *))
    GET(cuMemAlloc_v2, (uint64_t *, size_t))
    GET(cuMemFree_v2, (uint64_t))
    GET(cuMemAllocHost_v2, (void **, size_t))
    GET(cuMemFreeHost, (void *))
    GET(cuMemAllocManaged, (uint64_t *, size_t, unsigned))
    GET(cuMemcpyDtoH_v2, (void *, uint64_t, size_t))
    GET(cuMemAdvise, (uint64_t, size_t, int, int))
    GET(cuMemPrefetchAsync, (uint64_t, size_t, int, void *))
    GET(cuMemcpyHtoDAsync_v2, (uint64_t, const void *, size_t, void *))
    GET(cuMemcpyDtoDAsync_v2, (uint64_t, uint64_t, size_t, void *))
    GET(cuMemcpyDtoHAsync_v2, (void *, uint64_t, size_t, void *))
    GET(cuStreamCreate, (void **, unsigned))
    GET(cuStreamDestroy_v2, (void *))
    GET(cuStreamSynchronize, (void *))
    GET(cuStreamAddCallback, (void *, void (*)(void *, int, void *), void *, unsigned))
    GET(cuModuleLoadData, (void **, const void *))
    GET(cuModuleGetFunction, (void **, void *, const char *))
    GET(cuModuleUnload, (void *))
    GET(cuLaunchKernel, (void *, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, void *, void **, void **))
    GET(cuEventCreate, (void **, unsigned))
    GET(cuEventRecord, (void *, void *))
    GET(cuEventSynchronize, (void *))
    GET(cuEventElapsedTime, (float *, void *, void *))
    GET(cuEventDestroy_v2, (void *))
    GET(cuCtxGetDevice, (int *))
    const char *stop = getenv("CUDA_PROBE_KILL"); /* the process dies there, with its work on the card */
    const bool made_up = getenv("CUDA_PROBE_SIMULATED") != NULL; /* a card that runs no kernel */
    /* Each process its own numbers, so a value that came from another one is wrong here. */
    const char *seed_text = getenv("CUDA_PROBE_SEED"), *repeat_text = getenv("CUDA_PROBE_REPEAT");
    const float seed = seed_text ? (float)atoi(seed_text) : 0.0f;
    const unsigned repeat = repeat_text && atoi(repeat_text) > 0 ? (unsigned)atoi(repeat_text) : 1;
    int version = 0, count = 0, device = 0;
    char name[128] = "";
    void *context = NULL, *stream = NULL, *module = NULL, *function = NULL;
    began = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    DO(cuInit, 0);
    DO(cuDriverGetVersion, &version);
    DO(cuDeviceGetCount, &count);
    if (count != 1) return 12;
    DO(cuDeviceGet, &device, 0);
    DO(cuDeviceGetName, name, sizeof(name), device);
    size_t total = 0, available = 0;
    int major = 0;
    DO(cuDeviceTotalMem_v2, &total, device);
    DO(cuDeviceGetAttribute, &major, 75, device); /* compute capability */
    printf("CUDA_PROBE version=%d devices=%d name=%s total=%zu compute=%d\n", version, count, name, total, major);
    if (stop && !strcmp(stop, "init")) raise(SIGKILL);
    DO(cuCtxCreate_v2, &context, 0, device);
    if (stop && !strcmp(stop, "context")) raise(SIGKILL);

    DO(cuMemGetInfo_v2, &available, &total);
    printf("CUDA_PROBE free=%zu total=%zu\n", available, total);

    float *a, *b;
    uint64_t da = 0, db = 0, dc = 0;
    DO(cuMemAllocHost_v2, (void **)&a, BYTES);
    DO(cuMemAllocHost_v2, (void **)&b, BYTES);
    for (int i = 0; i < N; ++i) { a[i] = (float)(i & 0xffff) + seed; b[i] = 0; }
    DO(cuMemAlloc_v2, &da, BYTES);
    DO(cuMemAlloc_v2, &db, BYTES);
    DO(cuMemAlloc_v2, &dc, BYTES);
    DO(cuStreamCreate, &stream, 0);
    DO(cuMemcpyHtoDAsync_v2, da, a, BYTES, stream);
    DO(cuMemcpyDtoHAsync_v2, b, da, BYTES, stream);
    DO(cuStreamSynchronize, stream);
    int wrong = 0;
    for (int i = 0; i < N; ++i) wrong += b[i] != a[i];
    printf("CUDA_PROBE copy bytes=%d wrong=%d\n", BYTES, wrong);
    if (wrong) return 13;
    /* CUDA copies on the card with a kernel of its own. */
    DO(cuMemcpyDtoDAsync_v2, db, da, BYTES, stream);
    DO(cuStreamSynchronize, stream);

    DO(cuStreamAddCallback, stream, on_stream, (void *)42, 0);
    DO(cuStreamSynchronize, stream);
    printf("CUDA_PROBE callback=%d\n", called);
    if (called != 42) return 14;
    DO(cuStreamDestroy_v2, stream);

    /* Without a cache directory the compiler runs each time. */
    DO(cuModuleLoadData, &module, code);
    DO(cuModuleGetFunction, &function, module, "add");
    unsigned n = N;
    void *values[] = {&da, &db, &dc, &n};
    DO(cuLaunchKernel, function, N / 256, 1, 1, 256, 1, 1, 0, NULL, values, NULL);
    if (stop && !strcmp(stop, "kernel")) raise(SIGKILL);
    DO(cuCtxSynchronize);
    /* The same kernel again and again between two events: GPU time of this process,
     * and when its work began and ended on the Mac's clock, to see two at once. */
    void *first = NULL, *last = NULL;
    int current = -1;
    DO(cuCtxGetDevice, &current);
    DO(cuEventCreate, &first, 0);
    DO(cuEventCreate, &last, 0);
    const uint64_t window_begin = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    DO(cuEventRecord, first, NULL);
    for (unsigned r = 0; r < repeat; ++r) {
        const int failed = cuLaunchKernel(function, N / 256, 1, 1, 256, 1, 1, 0, NULL, values, NULL);
        if (failed) { (void)step("cuLaunchKernel", failed); return 11; }
    }
    DO(cuEventRecord, last, NULL);
    DO(cuEventSynchronize, last);
    const uint64_t window_end = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    float gpu_ms = -1;
    DO(cuEventElapsedTime, &gpu_ms, first, last);
    printf("CUDA_PROBE window pid=%d device=%d launches=%u begin_ns=%llu end_ns=%llu gpu_ms=%.3f\n", getpid(), current, repeat,
           (unsigned long long)window_begin, (unsigned long long)window_end, gpu_ms);
    DO(cuEventDestroy_v2, first);
    DO(cuEventDestroy_v2, last);
    DO(cuMemcpyDtoH_v2, b, dc, BYTES);
    wrong = 0;
    for (int i = 0; i < N; ++i) wrong += b[i] != 2 * a[i];
    printf("CUDA_PROBE kernel values=%d wrong=%d seed=%.0f\n", N, wrong, seed);
    if (wrong && !made_up) return 15;

    /* Sharing memory with another process: a client has no way to another one (no
     * socket, no POSIX shared memory). Printed, not required: the driver decides. */
    int (*ipc)(void *, uint64_t) = (int (*)(void *, uint64_t))find("cuIpcGetMemHandle");
    unsigned char handle[64];
    if (ipc) printf("CUDA_PROBE ipc result=%d\n", ipc(handle, da));
    /* Managed memory: written by the CPU, read by the card (a copy, then a kernel), moved
     * both ways on request, read by the CPU again, with advice. On a made-up card no kernel
     * runs, so only what the copies show is checked there. */
    enum { ADVISE_READ_MOSTLY = 1, ADVISE_NOT_READ_MOSTLY, ADVISE_PREFERRED, ADVISE_NOT_PREFERRED, ADVISE_ACCESSED_BY,
           ADVISE_NOT_ACCESSED_BY, DEVICE_CPU = -1 };
    uint64_t ma = 0, mc = 0;
    void *queue = NULL;
    DO(cuMemAllocManaged, &ma, BYTES, 1 /* CU_MEM_ATTACH_GLOBAL */);
    DO(cuMemAllocManaged, &mc, BYTES, 1);
    float *pa = (float *)(uintptr_t)ma, *pc = (float *)(uintptr_t)mc;
    for (int i = 0; i < N; ++i) { pa[i] = a[i]; pc[i] = -1.0f; }
    step("cpu_write", 0);
    DO(cuMemAdvise, ma, BYTES, ADVISE_PREFERRED, device);
    DO(cuMemAdvise, ma, BYTES, ADVISE_ACCESSED_BY, device);
    DO(cuStreamCreate, &queue, 0);
    DO(cuMemPrefetchAsync, ma, BYTES, device, queue);
    DO(cuStreamSynchronize, queue);
    void *managed_values[] = {&ma, &ma, &mc, &n};
    DO(cuLaunchKernel, function, N / 256, 1, 1, 256, 1, 1, 0, NULL, managed_values, NULL);
    DO(cuCtxSynchronize);
    /* What the card reads there is what the CPU wrote. libcuda copies from managed memory with
     * a kernel of its own, which a made-up card does not run. */
    DO(cuMemcpyDtoH_v2, b, ma, BYTES);
    int seen_by_gpu = 0;
    for (int i = 0; i < N; ++i) seen_by_gpu += b[i] != a[i];
    DO(cuMemPrefetchAsync, ma, BYTES, DEVICE_CPU, queue);
    DO(cuMemPrefetchAsync, mc, BYTES, DEVICE_CPU, queue);
    DO(cuStreamSynchronize, queue);
    int back = 0, computed = 0;
    for (int i = 0; i < N; ++i) { back += pa[i] != a[i]; computed += pc[i] != 2 * a[i]; }
    step("cpu_read", 0);
    /* Once more to the card, then a CPU write takes the page back by itself. */
    DO(cuMemPrefetchAsync, ma, BYTES, device, queue);
    DO(cuStreamSynchronize, queue);
    for (int i = 0; i < N; i += 4096) pa[i] = (float)i;
    int again = 0;
    for (int i = 0; i < N; ++i) again += pa[i] != (i % 4096 ? a[i] : (float)i);
    step("cpu_again", 0);
    DO(cuMemAdvise, ma, BYTES, ADVISE_NOT_PREFERRED, device);
    DO(cuMemAdvise, ma, BYTES, ADVISE_NOT_ACCESSED_BY, device);
    DO(cuMemAdvise, ma, BYTES, ADVISE_READ_MOSTLY, device);
    DO(cuMemAdvise, ma, BYTES, ADVISE_NOT_READ_MOSTLY, device);
    DO(cuStreamDestroy_v2, queue);
    DO(cuMemFree_v2, ma);
    DO(cuMemFree_v2, mc);
    printf("CUDA_PROBE managed bytes=%d gpu_wrong=%d back_wrong=%d again_wrong=%d kernel_wrong=%d\n", BYTES, made_up ? -1 : seen_by_gpu,
           back, again, made_up ? -1 : computed);
    if (back || again || (!made_up && (seen_by_gpu || computed))) return 16;

    DO(cuModuleUnload, module);
    DO(cuMemFree_v2, da);
    DO(cuMemFree_v2, db);
    DO(cuMemFree_v2, dc);
    DO(cuMemFreeHost, a);
    DO(cuMemFreeHost, b);
    DO(cuCtxDestroy_v2, context);
    return 0;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc != 2) return 64;
    void *library = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL | RTLD_FIRST);
    if (!library) { printf("CUDA_PROBE load=%s\n", dlerror()); return 65; }
    ReadyDirectVulkanAcquireBackendV1 acquire = (ReadyDirectVulkanAcquireBackendV1)dlsym(library, READY_DIRECT_VULKAN_ACQUIRE_SYMBOL);
    find = (void *(*)(const char *))dlsym(library, "ready_linux_cuda_symbol_v1");
    if (!acquire || !find) return 66;
    ReadyDirectVulkanBackendV1 driver = {.version = READY_DIRECT_VULKAN_BACKEND_VERSION, .size = sizeof(driver)};
    const VkResult got = acquire(&driver);
    printf("CUDA_PROBE driver=%d vendor=%u device=%u\n", got, driver.vendor_id, driver.device_id);
    if (got != VK_SUCCESS) return 67;
    const int result = work();
    printf("CUDA_PROBE done=%d\n", result);
    return result;
}

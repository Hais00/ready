// SPDX-License-Identifier: GPL-3.0-only
// The CUDA path of Linux x86-64 titles without FEX, LKD or a card: the guest's
// libcuda.so.1 (cuda/guest.c, built with READY_CUDA_NATIVE) talks to the host side
// (cuda/ReadyLinuxCudaHost.c) over the real messages, and the host uses the real
// libcuda of a client of the card's owner. Started by the owner like cuda_probe:
//
//   shared-owner ./cuda-wire client/ReadyGPU.dylib ICD
//
// Guest memory is this process's own here, read and written with checked copies
// in the same shape as LKD's. Pinned memory is put at the guest address with
// mach_vm_remap, as ready_lkd_alias does.
//
// Built for Linux x86-64 with READY_CUDA_GUEST (zig cc, linked to the guest
// libcuda.so.1), the same program runs inside a title's family on the card:
//   cuda-linux            one process
//   cuda-linux pair N     two copies of itself, each after execve with its own driver
// In Wine's place in a disposable copy of the app (like exec_handoff.c) it works at
// Wine's first program (the prefix's graphics step) and answers wineserver and the
// rest with 0. A file /game/pair.exe in the title's folder chooses the pair
// (CUDA_PROBE_REPEAT or 20000 launches each).
#ifndef READY_CUDA_GUEST
#include "ReadyLinuxCudaHost.h"
#include <mach/mach.h>
#include <mach/mach_vm.h>
#else
#include <spawn.h>
#include <sys/wait.h>
#endif
#include <dlfcn.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

typedef int CUresult;
typedef unsigned long long CUdeviceptr;
typedef struct Object *CUcontext, *CUstream, *CUevent, *CUmodule, *CUfunction;
CUresult cuInit(unsigned);
CUresult cuDeviceGetCount(int *);
CUresult cuDeviceGet(int *, int);
CUresult cuDeviceGetName(char *, int, int);
CUresult cuDeviceGetAttribute(int *, int, int);
CUresult cuCtxCreate_v2(CUcontext *, unsigned, int);
CUresult cuCtxDestroy_v2(CUcontext);
CUresult cuCtxSynchronize(void);
CUresult cuCtxGetCurrent(CUcontext *);
CUresult cuMemAlloc_v2(CUdeviceptr *, size_t);
CUresult cuMemFree_v2(CUdeviceptr);
CUresult cuMemAllocHost_v2(void **, size_t);
CUresult cuMemFreeHost(void *);
CUresult cuMemAllocManaged(CUdeviceptr *, size_t, unsigned);
CUresult cuMemsetD32_v2(CUdeviceptr, unsigned, size_t);
CUresult cuMemcpyHtoD_v2(CUdeviceptr, const void *, size_t);
CUresult cuMemcpyDtoH_v2(void *, CUdeviceptr, size_t);
CUresult cuMemcpyHtoDAsync_v2(CUdeviceptr, const void *, size_t, CUstream);
CUresult cuMemcpyDtoHAsync_v2(void *, CUdeviceptr, size_t, CUstream);
CUresult cuStreamCreate(CUstream *, unsigned);
CUresult cuStreamDestroy_v2(CUstream);
CUresult cuStreamSynchronize(CUstream);
CUresult cuStreamAddCallback(CUstream, void (*)(CUstream, CUresult, void *), void *, unsigned);
CUresult cuLaunchHostFunc(CUstream, void (*)(void *), void *);
CUresult cuEventCreate(CUevent *, unsigned);
CUresult cuEventRecord(CUevent, CUstream);
CUresult cuEventSynchronize(CUevent);
CUresult cuEventElapsedTime(float *, CUevent, CUevent);
CUresult cuEventDestroy_v2(CUevent);
CUresult cuModuleLoadData(CUmodule *, const void *);
CUresult cuModuleGetFunction(CUfunction *, CUmodule, const char *);
CUresult cuModuleUnload(CUmodule);
CUresult cuLaunchKernel(CUfunction, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, CUstream, void **, void **);
CUresult cuGetErrorName(CUresult, const char **);

#ifndef READY_CUDA_GUEST
/* --- the host side, as the engine wires it ----------------------------------------- */
static int (*open_driver)(void);
static void *(*cuda_symbol)(const char *);
static unsigned reads, writes, strings, refused;
static int memory_read(uint64_t guest, void *target, size_t size)
{
    ++reads;
    if (!guest && size) { ++refused; return -14; }
    memcpy(target, (const void *)(uintptr_t)guest, size);
    return 0;
}
static int memory_write(uint64_t guest, const void *source, size_t size)
{
    ++writes;
    if (!guest && size) { ++refused; return -14; }
    memcpy((void *)(uintptr_t)guest, source, size);
    return 0;
}
static int64_t memory_string(uint64_t guest, char *target, size_t size)
{
    ++strings;
    const size_t length = strnlen((const char *)(uintptr_t)guest, size);
    if (length == size) return (int64_t)size;
    memcpy(target, (const void *)(uintptr_t)guest, length + 1);
    return (int64_t)length;
}
static unsigned aliases, detached;
static int alias(uint64_t guest, uint64_t bytes, void *native, int attach)
{
    if (!attach) {
        ++detached;
        /* What LKD leaves: the guest's own anonymous pages again. */
        mach_vm_address_t at = guest;
        return !mach_vm_allocate(mach_task_self(), &at, bytes, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE);
    }
    mach_vm_address_t at = guest;
    vm_prot_t current, most;
    const kern_return_t kr = mach_vm_remap(mach_task_self(), &at, bytes, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, mach_task_self(),
                                           (mach_vm_address_t)(uintptr_t)native, FALSE, &current, &most, VM_INHERIT_NONE);
    if (!kr) ++aliases;
    return !kr;
}
static struct ReadyLinuxCudaHost host;
static const struct ReadyLinuxMemory memory = {memory_read, memory_write, memory_string};
static unsigned messages;
void ready_cuda_native_enter(struct ReadyLinuxMessage *m)
{
    __atomic_add_fetch(&messages, 1, __ATOMIC_RELAXED);
    struct ReadyLinuxMessage copy = *m; /* as LKD reads it */
    copy.status = ready_linux_cuda_dispatch_v1(&host, &copy, &memory);
    *m = copy;
}

#endif

/* --- the program ------------------------------------------------------------------------- */
static const char code[] =
    ".version 6.0\n.target sm_50\n.address_size 64\n"
    ".visible .entry scale(.param .u64 a, .param .u64 b, .param .f32 k, .param .u32 n)\n{\n"
    "  .reg .pred p; .reg .b32 r<6>; .reg .f32 f<4>; .reg .b64 d<9>;\n"
    "  ld.param.u64 d1, [a]; ld.param.u64 d2, [b]; ld.param.f32 f1, [k]; ld.param.u32 r1, [n];\n"
    "  mov.u32 r2, %ctaid.x; mov.u32 r3, %ntid.x; mov.u32 r4, %tid.x; mad.lo.s32 r5, r2, r3, r4;\n"
    "  setp.ge.s32 p, r5, r1; @p bra done;\n"
    "  cvta.to.global.u64 d3, d1; cvta.to.global.u64 d4, d2; mul.wide.s32 d5, r5, 4;\n"
    "  add.s64 d6, d3, d5; add.s64 d7, d4, d5; ld.global.f32 f2, [d6]; mul.f32 f3, f2, f1; st.global.f32 [d7], f3;\n"
    "done:\n  ret;\n}\n";
static int step(const char *name, CUresult rc)
{
    printf("CUDA_WIRE call=%s result=%d\n", name, rc);
    return rc;
}
#define DO(call) do { if (step(#call, call)) return 11; } while (0)
static _Atomic int called, hosted;
static void on_stream(CUstream s, CUresult status, void *data) { (void)s; called = (int)(intptr_t)data + status; }
static void on_host(void *data) { hosted = (int)(intptr_t)data; }

static int work(void)
{
    enum { N = 1 << 20, BYTES = N * 4 };
    const char *seed_text = getenv("CUDA_PROBE_SEED");
    const float seed = seed_text ? (float)atoi(seed_text) : 0.0f;
    const bool made_up = getenv("CUDA_PROBE_SIMULATED") != NULL;
    int count = 0, device = 0, major = 0;
    char name[128] = "";
    CUcontext context = NULL, current = NULL;
    DO(cuInit(0));
    DO(cuDeviceGetCount(&count));
    DO(cuDeviceGet(&device, 0));
    DO(cuDeviceGetName(name, sizeof(name), device));
    DO(cuDeviceGetAttribute(&major, 75, device));
    printf("CUDA_WIRE devices=%d name=%s compute=%d\n", count, name, major);
    DO(cuCtxCreate_v2(&context, 0, device));
    DO(cuCtxGetCurrent(&current));
    if (current != context) { printf("CUDA_WIRE context mismatch\n"); return 12; }
    /* Pageable guest memory one way, page-locked memory the other. */
    float *pageable = malloc(BYTES), *locked = NULL;
    if (!pageable) return 13;
    for (int i = 0; i < N; ++i) pageable[i] = (float)(i & 0xffff) + seed;
    CUdeviceptr a = 0, b = 0;
    DO(cuMemAlloc_v2(&a, BYTES));
    DO(cuMemAlloc_v2(&b, BYTES));
    DO(cuMemAllocHost_v2((void **)&locked, BYTES));
    CUstream stream = NULL;
    DO(cuStreamCreate(&stream, 0));
    DO(cuMemcpyHtoDAsync_v2(a, pageable, BYTES, stream));
    DO(cuMemcpyDtoHAsync_v2(locked, a, BYTES, stream));
    DO(cuStreamSynchronize(stream));
    int wrong = 0;
    for (int i = 0; i < N; ++i) wrong += locked[i] != pageable[i];
    printf("CUDA_WIRE copy pageable_to_locked bytes=%d wrong=%d\n", BYTES, wrong);
    if (wrong) return 14;
    for (int i = 0; i < N; ++i) locked[i] = 3.0f * pageable[i];
    DO(cuMemcpyHtoDAsync_v2(b, locked, BYTES, stream));
    memset(pageable, 0, BYTES);
    DO(cuMemcpyDtoHAsync_v2(pageable, b, BYTES, stream));
    wrong = 0;
    for (int i = 0; i < N; ++i) wrong += pageable[i] != 3.0f * ((float)(i & 0xffff) + seed);
    printf("CUDA_WIRE copy locked_to_pageable bytes=%d wrong=%d\n", BYTES, wrong);
    if (wrong) return 15;
    DO(cuMemsetD32_v2(b, 0x3f800000u, N)); /* 1.0f */
    DO(cuMemcpyDtoH_v2(pageable, b, BYTES));
    wrong = 0;
    for (int i = 0; i < N; ++i) wrong += pageable[i] != 1.0f;
    printf("CUDA_WIRE memset values=%d wrong=%d\n", N, wrong);
    if (wrong && !made_up) return 16; /* libcuda clears with a kernel, which the made-up card does not run */
    /* Host functions run on the guest's own thread. */
    DO(cuStreamAddCallback(stream, on_stream, (void *)42, 0));
    DO(cuLaunchHostFunc(stream, on_host, (void *)7));
    DO(cuStreamSynchronize(stream));
    printf("CUDA_WIRE callback=%d host=%d\n", called, hosted);
    if (called != 42 || hosted != 7) return 17;
    /* A kernel with values the host has to size itself: two pointers, a float and an integer. */
    CUmodule module = NULL;
    CUfunction function = NULL;
    DO(cuModuleLoadData(&module, code));
    DO(cuModuleGetFunction(&function, module, "scale"));
    for (int i = 0; i < N; ++i) pageable[i] = (float)(i & 0xffff) + seed;
    DO(cuMemcpyHtoD_v2(a, pageable, BYTES));
    float k = 0.5f;
    unsigned n = N;
    void *values[] = {&a, &b, &k, &n};
    CUevent first = NULL, last = NULL;
    DO(cuEventCreate(&first, 0));
    DO(cuEventCreate(&last, 0));
    const char *repeat_text = getenv("CUDA_PROBE_REPEAT");
    const unsigned repeat = repeat_text && atoi(repeat_text) > 0 ? (unsigned)atoi(repeat_text) : 1;
    struct timespec began, ended;
    clock_gettime(CLOCK_MONOTONIC, &began);
    DO(cuEventRecord(first, stream));
    for (unsigned r = 0; r < repeat; ++r) {
        const CUresult failed = cuLaunchKernel(function, N / 256, 1, 1, 256, 1, 1, 0, stream, values, NULL);
        if (failed) { (void)step("cuLaunchKernel", failed); return 11; }
    }
    DO(cuEventRecord(last, stream));
    DO(cuEventSynchronize(last));
    clock_gettime(CLOCK_MONOTONIC, &ended);
    printf("CUDA_WIRE window pid=%d launches=%u begin_ns=%llu end_ns=%llu\n", getpid(), repeat,
           (unsigned long long)began.tv_sec * 1000000000ull + (unsigned long long)began.tv_nsec,
           (unsigned long long)ended.tv_sec * 1000000000ull + (unsigned long long)ended.tv_nsec);
    float ms = -1;
    DO(cuEventElapsedTime(&ms, first, last));
    DO(cuMemcpyDtoH_v2(pageable, b, BYTES));
    wrong = 0;
    for (int i = 0; i < N; ++i) wrong += pageable[i] != 0.5f * ((float)(i & 0xffff) + seed);
    printf("CUDA_WIRE kernel values=%d wrong=%d gpu_ms=%.3f seed=%.0f\n", N, wrong, ms, seed);
    if (wrong && !made_up) return 18;
    const char *text = NULL;
    DO(cuGetErrorName(700, &text));
    printf("CUDA_WIRE error_name=%s\n", text ? text : "");
    CUdeviceptr managed = 0;
    if (!step("cuMemAllocManaged", cuMemAllocManaged(&managed, 1 << 20, 1))) return 19; /* refused, never a pointer */
    /* A number that is not this process's: refused before anything native is touched. */
    if (step("cuStreamSynchronize(forged)", cuStreamSynchronize((CUstream)(uintptr_t)0x12345670)) != 400) return 20;
    if (step("cuCtxDestroy_v2(stream)", cuCtxDestroy_v2((CUcontext)stream)) != 400) return 21;
    DO(cuEventDestroy_v2(first));
    DO(cuEventDestroy_v2(last));
    DO(cuModuleUnload(module));
    DO(cuStreamDestroy_v2(stream));
    DO(cuMemFreeHost(locked));
    DO(cuMemFree_v2(a));
    DO(cuMemFree_v2(b));
    DO(cuCtxDestroy_v2(context));
    DO(cuCtxSynchronize() == 201 ? 0 : 1); /* no current context left */
    free(pageable);
    return 0;
}

#ifdef READY_CUDA_GUEST
extern char **environ;
int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    const char *base = strrchr(argv[0], '/');
    if (!strcmp(base ? base + 1 : argv[0], "wineserver")) return 0;
    char *pair[] = {argv[0], "pair", getenv("CUDA_PROBE_REPEAT") ? getenv("CUDA_PROBE_REPEAT") : "20000", NULL};
    if (argc >= 2 && strstr(argv[1], ".exe")) { /* in Wine's place */
        if (strstr(argv[1], "filter") || strstr(argv[1], "ready-")) return 0;
        const bool two = !access("/game/pair.exe", F_OK);
        printf("CUDA_LINUX program=%s pid=%d pair=%d\n", argv[1], (int)getpid(), two);
        if (two) { argc = 3; argv = pair; }
        else argc = 1;
    } else if (argc >= 2 && strcmp(argv[1], "pair")) {
        return 0; /* reg, wineboot and the like */
    }
    if (argc == 3 && !strcmp(argv[1], "pair")) {
        /* Two programs of the family at once: each one's execve gives it a driver of its own. */
        pid_t children[2];
        for (int i = 0; i < 2; ++i) {
            char seed[32], repeat[48];
            snprintf(seed, sizeof(seed), "CUDA_PROBE_SEED=%d", i + 1);
            snprintf(repeat, sizeof(repeat), "CUDA_PROBE_REPEAT=%s", argv[2]);
            char *env[256];
            int n = 0;
            for (char **e = environ; *e && n < 250; ++e)
                if (strncmp(*e, "CUDA_PROBE_", 11)) env[n++] = *e;
            env[n++] = seed;
            env[n++] = repeat;
            env[n] = NULL;
            char *args[] = {argv[0], NULL};
            if (posix_spawn(&children[i], "/proc/self/exe", NULL, NULL, args, env)) return 70;
        }
        int result = 0;
        for (int i = 0; i < 2; ++i) {
            int status = 0;
            if (waitpid(children[i], &status, 0) != children[i] || !WIFEXITED(status) || WEXITSTATUS(status)) result = 71;
            printf("CUDA_PAIR child=%d status=%d\n", children[i], status);
        }
        printf("CUDA_PAIR done=%d\n", result);
        return result;
    }
    const int result = work();
    printf("CUDA_PROBE done=%d\n", result);
    return result;
}
#else
int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc != 2) return 64;
    void *library = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL | RTLD_FIRST);
    if (!library) { printf("CUDA_WIRE load=%s\n", dlerror()); return 65; }
    open_driver = (int (*)(void))dlsym(library, "ready_linux_cuda_open_v1");
    cuda_symbol = (void *(*)(const char *))dlsym(library, "ready_linux_cuda_symbol_v1");
    if (!open_driver || !cuda_symbol) return 66;
    host = (struct ReadyLinuxCudaHost){open_driver, cuda_symbol, alias};
    const int result = work();
    printf("CUDA_WIRE messages=%u reads=%u writes=%u strings=%u aliases=%u detached=%u refused=%u\n", messages, reads, writes,
           strings, aliases, detached, refused);
    printf("CUDA_PROBE done=%d\n", result);
    return result;
}
#endif

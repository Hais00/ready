/* SPDX-License-Identifier: GPL-3.0-only
 * CUDA managed memory (cuMemAllocManaged) in the in-process path: this program,
 * the Linux kernel (LKL) with nvidia.ko and nvidia-uvm.ko, and libcuda (Ready's
 * ELF loader, a sibling of the Vulkan ICD) are one macOS process, and the
 * process claims the card itself through ReadyGPU.dylib, as ReadyEngine does.
 * A client of a separate owner is refused managed memory (Docs/SHARED_LKL.md,
 * "Memoria gestita"); here the owner is the process, CPU faults on Linux
 * pages go through LKL_SYSCALL_USER_FAULT (ready_linux_gpu_user_fault_v1).
 *
 *   cuda-managed-probe --selftest                 host logic only, no backend
 *   cuda-managed-probe --preflight ReadyGPU.dylib loads the backend, claims nothing
 *   cuda-managed-probe --run ReadyGPU.dylib       claims the card: lead only
 *
 * Scripts/test_cuda_inprocess.py builds, signs (OpenPCI user-client rights)
 * and starts it. One line per step (CUDA_MANAGED step=...), with the CUresult
 * and the number of wrong 32-bit words; exit 0 only when every step passed.
 *
 * Every CUDA phase runs under a watchdog thread (CUDA_MANAGED_STEP_S, default
 * 120 s each): on expiry the card is released the crash way
 * (ready_linux_gpu_emergency_release_v1) and the process ends with 75. The
 * normal release (the descriptor's release(): ICD files closed, modules
 * unloaded, lkl_halt, FLR, openpci_released=1) has no timeout: an uncertain
 * release is never a reason to exit (device_owner.inc does the same).
 *
 * A CPU access to a managed page Linux has not mirrored on the host faults.
 * The backend resolves it through LKL_SYSCALL_USER_FAULT, inside LKL's user
 * window (0x7000000000-0x7080000000) and in the mappings its ELF loader
 * routed to LKL outside it (CUDA's reservation); an unresolved fault still
 * ends in the crash rescue (emergency release). Before each CPU access the
 * probe prints the host view of the range (CUDA_MANAGED view ...), so the log
 * shows how many pages had to come back through a fault. */
#include <dlfcn.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include "ReadyDirectVulkanLibraryProbe.h"
#include "ready_openpci.h"

#define LKL_WINDOW_BEGIN UINT64_C(0x7000000000)
#define LKL_WINDOW_END UINT64_C(0x7080000000)

/* CUDA driver API values (cuda.h, CUDA 13): only those used here. */
enum {
    CUDA_SUCCESS = 0, CUDA_ERROR_NOT_READY = 600,
    CU_MEM_ATTACH_GLOBAL = 1, CU_DEVICE_CPU = -1, CU_DEVICE_INVALID = -2,
    CU_DEVICE_ATTRIBUTE_COMPUTE_CAPABILITY_MAJOR = 75, CU_DEVICE_ATTRIBUTE_MANAGED_MEMORY = 83,
    CU_DEVICE_ATTRIBUTE_PAGEABLE_MEMORY_ACCESS = 88, CU_DEVICE_ATTRIBUTE_CONCURRENT_MANAGED_ACCESS = 89,
    CU_POINTER_ATTRIBUTE_IS_MANAGED = 8,
    CU_MEM_ADVISE_SET_READ_MOSTLY = 1, CU_MEM_ADVISE_UNSET_READ_MOSTLY = 2,
    CU_MEM_ADVISE_SET_PREFERRED_LOCATION = 3, CU_MEM_ADVISE_UNSET_PREFERRED_LOCATION = 4,
    CU_MEM_ADVISE_SET_ACCESSED_BY = 5, CU_MEM_ADVISE_UNSET_ACCESSED_BY = 6,
    CU_MEM_RANGE_ATTRIBUTE_READ_MOSTLY = 1, CU_MEM_RANGE_ATTRIBUTE_PREFERRED_LOCATION = 2,
    CU_MEM_RANGE_ATTRIBUTE_ACCESSED_BY = 3, CU_MEM_RANGE_ATTRIBUTE_LAST_PREFETCH_LOCATION = 4,
};

/* xform: w[i] = w[i] * 3 + i, `rounds` times. copy1: dst[i] = src[i] + 1.
 * spin: one thread waits `cycles` GPU clocks (keeps a stream busy). */
static const char code[] =
    ".version 6.0\n.target sm_50\n.address_size 64\n"
    ".visible .entry xform(.param .u64 p, .param .u32 n, .param .u32 rounds)\n{\n"
    "  .reg .pred q; .reg .b32 r<10>; .reg .b64 d<5>;\n"
    "  ld.param.u64 d1, [p]; ld.param.u32 r1, [n]; ld.param.u32 r6, [rounds];\n"
    "  mov.u32 r2, %ctaid.x; mov.u32 r3, %ntid.x; mov.u32 r4, %tid.x; mad.lo.s32 r5, r2, r3, r4;\n"
    "  setp.ge.u32 q, r5, r1; @q bra done;\n"
    "  cvta.to.global.u64 d2, d1; mul.wide.u32 d3, r5, 4; add.s64 d4, d2, d3;\n"
    "  ld.global.u32 r7, [d4]; mov.u32 r8, 0; mov.u32 r9, 3;\n"
    "again:\n  setp.ge.u32 q, r8, r6; @q bra store;\n"
    "  mad.lo.s32 r7, r7, r9, r5; add.u32 r8, r8, 1; bra again;\n"
    "store:\n  st.global.u32 [d4], r7;\n"
    "done:\n  ret;\n}\n"
    ".visible .entry copy1(.param .u64 a, .param .u64 b, .param .u32 n)\n{\n"
    "  .reg .pred q; .reg .b32 r<8>; .reg .b64 d<8>;\n"
    "  ld.param.u64 d1, [a]; ld.param.u64 d2, [b]; ld.param.u32 r1, [n];\n"
    "  mov.u32 r2, %ctaid.x; mov.u32 r3, %ntid.x; mov.u32 r4, %tid.x; mad.lo.s32 r5, r2, r3, r4;\n"
    "  setp.ge.u32 q, r5, r1; @q bra finish;\n"
    "  cvta.to.global.u64 d3, d1; cvta.to.global.u64 d4, d2; mul.wide.u32 d5, r5, 4;\n"
    "  add.s64 d6, d3, d5; add.s64 d7, d4, d5;\n"
    "  ld.global.u32 r6, [d6]; add.u32 r7, r6, 1; st.global.u32 [d7], r7;\n"
    "finish:\n  ret;\n}\n"
    ".visible .entry spin(.param .u64 cycles)\n{\n"
    "  .reg .pred q; .reg .b64 d<5>;\n"
    "  ld.param.u64 d1, [cycles]; mov.u64 d2, %clock64;\n"
    "wait:\n  mov.u64 d3, %clock64; sub.s64 d4, d3, d2; setp.lt.u64 q, d4, d1; @q bra wait;\n"
    "  ret;\n}\n";

typedef uint64_t CUdeviceptr;
static void *(*find)(const char *);
static int (*emergency)(void);

/* --- watchdog ----------------------------------------------------------------- */
static pthread_mutex_t watch_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t watch_changed = PTHREAD_COND_INITIALIZER;
static struct timespec watch_deadline; /* zero: nothing watched */
static char watch_phase[64];
static unsigned step_seconds = 120;

static void watch(const char *phase, unsigned seconds)
{
    pthread_mutex_lock(&watch_lock);
    snprintf(watch_phase, sizeof(watch_phase), "%s", phase);
    watch_deadline = (struct timespec){0};
    if (seconds) {
        clock_gettime(CLOCK_REALTIME, &watch_deadline);
        watch_deadline.tv_sec += seconds;
    }
    pthread_cond_broadcast(&watch_changed);
    pthread_mutex_unlock(&watch_lock);
}

static void *watchdog(void *unused)
{
    (void)unused;
    pthread_setname_np("cuda.managed.watchdog");
    pthread_mutex_lock(&watch_lock);
    for (;;) {
        if (!watch_deadline.tv_sec) { pthread_cond_wait(&watch_changed, &watch_lock); continue; }
        const struct timespec until = watch_deadline;
        if (pthread_cond_timedwait(&watch_changed, &watch_lock, &until) == 0) continue;
        struct timespec now;
        clock_gettime(CLOCK_REALTIME, &now);
        if (!watch_deadline.tv_sec || now.tv_sec < watch_deadline.tv_sec) continue;
        char line[160];
        int n = snprintf(line, sizeof(line), "CUDA_MANAGED timeout phase=%s seconds=%u\n", watch_phase, step_seconds);
        (void)write(STDOUT_FILENO, line, (size_t)n);
        const int released = emergency ? emergency() : -9;
        n = snprintf(line, sizeof(line), "CUDA_MANAGED emergency_release=%d\nCUDA_MANAGED done=75\n", released);
        (void)write(STDOUT_FILENO, line, (size_t)n);
        _exit(75);
    }
    return NULL;
}

/* --- output ------------------------------------------------------------------- */
static uint64_t began;
static unsigned passed, failed, skipped, skipped_allowed;
static uint64_t now_ns(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

/* One line per step; `ok` decides pass or fail. */
static bool report(const char *step, size_t size, int result, long wrong, bool ok, const char *extra)
{
    const uint64_t t = now_ns();
    printf("CUDA_MANAGED step=%s size=%zu result=%d wrong=%ld ok=%d us=%llu%s%s\n", step, size, result, wrong, ok,
           (unsigned long long)((t - began) / 1000), extra && *extra ? " " : "", extra ? extra : "");
    fflush(stdout);
    began = t;
    if (ok) ++passed; else ++failed;
    return ok;
}

static void skip(const char *step, size_t size, const char *why)
{
    printf("CUDA_MANAGED step=%s size=%zu skipped=%s\n", step, size, why);
    fflush(stdout);
    ++skipped;
}

/* --- host view of a range ----------------------------------------------------- */
static bool in_window(uint64_t address, size_t size)
{
    return address >= LKL_WINDOW_BEGIN && size <= LKL_WINDOW_END - address;
}

/* Bytes of [address, address+size) the host maps readable now; *writable gets those also
 * writable (a page Linux maps read-only, e.g. a read duplicate, should not be). */
static size_t host_view(uint64_t address, size_t size, size_t *writable)
{
    mach_vm_address_t at = address;
    const mach_vm_address_t end = address + size;
    size_t readable = 0;
    if (writable) *writable = 0;
    while (at < end) {
        mach_vm_address_t region = at;
        mach_vm_size_t length = 0;
        vm_region_basic_info_data_64_t info;
        mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t object = MACH_PORT_NULL;
        if (mach_vm_region(mach_task_self(), &region, &length, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&info, &count,
                           &object) != KERN_SUCCESS || region >= end)
            break;
        if (region > at) at = region; /* a hole: not readable */
        const mach_vm_address_t stop = region + length < end ? region + length : end;
        if (info.protection & VM_PROT_READ) readable += stop - at;
        if (writable && (info.protection & VM_PROT_WRITE)) *writable += stop - at;
        at = stop;
    }
    return readable;
}
static size_t host_readable(uint64_t address, size_t size) { return host_view(address, size, NULL); }

/* The host view of the range before a CPU access. Pages missing there fault and the
 * backend brings them back; the access always happens. */
static bool cpu_may_touch(const char *step, uint64_t address, size_t size)
{
    size_t writable = 0;
    const size_t readable = host_view(address, size, &writable);
    const bool window = in_window(address, size);
    printf("CUDA_MANAGED view step=%s ptr=0x%llx size=%zu window=%d host_readable=%zu host_writable=%zu\n", step,
           (unsigned long long)address, size, window, readable, writable);
    return true;
}

/* --- values ------------------------------------------------------------------- */
static uint32_t pattern(uint32_t i, uint32_t seed) { return (i * UINT32_C(2654435761)) ^ seed; }
static uint32_t xformed(uint32_t value, uint32_t i, unsigned rounds)
{
    while (rounds--) value = value * 3 + i;
    return value;
}
static void fill(volatile uint32_t *w, size_t count, uint32_t seed)
{
    for (size_t i = 0; i < count; ++i) w[i] = pattern((uint32_t)i, seed);
}
/* Words that are not pattern(i, seed) transformed `rounds` times, plus `add`. */
static long wrong_words(const volatile uint32_t *w, size_t from, size_t count, uint32_t seed, unsigned rounds, uint32_t add)
{
    long wrong = 0;
    for (size_t i = from; i < from + count; ++i)
        wrong += w[i] != xformed(pattern((uint32_t)i, seed), (uint32_t)i, rounds) + add;
    return wrong;
}

static int selftest(void)
{
    /* The expected values: the same arithmetic as the PTX (32-bit wrap). */
    int bad = xformed(5, 2, 1) != 17 || xformed(5, 2, 2) != 53 || xformed(UINT32_MAX, 1, 1) != UINT32_MAX - 1;
    uint32_t w[64];
    fill(w, 64, 0x1234);
    bad |= wrong_words(w, 0, 64, 0x1234, 0, 0) != 0;
    for (uint32_t i = 0; i < 32; ++i) w[i] = xformed(w[i], i, 3);
    bad |= wrong_words(w, 0, 32, 0x1234, 3, 0) != 0 || wrong_words(w, 32, 32, 0x1234, 0, 0) != 0 ||
           wrong_words(w, 0, 64, 0x1234, 3, 0) != 32;
    /* The host view: three pages readable, one not, outside the window. */
    const size_t page = (size_t)getpagesize();
    char *range = mmap(NULL, 4 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (range == MAP_FAILED) return 2;
    bad |= mprotect(range + 2 * page, page, PROT_NONE) != 0;
    const size_t readable = host_readable((uint64_t)(uintptr_t)range, 4 * page);
    size_t writable = 0;
    bad |= mprotect(range + 3 * page, page, PROT_READ) != 0;
    bad |= readable != 3 * page || host_readable((uint64_t)(uintptr_t)range, page) != page ||
           host_view((uint64_t)(uintptr_t)range, 4 * page, &writable) != 3 * page || writable != 2 * page;
    bad |= in_window((uint64_t)(uintptr_t)range, page) || !in_window(LKL_WINDOW_BEGIN, 65536) ||
           in_window(LKL_WINDOW_END - 4096, 8192);
    bad |= !cpu_may_touch("selftest", (uint64_t)(uintptr_t)range, 4 * page) || skipped;
    munmap(range, 4 * page);
    for (const char *entry = code; (entry = strstr(entry, ".entry ")); entry += 7)
        printf("CUDA_MANAGED kernel=%.*s\n", (int)strcspn(entry + 7, "("), entry + 7);
    printf("CUDA_MANAGED selftest=%d page=%zu readable=%zu\n", bad, page, readable);
    return bad;
}

/* --- CUDA --------------------------------------------------------------------- */
#define GET(name, proto) int (*name) proto = (int (*) proto)find(#name); \
    if (!name) { printf("CUDA_MANAGED missing=%s\n", #name); return 10; }

static int managed(void)
{
    GET(cuInit, (unsigned))
    GET(cuDriverGetVersion, (int *))
    GET(cuDeviceGetCount, (int *))
    GET(cuDeviceGet, (int *, int))
    GET(cuDeviceGetName, (char *, int, int))
    GET(cuDeviceGetAttribute, (int *, int, int))
    GET(cuCtxCreate_v2, (void **, unsigned, int))
    GET(cuCtxDestroy_v2, (void *))
    GET(cuCtxSynchronize, (void))
    GET(cuMemAllocManaged, (CUdeviceptr *, size_t, unsigned))
    GET(cuMemFree_v2, (CUdeviceptr))
    GET(cuPointerGetAttribute, (void *, int, CUdeviceptr))
    GET(cuMemPrefetchAsync, (CUdeviceptr, size_t, int, void *))
    GET(cuMemAdvise, (CUdeviceptr, size_t, int, int))
    GET(cuMemRangeGetAttribute, (void *, size_t, int, CUdeviceptr, size_t))
    GET(cuStreamCreate, (void **, unsigned))
    GET(cuStreamDestroy_v2, (void *))
    GET(cuStreamQuery, (void *))
    GET(cuStreamSynchronize, (void *))
    GET(cuModuleLoadData, (void **, const void *))
    GET(cuModuleGetFunction, (void **, void *, const char *))
    GET(cuModuleUnload, (void *))
    GET(cuLaunchKernel, (void *, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, void *, void **, void **))

    char extra[256];
    int version = 0, count = 0, device = 0, result;
    char name[128] = "";
    began = now_ns();
    watch("init", step_seconds);
    result = cuInit(0);
    if (!report("cuInit", 0, result, 0, !result, NULL)) return 11;
    (void)cuDriverGetVersion(&version);
    result = cuDeviceGetCount(&count);
    if (result || count != 1) return report("cuDeviceGetCount", 0, result, 0, false, NULL), 12;
    (void)cuDeviceGet(&device, 0);
    (void)cuDeviceGetName(name, sizeof(name), device);
    int major = 0, managed_memory = 0, concurrent = 0, pageable = 0;
    (void)cuDeviceGetAttribute(&major, CU_DEVICE_ATTRIBUTE_COMPUTE_CAPABILITY_MAJOR, device);
    (void)cuDeviceGetAttribute(&managed_memory, CU_DEVICE_ATTRIBUTE_MANAGED_MEMORY, device);
    (void)cuDeviceGetAttribute(&concurrent, CU_DEVICE_ATTRIBUTE_CONCURRENT_MANAGED_ACCESS, device);
    (void)cuDeviceGetAttribute(&pageable, CU_DEVICE_ATTRIBUTE_PAGEABLE_MEMORY_ACCESS, device);
    for (char *c = name; *c; ++c) if (*c == ' ') *c = '_';
    printf("CUDA_MANAGED device version=%d name=%s compute=%d managed_memory=%d concurrent_managed_access=%d "
           "pageable_memory_access=%d\n", version, name, major, managed_memory, concurrent, pageable);
    void *context = NULL, *module = NULL, *xform = NULL, *copy1 = NULL, *spin = NULL, *stream = NULL;
    watch("context", step_seconds);
    result = cuCtxCreate_v2(&context, 0, device);
    if (!report("cuCtxCreate", 0, result, 0, !result, NULL)) return 13;
    watch("module", step_seconds);
    result = cuModuleLoadData(&module, code);
    if (!result) result = cuModuleGetFunction(&xform, module, "xform");
    if (!result) result = cuModuleGetFunction(&copy1, module, "copy1");
    if (!result) result = cuModuleGetFunction(&spin, module, "spin");
    if (!result) result = cuStreamCreate(&stream, 1 /* CU_STREAM_NON_BLOCKING */);
    if (!report("module", 0, result, 0, !result, NULL)) { (void)cuCtxDestroy_v2(context); return 14; }

    static const size_t sizes[] = {4096, 2u << 20, 64u << 20};
    const char *spin_text = getenv("CUDA_MANAGED_SPIN_CYCLES");
    const uint64_t spin_cycles = spin_text ? strtoull(spin_text, NULL, 10) : UINT64_C(800000000);
    for (size_t s = 0; s < sizeof(sizes) / sizeof(sizes[0]); ++s) {
        const size_t size = sizes[s], words = size / 4;
        const uint32_t seed = 0x5eed0000u + (uint32_t)s;
        const unsigned blocks = (unsigned)((words + 255) / 256);
        unsigned n = (unsigned)words, one = 1;
        CUdeviceptr a = 0, b = 0;
        unsigned rounds = 0; /* applied to a so far */
        watch("alloc", step_seconds);
        result = cuMemAllocManaged(&a, size, CU_MEM_ATTACH_GLOBAL);
        unsigned is_managed = 0;
        if (!result) (void)cuPointerGetAttribute(&is_managed, CU_POINTER_ATTRIBUTE_IS_MANAGED, a);
        snprintf(extra, sizeof(extra), "ptr=0x%llx managed=%u window=%d host_readable=%zu", (unsigned long long)a, is_managed,
                 result ? 0 : in_window(a, size), result ? 0 : host_readable(a, size));
        if (!report("alloc", size, result, 0, !result && a && is_managed == 1, extra)) {
            if (!result && a) (void)cuMemFree_v2(a);
            continue;
        }
        volatile uint32_t *w = (volatile uint32_t *)(uintptr_t)a;
        void *xform_args[] = {&a, &n, &one};
        bool cpu = true;

        /* 1. CPU writes, the GPU transforms (it faults the pages over), the CPU reads back. */
        watch("cpu_write", step_seconds);
        if ((cpu = cpu_may_touch("cpu_write", a, size))) { fill(w, words, seed); report("cpu_write", size, 0, 0, true, NULL); }
        if (cpu) {
            watch("kernel", step_seconds);
            result = cuLaunchKernel(xform, blocks, 1, 1, 256, 1, 1, 0, NULL, xform_args, NULL);
            const int synced = result ? result : cuCtxSynchronize();
            rounds = 1;
            report("kernel", size, synced, 0, !synced, NULL);
            watch("cpu_check", step_seconds);
            if (synced) cpu = false;
            else if ((cpu = cpu_may_touch("cpu_check", a, size))) {
                const long wrong = wrong_words(w, 0, words, seed, rounds, 0);
                report("cpu_check", size, 0, wrong, wrong == 0, NULL);
            }
        }

        /* 2. Prefetch to the card, transform there, prefetch back to the CPU. */
        int where = CU_DEVICE_INVALID;
        watch("prefetch_gpu", step_seconds);
        result = cuMemPrefetchAsync(a, size, device, NULL);
        if (!result) result = cuCtxSynchronize();
        if (!result) (void)cuMemRangeGetAttribute(&where, sizeof(where), CU_MEM_RANGE_ATTRIBUTE_LAST_PREFETCH_LOCATION, a, size);
        snprintf(extra, sizeof(extra), "last_prefetch=%d host_readable=%zu", where, host_readable(a, size));
        report("prefetch_gpu", size, result, 0, !result && where == device, extra);
        if (cpu) {
            watch("kernel_on_gpu", step_seconds);
            result = cuLaunchKernel(xform, blocks, 1, 1, 256, 1, 1, 0, NULL, xform_args, NULL);
            if (!result) result = cuCtxSynchronize();
            if (!result) ++rounds;
            report("kernel_on_gpu", size, result, 0, !result, NULL);
        }
        where = CU_DEVICE_INVALID;
        watch("prefetch_cpu", step_seconds);
        result = cuMemPrefetchAsync(a, size, CU_DEVICE_CPU, NULL);
        if (!result) result = cuCtxSynchronize();
        if (!result) (void)cuMemRangeGetAttribute(&where, sizeof(where), CU_MEM_RANGE_ATTRIBUTE_LAST_PREFETCH_LOCATION, a, size);
        snprintf(extra, sizeof(extra), "last_prefetch=%d host_readable=%zu", where, host_readable(a, size));
        report("prefetch_cpu", size, result, 0, !result && where == CU_DEVICE_CPU, extra);
        watch("cpu_check_prefetched", step_seconds);
        if (cpu && (cpu = cpu_may_touch("cpu_check_prefetched", a, size))) {
            const long wrong = wrong_words(w, 0, words, seed, rounds, 0);
            report("cpu_check_prefetched", size, 0, wrong, wrong == 0, NULL);
        }

        /* 3. Advice: preferred location and accessed-by the card, recorded and honoured. */
        int preferred = CU_DEVICE_INVALID, accessed[4] = {CU_DEVICE_INVALID, CU_DEVICE_INVALID, CU_DEVICE_INVALID, CU_DEVICE_INVALID};
        watch("advise", step_seconds);
        result = cuMemAdvise(a, size, CU_MEM_ADVISE_SET_PREFERRED_LOCATION, device);
        if (!result) result = cuMemRangeGetAttribute(&preferred, sizeof(preferred), CU_MEM_RANGE_ATTRIBUTE_PREFERRED_LOCATION, a, size);
        snprintf(extra, sizeof(extra), "preferred=%d", preferred);
        report("advise_preferred_location", size, result, 0, !result && preferred == device, extra);
        result = cuMemAdvise(a, size, CU_MEM_ADVISE_SET_ACCESSED_BY, device);
        if (!result) result = cuMemRangeGetAttribute(accessed, sizeof(accessed), CU_MEM_RANGE_ATTRIBUTE_ACCESSED_BY, a, size);
        snprintf(extra, sizeof(extra), "accessed_by=%d,%d", accessed[0], accessed[1]);
        report("advise_accessed_by", size, result, 0, !result && accessed[0] == device, extra);
        if (cpu) {
            watch("kernel_advised", step_seconds);
            result = cuLaunchKernel(xform, blocks, 1, 1, 256, 1, 1, 0, NULL, xform_args, NULL);
            if (!result) result = cuCtxSynchronize();
            if (!result) ++rounds;
            report("kernel_advised", size, result, 0, !result, NULL);
            watch("cpu_check_advised", step_seconds);
            if (!result && (cpu = cpu_may_touch("cpu_check_advised", a, size))) {
                const long wrong = wrong_words(w, 0, words, seed, rounds, 0);
                report("cpu_check_advised", size, 0, wrong, wrong == 0, NULL);
            }
        }
        watch("advise_unset", step_seconds);
        result = cuMemAdvise(a, size, CU_MEM_ADVISE_UNSET_PREFERRED_LOCATION, device);
        if (!result) result = cuMemAdvise(a, size, CU_MEM_ADVISE_UNSET_ACCESSED_BY, device);
        preferred = device;
        if (!result) result = cuMemRangeGetAttribute(&preferred, sizeof(preferred), CU_MEM_RANGE_ATTRIBUTE_PREFERRED_LOCATION, a, size);
        snprintf(extra, sizeof(extra), "preferred=%d", preferred);
        report("advise_unset", size, result, 0, !result && preferred == CU_DEVICE_INVALID, extra);

        /* 4. Read mostly: the card reads a duplicate, the CPU keeps its copy; a CPU write ends the duplicates. */
        watch("read_mostly", step_seconds);
        result = cuMemAllocManaged(&b, size, CU_MEM_ATTACH_GLOBAL);
        int mostly = 0;
        if (!result) result = cuMemAdvise(a, size, CU_MEM_ADVISE_SET_READ_MOSTLY, device);
        if (!result) result = cuMemRangeGetAttribute(&mostly, sizeof(mostly), CU_MEM_RANGE_ATTRIBUTE_READ_MOSTLY, a, size);
        snprintf(extra, sizeof(extra), "read_mostly=%d ptr_b=0x%llx", mostly, (unsigned long long)b);
        report("advise_read_mostly", size, result, 0, !result && mostly == 1, extra);
        void *copy_args[] = {&a, &b, &n};
        for (unsigned round = 0; !result && cpu && round < 2; ++round) {
            const uint32_t seed2 = seed ^ (0xa5a50000u + round);
            const char *write_step = round ? "read_mostly_cpu_rewrite" : "read_mostly_cpu_write";
            watch(write_step, step_seconds);
            if (!(cpu = cpu_may_touch(write_step, a, size))) break;
            fill(w, words, seed2);
            report(write_step, size, 0, 0, true, NULL);
            int r = round ? 0 : cuMemPrefetchAsync(a, size, device, NULL);
            if (!r) r = cuLaunchKernel(copy1, blocks, 1, 1, 256, 1, 1, 0, NULL, copy_args, NULL);
            if (!r) r = cuCtxSynchronize();
            report(round ? "read_mostly_kernel_again" : "read_mostly_kernel", size, r, 0, !r, NULL);
            if (r) break;
            const char *check_step = round ? "read_mostly_check_again" : "read_mostly_check";
            watch(check_step, step_seconds);
            if (!(cpu = cpu_may_touch(check_step, a, size) && cpu_may_touch(check_step, b, size))) break;
            const long source = wrong_words(w, 0, words, seed2, 0, 0);
            const long copied = wrong_words((volatile uint32_t *)(uintptr_t)b, 0, words, seed2, 0, 1);
            snprintf(extra, sizeof(extra), "source_wrong=%ld copy_wrong=%ld", source, copied);
            report(check_step, size, 0, source + copied, source + copied == 0, extra);
        }
        watch("read_mostly_unset", step_seconds);
        if (!result) {
            result = cuMemAdvise(a, size, CU_MEM_ADVISE_UNSET_READ_MOSTLY, device);
            mostly = -1;
            if (!result) result = cuMemRangeGetAttribute(&mostly, sizeof(mostly), CU_MEM_RANGE_ATTRIBUTE_READ_MOSTLY, a, size);
            snprintf(extra, sizeof(extra), "read_mostly=%d", mostly);
            report("unset_read_mostly", size, result, 0, !result && mostly == 0, extra);
        }
        if (b) {
            const int freed = cuMemFree_v2(b);
            report("free_b", size, freed, 0, !freed, NULL);
        }

        /* 5. Concurrent access, on a buffer of its own (no advice or read duplicates behind it):
         * the CPU fills it, then the card transforms the first half while the CPU rewrites and
         * reads back the second half. With concurrentManagedAccess Linux keeps both coherent,
         * also when both halves share one page (4 KiB). */
        if (!concurrent) { skip("concurrent", size, "concurrent_managed_access_0"); ++skipped_allowed; }
        else {
            CUdeviceptr c = 0;
            watch("concurrent", step_seconds);
            result = cuMemAllocManaged(&c, size, CU_MEM_ATTACH_GLOBAL);
            if (result || !c) report("concurrent_alloc", size, result, 0, false, NULL);
            else {
                volatile uint32_t *v = (volatile uint32_t *)(uintptr_t)c;
                const size_t half = words / 2;
                unsigned half_n = (unsigned)half;
                const unsigned half_blocks = (unsigned)((half + 255) / 256);
                void *half_args[] = {&c, &half_n, &one};
                void *spin_args[] = {(void *)&spin_cycles};
                const uint32_t first_seed = seed ^ 0xc0c0c0c0u, second_seed = seed ^ 0x3c3c3c3cu;
                (void)cpu_may_touch("concurrent_fill", c, size);
                fill(v, words, first_seed);
                result = cuLaunchKernel(spin, 1, 1, 1, 1, 1, 1, 0, stream, spin_args, NULL);
                if (!result) result = cuLaunchKernel(xform, half_blocks, 1, 1, 256, 1, 1, 0, stream, half_args, NULL);
                if (result) report("concurrent", size, result, 0, false, NULL);
                else {
                    (void)cpu_may_touch("concurrent_cpu", c + half * 4, size - half * 4);
                    for (size_t i = half; i < words; ++i) v[i] = pattern((uint32_t)i, second_seed);
                    const long second = wrong_words(v, half, words - half, second_seed, 0, 0);
                    const int busy = cuStreamQuery(stream); /* 600: the card was still at work */
                    const int synced = cuStreamSynchronize(stream);
                    snprintf(extra, sizeof(extra), "overlapped=%d stream_query=%d", busy == CUDA_ERROR_NOT_READY, busy);
                    if (synced) report("concurrent", size, synced, second, false, extra);
                    else {
                        (void)cpu_may_touch("concurrent_check", c, size);
                        const long first = wrong_words(v, 0, half, first_seed, 1, 0);
                        const long after = wrong_words(v, half, words - half, second_seed, 0, 0);
                        snprintf(extra, sizeof(extra), "overlapped=%d stream_query=%d first_wrong=%ld second_wrong=%ld "
                                 "second_after_wrong=%ld", busy == CUDA_ERROR_NOT_READY, busy, first, second, after);
                        report("concurrent", size, 0, first + second + after, first + second + after == 0, extra);
                    }
                }
                const int freed = cuMemFree_v2(c);
                report("free_concurrent", size, freed, 0, !freed, NULL);
            }
        }

        watch("free", step_seconds);
        result = cuMemFree_v2(a);
        report("free", size, result, 0, !result, NULL);
    }
    watch("teardown", step_seconds);
    int result_teardown = cuStreamDestroy_v2(stream);
    if (!result_teardown) result_teardown = cuModuleUnload(module);
    if (!result_teardown) result_teardown = cuCtxDestroy_v2(context);
    report("teardown", 0, result_teardown, 0, !result_teardown, NULL);
    watch("idle", 0);
    return 0;
}

/* The backend's DMA view: OPCI_E_NOT_CLAIMED once the card is free. */
typedef int (*Snapshot)(opci_dma_stats *, size_t);
static int claim_state(Snapshot snapshot)
{
    opci_dma_stats d = {0};
    int status = OPCI_E_BUSY;
    for (unsigned i = 0; i < 50 && status == OPCI_E_BUSY; ++i) {
        status = snapshot(&d, sizeof(d));
        if (status == OPCI_E_BUSY) usleep(20000);
    }
    if (status == OPCI_OK)
        printf("CUDA_MANAGED dma limit=%llu charged=%llu peak=%llu reserve=%llu uncertain=%llu refused=%llu fault=%llu\n",
               d.limit, d.charged, d.peak, d.reserve, d.uncertain, d.refused, d.fault);
    return status;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc == 2 && !strcmp(argv[1], "--selftest")) return selftest();
    if (argc != 3 || (strcmp(argv[1], "--preflight") && strcmp(argv[1], "--run")) || argv[2][0] != '/') {
        fprintf(stderr, "usage: %s --selftest | --preflight|--run /path/ReadyGPU.dylib\n", argv[0]);
        return 64;
    }
    void *backend = dlopen(argv[2], RTLD_NOW | RTLD_LOCAL | RTLD_FIRST);
    if (!backend) { printf("CUDA_MANAGED load=%s\n", dlerror()); return 65; }
    ReadyDirectVulkanAcquireBackendV1 acquire = (ReadyDirectVulkanAcquireBackendV1)dlsym(backend, READY_DIRECT_VULKAN_ACQUIRE_SYMBOL);
    find = (void *(*)(const char *))dlsym(backend, "ready_linux_cuda_symbol_v1");
    emergency = (int (*)(void))dlsym(backend, "ready_linux_gpu_emergency_release_v1");
    Snapshot snapshot = (Snapshot)dlsym(backend, "ready_linux_gpu_dma_status_v1");
    const bool fault_entry = dlsym(backend, "ready_linux_gpu_user_fault_v1") != NULL;
    if (!acquire || !find || !emergency || !snapshot || !fault_entry) { printf("CUDA_MANAGED symbols=missing\n"); return 66; }
    const int before = claim_state(snapshot);
    printf("CUDA_MANAGED preflight claim_state=%d not_claimed=%d\n", before, before == OPCI_E_NOT_CLAIMED);
    if (before != OPCI_E_NOT_CLAIMED) return 67;
    if (!strcmp(argv[1], "--preflight")) return 0;

    /* The exact card, the NVIDIA stack with nvidia-uvm, never a guess. */
    const char *sim = getenv("READY_OPENPCI_SIM"), *pci = getenv("READY_LINUX_GPU_PCI_ID"),
               *vendor = getenv("READY_LINUX_GPU_VENDOR"), *uvm = getenv("READY_NVIDIA_UVM_MODULE"),
               *icd = getenv("READY_NVIDIA_ICD");
    const bool simulated = sim && *sim && strcmp(sim, "0");
    if ((!simulated && (!pci || !*pci)) || !vendor || strcmp(vendor, "nvidia") || !uvm || *uvm != '/' || !icd || *icd != '/') {
        printf("CUDA_MANAGED environment=incomplete\n");
        return 68;
    }
    const char *seconds = getenv("CUDA_MANAGED_STEP_S");
    if (seconds && atoi(seconds) > 0) step_seconds = (unsigned)atoi(seconds);
    pthread_t thread;
    if (pthread_create(&thread, NULL, watchdog, NULL)) return 69;
    pthread_detach(thread);

    ReadyDirectVulkanBackendV1 driver = {.version = READY_DIRECT_VULKAN_BACKEND_VERSION, .size = sizeof(driver)};
    watch("acquire", step_seconds * 5);
    const VkResult got = acquire(&driver);
    watch("idle", 0);
    printf("CUDA_MANAGED acquire=%d vendor=0x%04x device=0x%04x\n", got, driver.vendor_id, driver.device_id);
    int code = 0;
    if (got != VK_SUCCESS || driver.vendor_id != READY_DIRECT_VULKAN_NVIDIA_VENDOR || !driver.release) code = 70;
    else if (!find("cuInit")) { printf("CUDA_MANAGED libcuda=absent\n"); code = 71; }
    else code = managed();
    watch("idle", 0);
    /* A skipped step is not a pass, except concurrency on a card that does not offer it. */
    if (!code && (failed || skipped > skipped_allowed)) code = 1;
    printf("CUDA_MANAGED summary passed=%u failed=%u skipped=%u code=%d\n", passed, failed, skipped, code);
    /* Release with nothing watched: ICD files closed, modules unloaded, halt, FLR. */
    if (driver.release) {
        driver.release(driver.context);
        printf("CUDA_MANAGED released_by_backend=1\n");
    }
    const int after = claim_state(snapshot);
    if (after != OPCI_E_NOT_CLAIMED) {
        printf("CUDA_MANAGED retained claim_state=%d\n", after);
        /* An uncertain release is not permission to exit and lose the backing. */
        for (;;) pause();
    }
    printf("CUDA_MANAGED done=%d\n", code);
    return code;
}

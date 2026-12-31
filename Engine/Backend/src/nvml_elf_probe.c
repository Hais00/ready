/* SPDX-License-Identifier: MIT
 * Minimal native AArch64 ELF loader for the unmodified Linux NVML library.
 * This first executable records unresolved Linux ABI calls before GPU use.
 */
#include <dlfcn.h>
#include <stdarg.h>
#include <execinfo.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <locale.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <malloc/malloc.h>
#include <os/arch/arm64.h>
#include <os/os_sync_wait_on_address.h>
#include <setjmp.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <wchar.h>
#include <wctype.h>
#ifdef VULKAN_ELF_PROBE
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#endif
#ifdef NVML_EMBEDDED
#include <lkl.h>
#include <lkl/linux/fcntl.h>
#endif
#ifdef READY_ICD_BACKEND
#include "ready_driver_memory.h"
#endif

#if !defined(__APPLE__) || !defined(__arm64__)
#error Native macOS arm64 is required
#endif

#if defined(LEGACY_X18) || defined(READY_ELF_AOT)
/* macOS 11 compatibility binaries retain x18 across context switches.
 * The existing host veneers still save and restore x18 around Darwin calls.
 * With READY_ELF_AOT no library uses the register: there is no mode either. */
static void legacy_x18_toggle(bool enabled) { (void)enabled; }
static bool legacy_x18_enabled(void) { return true; }
#define os_set_custom_x18_abi_enabled legacy_x18_toggle
#define os_custom_x18_abi_enabled legacy_x18_enabled
#endif

#if defined(READY_ISOLATED_ICD_LAB) && !defined(LEGACY_X18) && !defined(READY_ELF_AOT)
/* Only the OS ABI helpers are legal Darwin calls in custom mode. The
 * OS toggle is strict. Calling it with the existing mode is a trap. */
bool ready_lab_x18_swap(bool enabled);
bool ready_lab_x18_swap(bool enabled)
{
    const bool previous = os_custom_x18_abi_enabled();
    if (previous != enabled) os_set_custom_x18_abi_enabled(enabled);
    return previous;
}
#endif

#define MAX_IMPORTS 8192u
static const char *unresolved_names[MAX_IMPORTS];
static unsigned unresolved_count;
struct exported_symbol { const char *name; void *value; };
static struct exported_symbol exported_symbols[16384];
static unsigned exported_count;
#ifndef READY_ELF_AOT
static uint8_t *thunks;      /* executable alias, never writable */
static uint8_t *thunks_rw;   /* writable alias of the same pages */
static size_t thunk_bytes;
static bool thunks_sealed;
#endif
static pthread_mutex_t thunk_lock = PTHREAD_MUTEX_INITIALIZER;
#ifdef VULKAN_ELF_PROBE
#ifndef READY_ELF_AOT
extern const uint8_t elf_host_veneer_template[];
extern const uint8_t elf_host_veneer_target[];
extern const uint8_t elf_host_veneer_toggle[];
extern const uint8_t elf_host_veneer_end[];
static uint8_t *host_veneers;     /* executable alias, never writable */
static uint8_t *host_veneers_rw;  /* writable alias of the same pages */
static size_t host_veneer_bytes;
static bool host_veneers_sealed;
static pthread_mutex_t host_veneer_lock = PTHREAD_MUTEX_INITIALIZER;
struct host_veneer_record { void *target; void *veneer; };
static struct host_veneer_record host_veneer_records[8192];
static unsigned host_veneer_count;
#endif
extern uintptr_t elf_tlsdesc_veneer(void);
extern void elf_abort_capture(void);
struct fake_link_map {
    uintptr_t l_addr;
    char *l_name;
    Elf64_Dyn *l_ld;
    struct fake_link_map *l_next, *l_prev;
};
struct mapped_elf_range {
    uintptr_t start, end;
    char *path;
    Elf64_Phdr *phdrs;
    Elf64_Half phnum;
    struct fake_link_map map;
#ifdef READY_ELF_AOT
    uintptr_t sequences, sequences_end; /* code of this library outside its image */
#endif
};
static struct mapped_elf_range elf_ranges[32];
static unsigned elf_range_count;
static void *wrap_host_target(void *target);
#ifdef READY_ELF_AOT
#include "elf_aot.inc"
#endif
/* setjmp/longjmp for the Linux libraries (elf_setjmp.S): entered directly,
 * never through a host-call veneer. */
extern char elf_linux_setjmp[], elf_linux_sigsetjmp[], elf_linux_longjmp[];
static bool linux_signal_raise(int number);
static bool pure_host_symbol(const char *name);
#endif
static _Thread_local int linux_errno;
#ifdef NVML_EMBEDDED
static jmp_buf unresolved_jump;
static bool unresolved_jump_armed;
static int tracked_fds[128];
static unsigned tracked_count;
static void track_fd(int fd)
{
    if (fd >= 0 && tracked_count < sizeof(tracked_fds)/sizeof(tracked_fds[0]))
        tracked_fds[tracked_count++] = fd;
}
static void forget_fd(int fd)
{
    for (unsigned i = 0; i < tracked_count; ++i) if (tracked_fds[i] == fd) {
        tracked_fds[i] = tracked_fds[--tracked_count];
        return;
    }
}
static void unmap_tracked_lkl_mappings(void);
#include "elf_host_files.inc"
#ifdef READY_LKL_CONTROL_LAB
#include "CPULoad.h"
#include "SelfMaps.h"
#endif
static void close_tracked_fds(void)
{
    /* A live VMA holds its file and the module: unmap before closing. */
    unmap_tracked_lkl_mappings();
    while (tracked_count) {
        int fd = tracked_fds[--tracked_count];
        long result = lkl_sys_close((unsigned int)fd);
        fprintf(stderr, "NVML_ELF_CLEANUP_CLOSE fd=%d result=%ld\n", fd, result);
    }
}
#endif
static uint64_t stack_guard = UINT64_C(0xb4a1f903d5c7e211);
static char *program_name = (char *)"nvml_elf_probe";
static FILE *linux_stderr;
static FILE *linux_stdout;
extern void nvml_unresolved_entry(void);
extern void lkl_linux_snprintf(void);
extern void nvml_linux_fscanf(void);
extern void nvml_linux_sscanf(void);
/* Called by nvml_linux_sscanf: the C library's vsscanf (by name, so not LKL's kernel sscanf linked
 * into this library). The NVIDIA PTX JIT parses its target with "%*[^0-9]%d"; LKL's sscanf left the
 * number unread and every target was "Unsupported" (2026-12-09). */
int nvml_host_vsscanf(const char *text, const char *format, va_list arguments);
int nvml_host_vsscanf(const char *text, const char *format, va_list arguments)
{
    static int (*host)(const char *, const char *, va_list);
    if (!host) {
        void *system = dlopen("/usr/lib/libSystem.B.dylib", RTLD_LAZY | RTLD_NOLOAD);
        host = (int (*)(const char *, const char *, va_list))dlsym(system ? system : RTLD_DEFAULT, "vsscanf");
    }
    return host ? host(text, format, arguments) : -1;
}
extern void nvml_linux_fprintf(void);

/* A backend shares its process with Ready and owns a physical GPU: an
 * unimplemented import fails like an unsupported call (-1, ENOSYS) instead
 * of ending the process with BARs exported. */
static bool unresolved_soft;
int64_t nvml_report_unresolved(uint64_t index)
{
    fprintf(stderr, "NVML_FIRST_UNROUTED_IMPORT name=%s index=%" PRIu64 "\n",
            index < unresolved_count ? unresolved_names[index] : "<invalid>", index);
    fflush(stderr);
    if (unresolved_soft) { linux_errno = 38; return -1; }
#ifdef NVML_EMBEDDED
    if (unresolved_jump_armed) longjmp(unresolved_jump, 1);
#endif
    _exit(86);
}

static int *shim_errno_location(void) { return &linux_errno; }
/* The page size Linux user code observes: the LKL kernel's, not Darwin's. */
#ifndef LKL_USER_PAGE_SIZE
#define LKL_USER_PAGE_SIZE 4096
#endif
/* --- the CPU as Linux describes it to user code ----------------------------
 * AT_HWCAP/AT_HWCAP2 and /proc/cpuinfo's "Features" line, from the host's
 * feature flags. Libraries pick their code paths from these (and LLVM-based
 * compilers read /proc/cpuinfo for the host CPU); all zero would describe a
 * CPU without floating point or Advanced SIMD, which no AArch64 Linux system
 * is. Left out on purpose: cpuid (ID registers trap on Darwin), SVE/SME,
 * pointer authentication, BTI, MTE and other state the host manages itself. */
#include <sys/sysctl.h>
static const struct linux_cpu_feature { const char *sysctl; unsigned word, bit; const char *name; } linux_cpu_features[] = {
    {NULL, 1, 0, "fp"}, {NULL, 1, 1, "asimd"},
    {"hw.optional.arm.FEAT_AES", 1, 3, "aes"}, {"hw.optional.arm.FEAT_PMULL", 1, 4, "pmull"},
    {"hw.optional.arm.FEAT_SHA1", 1, 5, "sha1"}, {"hw.optional.arm.FEAT_SHA256", 1, 6, "sha2"},
    {"hw.optional.arm.FEAT_CRC32", 1, 7, "crc32"}, {"hw.optional.arm.FEAT_LSE", 1, 8, "atomics"},
    {"hw.optional.arm.FEAT_FP16", 1, 9, "fphp"}, {"hw.optional.arm.FEAT_FP16", 1, 10, "asimdhp"},
    {"hw.optional.arm.FEAT_RDM", 1, 12, "asimdrdm"}, {"hw.optional.arm.FEAT_JSCVT", 1, 13, "jscvt"},
    {"hw.optional.arm.FEAT_FCMA", 1, 14, "fcma"}, {"hw.optional.arm.FEAT_LRCPC", 1, 15, "lrcpc"},
    {"hw.optional.arm.FEAT_DPB", 1, 16, "dcpop"}, {"hw.optional.arm.FEAT_SHA3", 1, 17, "sha3"},
    {"hw.optional.arm.FEAT_DotProd", 1, 20, "asimddp"}, {"hw.optional.arm.FEAT_SHA512", 1, 21, "sha512"},
    {"hw.optional.arm.FEAT_FHM", 1, 23, "asimdfhm"}, {"hw.optional.arm.FEAT_LSE2", 1, 25, "uscat"},
    {"hw.optional.arm.FEAT_LRCPC2", 1, 26, "ilrcpc"}, {"hw.optional.arm.FEAT_FlagM", 1, 27, "flagm"},
    {"hw.optional.arm.FEAT_SB", 1, 29, "sb"},
    {"hw.optional.arm.FEAT_DPB2", 2, 0, "dcpodp"}, {"hw.optional.arm.FEAT_FlagM2", 2, 7, "flagm2"},
    {"hw.optional.arm.FEAT_FRINTTS", 2, 8, "frint"}, {"hw.optional.arm.FEAT_I8MM", 2, 13, "i8mm"},
    {"hw.optional.arm.FEAT_BF16", 2, 14, "bf16"},
};
static bool linux_cpu_has(const struct linux_cpu_feature *feature)
{
    if (!feature->sysctl) return true;
    int value = 0;
    size_t size = sizeof(value);
    return sysctlbyname(feature->sysctl, &value, &size, NULL, 0) == 0 && value != 0;
}
static unsigned long linux_cpu_hwcap(unsigned word)
{
    static unsigned long caps[3];
    static bool known;
    if (!known) {
        unsigned long fresh[3] = {0};
        for (size_t i = 0; i < sizeof(linux_cpu_features) / sizeof(linux_cpu_features[0]); ++i)
            if (linux_cpu_has(&linux_cpu_features[i]))
                fresh[linux_cpu_features[i].word] |= 1ul << linux_cpu_features[i].bit;
        /* READY_ELF_HWCAP=<hex>[,<hex>] overrides AT_HWCAP[,AT_HWCAP2] (diagnostic). */
        const char *override = getenv("READY_ELF_HWCAP");
        if (override) {
            char *end = NULL;
            fresh[1] = strtoul(override, &end, 16);
            fresh[2] = end && *end == ',' ? strtoul(end + 1, NULL, 16) : 0;
        }
        caps[1] = fresh[1];
        caps[2] = fresh[2];
        known = true;
        fprintf(stderr, "ELF_HWCAP hwcap=0x%lx hwcap2=0x%lx\n", caps[1], caps[2]);
    }
    return caps[word];
}
/* /proc/cpuinfo in the arm64 kernel's format, one block per logical CPU. The
 * implementer is Apple's (0x61); the part number is not readable from user
 * space here (MIDR_EL1 traps), so it is reported as 0: an unknown Apple core. */
static size_t linux_cpuinfo_text(char *text, size_t size)
{
    int cpus = 1;
    size_t length = sizeof(cpus);
    if (sysctlbyname("hw.logicalcpu", &cpus, &length, NULL, 0) != 0 || cpus < 1) cpus = 1;
    char features[512] = "";
    for (size_t i = 0; i < sizeof(linux_cpu_features) / sizeof(linux_cpu_features[0]); ++i)
        if (linux_cpu_has(&linux_cpu_features[i])) {
            if (features[0]) strlcat(features, " ", sizeof(features));
            strlcat(features, linux_cpu_features[i].name, sizeof(features));
        }
    size_t at = 0;
    for (int cpu = 0; cpu < cpus && at + 512 < size; ++cpu)
        at += (size_t)snprintf(text + at, size - at,
                               "processor\t: %d\nBogoMIPS\t: 48.00\nFeatures\t: %s\nCPU implementer\t: 0x61\n"
                               "CPU architecture: 8\nCPU variant\t: 0x0\nCPU part\t: 0x000\nCPU revision\t: 0\n\n",
                               cpu, features);
    return at;
}
static unsigned long shim_getauxval(unsigned long key)
{
    static uint8_t random_bytes[16];
    switch (key) {
    case 6: return LKL_USER_PAGE_SIZE;                 /* AT_PAGESZ */
    case 11: case 12: case 13: case 14: return 0;      /* AT_UID, AT_EUID, AT_GID, AT_EGID: root, as in LKL */
    case 15: return (unsigned long)"aarch64";          /* AT_PLATFORM */
    case 16: return linux_cpu_hwcap(1);                /* AT_HWCAP */
    case 17: return 100;                               /* AT_CLKTCK */
    case 23: return 0;                                 /* AT_SECURE */
    case 25:                                           /* AT_RANDOM */
        if (!random_bytes[0] && !random_bytes[1]) arc4random_buf(random_bytes, sizeof(random_bytes));
        return (unsigned long)random_bytes;
    case 26: return linux_cpu_hwcap(2);                /* AT_HWCAP2 */
    default: return 0;
    }
}
static int shim_cxa_atexit(void (*fn)(void *), void *arg, void *dso)
{ (void)fn; (void)arg; (void)dso; return 0; }
static locale_t shim_newlocale(int mask, const char *name, locale_t base)
{
    (void)mask;
    locale_t result = newlocale(LC_ALL_MASK, name ? name : "C", base);
    fprintf(stderr, "ELF_NEWLOCALE name=%s result=%p\n",
            name ? name : "<null>", (void *)result);
    return result;
}
static size_t shim_mb_cur_max(void) { return MB_CUR_MAX; }
static void *shim_aligned_alloc(size_t alignment, size_t bytes)
{
    void *result = NULL;
    size_t host_alignment = alignment < sizeof(void *) ? sizeof(void *) : alignment;
    int status = posix_memalign(&result, host_alignment, bytes);
#ifdef VULKAN_ELF_PROBE
    if (status) /* only then: a driver asks thousands of times while it compiles a shader */
        fprintf(stderr, "ELF_ALIGNED_ALLOC alignment=%zu host_alignment=%zu bytes=%zu status=%d result=%p\n",
                alignment, host_alignment, bytes, status, result);
#endif
    return status == 0 ? result : NULL;
}
#ifdef VULKAN_ELF_PROBE
static void *shim_malloc(size_t bytes)
{
    void *result = malloc(bytes);
    if (!result)
        fprintf(stderr, "ELF_MALLOC bytes=%zu result=%p\n", bytes, result);
    return result;
}
__attribute__((noreturn)) void elf_abort_with_guest_lr(const void *guest_lr,
                                                       const uintptr_t *guest_fp)
{
    /* abort() raises SIGABRT: a handler the library installed (LLVM's crash
     * recovery) gets it first and normally does not return. */
    (void)linux_signal_raise(6);
    fprintf(stderr, "ELF_ABORT_GUEST_LR address=%p\n", guest_lr);
    uintptr_t stack_top = (uintptr_t)pthread_get_stackaddr_np(pthread_self());
    uintptr_t stack_bottom = stack_top - pthread_get_stacksize_np(pthread_self());
    for (unsigned depth = 0; depth < 24; ++depth) {
        uintptr_t fp = (uintptr_t)guest_fp;
        if (fp < stack_bottom || fp + 16 > stack_top || (fp & 15)) break;
        uintptr_t lr = guest_fp[1];
        const char *path = "<host>";
        uintptr_t offset = 0;
        for (unsigned j = 0; j < elf_range_count; ++j)
            if (lr >= elf_ranges[j].start && lr < elf_ranges[j].end) {
                path = elf_ranges[j].path;
                offset = lr - elf_ranges[j].map.l_addr;
                break;
            }
        fprintf(stderr, "ELF_GUEST_FP depth=%u fp=%p lr=%p offset=0x%lx image=%s\n",
                depth, (const void *)guest_fp, (void *)lr,
                (unsigned long)offset, path);
        uintptr_t next = guest_fp[0];
        if (next <= fp) break;
        guest_fp = (const uintptr_t *)next;
    }
    void *frames[32];
    int count = backtrace(frames, 32);
    fprintf(stderr, "ELF_ABORT_BACKTRACE count=%d\n", count);
    for (int i = 0; i < count; ++i) {
        const char *path = "<host>";
        uintptr_t offset = 0;
        uintptr_t address = (uintptr_t)frames[i];
        for (unsigned j = 0; j < elf_range_count; ++j)
            if (address >= elf_ranges[j].start && address < elf_ranges[j].end) {
                path = elf_ranges[j].path;
                offset = address - elf_ranges[j].map.l_addr;
                break;
            }
        fprintf(stderr, "ELF_ABORT_FRAME index=%d addr=%p offset=0x%lx image=%s\n",
                i, frames[i], (unsigned long)offset, path);
    }
#ifdef READY_ICD_BACKEND
    {
        /* The process ends here: give the device back first, or it is left
         * claimed and unusable until a reboot. */
        extern int ready_linux_gpu_emergency_release_v1(void);
        fprintf(stderr, "ELF_ABORT gpu_emergency_release=%d\n", ready_linux_gpu_emergency_release_v1());
    }
#endif
    _exit(88);
}
static void *shim_calloc(size_t count, size_t bytes)
{
    void *result = calloc(count, bytes);
    if ((count && bytes >= 1024 * 1024 / count) || !result)
        fprintf(stderr, "ELF_CALLOC count=%zu bytes=%zu result=%p\n",
                count, bytes, result);
    return result;
}
static void *shim_realloc(void *old, size_t bytes)
{
    void *result = realloc(old, bytes);
    if (bytes >= 1024 * 1024 || (!result && bytes))
        fprintf(stderr, "ELF_REALLOC old=%p bytes=%zu result=%p\n",
                old, bytes, result);
    return result;
}
static int shim_posix_memalign(void **output, size_t alignment, size_t bytes)
{
    int status = posix_memalign(output, alignment, bytes);
    if (bytes >= 1024 * 1024 || status)
        fprintf(stderr, "ELF_POSIX_MEMALIGN alignment=%zu bytes=%zu status=%d\n",
                alignment, bytes, status);
    return status;
}
#endif
static size_t shim_malloc_usable_size(const void *address)
{ return malloc_size(address); }
static double shim_strtod_l(const char *text, char **end, locale_t locale)
{ (void)locale; return strtod(text, end); }
static wctype_t shim_wctype_l(const char *name, locale_t locale)
{ (void)locale; return wctype(name); }
static int shim_iswctype_l(wint_t value, wctype_t category, locale_t locale)
{ (void)locale; return iswctype(value, category); }
static void *resolve_import(const char *name, bool weak);
static long shim_sysconf(int name)
{
    fprintf(stderr, "NVML_ELF_SYSCONF name=%d\n", name);
    if (name == 30) return LKL_USER_PAGE_SIZE; /* Linux _SC_PAGESIZE */
    if (name == 83 || name == 84) return 1; /* Linux processor counts */
    return -1;
}
#ifdef VULKAN_ELF_PROBE
static int shim_getpagesize(void) { return LKL_USER_PAGE_SIZE; }
/* Linux futex(2) for drivers that call syscall(SYS_futex) directly (Mesa's
 * simple_mtx, util_queue fences, ...). Without it every contended wait
 * returned ENOSYS at once and the caller spun. Waits are process-private
 * (the drivers live in this process) and map to Darwin's os_sync address
 * waits. Ops: WAIT (relative CLOCK_MONOTONIC timeout), WAIT_BITSET (absolute,
 * MONOTONIC or REALTIME with FUTEX_CLOCK_REALTIME), WAKE, WAKE_BITSET; any
 * bitset is treated as "all waiters" (a superset wake is allowed by futex
 * semantics: waiters re-check their word). */
static long futex_errno(int error) { linux_errno = error; return -1; }
static long shim_futex(uint32_t *address, int op, uint32_t value, const struct timespec *timeout)
{
    const int command = op & 127;
    if (!address) return futex_errno(EFAULT);
    if (command == 1 || command == 10) { /* FUTEX_WAKE, FUTEX_WAKE_BITSET */
        if (value == 0) return 0;
        int woken = value == 1 ? os_sync_wake_by_address_any(address, 4, OS_SYNC_WAKE_BY_ADDRESS_NONE)
                               : os_sync_wake_by_address_all(address, 4, OS_SYNC_WAKE_BY_ADDRESS_NONE);
        return woken == 0 ? 1 : 0; /* -1/ENOENT: nobody waited */
    }
    if (command != 0 && command != 9) {
        fprintf(stderr, "ELF_FUTEX unsupported op=%d\n", op);
        return futex_errno(ENOSYS);
    }
    if (__atomic_load_n(address, __ATOMIC_SEQ_CST) != value) return futex_errno(EAGAIN);
    int status;
    if (!timeout) {
        status = os_sync_wait_on_address(address, value, 4, OS_SYNC_WAIT_ON_ADDRESS_NONE);
    } else {
        int64_t left = (int64_t)timeout->tv_sec * 1000000000 + timeout->tv_nsec;
        if (command == 9) { /* absolute deadline on the caller's clock */
            struct timespec now;
            clock_gettime((op & 256) ? CLOCK_REALTIME : CLOCK_MONOTONIC, &now);
            left -= (int64_t)now.tv_sec * 1000000000 + now.tv_nsec;
        }
        if (left <= 0) return futex_errno(ETIMEDOUT);
        status = os_sync_wait_on_address_with_timeout(address, value, 4, OS_SYNC_WAIT_ON_ADDRESS_NONE,
                                                      OS_CLOCK_MACH_ABSOLUTE_TIME, (uint64_t)left);
    }
    if (status >= 0) return 0;
    return futex_errno(errno == ETIMEDOUT ? ETIMEDOUT : errno == EINTR ? EINTR : errno == EFAULT ? EFAULT : EAGAIN);
}
static long shim_syscall(long number, long a1, long a2, long a3,
                         long a4, long a5, long a6)
{
    if (number == 178) { /* Linux arm64 gettid */
        uint64_t tid = 0;
        int status = pthread_threadid_np(NULL, &tid);
        if (status == 0) return (long)tid;
        linux_errno = status;
        return -1;
    }
    if (number == 172) return getpid(); /* Linux arm64 getpid */
    if (number == 98) return shim_futex((uint32_t *)a1, (int)a2, (uint32_t)a3, (const struct timespec *)a4);
    fprintf(stderr, "ELF_SYSCALL nr=%ld args=0x%lx,0x%lx,0x%lx,0x%lx,0x%lx,0x%lx\n",
            number, (unsigned long)a1, (unsigned long)a2,
            (unsigned long)a3, (unsigned long)a4,
            (unsigned long)a5, (unsigned long)a6);
    linux_errno = ENOSYS;
    return -1;
}
#endif
static int host_sched_policy(int linux_policy)
{
    return linux_policy == 1 ? SCHED_FIFO :
        linux_policy == 2 ? SCHED_RR : SCHED_OTHER;
}
static int shim_sched_get_priority_max(int linux_policy)
{
    int result = sched_get_priority_max(host_sched_policy(linux_policy));
    linux_errno = errno;
    fprintf(stderr, "ELF_SCHED_PRIORITY_MAX policy=%d result=%d\n",
            linux_policy, result);
    return result;
}
static int shim_sched_get_priority_min(int linux_policy)
{
    int result = sched_get_priority_min(host_sched_policy(linux_policy));
    linux_errno = errno;
    return result;
}
#ifdef VULKAN_ELF_PROBE
/* glibc AArch64 sigset_t is 128 bytes; Darwin's sigset_t is 4 bytes. */
/* Linux (asm-generic) signal numbers <-> Darwin's. */
static int linux_signal_to_host(int number)
{
    switch (number) {
    case 7: return SIGBUS;
    case 10: return SIGUSR1;
    case 12: return SIGUSR2;
    case 16: return 0;          /* SIGSTKFLT */
    case 17: return SIGCHLD;
    case 18: return SIGCONT;
    case 19: return SIGSTOP;
    case 20: return SIGTSTP;
    case 23: return SIGURG;
    case 29: return SIGIO;
    case 30: return 0;          /* SIGPWR */
    case 31: return SIGSYS;
    default: return number > 0 && number < 32 ? number : 0; /* no real-time signals */
    }
}
static int host_signal_to_linux(int number)
{
    switch (number) {
    case SIGBUS: return 7;
    case SIGUSR1: return 10;
    case SIGUSR2: return 12;
    case SIGCHLD: return 17;
    case SIGCONT: return 18;
    case SIGSTOP: return 19;
    case SIGTSTP: return 20;
    case SIGURG: return 23;
    case SIGIO: return 29;
    case SIGSYS: return 31;
    case SIGEMT: case SIGINFO: return 0;
    default: return number > 0 && number < 32 ? number : 0;
    }
}
/* Synchronous fault signals cannot be held off: Linux forces them through a
 * blocked mask (the fault kills the process), while XNU would leave the
 * fault pending and re-run the faulting instruction forever. */
static bool host_fault_signal(int number)
{
    return number == SIGSEGV || number == SIGBUS || number == SIGILL || number == SIGTRAP || number == SIGFPE;
}
static int shim_sigemptyset(uint64_t *set)
{ if (!set) { linux_errno = EINVAL; return -1; } memset(set, 0, 128); return 0; }
static int shim_sigfillset(uint64_t *set)
{ if (!set) { linux_errno = EINVAL; return -1; } memset(set, 0xff, 128); return 0; }
static int shim_sigaddset(uint64_t *set, int number)
{
    if (!set || number <= 0 || number > 64) { linux_errno = EINVAL; return -1; }
    set[(number - 1) / 64] |= UINT64_C(1) << ((number - 1) % 64);
    return 0;
}
static int shim_sigdelset(uint64_t *set, int number)
{
    if (!set || number <= 0 || number > 64) { linux_errno = EINVAL; return -1; }
    set[(number - 1) / 64] &= ~(UINT64_C(1) << ((number - 1) % 64));
    return 0;
}
static int shim_sigismember(const uint64_t *set, int number)
{
    if (!set || number <= 0 || number > 64) { linux_errno = EINVAL; return -1; }
    return !!(set[(number - 1) / 64] & (UINT64_C(1) << ((number - 1) % 64)));
}
static int shim_pthread_sigmask(int how, const uint64_t *set, uint64_t *oldset)
{
    int host_how = how == 0 ? SIG_BLOCK : how == 1 ? SIG_UNBLOCK :
                   how == 2 ? SIG_SETMASK : -1;
    if (host_how < 0) return EINVAL;
    sigset_t host_set = 0, host_old = 0;
    if (set) for (int n = 1; n <= 64; ++n)
        if (set[(n - 1) / 64] & (UINT64_C(1) << ((n - 1) % 64))) {
            int mapped = linux_signal_to_host(n);
            if (mapped && !(host_fault_signal(mapped) && host_how != SIG_UNBLOCK))
                (void)sigaddset(&host_set, mapped);
        }
    int result = pthread_sigmask(host_how, set ? &host_set : NULL,
                                 oldset ? &host_old : NULL);
    if (!result && oldset) {
        memset(oldset, 0, 128);
        for (int n = 1; n <= 64; ++n) {
            int mapped = linux_signal_to_host(n);
            if (mapped && sigismember(&host_old, mapped) == 1)
                oldset[(n - 1) / 64] |= UINT64_C(1) << ((n - 1) % 64);
        }
    }
    fprintf(stderr, "ELF_PTHREAD_SIGMASK how=%d result=%d\n", how, result);
    return result;
}
static int shim_sigprocmask(int how, const uint64_t *set, uint64_t *oldset)
{
    int result = shim_pthread_sigmask(how, set, oldset);
    if (result) { linux_errno = result; return -1; }
    return 0;
}

/* --- signal dispositions of the Linux libraries -----------------------------
 * Linux libraries install handlers for synchronous signals. LLVM's
 * CrashRecoveryContext, inside GPU shader compilers, is the important one: a
 * compiler pass that cannot handle its input reports a fatal error through a
 * deliberate trap, and the handler for SIGTRAP (also SIGILL, SIGSEGV, SIGBUS,
 * SIGFPE, SIGABRT) longjmps back so the compiler can take another path.
 * Without the handler that trap is simply the end of the process.
 *
 * The host process owns the real dispositions, so the libraries' actions are
 * kept here. The host's handlers offer each synchronous signal raised in
 * Linux library code to ready_linux_elf_signal_v1 first; raise() and abort()
 * from a library reach its handler directly. */
struct linux_sigaction { uint64_t handler; uint64_t mask[16]; int32_t flags; int32_t pad; uint64_t restorer; };
_Static_assert(sizeof(struct linux_sigaction) == 152, "glibc AArch64 struct sigaction");
#define LINUX_SA_SIGINFO 0x4
#define LINUX_SA_RESTART 0x10000000
#define LINUX_SA_NODEFER 0x40000000
#define LINUX_SA_RESETHAND ((int32_t)0x80000000)
static struct linux_sigaction linux_actions[65];
static _Atomic uint64_t linux_actions_given[2]; /* the signals whose action a library has set */
static pthread_mutex_t linux_action_lock = PTHREAD_MUTEX_INITIALIZER;

struct linux_siginfo { int32_t signo, error, code, pad; uint64_t address; uint8_t rest[104]; };
_Static_assert(sizeof(struct linux_siginfo) == 128, "Linux siginfo_t");
struct linux_fpsimd { uint32_t magic, size, fpsr, fpcr; __uint128_t vregs[32]; };
struct linux_ucontext {
    uint64_t flags, link;
    uint64_t stack_sp; int32_t stack_flags, stack_pad; uint64_t stack_size;
    uint64_t sigmask[16];
    uint64_t pad;
    uint64_t fault_address, regs[31], sp, pc, pstate;
    uint64_t pad2;
    /* Linux reserves 4096 bytes for extension records; only the FP/SIMD
     * record and its terminator are provided here, so a handler on a small
     * signal stack does not cost a page of it. */
    uint8_t reserved[sizeof(struct linux_fpsimd) + 16];
};
_Static_assert(offsetof(struct linux_ucontext, fault_address) == 176, "glibc AArch64 ucontext_t");
_Static_assert(offsetof(struct linux_ucontext, reserved) == 464, "glibc AArch64 ucontext_t");

static int linux_sigaction_set(int number, const struct linux_sigaction *action, struct linux_sigaction *old)
{
    if (number <= 0 || number > 64 || (action && (number == 9 || number == 19))) { linux_errno = EINVAL; return -1; }
    pthread_mutex_lock(&linux_action_lock);
    if (old) *old = linux_actions[number];
    if (action) {
        linux_actions[number] = *action;
        atomic_fetch_or(&linux_actions_given[number / 64], UINT64_C(1) << (number % 64));
    }
    pthread_mutex_unlock(&linux_action_lock);
    if (action)
        fprintf(stderr, "ELF_SIGACTION signal=%d handler=0x%llx flags=0x%x\n", number,
                (unsigned long long)action->handler, (unsigned)action->flags);
    linux_errno = 0;
    return 0;
}

static void linux_mask_to_host(const uint64_t *mask, sigset_t *host)
{
    for (int n = 1; n <= 64; ++n)
        if (mask[(n - 1) / 64] & (UINT64_C(1) << ((n - 1) % 64))) {
            const int mapped = linux_signal_to_host(n);
            if (mapped && !host_fault_signal(mapped)) (void)sigaddset(host, mapped);
        }
}

/* raise()/abort() from a library: its handler runs in place. */
static bool linux_signal_run(int number, const struct linux_siginfo *told);
static bool linux_signal_raise(int number)
{
    const struct linux_siginfo info = {.signo = number, .code = -6 /* SI_TKILL */};
    return linux_signal_run(number, &info);
}
static bool linux_signal_run(int number, const struct linux_siginfo *told)
{
    if (number <= 0 || number > 64) return false;
    const struct linux_sigaction action = linux_actions[number];
    if (action.handler <= 1) return false;                     /* SIG_DFL, SIG_IGN */
    if (action.flags & LINUX_SA_RESETHAND) linux_actions[number].handler = 0;
    sigset_t block, entry;
    sigemptyset(&block);
    linux_mask_to_host(action.mask, &block);
    const int host = linux_signal_to_host(number);
    if (host && !(action.flags & LINUX_SA_NODEFER) && !host_fault_signal(host)) (void)sigaddset(&block, host);
    (void)pthread_sigmask(SIG_BLOCK, &block, &entry);
    struct linux_siginfo info = *told;
    struct linux_ucontext *context = calloc(1, sizeof(*context));
    ((void (*)(int, void *, void *))(uintptr_t)action.handler)(number, &info, context);
    free(context);
    (void)pthread_sigmask(SIG_SETMASK, &entry, NULL);
    return true;
}

#ifdef READY_ISOLATED_ICD_LAB
static bool elf_root(void);
/* A write to a pipe or a socket whose reader is gone (EPIPE from the client's own pipes and sockets): Linux also
 * sends the writing thread SIGPIPE, unless the call said MSG_NOSIGNAL. Blocked, it changes nothing here (Linux
 * would keep it for later); ignored, nothing; a handler that a library installed runs now, on this thread, with
 * Linux's siginfo for a signal the kernel sends on the caller's behalf (SI_USER, this process, the user the
 * libraries see); the default action ends the process. While no library has set an action the program's own
 * applies, because on Linux the libraries live in the program and share its dispositions: the Mac's signal goes
 * to this thread and macOS does what the program asked for. */
static void linux_broken_pipe(void)
{
    sigset_t held;
    sigemptyset(&held);
    (void)pthread_sigmask(SIG_SETMASK, NULL, &held);
    const bool given = atomic_load(&linux_actions_given[0]) >> 13 & 1;
    const uint64_t handler = linux_actions[13].handler;
    if (sigismember(&held, SIGPIPE) == 1) { fprintf(stderr, "ELF_SIGPIPE action=blocked\n"); return; }
    if (given && handler == 1) { fprintf(stderr, "ELF_SIGPIPE action=ignored\n"); return; }
    if (given && handler > 1) {
        const struct linux_siginfo info = {.signo = 13, .code = 0 /* SI_USER */,
                                           .address = (uint32_t)getpid() | (uint64_t)(elf_root() ? 0 : getuid()) << 32 /* si_pid, si_uid */};
        fprintf(stderr, "ELF_SIGPIPE action=handler\n");
        (void)linux_signal_run(13, &info);
        return;
    }
    fprintf(stderr, "ELF_SIGPIPE action=%s\n", given ? "default" : "program");
    if (given) (void)signal(SIGPIPE, SIG_DFL); /* a library asked for Linux's default: the process ends */
    (void)pthread_kill(pthread_self(), SIGPIPE);
}
#endif
/* The result of a write or a send: with EPIPE, the signal too. */
static long linux_pipe_result(long result, bool silent)
{
#ifdef READY_ISOLATED_ICD_LAB
    if (result == -1 && linux_errno == 32 /* EPIPE */ && !silent) { linux_broken_pipe(); linux_errno = 32; }
#else
    (void)silent;
#endif
    return result;
}

static bool elf_code_address(uintptr_t address)
{
#ifdef VULKAN_ELF_PROBE
    for (unsigned i = 0; i < elf_range_count; ++i)
        if (address >= elf_ranges[i].start && address < elf_ranges[i].end) return true;
#ifdef READY_ELF_AOT
    return elf_aot_sequence(address);
#else
    if (host_veneers && address >= (uintptr_t)host_veneers && address < (uintptr_t)host_veneers + host_veneer_bytes)
        return true;
#endif
#endif
#ifndef READY_ELF_AOT
    return thunks && address >= (uintptr_t)thunks && address < (uintptr_t)thunks + thunk_bytes;
#endif
}

/* Called by the host's signal handlers, in signal context, before they act
 * on a synchronous signal. True: a Linux library's handler took it and
 * returned (the instruction is retried, as on Linux). A handler that leaves
 * with longjmp never comes back here; elf_longjmp_prepare then puts the
 * thread's signal state in order. */
/* The Linux handler call, with a Linux context built from the host's. Kept
 * out of line: its frame (about 1 KiB) is paid only when a handler runs. */
__attribute__((noinline)) static void linux_signal_deliver(int signal, int number, const struct linux_sigaction *action,
                                                           siginfo_t *info, ucontext_t *uc)
{
    if (action->flags & LINUX_SA_RESETHAND) linux_actions[number].handler = 0;
#ifdef READY_ELF_AOT
    /* The interrupted library code can have a live x18 in the slot; the handler has its own use for it. */
    const uint64_t guest_x18 = *elf_x18_slot();
#endif
    /* The mask a Linux handler starts with: the interrupted one, the
     * action's, and the signal itself. */
    sigset_t run = uc->uc_sigmask, entry;
    linux_mask_to_host(action->mask, &run);
    if (!(action->flags & LINUX_SA_NODEFER)) (void)sigaddset(&run, signal);
    (void)pthread_sigmask(SIG_SETMASK, &run, &entry);

    struct linux_siginfo linux_info = {.signo = number, .error = info ? info->si_errno : 0,
                                       .code = info ? info->si_code : 0,
                                       .address = info ? (uint64_t)(uintptr_t)info->si_addr : 0};
    struct linux_ucontext linux_context;
    memset(&linux_context, 0, sizeof(linux_context));
    linux_context.fault_address = uc->uc_mcontext->__es.__far;
    memcpy(linux_context.regs, uc->uc_mcontext->__ss.__x, 29 * sizeof(uint64_t));
#ifdef READY_ELF_AOT
    linux_context.regs[18] = guest_x18;
#endif
    linux_context.regs[29] = uc->uc_mcontext->__ss.__fp;
    linux_context.regs[30] = uc->uc_mcontext->__ss.__lr;
    linux_context.sp = uc->uc_mcontext->__ss.__sp;
    linux_context.pc = uc->uc_mcontext->__ss.__pc;
    linux_context.pstate = uc->uc_mcontext->__ss.__cpsr;
    struct linux_fpsimd *fpsimd = (struct linux_fpsimd *)linux_context.reserved;
    fpsimd->magic = UINT32_C(0x46508001);
    fpsimd->size = sizeof(*fpsimd);
    fpsimd->fpsr = uc->uc_mcontext->__ns.__fpsr;
    fpsimd->fpcr = uc->uc_mcontext->__ns.__fpcr;
    memcpy(fpsimd->vregs, uc->uc_mcontext->__ns.__v, sizeof(fpsimd->vregs));

    ((void (*)(int, void *, void *))(uintptr_t)action->handler)(number, &linux_info, &linux_context);

    /* The handler returned: resume with the context it left. */
#ifdef READY_ELF_AOT
    *elf_x18_slot() = linux_context.regs[18];
#endif
    memcpy(uc->uc_mcontext->__ss.__x, linux_context.regs, 29 * sizeof(uint64_t));
    uc->uc_mcontext->__ss.__fp = linux_context.regs[29];
    uc->uc_mcontext->__ss.__lr = linux_context.regs[30];
    uc->uc_mcontext->__ss.__sp = linux_context.sp;
    uc->uc_mcontext->__ss.__pc = linux_context.pc;
    uc->uc_mcontext->__ss.__cpsr = (uint32_t)linux_context.pstate;
    uc->uc_mcontext->__ns.__fpsr = fpsimd->fpsr;
    uc->uc_mcontext->__ns.__fpcr = fpsimd->fpcr;
    memcpy(uc->uc_mcontext->__ns.__v, fpsimd->vregs, sizeof(fpsimd->vregs));
    (void)pthread_sigmask(SIG_SETMASK, &entry, NULL);
}

/* Called by the host's signal handlers, in signal context, before they act
 * on a synchronous signal; it runs for every such signal in the process, so
 * the common path (no Linux handler, or not Linux code) touches almost no
 * stack. True: a Linux library's handler took it and returned (the
 * instruction is retried, as on Linux). A handler that leaves with longjmp
 * never comes back here; elf_longjmp_prepare then puts the thread's signal
 * state in order. */
__attribute__((visibility("default"))) bool ready_linux_elf_signal_v1(int signal, siginfo_t *info, void *context);
bool ready_linux_elf_signal_v1(int signal, siginfo_t *info, void *context)
{
    ucontext_t *uc = context;
    if (!uc || !uc->uc_mcontext) return false;
#ifdef READY_ICD_BACKEND
    {
        /* Kernel module code reading a privileged ID register: completed by
         * the Linux GPU subsystem (the host's handlers reach it through this
         * entry once an application has installed its own). */
        extern bool ready_linux_kernel_sysreg_access(int signal, ucontext_t *uc);
        if (signal == SIGILL && ready_linux_kernel_sysreg_access(signal, uc)) return true;
    }
#endif
    const int number = host_signal_to_linux(signal);
    if (!number || linux_actions[number].handler <= 1) return false;
    /* Only for code of the Linux libraries: their text, or a host routine
     * they called directly. Everything else keeps the host's handling. */
    if (!elf_code_address(uc->uc_mcontext->__ss.__pc) && !elf_code_address(uc->uc_mcontext->__ss.__lr)) return false;
    const struct linux_sigaction action = linux_actions[number];
    linux_signal_deliver(signal, number, &action, info, uc);
    return true;
}

/* elf_setjmp.S: sigsetjmp(buf, nonzero) keeps the signal mask at +176. */
__attribute__((used, visibility("hidden"))) void elf_jmp_save_mask(uint8_t *buffer);
void elf_jmp_save_mask(uint8_t *buffer)
{
    sigset_t mask;
    (void)pthread_sigmask(SIG_SETMASK, NULL, &mask);
    memcpy(buffer + 176, &mask, sizeof(mask));
}

/* elf_setjmp.S, before longjmp restores the registers. A longjmp out of a
 * signal handler skips the kernel's return path: if the handler ran on the
 * alternate signal stack and the target is not on it, tell the kernel the
 * thread has left that stack (as Darwin's own siglongjmp does), or the next
 * signal would be delivered on whatever stack is current. */
extern int __sigreturn(ucontext_t *, int, uintptr_t);
__attribute__((used, visibility("hidden"))) void elf_longjmp_prepare(uint8_t *buffer);
void elf_longjmp_prepare(uint8_t *buffer)
{
    int saved;
    memcpy(&saved, buffer + 168, sizeof(saved));
    if (saved) {
        sigset_t mask;
        memcpy(&mask, buffer + 176, sizeof(mask));
        (void)pthread_sigmask(SIG_SETMASK, &mask, NULL);
    }
    stack_t alternate;
    if (sigaltstack(NULL, &alternate) == 0 && (alternate.ss_flags & SS_ONSTACK)) {
        uintptr_t target;
        memcpy(&target, buffer + 96, sizeof(target));
        if (target < (uintptr_t)alternate.ss_sp || target >= (uintptr_t)alternate.ss_sp + alternate.ss_size)
            (void)__sigreturn(NULL, (int)0x80000000 /* UC_RESET_ALT_STACK */, 0);
    }
}
static size_t elf_mmap_aligned_size(size_t length, size_t page_size)
{
    if (length > SIZE_MAX - (page_size - 1)) return 0;
    return (length + page_size - 1) & ~(page_size - 1);
}

#ifdef NVML_EMBEDDED
struct elf_mmap_record {
    uintptr_t begin, end;
    bool lkl;
};
static struct elf_mmap_record *elf_mmaps;
static size_t elf_mmap_count, elf_mmap_capacity;
static pthread_mutex_t elf_mmap_lock = PTHREAD_MUTEX_INITIALIZER;

/* Ranges on each side are disjoint, so removing one interval can split at
 * most one record per side. Hold this lock across the matching VM calls. */
static bool reserve_elf_mmap_records(void)
{
    if (elf_mmap_capacity - elf_mmap_count >= 3) return true;
    if (elf_mmap_capacity > SIZE_MAX / sizeof(*elf_mmaps) / 2) return false;
    const size_t capacity = elf_mmap_capacity ? elf_mmap_capacity * 2 : 64;
    struct elf_mmap_record *records = realloc(elf_mmaps, capacity * sizeof(*records));
    if (!records) return false;
    elf_mmaps = records;
    elf_mmap_capacity = capacity;
    return true;
}

static void forget_elf_mappings(uintptr_t begin, uintptr_t end, bool lkl)
{
    if (begin == end) return;
    for (size_t i = 0; i < elf_mmap_count;) {
        struct elf_mmap_record *map = &elf_mmaps[i];
        if (map->lkl != lkl || end <= map->begin || begin >= map->end) {
            ++i;
        } else if (begin <= map->begin && end >= map->end) {
            *map = elf_mmaps[--elf_mmap_count];
        } else if (begin <= map->begin) {
            map->begin = end;
            ++i;
        } else {
            if (end < map->end)
                elf_mmaps[elf_mmap_count++] = (struct elf_mmap_record){end, map->end, lkl};
            map->end = begin;
            ++i;
        }
    }
}

static void remember_elf_mapping(uintptr_t begin, size_t length, bool lkl)
{
    forget_elf_mappings(begin, begin + length, lkl);
    elf_mmaps[elf_mmap_count++] = (struct elf_mmap_record){begin, begin + length, lkl};
}

#ifndef READY_ISOLATED_ICD_LAB
/* For the host fault handler (ready_linux_gpu_user_fault_v1), in signal context: 1 when
 * `address` lies in a mapping this process's ELF loader made through LKL (route=lkl, e.g.
 * nvidia-uvm's managed ranges inside CUDA's reservation, outside LKL's user window), 0 when
 * not, -1 when the registry stayed busy. Only trylock, an atomic compare: it never blocks,
 * allocates or prints, and a thread that faulted while holding the lock gets -1 after the
 * bounded wait instead of a deadlock. In process only: a client library has no such kernel. */
int linux_elf_lkl_mapping_contains(uintptr_t address);
int linux_elf_lkl_mapping_contains(uintptr_t address)
{
    for (unsigned attempt = 0; attempt < 2000; ++attempt) {
        if (pthread_mutex_trylock(&elf_mmap_lock) == 0) {
            int found = 0;
            for (size_t i = 0; i < elf_mmap_count && !found; ++i)
                found = elf_mmaps[i].lkl && address >= elf_mmaps[i].begin && address < elf_mmaps[i].end;
            pthread_mutex_unlock(&elf_mmap_lock);
            return found;
        }
        const struct timespec pause = {0, 1000 * 1000};
        (void)nanosleep(&pause, NULL);
    }
    return -1;
}
#endif

/* LKL's user address space, as the host sees it (LKL_MMU_HOST_ACCESS). */
static inline bool lkl_user_window(uintptr_t address)
#ifdef READY_ISOLATED_ICD_LAB
{ return address && false; } /* that kernel is in another process */
#else
{ return address >= UINT64_C(0x7000000000) && address < UINT64_C(0x7080000000); } /* CONFIG_LKL_TASK_UNMAPPED_BASE..CONFIG_LKL_MEMORY_START */
#endif
int lkl_darwin_mmu_adopt(void *base, size_t length);
void lkl_darwin_mmu_disown(void *base, size_t length);
#endif
static void elf_backtrace(const char *what);
#ifdef READY_ISOLATED_ICD_LAB
/* The whole range lies in what shim_mmap64 gave out and nobody returned. */
static bool own_elf_mapping(uintptr_t begin, size_t length)
{
    const size_t whole = elf_mmap_aligned_size(length, (size_t)getpagesize());
    if (!whole || begin % (size_t)getpagesize() || begin > UINTPTR_MAX - whole) return false;
    const uintptr_t end = begin + whole;
    pthread_mutex_lock(&elf_mmap_lock);
    for (size_t i = 0; begin < end && i < elf_mmap_count;) {
        const struct elf_mmap_record *map = &elf_mmaps[i++];
        if (map->lkl || begin < map->begin || begin >= map->end) continue;
        begin = map->end;
        i = 0;
    }
    pthread_mutex_unlock(&elf_mmap_lock);
    return begin >= end;
}
#endif
static void *shim_mmap64(void *address, size_t length, int prot, int flags,
                         int fd, int64_t offset)
{
#ifdef READY_ISOLATED_ICD_LAB
    /* No client can import device pages, and a fixed mapping only replaces a
     * range that these libraries got here before: CUDA reserves its address
     * space first and then places memory in it. */
    const bool replaced = (flags & 0x10) && own_elf_mapping((uintptr_t)address, length);
    /* A file of the private directories on the Mac (libcuda maps the index of its compute cache, shared and
     * writable) is no device page: macOS maps it below, as Linux maps a regular file. */
    const bool host_file = host_fd(fd) && !(flags & 0x20) && (replaced || !(flags & 0x10));
#ifdef READY_LKL_CONTROL_LAB
    /* A fixed mapping replaces what was there: a managed range of CUDA ends there (ManagedClient.inc). */
    extern void rk_elf_unmapped(void *, size_t);
    if (replaced) rk_elf_unmapped(address, length);
#endif
    if (!host_file && (((flags & 0x10) && !replaced) || !(flags & 0x20))) {
#ifdef READY_LKL_CONTROL_LAB
        extern bool rk_elf_mmap(void *, int, size_t, int, int, int64_t, void **);
        void *view;
        if ((replaced || !(flags & 0x10)) && rk_elf_mmap(address, fd, length, prot, flags, offset, &view)) {
            linux_errno = 0;
            return view;
        }
#endif
        extern void lab_icd_refused(int);
        lab_icd_refused(0);
        linux_errno = 13;
        return MAP_FAILED;
    }
#endif
#ifdef READY_ELF_AOT
    if (prot & 4) { /* this process makes no code */
        fprintf(stderr, "READY_ELF_AOT executable memory refused bytes=%zu\n", length);
        return linux_errno = 13 /* EACCES */, MAP_FAILED;
    }
#endif
    void *result;
    if (length >= (16u << 20)) elf_backtrace("mmap");
    bool attempted_lkl = false;
    const size_t host_page = (size_t)getpagesize();
    const size_t host_length = elf_mmap_aligned_size(length, host_page);
    if (!host_length) {
        linux_errno = EINVAL;
        return MAP_FAILED;
    }
#ifdef NVML_EMBEDDED
    const size_t aligned_lkl_length = elf_mmap_aligned_size(length, LKL_USER_PAGE_SIZE);
    if (!aligned_lkl_length) {
        linux_errno = EINVAL;
        return MAP_FAILED;
    }
    bool from_lkl = false;
    pthread_mutex_lock(&elf_mmap_lock);
    if (!reserve_elf_mmap_records()) {
        pthread_mutex_unlock(&elf_mmap_lock);
        linux_errno = ENOMEM;
        return MAP_FAILED;
    }
    /* Fixed mappings inside LKL's user window belong to LKL: CUDA/UVM reserve
     * or release ranges there (MAP_FIXED|MAP_ANONYMOUS), and a host mapping
     * would silently replace memory the kernel still maps. */
    const bool fixed_in_window = (flags & 0x10) && lkl_user_window((uintptr_t)address);
    if (host_fd(fd) && !(flags & 0x20)) {
        /* A file in a host directory: the host maps it. Linux wants a shared or a private mapping, not both
         * or neither, and a length; the rest (the offset on a page, write only through a descriptor open for
         * writing, a directory) macOS refuses with the same errors. */
        int host_flags = (flags & 1) ? MAP_SHARED : MAP_PRIVATE;
        if (flags & 0x10) host_flags |= MAP_FIXED;
        if (!length || (flags & 3) == 0 || (flags & 3) == 3) { errno = EINVAL; result = MAP_FAILED; }
        else result = mmap(address, length, prot, host_flags, host_real(fd), offset);
        linux_errno = result == MAP_FAILED ? host_linux_errno(errno) : 0;
        char mapped[1024] = "";
        if (fcntl(host_real(fd), F_GETPATH, mapped)) mapped[0] = 0;
        fprintf(stderr, "ELF_MMAP_FILE path=%s bytes=%zu prot=%d shared=%d offset=%lld errno=%d\n", mapped, length, prot, flags & 1,
                (long long)offset, linux_errno);
    } else if ((fd >= 0 && !(flags & 0x20)) || fixed_in_window) {
        attempted_lkl = true;
#ifdef LKL_MMU_HOST_ACCESS
        /* LKL's MMU cannot take a fault from host code: build every PTE now.
         * VM_PFNMAP device mappings are populated by remap_pfn_range anyway. */
        flags |= 0x8000; /* Linux MAP_POPULATE */
#endif
        /* lkl_sys_mmap() turns the byte offset into 4 KiB units, but LKL's
         * mmap takes it in units of the kernel's own page (64 KiB here).
         * Linux requires a page-aligned offset: keep that check. */
        if (offset & (LKL_USER_PAGE_SIZE - 1))
            result = (void *)(intptr_t)-EINVAL;
        else if ((flags & 0x20) && !prot)
            /* An inaccessible reservation: nothing for the host to populate. */
            result = (void *)lkl_sys_mmap_pgoff((long)address, length, prot, flags & ~0x8000, -1, 0);
        else
            result = (void *)lkl_sys_mmap_pgoff((long)address, length, prot, flags, (flags & 0x20) ? -1 : fd,
                                                (long)(offset / LKL_USER_PAGE_SIZE));
        intptr_t raw = (intptr_t)result;
        if (raw < 0 && raw >= -4095) {
            linux_errno = (int)-raw;
            result = MAP_FAILED;
        } else {
            linux_errno = 0;
            from_lkl = true;
        }
    } else
#endif
    {
        int host_flags = (flags & 1) ? MAP_SHARED : MAP_PRIVATE;
        if (flags & 0x20) host_flags |= MAP_ANON;
        if (flags & 0x10) host_flags |= MAP_FIXED;
        if (LKL_USER_PAGE_SIZE > host_page && !(flags & 0x10) && !address && (flags & 0x20)) {
            /* A Linux kernel with larger pages returns addresses aligned to
             * them: reserve extra and trim to the Linux page boundary. */
            const size_t extra = LKL_USER_PAGE_SIZE - host_page;
            char *raw = host_length <= SIZE_MAX - extra
                ? mmap(NULL, host_length + extra, prot, host_flags, -1, 0) : MAP_FAILED;
            if (host_length > SIZE_MAX - extra) errno = EINVAL;
            result = raw;
            if (raw != MAP_FAILED) {
                char *aligned = (char *)(((uintptr_t)raw + LKL_USER_PAGE_SIZE - 1) &
                                         ~(uintptr_t)(LKL_USER_PAGE_SIZE - 1));
                if (aligned > raw) (void)munmap(raw, (size_t)(aligned - raw));
                const size_t tail = extra - (size_t)(aligned - raw);
                if (tail) (void)munmap(aligned + host_length, tail);
                result = aligned;
            }
        } else {
            result = mmap(address, length, prot, host_flags,
                          flags & 0x20 ? -1 : fd, offset);
        }
        linux_errno = result == MAP_FAILED ? errno : 0;
#ifdef NVML_EMBEDDED
        /* An inaccessible anonymous reservation outside Linux's window: the
         * library will place fixed mappings in it (CUDA's unified address
         * space maps device memory there). Linux may map inside it. */
        if (result != MAP_FAILED && (flags & 0x20) && !prot && !(flags & 0x10))
            (void)lkl_darwin_mmu_adopt(result, host_length);
#endif
    }
#ifdef NVML_EMBEDDED
    if (result != MAP_FAILED) {
        const uintptr_t begin = (uintptr_t)result;
        const size_t mapped = from_lkl ? aligned_lkl_length : host_length;
        remember_elf_mapping(begin, mapped, from_lkl);
    }
    pthread_mutex_unlock(&elf_mmap_lock);
#endif
    fprintf(stderr, "ELF_MMAP64 addr=%p length=%zu prot=0x%x flags=0x%x fd=%d offset=0x%llx result=%p errno=%d route=%s\n",
            address, length, prot, flags, fd, (unsigned long long)offset,
            result, linux_errno, attempted_lkl ? "lkl" : "darwin");
    return result;
}
#ifdef NVML_EMBEDDED
static void unmap_tracked_lkl_mappings(void)
{
    pthread_mutex_lock(&elf_mmap_lock);
    for (size_t i = elf_mmap_count; i-- > 0;) {
        const struct elf_mmap_record map = elf_mmaps[i];
        if (!map.lkl) continue;
        const size_t length = map.end - map.begin;
        long result = lkl_sys_munmap((long)map.begin, length);
        fprintf(stderr, "NVML_ELF_CLEANUP_MUNMAP addr=%p length=%zu result=%ld\n",
                (void *)map.begin, length, result);
        if (!result) elf_mmaps[i] = elf_mmaps[--elf_mmap_count];
    }
    pthread_mutex_unlock(&elf_mmap_lock);
}
#endif
/* READY_ELF_BT=1: the callers of a large munmap (frame-pointer chain), to find
 * in a library's code the path that gives a reservation back. Addresses map
 * to libraries with the ELF_IMAGE lines. */
static void elf_backtrace(const char *what)
{
    static int on = -1;
    if (on < 0) on = getenv("READY_ELF_BT") != NULL;
    if (!on) return;
    char line[512];
    int used = snprintf(line, sizeof(line), "ELF_BT %s", what);
    const uintptr_t *frame = __builtin_frame_address(0);
    for (unsigned depth = 0; depth < 20 && frame && used < (int)sizeof(line) - 24; ++depth) {
        uintptr_t pair[2] = {0, 0};
        mach_vm_size_t got = 0;
        if (mach_vm_read_overwrite(mach_task_self(), (mach_vm_address_t)frame, sizeof(pair),
                                   (mach_vm_address_t)pair, &got) != KERN_SUCCESS) break;
        used += snprintf(line + used, sizeof(line) - (size_t)used, " %#lx", (unsigned long)pair[1]);
        if (pair[0] <= (uintptr_t)frame) break;
        frame = (const uintptr_t *)pair[0];
    }
    fprintf(stderr, "%s\n", line);
}
static int elf_munmap(void *address, size_t length, bool release_host)
{
    if (length >= (16u << 20)) elf_backtrace("munmap");
#if defined(READY_ISOLATED_ICD_LAB) && defined(READY_LKL_CONTROL_LAB)
    {
        /* CUDA's managed ranges there end, here and in the owner (ManagedClient.inc). */
        extern void rk_elf_unmapped(void *, size_t);
        rk_elf_unmapped(address, length);
    }
#endif
#ifdef NVML_EMBEDDED
    const size_t host_page = (size_t)getpagesize();
    const uintptr_t begin = (uintptr_t)address;
    const size_t host_length = elf_mmap_aligned_size(length, host_page);
    if (!host_length || begin % host_page || begin > UINTPTR_MAX - host_length) {
        linux_errno = EINVAL;
        return -1;
    }
    const uintptr_t host_end = begin + host_length;
    bool starts_in_lkl = false, releases_host_range = false;
    uintptr_t lkl_overlap_begin = host_end, lkl_overlap_end = begin;
    pthread_mutex_lock(&elf_mmap_lock);
    for (size_t i = 0; i < elf_mmap_count; ++i) {
        const struct elf_mmap_record map = elf_mmaps[i];
        if (!map.lkl) {
            releases_host_range |= map.begin == begin && map.end <= host_end;
        } else {
            starts_in_lkl |= map.begin <= begin && begin < map.end;
            if (map.begin < host_end && begin < map.end) {
                if (map.begin < lkl_overlap_begin) lkl_overlap_begin = map.begin;
                if (map.end > lkl_overlap_end) lkl_overlap_end = map.end;
            }
        }
    }
    const bool only_lkl = !release_host && (lkl_user_window(begin) || (starts_in_lkl && !releases_host_range));
    if (!reserve_elf_mmap_records()) {
        pthread_mutex_unlock(&elf_mmap_lock);
        linux_errno = ENOMEM;
        return -1;
    }
    if (only_lkl || lkl_overlap_begin < lkl_overlap_end) {
        const uintptr_t lkl_begin = only_lkl || lkl_overlap_begin < begin ? begin : lkl_overlap_begin;
        const uintptr_t lkl_end = lkl_overlap_end > host_end ? host_end : lkl_overlap_end;
        const size_t lkl_length = only_lkl ? elf_mmap_aligned_size(length, LKL_USER_PAGE_SIZE)
                                          : lkl_end - lkl_begin;
        if (!lkl_length || lkl_begin % LKL_USER_PAGE_SIZE || lkl_length % LKL_USER_PAGE_SIZE ||
            lkl_begin > UINTPTR_MAX - lkl_length) {
            pthread_mutex_unlock(&elf_mmap_lock);
            linux_errno = EINVAL;
            return -1;
        }
        /* Remove child VMAs before Darwin can reuse an adopted reservation.
         * LKL unmap can still access that address after the Vulkan device exits. */
        const long result = lkl_sys_munmap((long)lkl_begin, lkl_length);
        if (!result) forget_elf_mappings(lkl_begin, lkl_begin + lkl_length, true);
        if (result || only_lkl) {
            pthread_mutex_unlock(&elf_mmap_lock);
            linux_errno = result < 0 ? (int)-result : 0;
            fprintf(stderr, "ELF_MUNMAP addr=%p length=%zu result=%ld lkl=1\n",
                    address, length, result);
            return result < 0 ? -1 : 0;
        }
    }
#endif
    (void)release_host;
    int result = munmap(address, length);
    linux_errno = result < 0 ? errno : 0;
#ifdef NVML_EMBEDDED
    if (!result) {
        lkl_darwin_mmu_disown(address, host_length);
        forget_elf_mappings(begin, host_end, false);
    }
    pthread_mutex_unlock(&elf_mmap_lock);
#endif
    fprintf(stderr, "ELF_MUNMAP addr=%p length=%zu result=%d lkl=0\n",
            address, length, result);
    return result;
}
static int shim_munmap(void *address, size_t length) { return elf_munmap(address, length, false); }
#endif
#ifdef NVML_EMBEDDED
struct file_cookie { long fd; };
static struct { FILE *stream; struct file_cookie *cookie; } lkl_streams[256];
static pthread_mutex_t lkl_streams_lock = PTHREAD_MUTEX_INITIALIZER;
static void remember_stream(FILE *stream, struct file_cookie *cookie)
{
    pthread_mutex_lock(&lkl_streams_lock);
    for (size_t i = 0; i < sizeof(lkl_streams) / sizeof(lkl_streams[0]); ++i)
        if (!lkl_streams[i].stream) { lkl_streams[i].stream = stream; lkl_streams[i].cookie = cookie; break; }
    pthread_mutex_unlock(&lkl_streams_lock);
}
static void forget_stream(struct file_cookie *cookie)
{
    pthread_mutex_lock(&lkl_streams_lock);
    for (size_t i = 0; i < sizeof(lkl_streams) / sizeof(lkl_streams[0]); ++i)
        if (lkl_streams[i].cookie == cookie) { lkl_streams[i].stream = NULL; lkl_streams[i].cookie = NULL; }
    pthread_mutex_unlock(&lkl_streams_lock);
}
static long stream_descriptor(FILE *stream)
{
    long fd = -1;
    pthread_mutex_lock(&lkl_streams_lock);
    for (size_t i = 0; i < sizeof(lkl_streams) / sizeof(lkl_streams[0]); ++i)
        if (lkl_streams[i].stream == stream) { fd = lkl_streams[i].cookie->fd; break; }
    pthread_mutex_unlock(&lkl_streams_lock);
    return fd;
}
static int lkl_cookie_read(void *opaque, char *buffer, int bytes)
{
    struct file_cookie *cookie = opaque;
    if (host_fd(cookie->fd)) {
        ssize_t host = read(host_real(cookie->fd), buffer, (size_t)bytes);
        if (host < 0) { linux_errno = host_linux_errno(errno); return -1; }
        return (int)host;
    }
    long result = lkl_sys_read((unsigned int)cookie->fd, buffer, (size_t)bytes);
    if (result < 0) { linux_errno = errno = (int)-result; return -1; }
    return (int)result;
}
static int lkl_cookie_write(void *opaque, const char *buffer, int bytes)
{
    struct file_cookie *cookie = opaque;
    if (host_fd(cookie->fd)) {
        ssize_t host = write(host_real(cookie->fd), buffer, (size_t)bytes);
        if (host < 0) { linux_errno = host_linux_errno(errno); return -1; }
        return (int)host;
    }
    long result = lkl_sys_write((unsigned int)cookie->fd, buffer, (size_t)bytes);
    if (result < 0) { linux_errno = errno = (int)-result; return -1; }
    return (int)result;
}
static fpos_t lkl_cookie_seek(void *opaque, fpos_t offset, int whence)
{
    struct file_cookie *cookie = opaque;
    if (host_fd(cookie->fd)) {
        off_t host = lseek(host_real(cookie->fd), offset, whence);
        if (host < 0) { linux_errno = host_linux_errno(errno); return -1; }
        return (fpos_t)host;
    }
    long result = lkl_sys_lseek((unsigned int)cookie->fd, offset, whence);
    if (result < 0) { linux_errno = errno = (int)-result; return -1; }
    return (fpos_t)result;
}
static int lkl_cookie_close(void *opaque)
{
    struct file_cookie *cookie = opaque;
    long result = host_fd(cookie->fd) ? (close(host_real(cookie->fd)) ? -host_linux_errno(errno) : 0)
                                      : lkl_sys_close((unsigned int)cookie->fd);
    forget_fd((int)cookie->fd);
    forget_stream(cookie);
    free(cookie);
    if (result < 0) { linux_errno = errno = (int)-result; return -1; }
    return 0;
}
static FILE *nvml_lkl_fopen(const char *path, const char *mode)
{
    /* glibc modes: r/w/a, then any of b, +, e (O_CLOEXEC), x (O_EXCL). */
    bool update = strchr(mode, '+') != NULL;
    int flags = mode[0] == 'r' ? (update ? LKL_O_RDWR : LKL_O_RDONLY) :
        mode[0] == 'w' ? (update ? LKL_O_RDWR : LKL_O_WRONLY) | LKL_O_CREAT | LKL_O_TRUNC :
        mode[0] == 'a' ? (update ? LKL_O_RDWR : LKL_O_WRONLY) | LKL_O_CREAT | LKL_O_APPEND : -1;
    if (flags < 0) { linux_errno = EINVAL; return NULL; }
    if (strchr(mode + 1, 'e')) flags |= LKL_O_CLOEXEC;
    if (strchr(mode + 1, 'x')) flags |= LKL_O_EXCL;
    long fd;
    if (host_path(path)) {
        /* LKL_O_* here are Linux's generic values; the host open takes glibc's. */
        int linux_flags = flags & 3;
        if (flags & LKL_O_CREAT) linux_flags |= 0100;
        if (flags & LKL_O_EXCL) linux_flags |= 0200;
        if (flags & LKL_O_TRUNC) linux_flags |= 01000;
        if (flags & LKL_O_APPEND) linux_flags |= 02000;
        if (flags & LKL_O_CLOEXEC) linux_flags |= 02000000;
        fd = host_open(path, linux_flags, 0644);
        if (fd < 0) return NULL;
    } else {
        fd = lkl_sys_open(path, flags, 0644);
        if (fd < 0) { linux_errno = (int)-fd; return NULL; }
    }
    track_fd((int)fd);
    struct file_cookie *cookie = malloc(sizeof(*cookie));
    if (!cookie) {
        if (host_fd(fd)) (void)close(host_real(fd));
        else (void)lkl_sys_close((unsigned int)fd);
        forget_fd((int)fd);
        linux_errno = ENOMEM;
        return NULL;
    }
    cookie->fd = fd;
    FILE *stream = funopen(cookie, lkl_cookie_read, lkl_cookie_write,
                           lkl_cookie_seek, lkl_cookie_close);
    if (!stream) { (void)lkl_cookie_close(cookie); linux_errno = errno; }
    else remember_stream(stream, cookie);
    return stream;
}
/* Linux descriptors are LKL's: a FILE over one must do its I/O in LKL. Host
 * fdopen/fileno would wrap (and later write to and close) the host
 * descriptor with the same number, which belongs to someone else in this
 * process (Wine's server pipes, Linux's RAM). */
/* Per-call file/ioctl logging costs a stderr write per driver call (RADV
 * makes thousands per second: shader-cache files, INFO queries, CS
 * submissions). Failures are always logged; READY_ELF_IOTRACE=1 logs all. */
static int elf_iotrace = -1;
static bool elf_iotrace_on(void)
{
    if (elf_iotrace < 0) elf_iotrace = getenv("READY_ELF_IOTRACE") && getenv("READY_ELF_IOTRACE")[0] == '1';
    return elf_iotrace > 0;
}
/* READY_ELF_IOSTATS=<seconds>: per ioctl request, count / total / max time
 * spent in Linux (including waiting for its CPU), printed every interval as
 * ELF_IOSTATS lines, busiest first. */
#define ELF_IOSTATS_SLOTS 512
static struct { _Atomic unsigned request; _Atomic uint64_t count, total_ns, max_ns; } elf_iostats[ELF_IOSTATS_SLOTS];
static int elf_iostats_interval = -1;
static _Atomic uint64_t elf_iostats_last;
static bool elf_iostats_on(void)
{
    if (elf_iostats_interval < 0) {
        const char *value = getenv("READY_ELF_IOSTATS");
        elf_iostats_interval = value ? atoi(value) : 0;
    }
    return elf_iostats_interval > 0;
}
static void elf_iostats_add(unsigned request, uint64_t ns)
{
    unsigned slot = (request * 2654435761u) % ELF_IOSTATS_SLOTS;
    for (unsigned probe = 0; probe < ELF_IOSTATS_SLOTS; ++probe, slot = (slot + 1) % ELF_IOSTATS_SLOTS) {
        unsigned current = atomic_load(&elf_iostats[slot].request);
        if (current == 0) {
            unsigned expected = 0;
            if (!atomic_compare_exchange_strong(&elf_iostats[slot].request, &expected, request) && expected != request) continue;
        } else if (current != request) continue;
        atomic_fetch_add(&elf_iostats[slot].count, 1);
        atomic_fetch_add(&elf_iostats[slot].total_ns, ns);
        uint64_t max = atomic_load(&elf_iostats[slot].max_ns);
        while (ns > max && !atomic_compare_exchange_weak(&elf_iostats[slot].max_ns, &max, ns)) {}
        break;
    }
    const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    uint64_t last = atomic_load(&elf_iostats_last);
    if (last == 0) { atomic_compare_exchange_strong(&elf_iostats_last, &last, now); return; }
    if (now - last < (uint64_t)elf_iostats_interval * 1000000000ull) return;
    if (!atomic_compare_exchange_strong(&elf_iostats_last, &last, now)) return;
    const double seconds = (now - last) / 1e9;
    struct { unsigned request; uint64_t count, total, max; } rows[ELF_IOSTATS_SLOTS];
    unsigned n = 0;
    for (unsigned i = 0; i < ELF_IOSTATS_SLOTS; ++i) {
        unsigned request_i = atomic_load(&elf_iostats[i].request);
        if (!request_i) continue;
        rows[n].request = request_i;
        rows[n].count = atomic_exchange(&elf_iostats[i].count, 0);
        rows[n].total = atomic_exchange(&elf_iostats[i].total_ns, 0);
        rows[n].max = atomic_exchange(&elf_iostats[i].max_ns, 0);
        if (rows[n].count) ++n;
    }
    for (unsigned i = 1; i < n; ++i)
        for (unsigned j = i; j > 0 && rows[j].total > rows[j - 1].total; --j) {
            __typeof__(rows[0]) t = rows[j]; rows[j] = rows[j - 1]; rows[j - 1] = t;
        }
    for (unsigned i = 0; i < n && i < 40; ++i)
        fprintf(stderr, "ELF_IOSTATS window_s=%.1f request=0x%08x per_s=%.0f avg_us=%.1f max_us=%.0f busy_ms_per_s=%.1f\n",
                seconds, rows[i].request, rows[i].count / seconds, rows[i].total / 1e3 / rows[i].count,
                rows[i].max / 1e3, rows[i].total / 1e6 / seconds);
}
static long shim_result(long native);
static FILE *shim_fdopen(int fd, const char *mode)
{
    (void)mode;
    struct file_cookie *cookie = malloc(sizeof(*cookie));
    if (!cookie) { linux_errno = ENOMEM; return NULL; }
    cookie->fd = fd;
    FILE *stream = funopen(cookie, lkl_cookie_read, lkl_cookie_write, lkl_cookie_seek, lkl_cookie_close);
    if (!stream) { free(cookie); linux_errno = errno; return NULL; }
    remember_stream(stream, cookie);
    if (elf_iotrace_on()) fprintf(stderr, "NVML_ELF_FDOPEN fd=%d mode=%s stream=%p\n", fd, mode ? mode : "?", (void *)stream);
    return stream;
}
static int shim_fileno(FILE *stream)
{
    const long fd = stream_descriptor(stream);
    if (fd >= 0) return (int)fd;
    return fileno(stream);
}
static int shim_flock(int fd, int operation)
{
    if (host_fd(fd)) return (int)host_result(flock(host_real(fd), operation));
    long params[6] = {fd, operation};
    return (int)shim_result(lkl_syscall(__lkl__NR_flock, params));
}
static int shim_ftruncate(int fd, long length)
{
    if (host_fd(fd)) return (int)host_result(ftruncate(host_real(fd), length));
    long params[6] = {fd, length};
    return (int)shim_result(lkl_syscall(__lkl__NR_ftruncate, params));
}
static int shim_posix_fallocate(int fd, long offset, long length)
{
    if (host_fd(fd)) return host_allocate(fd, offset, length);
    long params[6] = {fd, 0, offset, length};
    long result = lkl_syscall(__lkl__NR_fallocate, params);
    return result < 0 ? (int)-result : 0; /* posix_fallocate returns the error */
}
static int shim_dup(int fd)
{
    if (host_fd(fd)) return host_wrap((int)host_result(dup(host_real(fd))));
    long params[6] = {fd};
    long result = shim_result(lkl_syscall(__lkl__NR_dup, params));
    if (result >= 0) track_fd((int)result);
    return (int)result;
}
static int shim_unlink(const char *path)
{
    if (host_path(path)) return (int)host_result(unlink(path));
    long params[6] = {LKL_AT_FDCWD, (long)path, 0};
    return (int)shim_result(lkl_syscall(__lkl__NR_unlinkat, params));
}
#endif
#ifdef NVML_EMBEDDED
/* --- process identity ------------------------------------------------------
 * Linux libraries learn which program they run in from /proc/self/cmdline,
 * /proc/self/comm and /proc/self/exe (drivers key application profiles on
 * it). Here the Linux "process" is a kernel task with no command line, so
 * these would be empty. Serve the host process's identity instead: its
 * program name as the host sets it (Wine sets it to the Windows executable,
 * as it does on Linux with argv[0] and PR_SET_NAME) and its executable. */
#include <mach-o/dyld.h>
static pthread_mutex_t identity_lock = PTHREAD_MUTEX_INITIALIZER;
static char identity_name[256];

static void identity_file(const char *path, const char *content, size_t length)
{
    long fd = lkl_sys_open(path, LKL_O_WRONLY | LKL_O_CREAT | LKL_O_TRUNC, 0444);
    if (fd < 0) return;
    (void)lkl_sys_write((unsigned int)fd, content, length);
    (void)lkl_sys_close((unsigned int)fd);
}

static void identity_refresh(void)
{
    const char *name = getprogname();
    if (!name || !*name) return;
    pthread_mutex_lock(&identity_lock);
    if (strcmp(identity_name, name) != 0) {
        strlcpy(identity_name, name, sizeof(identity_name));
        (void)lkl_sys_mkdir("/run", 0755);
        (void)lkl_sys_mkdir("/run/ready-identity", 0755);
        /* cmdline: NUL-terminated arguments; comm: up to 15 bytes and a newline. */
        identity_file("/run/ready-identity/cmdline", identity_name, strlen(identity_name) + 1);
        char comm[17];
        size_t length = strnlen(identity_name, 15);
        memcpy(comm, identity_name, length);
        comm[length++] = '\n';
        identity_file("/run/ready-identity/comm", comm, length);
        program_name = strdup(identity_name);
        fprintf(stderr, "ELF_IDENTITY name=%s\n", identity_name);
    }
    pthread_mutex_unlock(&identity_lock);
}

/* "/proc/self/<entry>" or "/proc/<this pid>/<entry>": returns the entry. */
static const char *self_proc_entry(const char *path)
{
    if (!path || strncmp(path, "/proc/", 6) != 0) return NULL;
    const char *rest = path + 6;
    if (strncmp(rest, "self/", 5) == 0) return rest + 5;
    char pid[24];
    const int length = snprintf(pid, sizeof(pid), "%d/", (int)getpid());
    if (length > 0 && strncmp(rest, pid, (size_t)length) == 0) return rest + length;
    return NULL;
}

static const char *identity_path(const char *path)
{
    if (path && strcmp(path, "/proc/cpuinfo") == 0) {
        /* Linux here has no CPU of its own to describe: the host's. */
        static bool written;
        pthread_mutex_lock(&identity_lock);
        if (!written) {
            char *text = malloc(65536);
            if (text) {
                const size_t length = linux_cpuinfo_text(text, 65536);
                (void)lkl_sys_mkdir("/run", 0755);
                (void)lkl_sys_mkdir("/run/ready-identity", 0755);
                identity_file("/run/ready-identity/cpuinfo", text, length);
                free(text);
                written = true;
            }
        }
        pthread_mutex_unlock(&identity_lock);
        return written ? "/run/ready-identity/cpuinfo" : path;
    }
    const char *entry = self_proc_entry(path);
    if (!entry) return path;
    if (strcmp(entry, "cmdline") == 0) { identity_refresh(); return "/run/ready-identity/cmdline"; }
    if (strcmp(entry, "comm") == 0) { identity_refresh(); return "/run/ready-identity/comm"; }
    if (strncmp(entry, "ns/", 3) == 0 && entry[3] && !strchr(entry + 3, '/')) {
        /* Namespace identity (libraries compare the inode of /proc/<pid>/ns/<kind>
         * between processes): this process has one namespace of each kind, named
         * by a file of its own that lives as long as the process. */
        static _Thread_local char name[128];
        snprintf(name, sizeof(name), "/run/ready-identity/ns-%.64s", entry + 3);
        pthread_mutex_lock(&identity_lock);
        (void)lkl_sys_mkdir("/run", 0755);
        (void)lkl_sys_mkdir("/run/ready-identity", 0755);
        if (lkl_sys_access(name, 0) != 0) identity_file(name, entry + 3, strlen(entry + 3));
        pthread_mutex_unlock(&identity_lock);
        return name;
    }
    if (strncmp(path, "/proc/self/", 11) != 0) {
        /* Named by the host's process id: Linux knows this process as "self". */
        static _Thread_local char self[512];
        if ((size_t)snprintf(self, sizeof(self), "/proc/self/%s", entry) < sizeof(self)) return self;
    }
    return path;
}

/* "/proc/self/ns/<kind>" where the Linux kernel is in another process: the task that serves this
 * process there shares its namespaces with the tasks of the other clients, and this process reaches
 * none of them. It is alone in a namespace of each kind, and the number of that namespace is its own:
 * Linux numbers them from 0xf0000000 in the nsfs filesystem (device 0:4), here the process id is
 * added. The libraries compare the number with that of another process (libcuda before it shares
 * memory with one): no other process has this one. */
#ifdef READY_ISOLATED_ICD_LAB
static uint64_t identity_namespace_number(const char *kind)
{
    uint64_t number = UINT64_C(0xf0000000) + ((uint64_t)getpid() << 8);
    while (*kind) number += (unsigned char)*kind++;
    return number;
}
#endif
static bool identity_namespace(const char *path, void *stat_buffer)
{
#ifdef READY_ISOLATED_ICD_LAB
    const char *entry = self_proc_entry(path);
    if (!entry || strncmp(entry, "ns/", 3) != 0 || !entry[3] || strchr(entry + 3, '/')) return false;
    if (stat_buffer) {
        struct lkl_stat info = {.st_dev = 4, .st_ino = identity_namespace_number(entry + 3), .st_mode = 0100444, .st_nlink = 1,
                                .st_blksize = 4096};
        memcpy(stat_buffer, &info, sizeof(info));
    }
    linux_errno = 0;
    return true;
#else
    (void)path; (void)stat_buffer;
    return false; /* a file of its own in the Linux filesystem: identity_path */
#endif
}

/* The host executable, which Linux shows as "/proc/self/exe". */
static bool identity_executable(const char *path, char *executable, uint32_t size)
{
    const char *entry = self_proc_entry(path);
    return entry && strcmp(entry, "exe") == 0 && _NSGetExecutablePath(executable, &size) == 0;
}

/* readlink("/proc/self/exe"): the host executable. -1 when not handled. */
static ssize_t identity_readlink(const char *path, char *buffer, size_t count)
{
    char executable[1024];
    if (!identity_executable(path, executable, sizeof(executable))) {
#ifdef READY_ISOLATED_ICD_LAB
        const char *entry = self_proc_entry(path);
        if (identity_namespace(path, NULL)) { /* "pid:[4026531836]" */
            const int length = snprintf(executable, sizeof(executable), "%s:[%llu]", entry + 3, (unsigned long long)identity_namespace_number(entry + 3));
            const size_t copied = (size_t)length < count ? (size_t)length : count;
            memcpy(buffer, executable, copied);
            return (ssize_t)copied;
        }
#endif
        return -1;
    }
    const size_t length = strnlen(executable, sizeof(executable));
    const size_t copied = length < count ? length : count;
    memcpy(buffer, executable, copied); /* readlink does not terminate */
    return (ssize_t)copied;
}

/* open("/proc/self/exe") for reading: the executable itself, as on Linux (libcuda takes it with O_PATH
 * to tell which program it is in). A descriptor of the Mac. -2 when the path is another one. */
static int identity_open(const char *path, int flags)
{
    char executable[1024];
    if (!identity_executable(path, executable, sizeof(executable))) return -2;
    if ((flags & 3) != 0 || (flags & (0100 | 01000))) return host_fail(EACCES); /* written, made or cut: never */
    return host_wrap((int)host_result(open(executable, O_RDONLY | O_CLOEXEC)));
}
#endif
#ifdef NVML_EMBEDDED
#include "elf_client_files.inc"
#endif
static FILE *shim_fopen(const char *path, const char *mode)
{
#ifdef NVML_EMBEDDED
    if (package_file(path)) {
        FILE *file = mode[0] == 'r' && !strchr(mode, '+') ? fopen(package_file(path), "r") : NULL;
        linux_errno = file ? 0 : mode[0] == 'r' && !strchr(mode, '+') ? host_linux_errno(errno) : EACCES;
        fprintf(stderr, "NVML_ELF_FOPEN package path=%s found=%d\n", path, file != NULL);
        return file;
    }
#ifdef READY_ISOLATED_ICD_LAB
    uint64_t named;
    if (comm_thread(path, &named)) return comm_fopen(path, mode);
    if (client_file(path)) return client_fopen(path, mode);
#endif
    path = identity_path(path);
#endif
    fprintf(stderr, "NVML_ELF_FOPEN path=%s mode=%s\n", path, mode);
#ifdef READY_LKL_CONTROL_LAB
    if (path && !strcmp(path, "/proc/self/maps") && *mode == 'r') {
        FILE *maps = rk_self_maps();
        linux_errno = maps ? 0 : errno;
        return maps;
    }
#endif
#ifdef NVML_EMBEDDED
    return nvml_lkl_fopen(path, mode);
#else
    return fopen(path, mode);
#endif
}
static int shim_access(const char *path, int mode)
{
#ifdef NVML_EMBEDDED
    if (host_path(path)) return (int)host_result(access(path, mode));
    if (host_above(path)) return mode & 2 ? host_fail(EACCES) : (int)host_result(access(path, mode));
    if (package_file(path)) return mode & 3 ? host_fail(EACCES) : (int)host_result(access(package_file(path), mode));
#ifdef READY_ISOLATED_ICD_LAB
    if (client_file(path)) return mode & 3 ? host_fail(EACCES) : (linux_errno = 0);
#endif
    if (identity_namespace(path, NULL)) return mode & 3 ? host_fail(EACCES) : 0;
    path = identity_path(path);
    long native = lkl_sys_access(path, mode);
    int result = native < 0 ? -1 : 0;
    linux_errno = native < 0 ? (int)-native : 0;
#else
    int result = access(path, mode);
    linux_errno = errno;
#endif
    fprintf(stderr, "NVML_ELF_ACCESS path=%s mode=%d result=%d errno=%d\n",
            path, mode, result, linux_errno);
    return result;
}
static int shim_xstat(int version, const char *path, void *stat_buffer)
{
#ifdef NVML_EMBEDDED
    if (host_path(path) || host_above(path)) return host_stat_path(LINUX_AT_FDCWD, path, stat_buffer, 0);
    if (identity_namespace(path, stat_buffer)) return 0;
    if (package_file(path)) return host_stat_path(LINUX_AT_FDCWD, package_file(path), stat_buffer, 0);
#ifdef READY_ISOLATED_ICD_LAB
    if (client_file(path)) { client_stat(path, stat_buffer); return 0; }
#endif
    struct lkl_stat info = {0};
    path = identity_path(path);
    long status = lkl_sys_stat(path, &info);
    if (status >= 0) {
        memcpy(stat_buffer, &info, sizeof(info));
        linux_errno = 0;
        return 0;
    }
    linux_errno = (int)-status;
    fprintf(stderr, "NVML_ELF_XSTAT version=%d path=%s linux=%ld\n",
            version, path ? path : "<null>", status);
    return -1;
#else
    (void)stat_buffer;
    linux_errno = ENOENT;
    fprintf(stderr, "NVML_ELF_XSTAT version=%d path=%s result=-1\n",
            version, path ? path : "<null>");
    return -1;
#endif
}
static int shim_fxstat(int version, int descriptor, void *stat_buffer)
{
#ifdef NVML_EMBEDDED
    (void)version;
    if (host_fd(descriptor)) return host_fstat(descriptor, stat_buffer);
    struct lkl_stat info = {0};
    long status = lkl_sys_fstat((unsigned int)descriptor, &info);
    if (status >= 0) { memcpy(stat_buffer, &info, sizeof(info)); return 0; }
    linux_errno = (int)-status;
    return -1;
#else
    (void)version; (void)descriptor; (void)stat_buffer;
    linux_errno = ENOENT; return -1;
#endif
}
static int shim_fxstatat(int version, int directory, const char *path,
                        void *stat_buffer, int flags)
{
#ifdef NVML_EMBEDDED
    (void)version;
    if (host_fd(directory) && path && !*path && (flags & LINUX_AT_EMPTY_PATH)) return host_fstat(directory, stat_buffer);
    if (host_fd(directory) || (directory == LINUX_AT_FDCWD && host_path(path)))
        return host_stat_path(directory, path, stat_buffer, flags);
    struct lkl_stat info = {0};
    long status = lkl_sys_fstatat(directory, path, &info, flags);
    if (status >= 0) { memcpy(stat_buffer, &info, sizeof(info)); return 0; }
    linux_errno = (int)-status;
    return -1;
#else
    (void)version; (void)directory; (void)path; (void)stat_buffer;
    (void)flags; linux_errno = ENOENT; return -1;
#endif
}
static int shim_xmknod(int version, const char *path, unsigned mode,
                       const void *device)
{
#ifdef NVML_EMBEDDED
    (void)version;
    long status = lkl_sys_mknod(path, (mode_t)mode, *(const dev_t *)device);
    linux_errno = status < 0 ? (int)-status : 0;
    fprintf(stderr, "NVML_ELF_XMKNOD path=%s linux=%ld\n", path, status);
    return status < 0 ? -1 : 0;
#else
    (void)mode; (void)device;
    linux_errno = EPERM;
    fprintf(stderr, "NVML_ELF_XMKNOD version=%d path=%s denied\n",
            version, path ? path : "<null>");
    return -1;
#endif
}
#ifdef NVML_EMBEDDED
static long shim_result(long native)
{
    linux_errno = native < 0 ? (int)-native : 0;
    return native < 0 ? -1 : native;
}
#endif
#ifdef NVML_EMBEDDED
/* DRM primary nodes: Linux makes the first opener the DRM master and keeps it
 * there. Every Vulkan instance with VK_KHR_display opens one (DXGI and Wine
 * enumerate GPUs with instances of their own), and the one that asks about the
 * monitor or drives it is neither always the first nor the last. Master
 * therefore follows the descriptor that issues a mode-setting request
 * (DRM_IOCTL_MODE_*), as on a Linux session switch; LKL's process is root, so
 * the kernel allows it. Without it the kernel answers a connector query from a
 * non-master with a read-only probe: no modes and no EDID on a system where
 * nobody probed before. */
static int primary_fds[16];
static unsigned primary_count;
static int primary_master = -1;
static pthread_mutex_t primary_lock = PTHREAD_MUTEX_INITIALIZER;
static void primary_take_master_locked(int fd, const char *why);
int ready_elf_duplicate_primary_drm(void);
int ready_elf_duplicate_primary_drm(void)
{
    pthread_mutex_lock(&primary_lock);
    /* A driver that has not issued a mode request yet (NVIDIA acquires its
     * display through VK_EXT_acquire_drm_display) still owns a primary node. */
    if (primary_master < 0 && !primary_count) {
        /* The driver drives the display through the descriptor the
         * application gave it, not one of its own: open the node here. */
        const long own = lkl_sys_open("/dev/dri/card0", LKL_O_RDWR | LKL_O_CLOEXEC, 0);
        if (own >= 0) {
            track_fd((int)own); /* closed with the driver's descriptors at the end of the session */
            primary_fds[primary_count++] = (int)own;
        }
    }
    if (primary_master < 0 && primary_count) primary_take_master_locked(primary_fds[0], "presenter");
    /* A duplicate refers to the same DRM file and keeps its master rights.
     * The presenter never takes master on a second DRM file. */
    const long fd = primary_master >= 0 ? lkl_sys_fcntl(primary_master, LKL_F_DUPFD_CLOEXEC, 0) : -ENODEV;
    pthread_mutex_unlock(&primary_lock);
    return (int)fd;
}
static void primary_take_master_locked(int fd, const char *why)
{
    if (primary_master == fd) return;
    if (primary_master >= 0) (void)lkl_sys_ioctl((unsigned)primary_master, 0x641f /* DRM_IOCTL_DROP_MASTER */, 0);
    const long set = lkl_sys_ioctl((unsigned)fd, 0x641e /* DRM_IOCTL_SET_MASTER */, 0);
    fprintf(stderr, "ELF_DRM_MASTER fd=%d set=%ld previous=%d (%s)\n", fd, set, primary_master, why);
    primary_master = set == 0 ? fd : -1;
}
static void primary_opened(const char *path, long fd)
{
    if (fd < 0 || strncmp(path, "/dev/dri/card", 13)) return;
    pthread_mutex_lock(&primary_lock);
    if (primary_count < sizeof(primary_fds) / sizeof(primary_fds[0])) primary_fds[primary_count++] = (int)fd;
    pthread_mutex_unlock(&primary_lock);
    if (getenv("READY_ELF_DRM_MASTER_TRACE")) fprintf(stderr, "ELF_DRM_PRIMARY open path=%s fd=%ld\n", path, fd);
}
static void primary_closed(int fd)
{
    pthread_mutex_lock(&primary_lock);
    for (unsigned i = 0; i < primary_count; ++i)
        if (primary_fds[i] == fd) { primary_fds[i] = primary_fds[--primary_count]; break; }
    if (primary_master == fd) primary_master = -1;
    pthread_mutex_unlock(&primary_lock);
}
/* Set once a library drove the monitor itself (a mode set, an atomic commit or a page flip). */
static _Atomic bool primary_scanout;

/* Ready's own KMS output (ready_kms_output.c) drives the monitor too. */
void ready_elf_mark_primary_scanout(void);
void ready_elf_mark_primary_scanout(void)
{
    atomic_store(&primary_scanout, true);
}

/* End of the session: turn the monitor's outputs off. Linux keeps a CRTC scanning out its last
 * framebuffer after the program that set it is gone (a console or a compositor takes over there);
 * here nothing follows, and the monitor would keep showing the last frame out of video memory.
 * Every CRTC is disabled through a descriptor of this call's own. Returns the CRTCs disabled, or
 * a negative errno; 0 without touching the device when no library used the monitor. */
int ready_elf_drm_blank(void);
int ready_elf_drm_blank(void)
{
    if (!atomic_load(&primary_scanout)) return 0;
    const long fd = lkl_sys_open("/dev/dri/card0", LKL_O_RDWR, 0);
    if (fd < 0) return (int)fd;
    pthread_mutex_lock(&primary_lock);
    if (primary_master >= 0) (void)lkl_sys_ioctl((unsigned)primary_master, 0x641f /* DRM_IOCTL_DROP_MASTER */, 0);
    primary_master = -1;
    pthread_mutex_unlock(&primary_lock);
    long status = lkl_sys_ioctl((unsigned)fd, 0x641e /* DRM_IOCTL_SET_MASTER */, 0);
    int disabled = 0;
    uint32_t crtcs[16] = {0};
    struct { uint64_t fb_ptr, crtc_ptr, connector_ptr, encoder_ptr; uint32_t fbs, crtc_count, connectors, encoders, min_w, max_w, min_h, max_h; }
        resources = {.crtc_ptr = (uint64_t)(uintptr_t)crtcs, .crtc_count = 16};
    if (status == 0) status = lkl_sys_ioctl((unsigned)fd, 0xc04064a0 /* DRM_IOCTL_MODE_GETRESOURCES */, (unsigned long)&resources);
    for (uint32_t i = 0; status == 0 && i < resources.crtc_count && i < 16; ++i) {
        /* struct drm_mode_crtc: no connectors, no framebuffer, no mode = off */
        struct { uint64_t connectors_ptr; uint32_t connector_count, crtc_id, fb_id, x, y, gamma_size, mode_valid; uint8_t mode[68]; }
            off = {.crtc_id = crtcs[i]};
        if (lkl_sys_ioctl((unsigned)fd, 0xc06864a2 /* DRM_IOCTL_MODE_SETCRTC */, (unsigned long)&off) == 0) ++disabled;
    }
    (void)lkl_sys_close((unsigned)fd);
    return status < 0 ? (int)status : disabled;
}

/* NVIDIA's display engine (nvidia-modeset, NVKMS) is driven through /dev/nvidia-modeset, not DRM:
 * VK_KHR_display on the NVIDIA driver keeps a head scanning out of video memory until its last
 * NVKMS client goes away. Closing every descriptor the driver holds makes NVKMS free the device
 * (nvFreeDevEvo: console restore with the heads shut down, core channel freed), the state the
 * GPU's release expects; a head still scanning out through the release left the RTX 3090's GSP
 * unable to boot afterwards ("WPR2 already up", 2026-12-09). */
static int nvkms_fds[16];
static unsigned nvkms_count;
static void nvkms_opened(const char *path, long fd)
{
    if (fd < 0 || strcmp(path, "/dev/nvidia-modeset")) return;
    pthread_mutex_lock(&primary_lock);
    if (nvkms_count < sizeof(nvkms_fds) / sizeof(nvkms_fds[0])) nvkms_fds[nvkms_count++] = (int)fd;
    pthread_mutex_unlock(&primary_lock);
}
static void nvkms_closed(int fd)
{
    pthread_mutex_lock(&primary_lock);
    for (unsigned i = 0; i < nvkms_count; ++i)
        if (nvkms_fds[i] == fd) { nvkms_fds[i] = nvkms_fds[--nvkms_count]; break; }
    pthread_mutex_unlock(&primary_lock);
}
/* Returns the NVKMS descriptors closed (0 when the driver held none). */
int ready_elf_nvkms_release(void);
int ready_elf_nvkms_release(void)
{
    pthread_mutex_lock(&primary_lock);
    const unsigned count = nvkms_count;
    int fds[16];
    memcpy(fds, nvkms_fds, count * sizeof(fds[0]));
    nvkms_count = 0;
    pthread_mutex_unlock(&primary_lock);
    int closed = 0;
    for (unsigned i = 0; i < count; ++i) {
        forget_fd(fds[i]);
        if (lkl_sys_close((unsigned)fds[i]) == 0) ++closed;
    }
    return closed;
}

/* Before a DRM_IOCTL_MODE_* request on a primary node: its descriptor becomes master. */
static void primary_request(int fd, unsigned long request)
{
    if (((request >> 8) & 0xff) != 'd' || (request & 0xff) < 0xa0) return;
    if ((request & 0xff) == 0xa2 || (request & 0xff) == 0xb0 || (request & 0xff) == 0xbc) atomic_store(&primary_scanout, true);
    bool primary = false;
    pthread_mutex_lock(&primary_lock);
    for (unsigned i = 0; i < primary_count; ++i)
        if (primary_fds[i] == fd) { primary_take_master_locked(fd, "mode request"); primary = true; break; }
    pthread_mutex_unlock(&primary_lock);
    if (getenv("READY_ELF_DRM_MASTER_TRACE"))
        fprintf(stderr, "ELF_DRM_PRIMARY request=0x%lx fd=%d primary=%d master=%d\n", request, fd, primary, primary_master);
}
#endif
static int shim_open(const char *path, int flags, unsigned mode)
{
#ifdef NVML_EMBEDDED
#ifdef READY_LKL_CONTROL_LAB
    if (path && !strcmp(path, "/proc/stat") && !(flags & 3)) return host_wrap((int)host_result(rk_cpu_load_open()));
#endif
    if (host_path(path)) {
        const int host = host_open(path, flags, mode);
        if (host < 0 || elf_iotrace_on())
            fprintf(stderr, "NVML_ELF_OPEN host path=%s flags=0x%x result=%d errno=%d\n", path, flags, host, linux_errno);
        return host;
    }
    int own = identity_open(path, flags);
    if (own == -2 && package_file(path))
        own = (flags & 3) || (flags & (0100 | 01000)) ? host_fail(EACCES) : host_wrap((int)host_result(open(package_file(path), O_RDONLY | O_CLOEXEC)));
#ifdef READY_ISOLATED_ICD_LAB
    if (own == -2) own = client_open(path, flags);
#endif
    if (own != -2) return own;
    path = identity_path(path);
    long result = shim_result(lkl_sys_open(path, flags, (int)mode));
    track_fd((int)result);
    primary_opened(path, result);
    nvkms_opened(path, result);
#else
    long result = open(path, flags, mode);
    linux_errno = errno;
#endif
    if (result < 0 || elf_iotrace_on())
        fprintf(stderr, "NVML_ELF_OPEN path=%s flags=0x%x result=%ld errno=%d\n",
                path, flags, result, linux_errno);
    return (int)result;
}
static int shim_openat(int directory, const char *path, int flags, unsigned mode)
{
#ifdef NVML_EMBEDDED
    if (host_fd(directory) || (directory == LINUX_AT_FDCWD && host_path(path)))
        return host_openat(directory, path, flags, mode);
    int own = path && path[0] == '/' ? identity_open(path, flags) : -2;
#ifdef READY_ISOLATED_ICD_LAB
    if (own == -2 && path && path[0] == '/') own = client_open(path, flags);
#endif
    if (own != -2) return own;
    path = identity_path(path);
    long result = shim_result(lkl_sys_openat(directory, path, flags, (int)mode));
    track_fd((int)result);
    if (directory == LINUX_AT_FDCWD) primary_opened(path, result);
    nvkms_opened(path, result);
    return (int)result;
#else
    int result = openat(directory, path, flags, mode);
    linux_errno = errno;
    return result;
#endif
}
static int shim_close(int fd)
{
#ifdef NVML_EMBEDDED
    if (host_fd(fd)) return (int)host_result(close(host_real(fd)));
    long result = shim_result(lkl_sys_close((unsigned int)fd));
    if (result == 0) { forget_fd(fd); primary_closed(fd); nvkms_closed(fd); }
    return (int)result;
#else
    int result = close(fd); linux_errno = errno; return result;
#endif
}
static ssize_t shim_read(int fd, void *buffer, size_t count)
{
#ifdef NVML_EMBEDDED
    if (host_fd(fd)) return (ssize_t)host_result(read(host_real(fd), buffer, count));
    return (ssize_t)shim_result(lkl_sys_read((unsigned int)fd, buffer, count));
#else
    ssize_t result = read(fd, buffer, count); linux_errno = errno; return result;
#endif
}
static ssize_t shim_write(int fd, const void *buffer, size_t count)
{
#ifdef NVML_EMBEDDED
    /* Descriptors 1 and 2 are the process's standard output and error
     * (reserved in Linux at boot): diagnostics written there (LLVM's errs(),
     * a driver's messages) go to the host's. */
    if (fd == 1 || fd == 2) {
        ssize_t host = write(fd, buffer, count);
        linux_errno = host < 0 ? errno : 0;
        return host;
    }
    if (host_fd(fd)) return (ssize_t)host_result(write(host_real(fd), buffer, count));
    return (ssize_t)linux_pipe_result(shim_result(lkl_sys_write((unsigned int)fd, buffer, count)), false);
#else
    ssize_t result = write(fd, buffer, count); linux_errno = errno; return result;
#endif
}
static long shim_lseek(int fd, long offset, int whence)
{
#ifdef NVML_EMBEDDED
#ifdef READY_ISOLATED_ICD_LAB
    /* Standard output and error are the Mac's here, as for write(): a library that asks where it is in
     * them (glibc does for stderr when it starts) gets the Mac's answer, ESPIPE for a pipe or a terminal. */
    long result = host_fd(fd) || fd == 1 || fd == 2 ? host_result(lseek(host_fd(fd) ? host_real(fd) : fd, offset, whence))
#else
    long result = host_fd(fd) ? host_result(lseek(host_real(fd), offset, whence))
#endif
                              : shim_result(lkl_sys_lseek((unsigned int)fd, offset, whence));
#else
    long result = lseek(fd, offset, whence); linux_errno = errno;
#endif
    fprintf(stderr, "ELF_LSEEK fd=%d offset=%ld whence=%d result=%ld\n",
            fd, offset, whence, result);
    return result;
}
static ssize_t shim_readlink(const char *path, char *buffer, size_t count)
{
#ifdef NVML_EMBEDDED
    const ssize_t own = identity_readlink(path, buffer, count);
    if (own >= 0) { linux_errno = 0; return own; }
    long result = shim_result(lkl_sys_readlinkat(LKL_AT_FDCWD, path,
                                                 buffer, (int)count));
#else
    long result = readlink(path, buffer, count); linux_errno = errno;
#endif
    fprintf(stderr, "ELF_READLINK path=%s result=%ld errno=%d\n",
            path, result, linux_errno);
    return result;
}
static ssize_t shim_readlinkat(int directory, const char *path,
                               char *buffer, size_t count)
{
#ifdef NVML_EMBEDDED
    const ssize_t own = identity_readlink(path, buffer, count);
    if (own >= 0) { linux_errno = 0; return own; }
    return (ssize_t)shim_result(lkl_sys_readlinkat(directory, path,
                                                   buffer, (int)count));
#else
    ssize_t result = readlinkat(directory, path, buffer, count);
    linux_errno = errno;
    return result;
#endif
}
/* READY_ELF_DRMTRACE=1: decode DRM synchronisation (syncobj create/signal/
 * wait/transfer, amdgpu command submissions with their in/out syncobjs and
 * dependencies) so a GPU job waiting forever can be traced to the point
 * nobody signals. */
static int drm_trace_on = -1;
static void drm_trace(int fd, unsigned long request, const void *argument, long result, uint64_t elapsed_ns)
{
    if ((request & 0xff00) != 0x6400 || !argument) return;
    const unsigned nr = request & 0xff;
    char line[1600];
    /* t = end of the call, in microseconds; us = its duration. */
    char thread_name[32] = {0};
    (void)pthread_getname_np(pthread_self(), thread_name, sizeof(thread_name));
    int used = snprintf(line, sizeof(line), "DRMT t=%llu tid=%llx name=%s fd=%d ",
                        (unsigned long long)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000),
                        (unsigned long long)pthread_mach_thread_np(pthread_self()), thread_name[0] ? thread_name : "-", fd);
    const uint32_t *w = argument;
    const uint64_t *q = argument;
    switch (nr) {
    case 0xbf: used += snprintf(line + used, sizeof(line) - used, "syncobj_create flags=%x -> h=%u", w[1], w[0]); break;
    case 0xc0: used += snprintf(line + used, sizeof(line) - used, "syncobj_destroy h=%u", w[0]); break;
    case 0xc3: case 0xca: case 0xc4: case 0xc5: case 0xcb: case 0xcd: {
        const bool timeline = nr == 0xca || nr == 0xcb || nr == 0xcd;
        const uint32_t *handles = (const uint32_t *)(uintptr_t)q[0];
        const uint64_t *points = timeline ? (const uint64_t *)(uintptr_t)q[1] : NULL;
        uint32_t count = nr == 0xc3 ? w[4] : nr == 0xca ? w[6] : nr == 0xc4 || nr == 0xc5 ? w[2] : w[4];
        uint32_t flags = nr == 0xc3 ? w[5] : nr == 0xca ? w[7] : nr == 0xcb || nr == 0xcd ? w[5] : 0;
        const char *name = nr == 0xc3 ? "wait" : nr == 0xca ? "tl_wait" : nr == 0xc4 ? "reset" : nr == 0xc5 ? "signal" :
                           nr == 0xcb ? "query" : "tl_signal";
        used += snprintf(line + used, sizeof(line) - used, "syncobj_%s n=%u flags=%x", name, count, flags);
        if (nr == 0xc3) used += snprintf(line + used, sizeof(line) - used, " timeout=%lld", (long long)q[1]);
        if (nr == 0xca) used += snprintf(line + used, sizeof(line) - used, " timeout=%lld", (long long)q[2]);
        for (uint32_t i = 0; handles && i < count && i < 16 && used < (int)sizeof(line) - 64; ++i)
            used += snprintf(line + used, sizeof(line) - used, " %u@%llu", handles[i], points ? (unsigned long long)points[i] : 0ULL);
        break;
    }
    case 0xcc: used += snprintf(line + used, sizeof(line) - used, "syncobj_transfer %u@%llu -> %u@%llu flags=%x", w[0],
                                (unsigned long long)q[1], w[1], (unsigned long long)q[2], w[6]); break;
    case 0xc1: case 0xc2: used += snprintf(line + used, sizeof(line) - used, "syncobj_%s h=%u fd=%d flags=%x",
                                           nr == 0xc1 ? "to_fd" : "from_fd", w[0], (int)w[2], w[1]); break;
    case 0x44: { /* DRM_AMDGPU_CS */
        const uint32_t chunks = w[2];
        const uint64_t *list = (const uint64_t *)(uintptr_t)q[2];
        used += snprintf(line + used, sizeof(line) - used, "amdgpu_cs ctx=%u", w[0]);
        for (uint32_t c = 0; list && c < chunks && used < (int)sizeof(line) - 96; ++c) {
            const uint32_t *chunk = (const uint32_t *)(uintptr_t)list[c];
            const uint32_t id = chunk[0], dwords = chunk[1];
            const uint32_t *data = (const uint32_t *)(uintptr_t)(chunk[2] | ((uint64_t)chunk[3] << 32));
            if (id == 1) used += snprintf(line + used, sizeof(line) - used, " ib(ip=%u ring=%u bytes=%u)", data[5], data[7], data[4]);
            else if (id == 3 || id == 7) for (uint32_t k = 0; k + 6 <= dwords; k += 6)
                used += snprintf(line + used, sizeof(line) - used, " %s(ip=%u ring=%u ctx=%u seq=%llu)", id == 3 ? "dep" : "sdep",
                                 data[k], data[k + 2], data[k + 3], (unsigned long long)(data[k + 4] | ((uint64_t)data[k + 5] << 32)));
            else if (id == 4 || id == 5) for (uint32_t k = 0; k < dwords; ++k)
                used += snprintf(line + used, sizeof(line) - used, " %s=%u", id == 4 ? "in" : "out", data[k]);
            else if (id == 8 || id == 9) for (uint32_t k = 0; k + 4 <= dwords; k += 4)
                used += snprintf(line + used, sizeof(line) - used, " %s=%u@%llu/%x", id == 8 ? "tl_in" : "tl_out", data[k],
                                 (unsigned long long)(data[k + 2] | ((uint64_t)data[k + 3] << 32)), data[k + 1]);
        }
        if (result == 0) used += snprintf(line + used, sizeof(line) - used, " -> seq=%llu", (unsigned long long)q[0]);
        break;
    }
    case 0x49: used += snprintf(line + used, sizeof(line) - used, "amdgpu_wait_cs seq=%llu ip=%u ring=%u ctx=%u -> status=%llu",
                                (unsigned long long)q[0], w[2], w[4], w[5], (unsigned long long)q[0]); break;
    default: return;
    }
    if (used < (int)sizeof(line) - 40)
        used += snprintf(line + used, sizeof(line) - used, " r=%ld us=%llu\n", result, (unsigned long long)(elapsed_ns / 1000));
    fputs(line, stderr);
}
/* NVIDIA RM escapes report failure in the parameters' status field, not
 * in the ioctl result: log the failing ones (class / control command). */

static void nv_status_trace(int fd, unsigned long request, const void *argument)
{
    if ((request & 0xff00) != 0x4600 || !argument) return;
    const unsigned nr = request & 0xff, size = (request >> 16) & 0x3fff;
    const uint32_t *w = argument;
    uint32_t status = 0;
    char what[96] = "";
    switch (nr) {
    case 0x27: status = w[10]; snprintf(what, sizeof(what), "alloc_memory class=0x%x flags=0x%x limit=0x%llx", w[3], w[4],
                                        (unsigned long long)(w[8] | ((uint64_t)w[9] << 32))); break;
    case 0x2a: status = w[7]; snprintf(what, sizeof(what), "control cmd=0x%x obj=0x%x size=%u", w[2], w[1], w[6]); break;
    case 0x2b: status = size >= 48 ? w[10] : w[7];
               snprintf(what, sizeof(what), "alloc class=0x%x parent=0x%x", w[3], w[1]); break;
    case 0x4a: status = w[5]; snprintf(what, sizeof(what), "vid_heap function=%u type=%u flags=0x%x", w[2], w[12], w[13]); break;
    case 0x4e: status = w[10]; snprintf(what, sizeof(what), "map_memory mem=0x%x length=0x%llx", w[2],
                                        (unsigned long long)(w[6] | ((uint64_t)w[7] << 32))); break;
    default: return;
    }
    if (status) fprintf(stderr, "NVRM_FAIL fd=%d %s status=0x%x\n", fd, what, status);
}
/* READY_ELF_RMTRACE=1: every NVIDIA escape after the call, with the
 * parameters in hex (RM controls: the control's own parameter block), so
 * what the kernel tells the user-space driver can be read offline. */
static void nv_rm_trace(int fd, unsigned long request, const void *argument)
{
    static int on = -1;
    if (on < 0) on = getenv("READY_ELF_RMTRACE") && getenv("READY_ELF_RMTRACE")[0] == '1';
    if (!on || (request & 0xff00) != 0x4600 || !argument) return;
    const unsigned nr = request & 0xff, size = (request >> 16) & 0x3fff;
    const uint32_t *w = argument;
    const uint8_t *bytes = argument;
    uint32_t length = size;
    char line[2400];
    int used;
    if (nr == 0x2a) {
        bytes = (const uint8_t *)(uintptr_t)(w[4] | ((uint64_t)w[5] << 32));
        length = w[6];
        used = snprintf(line, sizeof(line), "NVRM_TRACE fd=%d control cmd=0x%x obj=0x%x size=%u status=0x%x", fd, w[2], w[1],
                        w[6], w[7]);
    } else {
        used = snprintf(line, sizeof(line), "NVRM_TRACE fd=%d escape nr=0x%x size=%u", fd, nr, size);
    }
    if (length > 1024) length = 1024;
    if (bytes) {
        used += snprintf(line + used, sizeof(line) - used, " hex=");
        for (uint32_t i = 0; i < length && used < (int)sizeof(line) - 4; ++i)
            used += snprintf(line + used, sizeof(line) - used, "%02x", bytes[i]);
    }
    fprintf(stderr, "%s\n", line);
}
#ifdef NVML_EMBEDDED
/* Host memory registered with the kernel by address (NVIDIA's OS descriptors:
 * vid_heap ALLOC_OS_DESCRIPTOR with a virtual address, used for cached
 * system memory). The kernel can only pin memory it owns, so the range is
 * moved into an LKL anonymous mapping and the same physical pages are mapped
 * back at the caller's address: process, driver and GPU share them. */
#include <mach/mach.h>
#include <mach/mach_vm.h>
struct os_descriptor { uint32_t memory; void *lkl; size_t length; };
static struct os_descriptor os_descriptors[1024];
static unsigned os_descriptor_count;
static pthread_mutex_t os_descriptor_lock = PTHREAD_MUTEX_INITIALIZER;
#define lkl_window_address lkl_user_window
static uint64_t os_descriptor_adopt(uint64_t descriptor, uint64_t length, void **lkl_out, size_t *lkl_size)
{
    const uintptr_t lkl_page = LKL_USER_PAGE_SIZE, host_page = (uintptr_t)getpagesize();
    const uintptr_t host_base = (uintptr_t)descriptor & ~(host_page - 1);
    const size_t host_length = (((uintptr_t)descriptor + length + host_page - 1) & ~(host_page - 1)) - host_base;
    const uintptr_t phase = host_base & (lkl_page - 1); /* keep the offset within an LKL page */
    const size_t lkl_length = (phase + host_length + lkl_page - 1) & ~(lkl_page - 1);
    long mapped = lkl_sys_mmap_pgoff(0, lkl_length, 3 /* RW */, 0x22 | 0x8000 /* PRIVATE|ANONYMOUS|POPULATE */, -1, 0);
    if (mapped < 0 && mapped >= -4095) { fprintf(stderr, "ELF_OSDESC lkl mmap failed %ld\n", mapped); return 0; }
    const uintptr_t source = (uintptr_t)mapped + phase;
    memcpy((void *)source, (const void *)host_base, host_length);
    mach_vm_address_t target = host_base;
    vm_prot_t current, maximum;
    kern_return_t kr = mach_vm_remap(mach_task_self(), &target, host_length, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE,
                                     mach_task_self(), source, FALSE, &current, &maximum, VM_INHERIT_NONE);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "ELF_OSDESC remap failed kr=%d\n", kr);
        (void)lkl_sys_munmap(mapped, lkl_length);
        return 0;
    }
    *lkl_out = (void *)mapped;
    *lkl_size = lkl_length;
    return source + ((uintptr_t)descriptor - host_base);
}
static void os_descriptor_release(uint32_t memory)
{
    pthread_mutex_lock(&os_descriptor_lock);
    for (unsigned i = 0; i < os_descriptor_count; ++i)
        if (os_descriptors[i].memory == memory) {
            (void)lkl_sys_munmap((long)os_descriptors[i].lkl, os_descriptors[i].length);
            os_descriptors[i] = os_descriptors[--os_descriptor_count];
            break;
        }
    pthread_mutex_unlock(&os_descriptor_lock);
}
#endif
#if defined(NVML_EMBEDDED) && defined(VULKAN_ELF_PROBE)
/* READY_AMD_GEM_TRACE=<seconds>: every amdgpu buffer the Linux Vulkan driver
 * creates (GEM_CREATE) or imports from host memory (GEM_USERPTR), with its
 * size, domains and flags, the thread that asked and the driver's call sites
 * (offsets in the ELF image, from the frame-pointer chain); every <seconds>,
 * the live bytes per kind:
 * READY_GEM total vram_mib= vis_mib= gtt_mib= userptr_mib= buffers=
 * READY_GEM site=N live_mib= peak_mib= live= made= dom=GTT|VRAM|VIS flags=0x thread= image= pcs=0x..,0x..
 * Diagnostic only; off unless set. */
#define GEM_LIVE_SLOTS 131072u
#define GEM_SITE_SLOTS 2048u
#define GEM_PCS 6
static struct { int fd; uint32_t handle; uint32_t site; uint64_t size; } gem_live[GEM_LIVE_SLOTS];
static struct {
    uint64_t key, live, peak, made;
    uint32_t count, domains;
    uint64_t flags;
    char thread[24];
    const char *image;
    uint64_t pcs[GEM_PCS];
} gem_sites[GEM_SITE_SLOTS];
static uint32_t gem_site_count;
static pthread_mutex_t gem_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t gem_last_report_ns, gem_interval_ns;
static int gem_trace_state; /* 0 unread, 1 on, -1 off */

static bool gem_trace_on(void)
{
    if (!gem_trace_state) {
        const char *value = getenv("READY_AMD_GEM_TRACE");
        gem_trace_state = value && atof(value) > 0 ? 1 : -1;
        if (gem_trace_state == 1) gem_interval_ns = (uint64_t)(atof(value) * 1e9);
    }
    return gem_trace_state == 1;
}

/* Return addresses inside the ELF images, walking the frame records while
 * they stay on this thread's stack. */
static unsigned gem_call_sites(uint64_t *pcs, const char **image)
{
    pthread_t self = pthread_self();
    const uintptr_t high = (uintptr_t)pthread_get_stackaddr_np(self);
    const uintptr_t low = high - pthread_get_stacksize_np(self);
    uintptr_t fp = (uintptr_t)__builtin_frame_address(0);
    unsigned found = 0;
    *image = NULL;
    for (unsigned depth = 0; depth < 32 && found < GEM_PCS; ++depth) {
        if (fp < low || fp + 16 > high || (fp & 7)) break;
        const uintptr_t next = ((const uintptr_t *)fp)[0];
        const uintptr_t lr = ((const uintptr_t *)fp)[1] & UINT64_C(0x0000ffffffffffff);
        for (unsigned j = 0; j < elf_range_count; ++j)
            if (lr >= elf_ranges[j].start && lr < elf_ranges[j].end) {
                if (!*image) *image = elf_ranges[j].path;
                if (elf_ranges[j].path == *image) pcs[found++] = lr - elf_ranges[j].map.l_addr;
                break;
            }
        if (next <= fp) break;
        fp = next;
    }
    return found;
}

static uint32_t gem_hash(int fd, uint32_t handle) { return ((uint32_t)fd * 2654435761u ^ handle * 40503u) & (GEM_LIVE_SLOTS - 1); }

static void gem_report_locked(uint64_t now)
{
    uint64_t vram = 0, vis = 0, gtt = 0, userptr = 0, buffers = 0;
    for (uint32_t i = 0; i < gem_site_count; ++i) {
        const uint64_t live = gem_sites[i].live;
        buffers += gem_sites[i].count;
        if (gem_sites[i].flags & (UINT64_C(1) << 63)) userptr += live;
        else if (gem_sites[i].domains & 4) {
            if (gem_sites[i].flags & 1) vis += live; else vram += live;
        } else if (gem_sites[i].domains & 2) gtt += live;
    }
    fprintf(stderr, "READY_GEM total vram_mib=%.1f vis_mib=%.1f gtt_mib=%.1f userptr_mib=%.1f buffers=%llu\n", vram / 1048576.0,
            vis / 1048576.0, gtt / 1048576.0, userptr / 1048576.0, (unsigned long long)buffers);
    /* The 30 largest kinds by live bytes (or by peak once freed). */
    bool shown[GEM_SITE_SLOTS] = {0};
    for (int rank = 0; rank < 30; ++rank) {
        int best = -1;
        for (uint32_t i = 0; i < gem_site_count; ++i)
            if (!shown[i] && (best < 0 || gem_sites[i].live > gem_sites[best].live ||
                              (gem_sites[i].live == gem_sites[best].live && gem_sites[i].peak > gem_sites[best].peak)))
                best = (int)i;
        if (best < 0 || !gem_sites[best].peak) break;
        shown[best] = true;
        char pcs[160] = {0};
        int used = 0;
        for (unsigned k = 0; k < GEM_PCS && gem_sites[best].pcs[k] && used < (int)sizeof(pcs) - 20; ++k)
            used += snprintf(pcs + used, sizeof(pcs) - (size_t)used, "%s0x%llx", k ? "," : "",
                             (unsigned long long)gem_sites[best].pcs[k]);
        const uint64_t flags = gem_sites[best].flags;
        fprintf(stderr, "READY_GEM site=%d live_mib=%.1f peak_mib=%.1f live=%u made=%llu dom=%s flags=0x%llx thread=%s image=%s pcs=%s\n",
                best, gem_sites[best].live / 1048576.0, gem_sites[best].peak / 1048576.0, gem_sites[best].count,
                (unsigned long long)gem_sites[best].made,
                flags & (UINT64_C(1) << 63) ? "USERPTR" : gem_sites[best].domains & 4 ? (flags & 1 ? "VIS" : "VRAM") :
                gem_sites[best].domains & 2 ? "GTT" : "OTHER",
                (unsigned long long)(flags & ~(UINT64_C(1) << 63)), gem_sites[best].thread,
                gem_sites[best].image ? strrchr(gem_sites[best].image, '/') ? strrchr(gem_sites[best].image, '/') + 1 :
                gem_sites[best].image : "-", pcs);
    }
    gem_last_report_ns = now;
}

static void gem_created(int fd, uint32_t handle, uint64_t size, uint32_t domains, uint64_t flags)
{
    uint64_t pcs[GEM_PCS] = {0};
    const char *image = NULL;
    gem_call_sites(pcs, &image);
    char thread[24] = {0};
    pthread_getname_np(pthread_self(), thread, sizeof(thread));
    uint64_t key = UINT64_C(1469598103934665603);
#define GEM_MIX(v) do { key ^= (uint64_t)(v); key *= UINT64_C(1099511628211); } while (0)
    GEM_MIX(domains); GEM_MIX(flags);
    for (unsigned k = 0; k < GEM_PCS; ++k) GEM_MIX(pcs[k]);
    for (const char *c = thread; *c; ++c) GEM_MIX((unsigned char)*c);
#undef GEM_MIX
    pthread_mutex_lock(&gem_lock);
    uint32_t site = UINT32_MAX;
    for (uint32_t i = 0; i < gem_site_count; ++i) if (gem_sites[i].key == key) { site = i; break; }
    if (site == UINT32_MAX && gem_site_count < GEM_SITE_SLOTS) {
        site = gem_site_count++;
        gem_sites[site].key = key;
        gem_sites[site].domains = domains;
        gem_sites[site].flags = flags;
        gem_sites[site].image = image;
        memcpy(gem_sites[site].thread, thread, sizeof(thread));
        memcpy(gem_sites[site].pcs, pcs, sizeof(pcs));
    }
    if (site != UINT32_MAX) {
        gem_sites[site].live += size;
        gem_sites[site].count++;
        gem_sites[site].made++;
        if (gem_sites[site].live > gem_sites[site].peak) gem_sites[site].peak = gem_sites[site].live;
        for (uint32_t i = gem_hash(fd, handle), probes = 0; probes < GEM_LIVE_SLOTS; i = (i + 1) & (GEM_LIVE_SLOTS - 1), ++probes)
            if (!gem_live[i].size) { gem_live[i].fd = fd; gem_live[i].handle = handle; gem_live[i].site = site; gem_live[i].size = size; break; }
    }
    const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (now - gem_last_report_ns >= gem_interval_ns) gem_report_locked(now);
    pthread_mutex_unlock(&gem_lock);
}

static void gem_closed(int fd, uint32_t handle)
{
    pthread_mutex_lock(&gem_lock);
    for (uint32_t i = gem_hash(fd, handle), probes = 0; probes < GEM_LIVE_SLOTS; i = (i + 1) & (GEM_LIVE_SLOTS - 1), ++probes) {
        if (!gem_live[i].size) break;
        if (gem_live[i].fd == fd && gem_live[i].handle == handle) {
            const uint32_t site = gem_live[i].site;
            gem_sites[site].live -= gem_live[i].size;
            gem_sites[site].count--;
            /* Keep the probe chain intact: move later entries of the chain back. */
            gem_live[i].size = 0;
            for (uint32_t j = (i + 1) & (GEM_LIVE_SLOTS - 1); gem_live[j].size; j = (j + 1) & (GEM_LIVE_SLOTS - 1)) {
                const uint32_t home = gem_hash(gem_live[j].fd, gem_live[j].handle);
                const bool between = i <= j ? (home <= i || home > j) : (home <= i && home > j);
                if (between) { gem_live[i] = gem_live[j]; gem_live[j].size = 0; i = j; }
            }
            break;
        }
    }
    const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (now - gem_last_report_ns >= gem_interval_ns) gem_report_locked(now);
    pthread_mutex_unlock(&gem_lock);
}

/* Around a DRM request: amdgpu buffer creation (GEM_CREATE: a union whose
 * input the reply overwrites, so it is read before), import of host memory
 * (GEM_USERPTR) and close. */
struct gem_pre { bool create, userptr; uint64_t size, domains, flags; };
static void gem_trace_before(unsigned long request, const void *argument, struct gem_pre *pre)
{
    pre->create = pre->userptr = false;
    if (!argument || !gem_trace_on()) return;
    const uint64_t *in = argument;
    if (request == 0xc0206440) { /* DRM_IOCTL_AMDGPU_GEM_CREATE: {bo_size, alignment, domains, domain_flags} */
        pre->create = true; pre->size = in[0]; pre->domains = in[2]; pre->flags = in[3];
    } else if (request == 0xc0186451) { /* DRM_IOCTL_AMDGPU_GEM_USERPTR: {addr, size, flags, handle} */
        pre->userptr = true; pre->size = in[1]; pre->domains = 2; pre->flags = UINT64_C(1) << 63 | ((const uint32_t *)argument)[4];
    }
}
static void gem_trace_after(int fd, unsigned long request, const void *argument, const struct gem_pre *pre)
{
    if (!argument || gem_trace_state != 1) return;
    if (pre->create) gem_created(fd, ((const uint32_t *)argument)[0], pre->size, (uint32_t)pre->domains, pre->flags);
    else if (pre->userptr) gem_created(fd, ((const uint32_t *)argument)[5], pre->size, 2, pre->flags);
    else if (request == 0x40086409) gem_closed(fd, ((const uint32_t *)argument)[0]); /* DRM_IOCTL_GEM_CLOSE */
}
#endif

#ifdef READY_ICD_BACKEND
extern long ready_nvkms_modeset_ioctl(int fd, const void *argument);
#endif

static int shim_ioctl(int fd, unsigned long request, void *argument)
{
#ifdef READY_ISOLATED_ICD_LAB
#ifdef READY_SHARED_LKL_LAB
    extern int rk_elf_ioctl(int, unsigned long, void *);
    int status = rk_elf_ioctl(fd, request, argument);
    if (status != -LKL_ENOTTY) {
        if (status < 0) { linux_errno = -status; return -1; }
        return status;
    }
#endif
    /* Stop before any driver-specific conversion or descriptor adoption. */
    extern void lab_icd_refused(int);
    lab_icd_refused(1);
    linux_errno = 25;
    return -1;
#endif
#ifdef NVML_EMBEDDED
    if (host_fd(fd)) return host_fail(25 /* ENOTTY */);
    primary_request(fd, request);
#ifdef READY_LKL_CONTROL_PROFILE
    extern void ready_lkl_note_ioctl(unsigned long, const void *);
    ready_lkl_note_ioctl(request, argument);
#endif
    /* READY_ELF_IOTRACE=1: the argument words of every DRM request, before the call. */
    if (((request >> 8) & 0xff) == 'd' && argument && elf_iotrace_on()) {
        const size_t words = (((request >> 16) & 0x3fff) + 7) / 8;
        char line[512];
        int used = snprintf(line, sizeof(line), "NVML_ELF_IOCTL_IN request=0x%lx", request);
        for (size_t i = 0; i < words && i < 16 && used < (int)sizeof(line) - 20; ++i) {
            uint64_t word;
            memcpy(&word, (const char *)argument + 8 * i, 8);
            used += snprintf(line + used, sizeof(line) - (size_t)used, " %016llx", (unsigned long long)word);
        }
        fprintf(stderr, "%s\n", line);
    }
    /* NV_ESC_RM_VID_HEAP_CONTROL, function ALLOC_OS_DESCRIPTOR, virtual address descriptor */
    if ((request & 0xffff) == 0x464a && argument && ((const uint32_t *)argument)[2] == 27 &&
        ((const uint32_t *)argument)[20] == 0) {
        uint8_t *params = argument;
        uint64_t descriptor, limit;
        memcpy(&descriptor, params + 64, 8);
        memcpy(&limit, params + 72, 8);
        if (descriptor && !lkl_window_address((uintptr_t)descriptor)) {
            void *lkl = NULL;
            size_t lkl_length = 0;
            const uint64_t adopted = os_descriptor_adopt(descriptor, limit + 1, &lkl, &lkl_length);
            if (adopted) {
                memcpy(params + 64, &adopted, 8);
                long result = shim_result(lkl_sys_ioctl((unsigned)fd, (unsigned)request, (unsigned long)argument));
                memcpy(params + 64, &descriptor, 8);
                uint32_t status, memory;
                memcpy(&status, params + 20, 4);
                memcpy(&memory, params + 40, 4);
                if (result == 0 && status == 0) {
                    pthread_mutex_lock(&os_descriptor_lock);
                    if (os_descriptor_count < sizeof(os_descriptors) / sizeof(os_descriptors[0]))
                        os_descriptors[os_descriptor_count++] = (struct os_descriptor){memory, lkl, lkl_length};
                    pthread_mutex_unlock(&os_descriptor_lock);
                } else {
                    (void)lkl_sys_munmap((long)lkl, lkl_length); /* the caller's range keeps the LKL pages until it unmaps */
                }
                fprintf(stderr, "ELF_OSDESC host=%#llx length=%#llx lkl=%#llx memory=%#x status=%#x result=%ld\n",
                        (unsigned long long)descriptor, (unsigned long long)(limit + 1), (unsigned long long)adopted,
                        memory, status, result);
                nv_status_trace(fd, request, argument);
                return (int)result;
            }
        }
    }
    /* NV_ESC_RM_ALLOC_MEMORY of NV01_MEMORY_SYSTEM_OS_DESCRIPTOR (0x71): the same
     * registration of the caller's own memory through the allocation escape
     * (CUDA uses it for its pinned and unified-memory ranges). */
    if ((request & 0xffff) == 0x4627 && argument && ((const uint32_t *)argument)[3] == 0x71) {
        uint8_t *params = argument;
        uint64_t descriptor, limit;
        memcpy(&descriptor, params + 24, 8);
        memcpy(&limit, params + 32, 8);
        if (descriptor && !lkl_window_address((uintptr_t)descriptor)) {
            void *lkl = NULL;
            size_t lkl_length = 0;
            const uint64_t adopted = os_descriptor_adopt(descriptor, limit + 1, &lkl, &lkl_length);
            if (adopted) {
                memcpy(params + 24, &adopted, 8);
                long result = shim_result(lkl_sys_ioctl((unsigned)fd, (unsigned)request, (unsigned long)argument));
                memcpy(params + 24, &descriptor, 8);
                uint32_t status, memory;
                memcpy(&status, params + 40, 4);
                memcpy(&memory, params + 8, 4);
                if (result == 0 && status == 0) {
                    pthread_mutex_lock(&os_descriptor_lock);
                    if (os_descriptor_count < sizeof(os_descriptors) / sizeof(os_descriptors[0]))
                        os_descriptors[os_descriptor_count++] = (struct os_descriptor){memory, lkl, lkl_length};
                    pthread_mutex_unlock(&os_descriptor_lock);
                } else {
                    (void)lkl_sys_munmap((long)lkl, lkl_length);
                }
                fprintf(stderr, "ELF_OSDESC alloc host=%#llx length=%#llx lkl=%#llx memory=%#x status=%#x result=%ld\n",
                        (unsigned long long)descriptor, (unsigned long long)(limit + 1), (unsigned long long)adopted,
                        memory, status, result);
                nv_status_trace(fd, request, argument);
                return (int)result;
            }
        }
    }
    /* NV_ESC_RM_FREE: drop the LKL side of a freed OS descriptor. */
    if ((request & 0xffff) == 0x4629 && argument) os_descriptor_release(((const uint32_t *)argument)[2]);
#endif
#ifdef NVML_EMBEDDED
    const bool io_stats = elf_iostats_on();
    const uint64_t stats_began = io_stats ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) : 0;
    if (drm_trace_on < 0) drm_trace_on = getenv("READY_ELF_DRMTRACE") && getenv("READY_ELF_DRMTRACE")[0] == '1';
    const uint64_t began = drm_trace_on ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) : 0;
    if (drm_trace_on && ((request & 0xff) == 0xc3 || (request & 0xff) == 0xca) && (request & 0xff00) == 0x6400)
        drm_trace(fd, request, argument, -999, 0); /* a wait that may never return is logged on entry too */
#ifdef VULKAN_ELF_PROBE
    struct gem_pre gem_pre;
    gem_trace_before(request, argument, &gem_pre);
#endif
    long native;
#ifdef READY_ICD_BACKEND
    if (request == 0xc0106d00u && argument)
        native = ready_nvkms_modeset_ioctl(fd, argument);
    else
#endif
        native = lkl_sys_ioctl((unsigned)fd, (unsigned)request, (unsigned long)argument);
    const long result = shim_result(native);
#ifdef READY_LKL_CONTROL_PROFILE
    if (result == 0) {
        extern void ready_lkl_note_result(unsigned long, const void *);
        ready_lkl_note_result(request, argument);
    }
#endif
#ifdef VULKAN_ELF_PROBE
    if (result == 0) gem_trace_after(fd, request, argument, &gem_pre);
#endif
    if (drm_trace_on) drm_trace(fd, request, argument, result, clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - began);
    if (io_stats) {
        const uint64_t spent = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - stats_began;
        elf_iostats_add((unsigned)request, spent);
        /* NVIDIA RM controls: also per control command (the request field shows the command). */
        if ((request & 0xffff) == 0x462a && argument) elf_iostats_add(((const uint32_t *)argument)[2], spent);
    }
    if (result == 0) nv_status_trace(fd, request, argument);
    if (result == 0) nv_rm_trace(fd, request, argument);
#else
    (void)argument;
    long result = -1; linux_errno = ENOSYS;
#endif
    if (result < 0 || elf_iotrace_on())
        fprintf(stderr, "NVML_ELF_IOCTL fd=%d request=0x%lx result=%ld errno=%d\n",
                fd, request, result, linux_errno);
    /* A refused DRM request: its argument words (the size is in the request number). */
    if (result < 0 && ((request >> 8) & 0xff) == 'd' && argument) {
        const size_t words = (((request >> 16) & 0x3fff) + 7) / 8;
        char line[512];
        int used = snprintf(line, sizeof(line), "NVML_ELF_IOCTL_ARG request=0x%lx", request);
        for (size_t i = 0; i < words && i < 16 && used < (int)sizeof(line) - 20; ++i) {
            uint64_t word;
            memcpy(&word, (const char *)argument + 8 * i, 8);
            used += snprintf(line + used, sizeof(line) - (size_t)used, " %016llx", (unsigned long long)word);
        }
        fprintf(stderr, "%s\n", line);
    }
    /* nvidia-uvm requests carry no size and report their status inside the
     * argument: READY_ELF_UVMTRACE=1 dumps its first words after the call. */
    if ((request < 0x10000 || (request >> 28) == 3) && argument) {
        static int uvm_trace = -1;
        if (uvm_trace < 0) uvm_trace = getenv("READY_ELF_UVMTRACE") != NULL;
        if (uvm_trace) {
            const uint32_t *w = argument;
            fprintf(stderr, "NVML_ELF_UVM fd=%d request=0x%lx words=%08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x\n",
                    fd, request, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7], w[8], w[9], w[10], w[11]);
        }
    }
    /* NVKMS (nvidia-modeset) answers every failed request with EPERM.
     * The ioctl trace also records successful modesets and flips. */
    if (request == 0xc0106d00 && argument && (result < 0 || elf_iotrace_on()))
        fprintf(stderr, "%s fd=%d cmd=%u size=%u result=%ld errno=%d\n",
                result < 0 ? "NVML_ELF_NVKMS_FAIL" : "NVML_ELF_NVKMS", fd,
                ((const uint32_t *)argument)[0], ((const uint32_t *)argument)[1], result, linux_errno);
    return (int)result;
}
static int shim_fcntl(int fd, int command, unsigned long argument)
{
#ifdef NVML_EMBEDDED
    if (host_fd(fd)) return host_fcntl(fd, command, argument);
    long result = shim_result(lkl_sys_fcntl((unsigned int)fd,
                                           (unsigned int)command, argument));
#else
    long result = fcntl(fd, command, argument); linux_errno = errno;
#endif
    fprintf(stderr, "NVML_ELF_FCNTL fd=%d cmd=%d arg=0x%lx result=%ld errno=%d\n",
            fd, command, argument, result, linux_errno);
    return (int)result;
}
static int shim_chmod(const char *path, unsigned mode)
{
#ifdef NVML_EMBEDDED
    if (host_path(path)) return (int)host_result(chmod(path, (mode_t)mode));
    return (int)shim_result(lkl_sys_chmod(path, (mode_t)mode));
#else
    int result = chmod(path, (mode_t)mode); linux_errno = errno; return result;
#endif
}
static int shim_chown(const char *path, unsigned uid, unsigned gid)
{
#ifdef NVML_EMBEDDED
    return (int)shim_result(lkl_sys_chown(path, uid, gid));
#else
    int result = chown(path, uid, gid); linux_errno = errno; return result;
#endif
}
static int shim_remove(const char *path)
{
#ifdef NVML_EMBEDDED
    if (host_path(path)) return (int)host_result(remove(path));
    return (int)shim_result(lkl_sys_unlinkat(LKL_AT_FDCWD, path, 0));
#else
    int result = remove(path); linux_errno = errno; return result;
#endif
}
static int shim_symlink(const char *target, const char *path)
{
#ifdef NVML_EMBEDDED
    long result = host_path(path) ? host_result(symlink(target, path))
                                  : shim_result(lkl_sys_symlinkat(target, LKL_AT_FDCWD, path));
#else
    long result = symlink(target, path); linux_errno = errno;
#endif
    fprintf(stderr, "NVML_ELF_SYMLINK target=%s path=%s result=%ld\n",
            target, path, result);
    return (int)result;
}
static int shim_mkdir(const char *path, unsigned mode)
{
#ifdef NVML_EMBEDDED
    long result = host_path(path) ? host_result(mkdir(path, (mode_t)mode))
                : host_above(path) ? host_fail(EEXIST)
                                  : shim_result(lkl_sys_mkdir(path, (mode_t)mode));
#else
    long result = mkdir(path, (mode_t)mode); linux_errno = errno;
#endif
    fprintf(stderr, "NVML_ELF_MKDIR path=%s mode=0%o result=%ld errno=%d\n",
            path, mode, result, linux_errno);
    return (int)result;
}
static int shim_scandir(const char *path, void *entries,
                        void *filter, void *compare)
{
    (void)filter; (void)compare;
    if (entries) *(void **)entries = NULL;
    linux_errno = ENOENT;
    fprintf(stderr, "ELF_SCANDIR path=%s result=-1\n", path ? path : "<null>");
    return -1;
}
static const char *last_dl_error;
static char *shim_dlerror(void)
{
    char *result = (char *)last_dl_error;
    last_dl_error = NULL;
    return result;
}
static bool rtcore_loaded; /* NVIDIA's ray tracing library, loaded beside the ICD */
static bool cuda_loaded, ptxjit_loaded, nvvm_loaded, libdrm_loaded;
/* NVIDIA's video codecs beside libcuda: NVDEC (libnvcuvid), NVENC (libnvidia-encode). */
static bool nvcuvid_loaded, nvencode_loaded;
/* libcuda's own extension (cuExtend*), which it opens by its versioned name at the first context. */
static bool nvcuextend_loaded;
/* NVIDIA's optical flow (NvOF*): beside libnvcuvid, which it needs. */
static bool opticalflow_loaded;
/* VA-API beside RADV: libva, libva-drm and Mesa's radeonsi VA driver. */
static bool libva_loaded, libva_drm_loaded, va_driver_loaded;
/* libva opens its driver as <LIBVA_DRIVERS_PATH entry>/radeonsi_drv_video.so: any directory, this file name. */
static bool dl_base_is(const char *name, const char *base)
{
    const char *slash = strrchr(name, '/');
    return strcmp(slash ? slash + 1 : name, base) == 0;
}
static void *shim_dlopen(const char *name, int flags)
{
    fprintf(stderr, "NVML_ELF_DLOPEN name=%s flags=0x%x\n",
            name ? name : "<self>", flags);
    if (!name) { last_dl_error = NULL; return (void *)(uintptr_t)2; }
    if (strcmp(name, "libpthread.so.0") == 0 ||
        strcmp(name, "libc.so.6") == 0 ||
        strcmp(name, "libdl.so.2") == 0 ||
        strcmp(name, "librt.so.1") == 0)
        { last_dl_error = NULL; return (void *)(uintptr_t)1; }
#ifdef VULKAN_ELF_PROBE
    if (strstr(name, "libnvidia-eglcore.so") ||
        strstr(name, "libnvidia-gpucomp.so") ||
        strstr(name, "libnvidia-glsi.so") ||
        strstr(name, "libnvidia-glvkspirv.so") ||
        strstr(name, "libnvidia-rmapi-tegra.so") ||
        (rtcore_loaded && strstr(name, "libnvidia-rtcore.so")) ||
        (cuda_loaded && strstr(name, "libcuda.so")) ||
        (ptxjit_loaded && strstr(name, "libnvidia-ptxjitcompiler.so")) ||
        (nvvm_loaded && strstr(name, "libnvidia-nvvm.so")) ||
        (nvcuvid_loaded && strstr(name, "libnvcuvid.so")) ||
        (nvcuextend_loaded && strstr(name, "libnvcuextend.so")) ||
        (opticalflow_loaded && strstr(name, "libnvidia-opticalflow.so")) ||
        (nvencode_loaded && strstr(name, "libnvidia-encode.so")) ||
        (libva_loaded && dl_base_is(name, "libva.so.2")) ||
        (libva_drm_loaded && dl_base_is(name, "libva-drm.so.2")) ||
        (va_driver_loaded && (dl_base_is(name, "radeonsi_drv_video.so") || dl_base_is(name, "libgallium_drv_video.so"))) ||
        (libdrm_loaded && strcmp(name, "libdrm.so.2") == 0))
        { last_dl_error = NULL; return (void *)(uintptr_t)3; }
#endif
    last_dl_error = "ELF dependency not loaded";
    return NULL;
}
static void *shim_dlsym(void *handle, const char *name)
{
    fprintf(stderr, "NVML_ELF_DLSYM handle=%p name=%s\n",
            handle, name ? name : "<null>");
    if (name && (!handle || handle == (void *)(uintptr_t)1 ||
                 handle == (void *)(uintptr_t)2 ||
                 handle == (void *)(uintptr_t)3)) {
        /* dlsym reports absent symbols as NULL; never hand out a thunk
         * (callers test hooks such as __malloc_hook by value). */
        void *target = resolve_import(name, true);
        if (!target && pure_host_symbol(name)) target = dlsym(RTLD_DEFAULT, name);
#ifdef VULKAN_ELF_PROBE
        void *wrapped = wrap_host_target(target);
        if (wrapped) last_dl_error = NULL;
        fprintf(stderr, "NVML_ELF_DLSYM_RESOLVED name=%s target=%p wrapped=%p\n",
                name, target, wrapped);
        return wrapped;
#else
        if (target) last_dl_error = NULL;
        return target;
#endif
    }
    last_dl_error = "ELF symbol not loaded";
    return NULL;
}
static int shim_dlclose(void *handle) { (void)handle; return 0; }
static int shim_dladdr1(const void *address, Dl_info *info,
                        void **extra, int flags)
{
    if (info) memset(info, 0, sizeof(*info));
    if (extra) *extra = NULL;
#ifdef VULKAN_ELF_PROBE
    uintptr_t at = (uintptr_t)address;
    for (unsigned i = 0; i < elf_range_count; ++i) {
        struct mapped_elf_range *range = &elf_ranges[i];
        if (at < range->start || at >= range->end) continue;
        if (info) {
            info->dli_fname = range->path;
            info->dli_fbase = (void *)range->map.l_addr;
        }
        if (extra && flags == 2) *extra = &range->map;
        fprintf(stderr, "ELF_DLADDR1 address=%p flags=%d result=1 image=%s\n",
                address, flags, range->path);
        return 1;
    }
#endif
    fprintf(stderr, "ELF_DLADDR1 address=%p flags=%d result=0\n", address, flags);
    return 0;
}
#ifdef VULKAN_ELF_PROBE
/* Linux's dl_phdr_info prefix, through dlpi_tls_data. */
struct linux_dl_phdr_info {
    Elf64_Addr dlpi_addr;
    const char *dlpi_name;
    const Elf64_Phdr *dlpi_phdr;
    Elf64_Half dlpi_phnum;
    uint64_t dlpi_adds, dlpi_subs;
    size_t dlpi_tls_modid;
    void *dlpi_tls_data;
};
static int shim_dl_iterate_phdr(int (*callback)(struct linux_dl_phdr_info *,
                                                size_t, void *), void *data)
{
    for (unsigned i = 0; i < elf_range_count; ++i) {
        struct mapped_elf_range *range = &elf_ranges[i];
        struct linux_dl_phdr_info info = {
            .dlpi_addr = range->map.l_addr,
            .dlpi_name = range->path,
            .dlpi_phdr = range->phdrs,
            .dlpi_phnum = range->phnum,
            .dlpi_adds = elf_range_count,
            .dlpi_tls_modid = i + 1,
        };
        fprintf(stderr, "ELF_DL_ITERATE_PHDR image=%s phnum=%u\n",
                range->path, range->phnum);
        os_set_custom_x18_abi_enabled(true);
        int status = callback(&info, sizeof(info), data);
        if (!os_custom_x18_abi_enabled()) {
            fprintf(stderr, "ELF_DL_ITERATE_PHDR_LOST_X18_MODE image=%s\n",
                    range->path);
            _exit(87);
        }
        os_set_custom_x18_abi_enabled(false);
        if (status) return status;
    }
    return 0;
}
#endif
static int shim_pthread_once(int *control, void (*initializer)(void))
{
    int expected = 0;
    if (__atomic_compare_exchange_n(control, &expected, 1, false,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
#ifdef VULKAN_ELF_PROBE
        os_set_custom_x18_abi_enabled(true);
#endif
        initializer();
#ifdef VULKAN_ELF_PROBE
        if (!os_custom_x18_abi_enabled()) {
            fprintf(stderr, "ELF_PTHREAD_ONCE_LOST_X18_MODE initializer=%p\n",
                    (void *)initializer);
            _exit(87);
        }
        os_set_custom_x18_abi_enabled(false);
#endif
        __atomic_store_n(control, 2, __ATOMIC_RELEASE);
    } else {
        while (__atomic_load_n(control, __ATOMIC_ACQUIRE) != 2)
            sched_yield();
    }
    return 0;
}
static pthread_mutex_t key_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_key_t native_keys[256];
static unsigned native_key_count;
static int shim_key_create(unsigned *output, void (*destructor)(void *))
{
    pthread_key_t native = 0;
    int status = pthread_key_create(&native, destructor);
    if (status) return status;
    pthread_mutex_lock(&key_lock);
    if (native_key_count + 1 >= sizeof(native_keys)/sizeof(native_keys[0])) {
        pthread_mutex_unlock(&key_lock);
        pthread_key_delete(native);
        return EAGAIN;
    }
    unsigned key = ++native_key_count;
    native_keys[key] = native;
    pthread_mutex_unlock(&key_lock);
    *output = key;
    return 0;
}
static void *shim_getspecific(unsigned key)
{ return key && key <= native_key_count ? pthread_getspecific(native_keys[key]) : NULL; }
static int shim_setspecific(unsigned key, const void *value)
{ return key && key <= native_key_count ?
    pthread_setspecific(native_keys[key], value) : EINVAL; }
static int shim_key_delete(unsigned key)
{ return key && key <= native_key_count ? pthread_key_delete(native_keys[key]) : EINVAL; }

#ifdef READY_ELF_AOT
/* A thread that waits in Darwin's pthread_rwlock and is interrupted by a signal is never woken again (macOS 27: a program
 * of 40 lines hangs in a second; mutexes and condition variables do not). A game may use signals. This lock waits on its
 * own word, which a signal only makes it look at again. As in glibc readers go first, so a thread may read twice. */
typedef struct { _Atomic uint32_t state; } guest_rwlock_t; /* the readers, or WRITTEN; WAITED: somebody sleeps */
enum { RWLOCK_WAITED = 1 << 30 };
#define RWLOCK_WRITTEN 0x80000000u
static int guest_rwlock_init(guest_rwlock_t *lock, const void *unused) { (void)unused; atomic_init(&lock->state, 0); return 0; }
static int guest_rwlock_destroy(guest_rwlock_t *lock) { return atomic_load(&lock->state) ? EBUSY : 0; }
static int guest_rwlock_take(guest_rwlock_t *lock, bool write, bool wait)
{
    uint32_t seen = atomic_load_explicit(&lock->state, memory_order_relaxed);
    for (;;) {
        if (write ? !(seen & ~(uint32_t)RWLOCK_WAITED) : !(seen & RWLOCK_WRITTEN)) {
            if (atomic_compare_exchange_weak_explicit(&lock->state, &seen, write ? seen | RWLOCK_WRITTEN : seen + 1, memory_order_acquire, memory_order_relaxed)) return 0;
            continue;
        }
        if (!wait) return EBUSY;
        const uint32_t waited = seen | RWLOCK_WAITED;
        if (seen != waited && !atomic_compare_exchange_weak_explicit(&lock->state, &seen, waited, memory_order_relaxed, memory_order_relaxed)) continue;
        (void)os_sync_wait_on_address(&lock->state, waited, sizeof(lock->state), OS_SYNC_WAIT_ON_ADDRESS_NONE);
        seen = atomic_load_explicit(&lock->state, memory_order_relaxed);
    }
}
static int guest_rwlock_rdlock(guest_rwlock_t *lock) { return guest_rwlock_take(lock, false, true); }
static int guest_rwlock_wrlock(guest_rwlock_t *lock) { return guest_rwlock_take(lock, true, true); }
static int guest_rwlock_trywrlock(guest_rwlock_t *lock) { return guest_rwlock_take(lock, true, false); }
static int guest_rwlock_tryrdlock(guest_rwlock_t *lock) { return guest_rwlock_take(lock, false, false); }
static int guest_rwlock_unlock(guest_rwlock_t *lock)
{
    uint32_t seen = atomic_load_explicit(&lock->state, memory_order_relaxed), after;
    do {
        if (!(seen & ~(uint32_t)RWLOCK_WAITED)) return EPERM;
        after = seen & RWLOCK_WRITTEN ? 0 : seen - 1;
        if (after == RWLOCK_WAITED) after = 0; /* the last reader */
    } while (!atomic_compare_exchange_weak_explicit(&lock->state, &seen, after, memory_order_release, memory_order_relaxed));
    if (!after && seen & RWLOCK_WAITED) (void)os_sync_wake_by_address_all(&lock->state, sizeof(lock->state), OS_SYNC_WAKE_BY_ADDRESS_NONE);
    return 0;
}
#else
typedef pthread_rwlock_t guest_rwlock_t;
#define guest_rwlock_init pthread_rwlock_init
#define guest_rwlock_destroy pthread_rwlock_destroy
#define guest_rwlock_rdlock pthread_rwlock_rdlock
#define guest_rwlock_wrlock pthread_rwlock_wrlock
#define guest_rwlock_trywrlock pthread_rwlock_trywrlock
#define guest_rwlock_tryrdlock pthread_rwlock_tryrdlock
#define guest_rwlock_unlock pthread_rwlock_unlock
#endif

enum sync_kind { SYNC_MUTEX, SYNC_RWLOCK, SYNC_COND };
/* Linux pthread objects are opaque memory the host never interprets: each
 * gets a native object, found by its Linux address. Lookups happen on every
 * lock and unlock, so the table is hashed (a GPU driver creates thousands of
 * these: one or more per pipeline, buffer, fence...). */
struct sync_record {
    const void *linux_address;
    enum sync_kind kind;
    bool monotonic; /* condition variable timed waits use CLOCK_MONOTONIC */
    union {
        pthread_mutex_t mutex;
        guest_rwlock_t rwlock;
        pthread_cond_t cond;
    } native;
    struct sync_record *next;
};
#define SYNC_BUCKETS 8192u
static pthread_mutex_t sync_bucket_locks[64] = {
#define SYNC_LOCK_INIT PTHREAD_MUTEX_INITIALIZER
    SYNC_LOCK_INIT, SYNC_LOCK_INIT, SYNC_LOCK_INIT, SYNC_LOCK_INIT, SYNC_LOCK_INIT, SYNC_LOCK_INIT, SYNC_LOCK_INIT, SYNC_LOCK_INIT,
    SYNC_LOCK_INIT, SYNC_LOCK_INIT, SYNC_LOCK_INIT, SYNC_LOCK_INIT, SYNC_LOCK_INIT, SYNC_LOCK_INIT, SYNC_LOCK_INIT, SYNC_LOCK_INIT,
    SYNC_LOCK_INIT, SYNC_LOCK_INIT, SYNC_LOCK_INIT, SYNC_LOCK_INIT, SYNC_LOCK_INIT, SYNC_LOCK_INIT, SYNC_LOCK_INIT, SYNC_LOCK_INIT,
    SYNC_LOCK_INIT, SYNC_LOCK_INIT, SYNC_LOCK_INIT, SYNC_LOCK_INIT, SYNC_LOCK_INIT, SYNC_LOCK_INIT, SYNC_LOCK_INIT, SYNC_LOCK_INIT,
    SYNC_LOCK_INIT, SYNC_LOCK_INIT, SYNC_LOCK_INIT, SYNC_LOCK_INIT, SYNC_LOCK_INIT, SYNC_LOCK_INIT, SYNC_LOCK_INIT, SYNC_LOCK_INIT,
    SYNC_LOCK_INIT, SYNC_LOCK_INIT, SYNC_LOCK_INIT, SYNC_LOCK_INIT, SYNC_LOCK_INIT, SYNC_LOCK_INIT, SYNC_LOCK_INIT, SYNC_LOCK_INIT,
    SYNC_LOCK_INIT, SYNC_LOCK_INIT, SYNC_LOCK_INIT, SYNC_LOCK_INIT, SYNC_LOCK_INIT, SYNC_LOCK_INIT, SYNC_LOCK_INIT, SYNC_LOCK_INIT,
    SYNC_LOCK_INIT, SYNC_LOCK_INIT, SYNC_LOCK_INIT, SYNC_LOCK_INIT, SYNC_LOCK_INIT, SYNC_LOCK_INIT, SYNC_LOCK_INIT, SYNC_LOCK_INIT,
#undef SYNC_LOCK_INIT
};
/* Each stripe shares its existing bucket lock. Keep the table and a bounded
 * supply of native wait objects together, so a lock/unlock or fence wait
 * never needs a residency call. Overflow retains the normal calloc path. */
#define SYNC_STRIPES (sizeof(sync_bucket_locks) / sizeof(sync_bucket_locks[0]))
struct sync_stripe {
    struct sync_record *available;
    unsigned used;
    struct sync_record records[SYNC_BUCKETS / SYNC_STRIPES];
};
static _Alignas(16384) struct {
    struct sync_record *buckets[SYNC_BUCKETS];
    struct sync_stripe stripes[SYNC_STRIPES];
} sync_table;
static atomic_bool sync_resident;

static struct sync_record *new_sync_record(unsigned bucket)
{
    if (atomic_load_explicit(&sync_resident, memory_order_relaxed)) {
        struct sync_stripe *stripe = &sync_table.stripes[bucket % SYNC_STRIPES];
        if (stripe->available) {
            struct sync_record *record = stripe->available;
            stripe->available = record->next;
            memset(record, 0, sizeof(*record));
            return record;
        }
        if (stripe->used < SYNC_BUCKETS / SYNC_STRIPES)
            return &stripe->records[stripe->used++];
    }
    return calloc(1, sizeof(struct sync_record));
}

static void recycle_sync_record(unsigned bucket, struct sync_record *record, bool locked)
{
    struct sync_stripe *stripe = &sync_table.stripes[bucket % SYNC_STRIPES];
    uintptr_t offset = (uintptr_t)record - (uintptr_t)stripe->records;
    if (offset >= sizeof(stripe->records)) {
        free(record);
        return;
    }
    pthread_mutex_t *guard = &sync_bucket_locks[bucket % SYNC_STRIPES];
    if (!locked) pthread_mutex_lock(guard);
    record->next = stripe->available;
    stripe->available = record;
    if (!locked) pthread_mutex_unlock(guard);
}

static unsigned sync_bucket(const void *address)
{
    uint64_t key = (uint64_t)(uintptr_t)address >> 3;
    key ^= key >> 17;
    key *= UINT64_C(0x9E3779B97F4A7C15);
    return (unsigned)(key >> 40) % SYNC_BUCKETS;
}

/* Darwin lets the thread that just released a mutex take it again first. A
 * driver thread that allocates in a loop then keeps the renderer waiting for
 * seconds. READY_ELF_FAIR_MUTEX=1 hands a contended mutex to the next waiter. */
static bool fair_mutexes(void)
{
    static _Atomic int known;
    if (!known) {
        const char *value = getenv("READY_ELF_FAIR_MUTEX");
#ifdef READY_LKL_CONTROL_LAB
        known = value && *value == '0' ? 1 : 2; /* isolated clients: on */
#else
        known = value && *value == '1' ? 2 : 1;
#endif
    }
    return known == 2;
}

static struct sync_record *sync_get(const void *address, enum sync_kind kind,
                                    bool create)
{
    if (!address) return NULL;
    const unsigned bucket = sync_bucket(address);
    pthread_mutex_t *lock = &sync_bucket_locks[bucket % SYNC_STRIPES];
    pthread_mutex_lock(lock);
    struct sync_record *record = sync_table.buckets[bucket];
    while (record && (record->linux_address != address || record->kind != kind))
        record = record->next;
    if (!record && create) {
        record = new_sync_record(bucket);
        if (record) {
            record->linux_address = address;
            record->kind = kind;
            int status = 0;
            if (kind == SYNC_MUTEX) {
                pthread_mutexattr_t attr;
                pthread_mutexattr_init(&attr);
                pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
                if (fair_mutexes()) pthread_mutexattr_setpolicy_np(&attr, PTHREAD_MUTEX_POLICY_FAIRSHARE_NP);
                status = pthread_mutex_init(&record->native.mutex, &attr);
                pthread_mutexattr_destroy(&attr);
            } else if (kind == SYNC_RWLOCK)
                status = guest_rwlock_init(&record->native.rwlock, NULL);
            else status = pthread_cond_init(&record->native.cond, NULL);
            if (status) { recycle_sync_record(bucket, record, true); record = NULL; }
            else { record->next = sync_table.buckets[bucket]; sync_table.buckets[bucket] = record; }
        }
    }
    pthread_mutex_unlock(lock);
    return record;
}

static int sync_drop(const void *address, enum sync_kind kind)
{
    const unsigned bucket = sync_bucket(address);
    pthread_mutex_t *lock = &sync_bucket_locks[bucket % SYNC_STRIPES];
    pthread_mutex_lock(lock);
    struct sync_record **link = &sync_table.buckets[bucket];
    while (*link && ((*link)->linux_address != address || (*link)->kind != kind))
        link = &(*link)->next;
    struct sync_record *record = *link;
    if (record) *link = record->next;
    pthread_mutex_unlock(lock);
    if (!record) return 0;
    int status = kind == SYNC_MUTEX ? pthread_mutex_destroy(&record->native.mutex) :
        kind == SYNC_RWLOCK ? guest_rwlock_destroy(&record->native.rwlock) :
        pthread_cond_destroy(&record->native.cond);
    recycle_sync_record(bucket, record, false);
    return status;
}

static int shim_mutex_init(void *address, const void *attr)
{ (void)attr; return sync_get(address, SYNC_MUTEX, true) ? 0 : ENOMEM; }
static int shim_mutex_lock(void *address)
{
    struct sync_record *r = sync_get(address, SYNC_MUTEX, true);
    return r ? pthread_mutex_lock(&r->native.mutex) : ENOMEM;
}
static int shim_mutex_unlock(void *address)
{
    struct sync_record *r = sync_get(address, SYNC_MUTEX, false);
    return r ? pthread_mutex_unlock(&r->native.mutex) : EINVAL;
}
static int shim_mutex_destroy(void *address)
{ return sync_drop(address, SYNC_MUTEX); }
static int shim_rwlock_init(void *address, const void *attr)
{ (void)attr; return sync_get(address, SYNC_RWLOCK, true) ? 0 : ENOMEM; }
static int shim_rwlock_rdlock(void *address)
{
    struct sync_record *r = sync_get(address, SYNC_RWLOCK, true);
    return r ? guest_rwlock_rdlock(&r->native.rwlock) : ENOMEM;
}
static int shim_rwlock_wrlock(void *address)
{
    struct sync_record *r = sync_get(address, SYNC_RWLOCK, true);
    return r ? guest_rwlock_wrlock(&r->native.rwlock) : ENOMEM;
}
static int shim_rwlock_trywrlock(void *address)
{
    struct sync_record *r = sync_get(address, SYNC_RWLOCK, true);
    return r ? guest_rwlock_trywrlock(&r->native.rwlock) : ENOMEM;
}
static int shim_rwlock_unlock(void *address)
{
    struct sync_record *r = sync_get(address, SYNC_RWLOCK, false);
    return r ? guest_rwlock_unlock(&r->native.rwlock) : EINVAL;
}
static int shim_rwlock_destroy(void *address)
{ return sync_drop(address, SYNC_RWLOCK); }
static int shim_cond_init(void *address, const void *attr)
{ (void)attr; return sync_get(address, SYNC_COND, true) ? 0 : ENOMEM; }
static int shim_cond_wait(void *address, void *mutex)
{
#if defined(NVML_EMBEDDED) && defined(READY_ISOLATED_ICD_LAB)
    comm_pending_apply(); /* a name another thread gave this one (elf_client_files.inc) */
#endif
    struct sync_record *c = sync_get(address, SYNC_COND, true);
    struct sync_record *m = sync_get(mutex, SYNC_MUTEX, false);
    return c && m ? pthread_cond_wait(&c->native.cond, &m->native.mutex) : EINVAL;
}
/* A condition variable nobody has waited on yet has no native object: it may
 * be statically initialized (PTHREAD_COND_INITIALIZER, as libstdc++'s
 * std::condition_variable is) and never passed to pthread_cond_init. Waking
 * it is valid and wakes nobody; glibc returns 0. */
static int shim_cond_signal(void *address)
{
    struct sync_record *r = sync_get(address, SYNC_COND, false);
    return r ? pthread_cond_signal(&r->native.cond) : 0;
}
static int shim_cond_broadcast(void *address)
{
    struct sync_record *r = sync_get(address, SYNC_COND, false);
    return r ? pthread_cond_broadcast(&r->native.cond) : 0;
}
static int shim_cond_destroy(void *address)
{ return sync_drop(address, SYNC_COND); }
static int shim_attr_ok(void *address)
{ (void)address; return 0; }
static int shim_attr_ok2(void *address, int value)
{ (void)address; (void)value; return 0; }

#ifdef NVML_EMBEDDED
#include "elf_glibc_abi.inc"
#endif
static bool pure_host_symbol(const char *name)
{
    static const char *const names[] = {
        "abort", "asprintf", "atof", "atoi", "calloc",
        "fclose", "feof", "ferror", "fflush", "fgets",
        "fread", "free", "fseek", "fwrite", "getenv",
        "getpid", "getuid", "geteuid", "getgid", "getegid",
        "gettimeofday", "gmtime", "htonl", "isalnum", "isalpha",
        "isascii", "isblank", "iscntrl", "isdigit", "isgraph", "islower",
        "isprint", "ispunct", "isspace", "isupper", "isxdigit",
        "lround", "malloc", "memchr", "memcmp", "bcmp", "memcpy", "memmove",
        "memset", "modff", "nanosleep", "ntohl", "printf", "puts",
        "posix_memalign", "qsort", "realloc", "snprintf", "sprintf",
        "sscanf", "stpcpy",
        "strcasecmp", "strcat", "strchr", "strcmp", "strcpy", "strcspn",
        "strdup", "strerror", "strlen", "strncasecmp", "strncat", "strncmp",
        "strncpy", "strnlen", "strrchr", "strsep", "strspn", "strstr",
        "strtok_r", "strtod", "strtol", "strtoul", "strtoull",
        "tolower", "fnmatch", "time", "timegm", "usleep",
        "vsnprintf", "wctob", "btowc", "write"
    };
    /* C99 <math.h>: same AAPCS64 signatures and register use in glibc and
     * Darwin's libm, and no process state beyond errno. */
    static const char *const math[] = {
        "acos", "acosf", "acosh", "asin", "asinf", "asinh", "atan", "atanf",
        "atan2", "atan2f", "atanh", "cbrt", "cbrtf", "ceil", "ceilf",
        "copysign", "copysignf", "cos", "cosf", "cosh", "coshf", "erf", "erff",
        "exp", "expf", "exp2", "exp2f", "expm1", "expm1f", "fabs", "fabsf",
        "fdim", "floor", "floorf", "fma", "fmaf", "fmax", "fmaxf", "fmin",
        "fminf", "fmod", "fmodf", "frexp", "frexpf", "hypot", "hypotf",
        "ldexp", "ldexpf", "llrint", "llrintf", "llround", "llroundf", "log",
        "logf", "log10", "log10f", "log1p", "log1pf", "log2", "log2f", "logb",
        "lrint", "lrintf", "lroundf", "modf", "nearbyint", "nearbyintf",
        "nextafter", "nextafterf", "pow", "powf", "remainder", "rint", "rintf",
        "round", "roundf", "scalbn", "scalbnf", "sin", "sinf", "sinh", "sinhf",
        "sqrt", "sqrtf", "tan", "tanf", "tanh", "tanhf", "trunc", "truncf"
    };
    for (size_t i = 0; i < sizeof(names)/sizeof(names[0]); ++i)
        if (strcmp(name, names[i]) == 0) return true;
    for (size_t i = 0; i < sizeof(math)/sizeof(math[0]); ++i)
        if (strcmp(name, math[i]) == 0) return true;
    return false;
}

#ifdef READY_ELF_AOT
static void *unresolved_thunk(const char *name)
{
    if (getenv("READY_ELF_STUBS")) fprintf(stderr, "ELF_STUB name=%s\n", name);
    pthread_mutex_lock(&thunk_lock);
    unsigned index = 0;
    while (index < unresolved_count && strcmp(unresolved_names[index], name)) ++index;
    if (index == unresolved_count && index < ELF_UNRESOLVED) unresolved_names[unresolved_count++] = name;
    pthread_mutex_unlock(&thunk_lock);
    return index < ELF_UNRESOLVED ? (void *)elf_unresolved_pool[index] : NULL;
}
/* Both sides follow the same calling convention once x18 is out of the way. */
static void *wrap_host_target(void *target) { return target; }
#else
/* Generated code lives in two views of the same pages: a writable one for
 * the loader and an executable one that is handed out. Adding a thunk or a
 * veneer at runtime (dlsym of a late library) then never flips protection
 * on pages other threads are executing. */
static bool elf_dual_map(size_t bytes, uint8_t **rw, uint8_t **rx)
{
    void *writable = mmap(NULL, bytes, PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANON, -1, 0);
    if (writable == MAP_FAILED) return false;
    mach_vm_address_t alias = 0;
    vm_prot_t current, maximum;
    kern_return_t kr = mach_vm_remap(mach_task_self(), &alias, bytes, 0,
                                     VM_FLAGS_ANYWHERE, mach_task_self(),
                                     (mach_vm_address_t)writable, FALSE,
                                     &current, &maximum, VM_INHERIT_NONE);
    if (kr != KERN_SUCCESS ||
        mprotect((void *)alias, bytes, PROT_READ | PROT_EXEC) != 0) {
        fprintf(stderr, "ELF_DUAL_MAP_FAILED kr=%d errno=%d\n", kr, errno);
        munmap(writable, bytes);
        return false;
    }
    *rw = writable;
    *rx = (uint8_t *)alias;
    return true;
}

static void *unresolved_thunk(const char *name)
{
    if (getenv("READY_ELF_STUBS")) fprintf(stderr, "ELF_STUB name=%s\n", name);
    pthread_mutex_lock(&thunk_lock);
    if (unresolved_count >= MAX_IMPORTS ||
        (size_t)(unresolved_count + 1) * 32 > thunk_bytes) {
        pthread_mutex_unlock(&thunk_lock);
        return NULL;
    }
    unsigned index = unresolved_count++;
    unresolved_names[index] = name;
    uint8_t *code = thunks + (size_t)index * 32;
    uint8_t *write = thunks_rw + (size_t)index * 32;
    /* movz x17,#index ; ldr x16,[pc,#12] ; br x16 ; nop ; pointer */
    const uint32_t instructions[4] = {
        UINT32_C(0xd2800011) | (index << 5), UINT32_C(0x58000070),
        UINT32_C(0xd61f0200), UINT32_C(0xd503201f)
    };
    memcpy(write, instructions, sizeof(instructions));
    void *entry = (void *)&nvml_unresolved_entry;
    memcpy(write + 16, &entry, sizeof(entry));
    __builtin___clear_cache((char *)code, (char *)code + 32);
    pthread_mutex_unlock(&thunk_lock);
    return code;
}

#ifdef VULKAN_ELF_PROBE
static void *wrap_host_target(void *target)
{
    if (!target) return NULL;
    if (target == (void *)elf_linux_setjmp || target == (void *)elf_linux_sigsetjmp ||
        target == (void *)elf_linux_longjmp)
        return target;   /* setjmp returns twice into its caller's frame: no frame in between */
    uintptr_t address = (uintptr_t)target;
    for (unsigned i = 0; i < elf_range_count; ++i)
        if (address >= elf_ranges[i].start && address < elf_ranges[i].end)
            return target;
    pthread_mutex_lock(&host_veneer_lock);
    for (unsigned i = 0; i < host_veneer_count; ++i)
        if (host_veneer_records[i].target == target) {
            void *result = host_veneer_records[i].veneer;
            pthread_mutex_unlock(&host_veneer_lock);
            return result;
        }
    const size_t code_bytes = (size_t)(elf_host_veneer_end -
                                       elf_host_veneer_template);
    if (host_veneer_count >= sizeof(host_veneer_records)/sizeof(host_veneer_records[0]) ||
        (size_t)(host_veneer_count + 1) * 256 > host_veneer_bytes ||
        code_bytes > 256) {
        pthread_mutex_unlock(&host_veneer_lock);
        return NULL;
    }
    /* Written through the RW alias: the executable alias never loses
     * PROT_EXEC, so threads running other veneers on the same page are
     * never exposed to a non-executable window. */
    uint8_t *code = host_veneers + (size_t)host_veneer_count * 256;
    uint8_t *write = host_veneers_rw + (size_t)host_veneer_count * 256;
    memcpy(write, elf_host_veneer_template, code_bytes);
    const size_t target_offset = (size_t)(elf_host_veneer_target -
                                          elf_host_veneer_template);
    const size_t toggle_offset = (size_t)(elf_host_veneer_toggle -
                                          elf_host_veneer_template);
#if defined(READY_ISOLATED_ICD_LAB) && !defined(LEGACY_X18)
    void *toggle = (void *)&ready_lab_x18_swap;
#else
    void *toggle = (void *)&os_set_custom_x18_abi_enabled;
#endif
    memcpy(write + target_offset, &target, sizeof(target));
    memcpy(write + toggle_offset, &toggle, sizeof(toggle));
    __builtin___clear_cache((char *)code, (char *)code + code_bytes);
    host_veneer_records[host_veneer_count++] =
        (struct host_veneer_record){target, code};
    pthread_mutex_unlock(&host_veneer_lock);
    return code;
}
#endif
#endif
#ifdef VULKAN_ELF_PROBE
static bool symbol_is_data(const char *name, const Elf64_Sym *symbol)
{
    if (ELF64_ST_TYPE(symbol->st_info) == STT_OBJECT ||
        ELF64_ST_TYPE(symbol->st_info) == STT_TLS) return true;
    return strcmp(name, "stderr") == 0 || strcmp(name, "stdout") == 0 ||
        strcmp(name, "__stack_chk_guard") == 0 ||
        strcmp(name, "program_invocation_name") == 0 ||
        strcmp(name, "__progname_full") == 0;
}
#endif

/* --- memory copies that may touch device memory ---------------------------
 * Linux user mappings live in LKL's window. Buffer objects there may be BAR
 * apertures (CPU-visible VRAM), mapped as Device memory on Apple silicon,
 * where any unaligned or SIMD-pair access faults. libSystem's memcpy family
 * uses exactly those, so each one would fault and be emulated. When a range
 * falls in the window, copy with naturally aligned 8-byte accesses instead
 * (as Linux's Normal-NC mapping of the BAR would allow); elsewhere use the
 * host routines unchanged. The ICD itself is not modified. */
#define ELF_DEVICE_WINDOW_LO UINT64_C(0x7000000000)
#define ELF_DEVICE_WINDOW_HI UINT64_C(0x7080000000)
static inline bool elf_device_range(const void *p, size_t n)
{
    const uintptr_t a = (uintptr_t)p;
    return n && a < ELF_DEVICE_WINDOW_HI && a + n > ELF_DEVICE_WINDOW_LO;
}
static void elf_device_copy_forward(uint8_t *d, const uint8_t *s, size_t n)
{
    const bool dst_dev = elf_device_range(d, n), src_dev = elf_device_range(s, n);
    /* Align the device side (the destination when both are). */
    const bool align_dst = dst_dev || !src_dev;
    uintptr_t key = align_dst ? (uintptr_t)d : (uintptr_t)s;
    while (n && (key & 7)) {
        *(volatile uint8_t *)d = *(const volatile uint8_t *)s;
        ++d; ++s; --n; ++key;
    }
    if (((uintptr_t)d ^ (uintptr_t)s) & 7) {
        if (dst_dev && src_dev) {
            while (n) { *(volatile uint8_t *)d = *(const volatile uint8_t *)s; ++d; ++s; --n; }
            return;
        }
        /* The other side is Normal memory: unaligned access is fine there. */
        while (n >= 8) {
            uint64_t v;
            if (align_dst) {
                __builtin_memcpy(&v, s, 8);
                *(volatile uint64_t *)d = v;
            } else {
                v = *(const volatile uint64_t *)s;
                __builtin_memcpy(d, &v, 8);
            }
            d += 8; s += 8; n -= 8;
        }
    } else {
        while (n >= 32) {
            const uint64_t a = ((const volatile uint64_t *)s)[0], b = ((const volatile uint64_t *)s)[1],
                           c = ((const volatile uint64_t *)s)[2], e = ((const volatile uint64_t *)s)[3];
            ((volatile uint64_t *)d)[0] = a; ((volatile uint64_t *)d)[1] = b;
            ((volatile uint64_t *)d)[2] = c; ((volatile uint64_t *)d)[3] = e;
            d += 32; s += 32; n -= 32;
        }
        while (n >= 8) { *(volatile uint64_t *)d = *(const volatile uint64_t *)s; d += 8; s += 8; n -= 8; }
    }
    while (n) { *(volatile uint8_t *)d = *(const volatile uint8_t *)s; ++d; ++s; --n; }
}
static void *elf_device_memcpy(void *dst, const void *src, size_t n)
{
    if (!elf_device_range(dst, n) && !elf_device_range(src, n)) return memcpy(dst, src, n);
    elf_device_copy_forward(dst, src, n);
    return dst;
}
static void *elf_device_memmove(void *dst, const void *src, size_t n)
{
    if (!elf_device_range(dst, n) && !elf_device_range(src, n)) return memmove(dst, src, n);
    uint8_t *d = dst;
    const uint8_t *s = src;
    if (d > s && d < s + n) {
        /* Overlapping, destination above source: copy backwards, bytewise. */
        while (n) { --n; *(volatile uint8_t *)(d + n) = *(const volatile uint8_t *)(s + n); }
        return dst;
    }
    elf_device_copy_forward(d, s, n);
    return dst;
}
static void *elf_device_memset(void *dst, int value, size_t n)
{
    if (!elf_device_range(dst, n)) return memset(dst, value, n);
    uint8_t *d = dst;
    const uint8_t byte = (uint8_t)value;
    while (n && ((uintptr_t)d & 7)) { *(volatile uint8_t *)d = byte; ++d; --n; }
    const uint64_t word = UINT64_C(0x0101010101010101) * byte;
    while (n >= 8) { *(volatile uint64_t *)d = word; d += 8; n -= 8; }
    while (n) { *(volatile uint8_t *)d = byte; ++d; --n; }
    return dst;
}

/* The Linux libraries run as root of the in-process Linux (its files live under /root), so
 * they see uid/gid 0 rather than the Mac user's: NVML refuses privileged calls such as
 * nvmlDeviceSetGpuLockedClocks (Reflex Boost, Ready's clock cap) with NO_PERMISSION otherwise.
 * READY_ELF_ROOT=0 hands them the host's ids. */
static unsigned shim_root_id(void) { return 0; }
static bool elf_root(void)
{
    static int on = -1;
    if (on < 0) { const char *v = getenv("READY_ELF_ROOT"); on = !(v && !strcmp(v, "0")); }
    return on;
}
static void *resolve_import(const char *name, bool weak)
{
    if (elf_root() && (!strcmp(name, "getuid") || !strcmp(name, "geteuid") || !strcmp(name, "getgid") || !strcmp(name, "getegid")))
        return (void *)&shim_root_id;
    for (unsigned i = 0; i < exported_count; ++i)
        if (strcmp(name, exported_symbols[i].name) == 0)
            return exported_symbols[i].value;
#ifdef NVML_EMBEDDED
    void *abi = glibc_abi_resolve(name);
    if (abi) return abi;
#endif
    if (strcmp(name, "__errno_location") == 0) return (void *)&shim_errno_location;
    if (strcmp(name, "__getdelim") == 0) return (void *)&getdelim;
    if (strcmp(name, "__strtok_r") == 0) return (void *)&strtok_r;
    if (strcmp(name, "__getauxval") == 0 || strcmp(name, "getauxval") == 0) return (void *)&shim_getauxval;
    if (strcmp(name, "__cxa_atexit") == 0) return (void *)&shim_cxa_atexit;
    if (strcmp(name, "__newlocale") == 0) return (void *)&shim_newlocale;
    if (strcmp(name, "__duplocale") == 0) return (void *)&duplocale;
    if (strcmp(name, "__freelocale") == 0) return (void *)&freelocale;
    if (strcmp(name, "__uselocale") == 0) return (void *)&uselocale;
    if (strcmp(name, "__strtod_l") == 0) return (void *)&shim_strtod_l;
    if (strcmp(name, "__wctype_l") == 0) return (void *)&shim_wctype_l;
    if (strcmp(name, "__iswctype_l") == 0) return (void *)&shim_iswctype_l;
    if (strcmp(name, "__ctype_get_mb_cur_max") == 0) return (void *)&shim_mb_cur_max;
    /* The public names of the two above: Mesa's util/strtod.c (radeonsi's VA driver). */
    if (strcmp(name, "newlocale") == 0) return (void *)&shim_newlocale;
    if (strcmp(name, "freelocale") == 0) return (void *)&freelocale;
#ifdef READY_SHARED_LKL_LAB
    /* The isolated Linux CPU reference uses the public glibc names. */
    if (strcmp(name, "duplocale") == 0) return (void *)&duplocale;
    if (strcmp(name, "uselocale") == 0) return (void *)&uselocale;
    if (strcmp(name, "mbtowc") == 0) return (void *)&mbtowc;
#endif
    if (strcmp(name, "aligned_alloc") == 0) return (void *)&shim_aligned_alloc;
    if (strcmp(name, "memalign") == 0) return (void *)&shim_aligned_alloc;
#ifdef VULKAN_ELF_PROBE
    if (strcmp(name, "abort") == 0) return (void *)&elf_abort_capture;
    if (strcmp(name, "malloc") == 0) return (void *)&shim_malloc;
    if (strcmp(name, "calloc") == 0) return (void *)&shim_calloc;
    if (strcmp(name, "realloc") == 0) return (void *)&shim_realloc;
    if (strcmp(name, "posix_memalign") == 0)
        return (void *)&shim_posix_memalign;
#endif
    if (strcmp(name, "malloc_usable_size") == 0)
        return (void *)&shim_malloc_usable_size;
    if (strcmp(name, "__pthread_key_create") == 0) return (void *)&shim_key_create;
    if (strcmp(name, "pthread_once") == 0) return (void *)&shim_pthread_once;
    if (strcmp(name, "pthread_key_create") == 0) return (void *)&shim_key_create;
    if (strcmp(name, "pthread_getspecific") == 0) return (void *)&shim_getspecific;
    if (strcmp(name, "pthread_setspecific") == 0) return (void *)&shim_setspecific;
    if (strcmp(name, "pthread_key_delete") == 0) return (void *)&shim_key_delete;
    if (strcmp(name, "pthread_self") == 0) return (void *)&pthread_self;
#ifdef VULKAN_ELF_PROBE
    if (strcmp(name, "pthread_equal") == 0) return (void *)&pthread_equal;
    if (strcmp(name, "sigemptyset") == 0) return (void *)&shim_sigemptyset;
    if (strcmp(name, "sigfillset") == 0) return (void *)&shim_sigfillset;
    if (strcmp(name, "sigaddset") == 0) return (void *)&shim_sigaddset;
    if (strcmp(name, "sigdelset") == 0) return (void *)&shim_sigdelset;
    if (strcmp(name, "sigismember") == 0) return (void *)&shim_sigismember;
    if (strcmp(name, "pthread_sigmask") == 0)
        return (void *)&shim_pthread_sigmask;
    if (strcmp(name, "sigprocmask") == 0) return (void *)&shim_sigprocmask;
    if (strcmp(name, "mmap") == 0 || strcmp(name, "mmap64") == 0)
        return (void *)&shim_mmap64;
    if (strcmp(name, "munmap") == 0) return (void *)&shim_munmap;
#endif
    if (strcmp(name, "sysconf") == 0) return (void *)&shim_sysconf;
#ifdef VULKAN_ELF_PROBE
    if (strcmp(name, "getpagesize") == 0) return (void *)&shim_getpagesize;
    if (strcmp(name, "syscall") == 0) return (void *)&shim_syscall;
#endif
    if (strcmp(name, "sched_get_priority_max") == 0)
        return (void *)&shim_sched_get_priority_max;
    if (strcmp(name, "sched_get_priority_min") == 0)
        return (void *)&shim_sched_get_priority_min;
    if (strcmp(name, "access") == 0) return (void *)&shim_access;
    if (strcmp(name, "__xstat") == 0 || strcmp(name, "__xstat64") == 0)
        return (void *)&shim_xstat;
    if (strcmp(name, "__fxstat") == 0 || strcmp(name, "__fxstat64") == 0)
        return (void *)&shim_fxstat;
    if (strcmp(name, "__fxstatat") == 0) return (void *)&shim_fxstatat;
    if (strcmp(name, "__xmknod") == 0) return (void *)&shim_xmknod;
    if (strcmp(name, "open") == 0 || strcmp(name, "open64") == 0)
        return (void *)&shim_open;
    if (strcmp(name, "openat") == 0 || strcmp(name, "openat64") == 0)
        return (void *)&shim_openat;
    if (strcmp(name, "close") == 0) return (void *)&shim_close;
    if (strcmp(name, "read") == 0) return (void *)&shim_read;
    if (strcmp(name, "write") == 0) return (void *)&shim_write;
    if (strcmp(name, "lseek") == 0) return (void *)&shim_lseek;
    if (strcmp(name, "readlink") == 0) return (void *)&shim_readlink;
    if (strcmp(name, "readlinkat") == 0) return (void *)&shim_readlinkat;
    if (strcmp(name, "ioctl") == 0) return (void *)&shim_ioctl;
    if (strcmp(name, "fcntl") == 0) return (void *)&shim_fcntl;
    if (strcmp(name, "chmod") == 0) return (void *)&shim_chmod;
    if (strcmp(name, "chown") == 0) return (void *)&shim_chown;
    if (strcmp(name, "remove") == 0) return (void *)&shim_remove;
    if (strcmp(name, "symlink") == 0) return (void *)&shim_symlink;
    if (strcmp(name, "mkdir") == 0) return (void *)&shim_mkdir;
    if (strcmp(name, "scandir") == 0 || strcmp(name, "scandir64") == 0)
        return (void *)&shim_scandir;
    if (strcmp(name, "fopen") == 0 || strcmp(name, "fopen64") == 0)
        return (void *)&shim_fopen;
    if (strcmp(name, "pthread_mutex_init") == 0) return (void *)&shim_mutex_init;
    if (strcmp(name, "pthread_mutex_lock") == 0) return (void *)&shim_mutex_lock;
    if (strcmp(name, "pthread_mutex_unlock") == 0) return (void *)&shim_mutex_unlock;
    if (strcmp(name, "pthread_mutex_destroy") == 0) return (void *)&shim_mutex_destroy;
    if (strcmp(name, "pthread_rwlock_init") == 0) return (void *)&shim_rwlock_init;
    if (strcmp(name, "pthread_rwlock_rdlock") == 0) return (void *)&shim_rwlock_rdlock;
    if (strcmp(name, "pthread_rwlock_wrlock") == 0) return (void *)&shim_rwlock_wrlock;
    if (strcmp(name, "pthread_rwlock_trywrlock") == 0) return (void *)&shim_rwlock_trywrlock;
    if (strcmp(name, "pthread_rwlock_unlock") == 0) return (void *)&shim_rwlock_unlock;
    if (strcmp(name, "pthread_rwlock_destroy") == 0) return (void *)&shim_rwlock_destroy;
    if (strcmp(name, "pthread_cond_init") == 0) return (void *)&shim_cond_init;
    if (strcmp(name, "pthread_cond_wait") == 0) return (void *)&shim_cond_wait;
    if (strcmp(name, "pthread_cond_signal") == 0) return (void *)&shim_cond_signal;
    if (strcmp(name, "pthread_cond_broadcast") == 0) return (void *)&shim_cond_broadcast;
    if (strcmp(name, "pthread_cond_destroy") == 0) return (void *)&shim_cond_destroy;
    if (strcmp(name, "pthread_mutexattr_init") == 0 ||
        strcmp(name, "pthread_mutexattr_destroy") == 0 ||
        strcmp(name, "pthread_rwlockattr_init") == 0 ||
        strcmp(name, "pthread_rwlockattr_destroy") == 0)
        return (void *)&shim_attr_ok;
    if (strcmp(name, "pthread_mutexattr_setprotocol") == 0 ||
        strcmp(name, "pthread_mutexattr_setpshared") == 0 ||
        strcmp(name, "pthread_mutexattr_settype") == 0 ||
        strcmp(name, "pthread_rwlockattr_setpshared") == 0)
        return (void *)&shim_attr_ok2;
    if (strcmp(name, "dlerror") == 0) return (void *)&shim_dlerror;
    if (strcmp(name, "dlopen") == 0) return (void *)&shim_dlopen;
    if (strcmp(name, "dlsym") == 0 || strcmp(name, "dlvsym") == 0)
        return (void *)&shim_dlsym;
    if (strcmp(name, "dlclose") == 0) return (void *)&shim_dlclose;
    if (strcmp(name, "dladdr1") == 0) return (void *)&shim_dladdr1;
#ifdef VULKAN_ELF_PROBE
    if (strcmp(name, "dl_iterate_phdr") == 0)
        return (void *)&shim_dl_iterate_phdr;
#endif
    if (strcmp(name, "snprintf") == 0) return (void *)&lkl_linux_snprintf;
    if (strcmp(name, "__isoc99_fscanf") == 0 || strcmp(name, "fscanf") == 0)
        return (void *)&nvml_linux_fscanf;
    if (strcmp(name, "__isoc23_fscanf") == 0) return (void *)&nvml_linux_fscanf;
    if (strcmp(name, "__isoc99_sscanf") == 0 || strcmp(name, "__isoc23_sscanf") == 0 || strcmp(name, "sscanf") == 0)
        return (void *)&nvml_linux_sscanf;
    if (strcmp(name, "fprintf") == 0) return (void *)&nvml_linux_fprintf;
#ifdef NVML_EMBEDDED
    if (strcmp(name, "fdopen") == 0) return (void *)&shim_fdopen;
    if (strcmp(name, "fileno") == 0) return (void *)&shim_fileno;
    if (strcmp(name, "flock") == 0) return (void *)&shim_flock;
    if (strcmp(name, "ftruncate") == 0 || strcmp(name, "ftruncate64") == 0) return (void *)&shim_ftruncate;
    if (strcmp(name, "posix_fallocate") == 0 || strcmp(name, "posix_fallocate64") == 0)
        return (void *)&shim_posix_fallocate;
    if (strcmp(name, "dup") == 0) return (void *)&shim_dup;
    if (strcmp(name, "unlink") == 0) return (void *)&shim_unlink;
    if (strcmp(name, "lseek64") == 0) return (void *)&shim_lseek;
    if (strcmp(name, "ftell") == 0) return dlsym(RTLD_DEFAULT, "ftell");
    if (strcmp(name, "ftello64") == 0) return dlsym(RTLD_DEFAULT, "ftello");
    if (strcmp(name, "fseeko64") == 0) return dlsym(RTLD_DEFAULT, "fseeko");
    if (strcmp(name, "fputc") == 0) return dlsym(RTLD_DEFAULT, "fputc");
    if (strcmp(name, "fputs") == 0) return dlsym(RTLD_DEFAULT, "fputs");
#endif
    if (strcmp(name, "memcpy") == 0) return (void *)&elf_device_memcpy;
    if (strcmp(name, "memmove") == 0) return (void *)&elf_device_memmove;
    if (strcmp(name, "memset") == 0) return (void *)&elf_device_memset;
    if (strcmp(name, "__stack_chk_guard") == 0) return &stack_guard;
    if (strcmp(name, "program_invocation_name") == 0 ||
        strcmp(name, "__progname_full") == 0) return &program_name;
    if (strcmp(name, "stderr") == 0) return &linux_stderr;
    if (strcmp(name, "stdout") == 0) return &linux_stdout;
    if (weak) return NULL;
    if (pure_host_symbol(name)) {
        void *found = dlsym(RTLD_DEFAULT, name);
        if (found) return found;
    }
    return unresolved_thunk(name);
}
#ifdef READY_ELF_TEST_IMPORTS
/* tests/linux_view_probe.c: the entry point a Linux library gets when it imports this name. */
void *linux_elf_test_import(const char *name);
void *linux_elf_test_import(const char *name) { return resolve_import(name, true); }
#endif

struct loaded_elf {
    uint8_t *mapping;
    size_t mapping_bytes;
    uintptr_t bias;
    const Elf64_Sym *symbols;
    const char *strings;
    size_t symbol_count;
    Elf64_Dyn *dynamic;
    const Elf64_Phdr *phdrs;
    unsigned phnum;
    const void *tls_template;
    size_t tls_filesz;
    size_t tls_memsz;
    size_t tls_align;
    pthread_key_t tls_key;
    bool tls_valid;
};

#ifdef READY_ICD_BACKEND
static struct loaded_elf backend_icd;
#endif

struct tlsdesc_argument {
    struct loaded_elf *image;
    uintptr_t offset;
#ifdef READY_ELF_AOT
    uintptr_t slot; /* of the image's key, from TPIDRRO_EL0 (elf_static.S) */
#endif
};

static uintptr_t tlsdesc_value(const uintptr_t descriptor[2],
                               uintptr_t thread_pointer)
{
    static unsigned tls_calls;
    const struct tlsdesc_argument *arg = (const void *)descriptor[1];
    struct loaded_elf *image = arg->image;
    void *block = pthread_getspecific(image->tls_key);
    if (!block) {
        size_t align = image->tls_align > 16 ? image->tls_align : 16;
        if (posix_memalign(&block, align, image->tls_memsz) != 0) {
            fprintf(stderr, "ELF_TLSDESC_ALLOC_FAILED size=%zu align=%zu\n",
                    image->tls_memsz, align);
            return 0;
        }
        memset(block, 0, image->tls_memsz);
        memcpy(block, image->tls_template, image->tls_filesz);
        pthread_setspecific(image->tls_key, block);
    }
    unsigned call = __atomic_add_fetch(&tls_calls, 1, __ATOMIC_RELAXED);
    if (call <= 8)
        fprintf(stderr, "ELF_TLSDESC call=%u image=%p offset=0x%lx block=%p tp=0x%lx\n",
                call, image->mapping, (unsigned long)arg->offset, block,
                (unsigned long)thread_pointer);
    return (uintptr_t)block + arg->offset - thread_pointer;
}

#ifdef VULKAN_ELF_PROBE
uintptr_t tlsdesc_resolver_with_tp(const uintptr_t descriptor[2],
                                    uintptr_t custom_thread_pointer)
{ return tlsdesc_value(descriptor, custom_thread_pointer); }
#else
static uintptr_t tlsdesc_resolver(const uintptr_t descriptor[2])
{
    uintptr_t thread_pointer = 0;
    __asm__ volatile("mrs %0, tpidrro_el0" : "=r"(thread_pointer));
    return tlsdesc_value(descriptor, thread_pointer);
}
#endif

#if defined(VULKAN_ELF_PROBE) && !defined(READY_ELF_AOT)
/* --- import call trace -----------------------------------------------------
 * READY_ELF_CALLTRACE=<part of a library's file name>: every call that
 * library makes through its PLT is reported (ELF_CALL name lr) before it
 * runs. Each traced import gets a thunk that saves the argument registers,
 * calls the reporter and continues at the real target. */
static const char *elf_loading_path;
static uint8_t *trace_thunks, *trace_thunks_rw;
static unsigned trace_thunk_count;
#define TRACE_THUNK_BYTES 160u
#define TRACE_THUNK_MAX 4096u
/* Text of a string argument, when the pointer is readable (bounded, printable). */
static void trace_text(char *out, size_t size, uintptr_t pointer)
{
    char raw[64] = {0};
    mach_vm_size_t got = 0;
    out[0] = 0;
    if (pointer < 0x10000 ||
        mach_vm_read_overwrite(mach_task_self(), pointer, sizeof(raw) - 1, (mach_vm_address_t)raw, &got) != KERN_SUCCESS)
        return;
    size_t n = 0;
    for (; n + 1 < size && raw[n]; ++n) out[n] = raw[n] >= 32 && raw[n] < 127 ? raw[n] : '.';
    out[n] = 0;
}
static void trace_import(const char *name, uintptr_t lr, const uintptr_t *saved)
{
    static const char *const text2[] = {"strcmp", "strncmp", "strcasecmp", "strncasecmp", "strstr", "strcpy", "strcat", "fopen", "fopen64"};
    static const char *const text1[] = {"getenv", "strlen", "strdup", "atoi", "strtol", "strtoul", "dlopen", "open", "open64", "puts", "strchr"};
    char line[320], a[64] = "", b[64] = "";
    int length = snprintf(line, sizeof(line), "ELF_CALL %s lr=%#lx", name, (unsigned long)lr);
    for (unsigned i = 0; i < sizeof(text2) / sizeof(text2[0]); ++i)
        if (!strcmp(name, text2[i])) { trace_text(a, sizeof(a), saved[0]); trace_text(b, sizeof(b), saved[1]); }
    for (unsigned i = 0; i < sizeof(text1) / sizeof(text1[0]); ++i)
        if (!strcmp(name, text1[i])) trace_text(a, sizeof(a), saved[0]);
    if (a[0] || b[0]) length += snprintf(line + length, sizeof(line) - (size_t)length, " \"%s\" \"%s\"", a, b);
    if (!strcmp(name, "bsearch") || !strcmp(name, "sscanf") || !strcmp(name, "__isoc99_sscanf")) {
        int key = 0;
        mach_vm_size_t got = 0;
        (void)mach_vm_read_overwrite(mach_task_self(), saved[0], sizeof(key), (mach_vm_address_t)&key, &got);
        trace_text(a, sizeof(a), saved[0]);
        trace_text(b, sizeof(b), saved[1]);
        length += snprintf(line + length, sizeof(line) - (size_t)length, " x0=%#lx(*int=%d \"%s\") x1=%#lx(\"%s\") x2=%#lx x3=%#lx x4=%#lx",
                           (unsigned long)saved[0], key, a, (unsigned long)saved[1], b, (unsigned long)saved[2],
                           (unsigned long)saved[3], (unsigned long)saved[4]);
    }
    if (length > 0 && length < (int)sizeof(line) - 1) { line[length++] = '\n'; (void)!write(2, line, (size_t)length); }
}
static void *trace_thunk(const char *name, void *target)
{
    static int state; /* 0 unknown, 1 on, -1 off */
    static const char *filter;
    static void *reporter;
    if (!state) {
        filter = getenv("READY_ELF_CALLTRACE");
        state = filter && filter[0] && elf_dual_map(TRACE_THUNK_BYTES * TRACE_THUNK_MAX, &trace_thunks_rw, &trace_thunks) &&
                (reporter = wrap_host_target((void *)&trace_import)) ? 1 : -1;
    }
    if (state < 0 || !elf_loading_path || !strstr(elf_loading_path, filter) || trace_thunk_count >= TRACE_THUNK_MAX ||
        strstr(name, "setjmp") || strstr(name, "longjmp"))
        return target;
    static const uint32_t code[28] = {
        0xD10483FF,                                     /* sub sp, sp, #0x120 */
        0xA90007E0, 0xA9010FE2, 0xA90217E4, 0xA9031FE6, /* stp x0..x7 */
        0xA9047BE8,                                     /* stp x8, x30, [sp, #64] */
        0xAD0307E0, 0xAD040FE2, 0xAD0517E4, 0xAD061FE6, /* stp q0..q7 */
        0x58000240,                                     /* ldr x0, name */
        0xAA1E03E1,                                     /* mov x1, x30 */
        0x910003E2,                                     /* mov x2, sp (saved arguments) */
        0x58000230,                                     /* ldr x16, reporter */
        0xD63F0200,                                     /* blr x16 */
        0xAD461FE6, 0xAD4517E4, 0xAD440FE2, 0xAD4307E0, /* ldp q7..q0 */
        0xA9447BE8, 0xA9431FE6, 0xA94217E4, 0xA9410FE2, 0xA94007E0,
        0x910483FF,                                     /* add sp, sp, #0x120 */
        0x580000F0,                                     /* ldr x16, target */
        0xD61F0200,                                     /* br x16 */
        0xD503201F,                                     /* nop */
    };
    uint8_t *write = trace_thunks_rw + (size_t)trace_thunk_count * TRACE_THUNK_BYTES;
    uint8_t *exec = trace_thunks + (size_t)trace_thunk_count * TRACE_THUNK_BYTES;
    ++trace_thunk_count;
    memcpy(write, code, sizeof(code));
    const uintptr_t literals[3] = {(uintptr_t)name, (uintptr_t)reporter, (uintptr_t)target};
    memcpy(write + 112, literals, sizeof(literals));
    __builtin___clear_cache((char *)exec, (char *)exec + TRACE_THUNK_BYTES);
    return exec;
}
#endif

static int relocate_range(struct loaded_elf *image, const Elf64_Rela *relocs,
                          size_t bytes, unsigned *counts)
{
    if (bytes % sizeof(*relocs)) return -1;
    for (size_t i = 0; i < bytes / sizeof(*relocs); ++i) {
        const Elf64_Rela *r = &relocs[i];
        unsigned kind = ELF64_R_TYPE(r->r_info);
        unsigned symbol = ELF64_R_SYM(r->r_info);
        uint64_t *where = (uint64_t *)(image->bias + r->r_offset);
        uintptr_t value = 0;
        if (kind == R_AARCH64_RELATIVE) {
            value = image->bias + r->r_addend;
        } else if (kind == R_AARCH64_TLSDESC) {
            uintptr_t tls_offset = (uintptr_t)r->r_addend;
            if (symbol) {
                if (symbol >= image->symbol_count ||
                    image->symbols[symbol].st_shndx == SHN_UNDEF ||
                    ELF64_ST_TYPE(image->symbols[symbol].st_info) != STT_TLS)
                    return -1;
                tls_offset += image->symbols[symbol].st_value;
            }
            if (!image->tls_valid || r->r_addend < 0 ||
                tls_offset >= image->tls_memsz)
                return -1;
            struct tlsdesc_argument *arg = malloc(sizeof(*arg));
            if (!arg) return -1;
#ifdef READY_ELF_AOT
            *arg = (struct tlsdesc_argument){image, tls_offset, image->tls_key * sizeof(void *)};
#else
            *arg = (struct tlsdesc_argument){image, tls_offset};
#endif
#ifdef VULKAN_ELF_PROBE
            void *resolver = (void *)&elf_tlsdesc_veneer;
#else
            void *resolver = (void *)&tlsdesc_resolver;
#endif
            where[0] = (uintptr_t)resolver;
            where[1] = (uintptr_t)arg;
            ++counts[2];
            continue;
        } else if (kind == R_AARCH64_GLOB_DAT || kind == R_AARCH64_JUMP_SLOT ||
                   kind == R_AARCH64_ABS64) {
            if (symbol >= image->symbol_count) return -1;
            const Elf64_Sym *s = &image->symbols[symbol];
            if (s->st_shndx != SHN_UNDEF) value = image->bias + s->st_value;
            else {
                const char *name = image->strings + s->st_name;
                void *target = resolve_import(name, ELF64_ST_BIND(s->st_info) == STB_WEAK);
                if (!target && ELF64_ST_BIND(s->st_info) != STB_WEAK) {
                    fprintf(stderr, "NVML_RELOC_UNRESOLVED name=%s\n", name);
                    return -1;
                }
#ifdef VULKAN_ELF_PROBE
                if (target && !symbol_is_data(name, s))
                    target = wrap_host_target(target);
                if (!target && ELF64_ST_BIND(s->st_info) != STB_WEAK)
                    return -1;
#ifndef READY_ELF_AOT
                if (target && kind == R_AARCH64_JUMP_SLOT) target = trace_thunk(name, target);
#endif
#endif
                value = (uintptr_t)target;
            }
            value += r->r_addend;
        } else {
            fprintf(stderr, "NVML_RELOC_UNSUPPORTED kind=%u index=%zu\n", kind, i);
            return -1;
        }
        *where = value;
        ++counts[kind == R_AARCH64_RELATIVE ? 0 :
                 kind == R_AARCH64_JUMP_SLOT ? 1 : 2];
    }
    return 0;
}

#if defined(NVML_EMBEDDED) && !defined(READY_ELF_AOT)
/* READY_NV_HOOKS=1 (diagnostic, NVIDIA 620.85.02 libnvidia-eglcore only): log entries of the
 * driver's internal VK_NV_low_latency2 frame tracking (found by disassembly) as NVHOOK lines,
 * host µs (CLOCK_UPTIME_RAW), within READY_NV_HOOK_WINDOW=<start s>:<seconds> counted from the
 * first hooked call. Each hook replaces the function's first instruction (verified against the
 * expected word, else nothing is patched) with a branch to a trampoline near the image that saves
 * the argument registers, calls nv_hook_log, runs the displaced instruction and jumps back. */
static const struct { uint32_t offset, word; const char *name; } nv_hook_points[] = {
    {0x9d6280, 0xa9bb53f3, "frame_register"},   /* (dev, type 0 present / 1 PRESENT_END / 2 submit, id) */
    {0x9d2880, 0xa9bc53f3, "slot_advance"},     /* (dev, flag): flag 0 -> slot counter++ */
    {0x9d3b30, 0xf9492001, "slot_submit_time"}, /* (dev): current slot +0x18 = min(now) */
    {0x9d3a00, 0xf9492001, "slot_present_time"},/* (dev): current slot +0x8/+0x28 = now */
    {0x9d29f0, 0xf9492000, "slot_open"},        /* (dev): current slot +0x18 = -1 */
    {0x9d4b70, 0xd10c83ff, "frames_process"},   /* (dev, flag): finalize pending frames */
    {0x9d4030, 0xa9b353f3, "frame_gpu_read"},   /* per queue, for the processed frame */
    {0x9d64b0, 0xa9b353f3, "pushbuffer_latency"},
    {0xb13140, 0xa9b453f3, "latency_sleep"},
};
static _Atomic uint64_t nv_hook_first_ns;
static double nv_hook_from = -1, nv_hook_len;
static uint64_t nv_hook_read(uint64_t address)
{
    if (address < 0x100000 || (address & 7)) return 0;
    return *(const volatile uint64_t *)(uintptr_t)address;
}
void nv_hook_log(uint64_t id, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3)
{
    const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    uint64_t first = atomic_load(&nv_hook_first_ns);
    if (!first) { uint64_t zero = 0; atomic_compare_exchange_strong(&nv_hook_first_ns, &zero, now); first = atomic_load(&nv_hook_first_ns); }
    if (nv_hook_from < 0) {
        const char *w = getenv("READY_NV_HOOK_WINDOW");
        char *end = NULL;
        nv_hook_from = 0; nv_hook_len = 1e9;
        if (w) { nv_hook_from = strtod(w, &end); nv_hook_len = end && *end == ':' ? strtod(end + 1, NULL) : 1e9; }
    }
    const double t = (double)(now - first) / 1e9;
    if (t < nv_hook_from || t >= nv_hook_from + nv_hook_len) return;
    /* Slot counters of the latency state, for hooks whose first argument is the device. */
    uint64_t counter = 0, processed = 0;
    if (id <= 5 || id == 7) {
        const uint64_t lat = nv_hook_read(a0 + 0x1240);
        const uint64_t slots = lat ? nv_hook_read(lat + 0x28000 + 0x3598) : 0;
        if (slots) { counter = nv_hook_read(slots + 0x250); processed = nv_hook_read(slots + 0x260); }
    }
    uint64_t tid = 0;
    pthread_threadid_np(NULL, &tid);
    fprintf(stderr, "NVHOOK %s t=%llu tid=%llu a0=%#llx a1=%#llx a2=%#llx a3=%#llx slot=%llu done=%llu\n",
            nv_hook_points[id].name, (unsigned long long)(now / 1000), (unsigned long long)tid, (unsigned long long)a0,
            (unsigned long long)a1, (unsigned long long)a2, (unsigned long long)a3, (unsigned long long)counter,
            (unsigned long long)processed);
}
static uint32_t nv_ldr_literal(uint32_t rt, uintptr_t pc, uintptr_t literal)
{
    return UINT32_C(0x58000000) | ((uint32_t)(((intptr_t)literal - (intptr_t)pc) / 4) & 0x7ffff) << 5 | rt;
}
static void nv_hooks_install(struct loaded_elf *image, const char *path)
{
    const char *on = getenv("READY_NV_HOOKS");
    if (!on || on[0] != '1' || !strstr(path, "libnvidia-eglcore.so.620.85.02")) return;
    const size_t count = sizeof(nv_hook_points) / sizeof(nv_hook_points[0]);
    for (size_t k = 0; k < count; ++k)
        if (*(const uint32_t *)(image->bias + nv_hook_points[k].offset) != nv_hook_points[k].word) {
            fprintf(stderr, "NVHOOK not installed: %s has %#x, expected %#x\n", nv_hook_points[k].name,
                    *(const uint32_t *)(image->bias + nv_hook_points[k].offset), nv_hook_points[k].word);
            return;
        }
    /* Trampolines within branch range (+-128 MiB) after the image. */
    const size_t page = (size_t)getpagesize(), bytes = page;
    uint32_t *code = MAP_FAILED;
    for (uintptr_t hint = ((uintptr_t)image->mapping + image->mapping_bytes + page) & ~(uintptr_t)(page - 1);
         hint < (uintptr_t)image->mapping + image->mapping_bytes + (64u << 20); hint += 16 * page) {
        void *m = mmap((void *)hint, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (m == MAP_FAILED) continue;
        const intptr_t distance = (intptr_t)m - (intptr_t)(image->bias + 0x9d0000);
        if (distance < (intptr_t)(100 << 20) && distance > -(intptr_t)(100 << 20)) { code = m; break; }
        munmap(m, bytes);
    }
    if (code == MAP_FAILED) { fprintf(stderr, "NVHOOK not installed: no trampoline page in range\n"); return; }
    for (size_t k = 0; k < count; ++k) {
        uint32_t *t = code + k * 32; /* 128 bytes per trampoline */
        const uintptr_t target = image->bias + nv_hook_points[k].offset;
        const uint32_t prologue[] = {
            0xa9ba7bfd, /* stp x29, x30, [sp, #-0x60]! */ 0x910003fd, /* mov x29, sp */
            0xa90107e0, /* stp x0, x1, [sp, #0x10] */ 0xa9020fe2, /* stp x2, x3, [sp, #0x20] */
            0xa90317e4, /* stp x4, x5, [sp, #0x30] */ 0xa9041fe6, /* stp x6, x7, [sp, #0x40] */
            0xa90527e8, /* stp x8, x9, [sp, #0x50] */
            0xaa0303e4, /* mov x4, x3 */ 0xaa0203e3, /* mov x3, x2 */ 0xaa0103e2, /* mov x2, x1 */ 0xaa0003e1, /* mov x1, x0 */
        };
        size_t n = 0;
        for (; n < sizeof(prologue) / 4; ++n) t[n] = prologue[n];
        const size_t lit_id = 24, lit_log = 26, lit_back = 28; /* 8-byte literals at word offsets */
        t[n] = nv_ldr_literal(0, (uintptr_t)&t[n], (uintptr_t)&t[lit_id]); ++n;   /* ldr x0, id */
        t[n] = nv_ldr_literal(16, (uintptr_t)&t[n], (uintptr_t)&t[lit_log]); ++n; /* ldr x16, logger */
        t[n++] = 0xd63f0200; /* blr x16 */
        t[n++] = 0xa94527e8; /* ldp x8, x9, [sp, #0x50] */ t[n++] = 0xa9441fe6; /* ldp x6, x7, [sp, #0x40] */
        t[n++] = 0xa94317e4; /* ldp x4, x5, [sp, #0x30] */ t[n++] = 0xa9420fe2; /* ldp x2, x3, [sp, #0x20] */
        t[n++] = 0xa94107e0; /* ldp x0, x1, [sp, #0x10] */ t[n++] = 0xa8c67bfd; /* ldp x29, x30, [sp], #0x60 */
        t[n++] = nv_hook_points[k].word; /* the displaced instruction (position independent) */
        t[n] = nv_ldr_literal(16, (uintptr_t)&t[n], (uintptr_t)&t[lit_back]); ++n; /* ldr x16, back */
        t[n++] = 0xd61f0200; /* br x16 */
        if (n > lit_id) { fprintf(stderr, "NVHOOK trampoline too long\n"); return; }
        *(uint64_t *)&t[lit_id] = (uint64_t)k;
        *(uint64_t *)&t[lit_log] = (uint64_t)(uintptr_t)&nv_hook_log;
        *(uint64_t *)&t[lit_back] = (uint64_t)(target + 4);
    }
    if (mprotect(code, bytes, PROT_READ | PROT_EXEC) != 0) { fprintf(stderr, "NVHOOK not installed: mprotect %d\n", errno); return; }
    __builtin___clear_cache((char *)code, (char *)code + bytes);
    for (size_t k = 0; k < count; ++k) {
        uint32_t *at = (uint32_t *)(image->bias + nv_hook_points[k].offset);
        const intptr_t delta = (intptr_t)(uintptr_t)(code + k * 32) - (intptr_t)(uintptr_t)at;
        *at = UINT32_C(0x14000000) | ((uint32_t)(delta / 4) & 0x3ffffff); /* b trampoline */
    }
    fprintf(stderr, "NVHOOK installed %zu hooks, trampolines at %p\n", count, (void *)code);
}
#endif

static int load_elf(const char *path, struct loaded_elf *image)
{
    const uint64_t began = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
#ifdef READY_ELF_AOT
    /* The image is in place, with its protections and its file's bytes: only its data are still to be relocated. */
    const struct ready_aot_image *aot = elf_aot_open(path);
    if (!aot) return -1;
    image->bias = (uintptr_t)aot + (uintptr_t)aot->image_base;
    const Elf64_Ehdr *eh = (const Elf64_Ehdr *)(image->bias + aot->ehdr_vaddr);
    if (memcmp(eh->e_ident, ELFMAG, SELFMAG)) return -1;
    const Elf64_Phdr *ph = (const Elf64_Phdr *)((const uint8_t *)eh + eh->e_phoff);
    uint64_t lower = UINT64_MAX;
    for (unsigned i = 0; i < eh->e_phnum; ++i)
        if (ph[i].p_type == PT_LOAD && ph[i].p_vaddr < lower) lower = ph[i].p_vaddr & ~(uint64_t)(getpagesize() - 1);
    image->mapping = (uint8_t *)(image->bias + lower);
    image->mapping_bytes = (size_t)(aot->image_span - lower);
    image->phdrs = ph;
    image->phnum = eh->e_phnum;
#else
#ifdef VULKAN_ELF_PROBE
    elf_loading_path = path;
#endif
    FILE *f = fopen(path, "rb");
    if (!f || fseek(f, 0, SEEK_END) != 0) return -1;
    long length = ftell(f);
    if (length <= 0 || fseek(f, 0, SEEK_SET) != 0) return -1;
    uint8_t *file = malloc((size_t)length);
    if (!file || fread(file, 1, (size_t)length, f) != (size_t)length) return -1;
    fclose(f);
    const Elf64_Ehdr *eh = (const Elf64_Ehdr *)file;
    if ((size_t)length < sizeof(*eh) || memcmp(eh->e_ident, ELFMAG, SELFMAG) ||
        eh->e_ident[EI_CLASS] != ELFCLASS64 || eh->e_ident[EI_DATA] != ELFDATA2LSB ||
        eh->e_type != ET_DYN || eh->e_machine != EM_AARCH64 ||
        eh->e_phentsize != sizeof(Elf64_Phdr) ||
        eh->e_phoff + (size_t)eh->e_phnum * sizeof(Elf64_Phdr) > (size_t)length)
        return -1;
    const Elf64_Phdr *ph = (const Elf64_Phdr *)(file + eh->e_phoff);
    const size_t page = (size_t)getpagesize();
    uint64_t lower = UINT64_MAX, upper = 0;
    for (unsigned i = 0; i < eh->e_phnum; ++i) if (ph[i].p_type == PT_LOAD) {
        if (ph[i].p_offset + ph[i].p_filesz > (uint64_t)length ||
            ph[i].p_filesz > ph[i].p_memsz) return -1;
        uint64_t start = ph[i].p_vaddr & ~(uint64_t)(page - 1);
        uint64_t end = (ph[i].p_vaddr + ph[i].p_memsz + page - 1) & ~(uint64_t)(page - 1);
        if (start < lower) lower = start;
        if (end > upper) upper = end;
    }
    if (lower == UINT64_MAX || upper <= lower ||
        upper - lower > 256 * 1024 * 1024)
        return -1;
    image->mapping_bytes = (size_t)(upper - lower);
    image->mapping = mmap(NULL, image->mapping_bytes, PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANON, -1, 0);
    if (image->mapping == MAP_FAILED) return -1;
    image->bias = (uintptr_t)image->mapping - lower;
    image->phdrs = ph;
    image->phnum = eh->e_phnum;
    for (unsigned i = 0; i < eh->e_phnum; ++i) if (ph[i].p_type == PT_LOAD)
        memcpy((void *)(image->bias + ph[i].p_vaddr), file + ph[i].p_offset,
               (size_t)ph[i].p_filesz);
#endif
    for (unsigned i = 0; i < eh->e_phnum; ++i) if (ph[i].p_type == PT_TLS) {
        image->tls_template = (const void *)(image->bias + ph[i].p_vaddr);
        image->tls_filesz = (size_t)ph[i].p_filesz;
        image->tls_memsz = (size_t)ph[i].p_memsz;
        image->tls_align = (size_t)ph[i].p_align;
        if (image->tls_filesz > image->tls_memsz ||
            pthread_key_create(&image->tls_key, free) != 0) return -1;
        image->tls_valid = true;
    }
#ifndef READY_ELF_AOT
    if (eh->e_shoff + (size_t)eh->e_shnum * sizeof(Elf64_Shdr) > (size_t)length)
        return -1;
    const Elf64_Shdr *sh = (const Elf64_Shdr *)(file + eh->e_shoff);
    for (unsigned i = 0; i < eh->e_shnum; ++i)
        if (sh[i].sh_type == SHT_DYNSYM)
            image->symbol_count = sh[i].sh_size / sizeof(Elf64_Sym);
    if (!image->symbol_count) return -1;
#endif
    for (unsigned i = 0; i < eh->e_phnum; ++i) if (ph[i].p_type == PT_DYNAMIC)
        image->dynamic = (Elf64_Dyn *)(image->bias + ph[i].p_vaddr);
    if (!image->dynamic) return -1;
#ifdef READY_ELF_AOT
    image->symbol_count = elf_aot_symbols(image->bias, image->dynamic);
    if (!image->symbol_count) return -1;
#endif
#ifdef VULKAN_ELF_PROBE
    if (elf_range_count >= sizeof(elf_ranges)/sizeof(elf_ranges[0])) return -1;
    struct mapped_elf_range *range = &elf_ranges[elf_range_count++];
    range->start = (uintptr_t)image->mapping;
    range->end = range->start + image->mapping_bytes;
#ifdef READY_ELF_AOT
    range->sequences = (uintptr_t)aot + (uintptr_t)aot->sequences;
    range->sequences_end = range->sequences + aot->sequences_size;
    fprintf(stderr, "READY_ELF_AOT patched=%u thread_pointers=%u sequences=0x%" PRIxPTR "-0x%" PRIxPTR "\n",
            aot->patched, aot->tpidr, range->sequences, range->sequences_end);
#endif
    range->path = strdup(path);
    if (!range->path) return -1;
    fprintf(stderr, "ELF_IMAGE start=0x%" PRIxPTR " end=0x%" PRIxPTR
            " bias=0x%" PRIxPTR " path=%s\n", range->start, range->end,
            (uintptr_t)image->bias, path);
    range->phdrs = malloc((size_t)eh->e_phnum * sizeof(Elf64_Phdr));
    if (!range->phdrs) return -1;
    memcpy(range->phdrs, ph, (size_t)eh->e_phnum * sizeof(Elf64_Phdr));
    range->phnum = eh->e_phnum;
    range->map = (struct fake_link_map){image->bias, range->path,
                                         image->dynamic, NULL, NULL};
    if (elf_range_count > 1) {
        struct mapped_elf_range *previous = &elf_ranges[elf_range_count - 2];
        previous->map.l_next = &range->map;
        range->map.l_prev = &previous->map;
    }
#endif
    uint64_t rela = 0, rela_bytes = 0, jmprel = 0, plt_bytes = 0;
    uint64_t symtab = 0, strtab = 0;
    for (Elf64_Dyn *d = image->dynamic; d->d_tag != DT_NULL; ++d) {
        switch (d->d_tag) {
        case DT_RELA: rela = d->d_un.d_ptr; break;
        case DT_RELASZ: rela_bytes = d->d_un.d_val; break;
        case DT_JMPREL: jmprel = d->d_un.d_ptr; break;
        case DT_PLTRELSZ: plt_bytes = d->d_un.d_val; break;
        case DT_SYMTAB: symtab = d->d_un.d_ptr; break;
        case DT_STRTAB: strtab = d->d_un.d_ptr; break;
        }
    }
    if (!rela || !symtab || !strtab || (plt_bytes && !jmprel)) return -1;
    image->symbols = (const Elf64_Sym *)(image->bias + symtab);
    image->strings = (const char *)(image->bias + strtab);
    unsigned counts[3] = {0};
    if (relocate_range(image, (const Elf64_Rela *)(image->bias + rela),
                       (size_t)rela_bytes, counts) != 0 ||
        relocate_range(image, (const Elf64_Rela *)(image->bias + jmprel),
                       (size_t)plt_bytes, counts) != 0)
        return -1;
#ifndef READY_ELF_AOT /* done in the translation */
    /* Linux AArch64 code takes its thread pointer from TPIDR_EL0. XNU keeps
     * the CPU number there and rewrites it on every migration, so a thread
     * pointer read on one core is wrong on the next. TPIDRRO_EL0 is stable per
     * thread: retarget each MRS (op2 2 -> 3). Writes cannot be retargeted. */
    unsigned tp_reads = 0, tp_writes = 0;
    for (unsigned i = 0; i < eh->e_phnum; ++i) if (ph[i].p_type == PT_LOAD &&
                                                  (ph[i].p_flags & PF_X)) {
        uint32_t *code = (uint32_t *)(image->bias + ph[i].p_vaddr);
        for (size_t n = 0; n < ph[i].p_filesz / 4; ++n) {
            if ((code[n] & ~UINT32_C(0x1f)) == UINT32_C(0xd53bd040)) {
                code[n] = (code[n] & UINT32_C(0x1f)) | UINT32_C(0xd53bd060);
                ++tp_reads;
            } else if ((code[n] & ~UINT32_C(0x1f)) == UINT32_C(0xd51bd040)) {
                ++tp_writes;
            }
        }
    }
    printf("NVML_ELF_THREAD_POINTER reads_retargeted=%u writes=%u\n", tp_reads, tp_writes);
    if (tp_writes) return -1;
#ifdef NVML_EMBEDDED
    nv_hooks_install(image, path);
#endif
    __builtin___clear_cache((char *)image->mapping,
                            (char *)image->mapping + image->mapping_bytes);
#ifdef READY_ICD_BACKEND
    /* Darwin may reject mlock once the anonymous text mapping is executable. */
    if (image == &backend_icd)
        ready_driver_pin_image(image->mapping, image->mapping_bytes, "icd");
    else
        ready_driver_pin_dependency(image->mapping, image->mapping_bytes);
#endif
    for (unsigned i = 0; i < eh->e_phnum; ++i) if (ph[i].p_type == PT_LOAD &&
                                                  (ph[i].p_flags & PF_X)) {
        uintptr_t start = (image->bias + ph[i].p_vaddr) & ~(uintptr_t)(page - 1);
        uintptr_t end = (image->bias + ph[i].p_vaddr + ph[i].p_memsz + page - 1) &
                        ~(uintptr_t)(page - 1);
        if (mprotect((void *)start, end - start, PROT_READ | PROT_EXEC) != 0) {
#ifdef READY_ICD_BACKEND
            if (ready_driver_unpin(image->mapping) &&
                mprotect((void *)start, end - start, PROT_READ | PROT_EXEC) == 0) continue;
#endif
            return -1;
        }
    }
#endif
    printf("NVML_ELF_MAPPED base=%p bytes=%zu symbols=%zu rela=%u jump=%u other=%u stubs=%u us=%llu\n",
           image->mapping, image->mapping_bytes, image->symbol_count,
           counts[0], counts[1], counts[2], unresolved_count,
           (unsigned long long)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - began) / 1000);
    fflush(stdout);
#ifdef NVML_EMBEDDED
    /* C++ code in the image (exceptions) unwinds through the host unwinder. */
    elf_register_eh_frame(ph, eh->e_phnum, image->bias);
#endif
    /* The copied program headers were only needed while loading. */
    image->phdrs = NULL;
#ifndef READY_ELF_AOT
    free(file);
#endif
    return 0;
}

static void *elf_symbol(struct loaded_elf *image, const char *name)
{
    for (size_t i = 0; i < image->symbol_count; ++i) {
        const Elf64_Sym *s = &image->symbols[i];
        if (s->st_shndx != SHN_UNDEF && strcmp(image->strings + s->st_name, name) == 0)
            return (void *)(image->bias + s->st_value);
    }
    return NULL;
}

#ifdef VULKAN_ELF_PROBE
static void register_exports(struct loaded_elf *image)
{
    for (size_t i = 0; i < image->symbol_count; ++i) {
        const Elf64_Sym *s = &image->symbols[i];
        if (s->st_shndx == SHN_UNDEF || !s->st_name ||
            (ELF64_ST_BIND(s->st_info) != STB_GLOBAL &&
             ELF64_ST_BIND(s->st_info) != STB_WEAK)) continue;
        if (exported_count >= sizeof(exported_symbols)/sizeof(exported_symbols[0]))
            break;
        exported_symbols[exported_count++] =
            (struct exported_symbol){image->strings + s->st_name,
                                     (void *)(image->bias + s->st_value)};
    }
}
#endif

static void call_initializers(struct loaded_elf *image)
{
    uintptr_t init = 0, init_array = 0;
    size_t init_array_bytes = 0;
    for (Elf64_Dyn *d = image->dynamic; d->d_tag != DT_NULL; ++d) {
        if (d->d_tag == DT_INIT) init = d->d_un.d_ptr;
        else if (d->d_tag == DT_INIT_ARRAY) init_array = d->d_un.d_ptr;
        else if (d->d_tag == DT_INIT_ARRAYSZ) init_array_bytes = d->d_un.d_val;
    }
    if (init) {
#ifdef VULKAN_ELF_PROBE
        os_set_custom_x18_abi_enabled(true);
#endif
        ((void (*)(void))(image->bias + init))();
#ifdef VULKAN_ELF_PROBE
        if (!os_custom_x18_abi_enabled()) {
            fprintf(stderr, "ELF_INIT_LOST_X18_MODE image=%p init=%p\n",
                    image->mapping, (void *)(image->bias + init));
            _exit(87);
        }
        os_set_custom_x18_abi_enabled(false);
#endif
    }
    if (init_array) {
        void (**array)(void) = (void (**)(void))(image->bias + init_array);
        for (size_t i = 0; i < init_array_bytes / sizeof(*array); ++i)
            if (array[i]) {
#ifdef VULKAN_ELF_PROBE
                os_set_custom_x18_abi_enabled(true);
#endif
                array[i]();
#ifdef VULKAN_ELF_PROBE
                if (!os_custom_x18_abi_enabled()) {
                    fprintf(stderr,
                            "ELF_INIT_ARRAY_LOST_X18_MODE image=%p index=%zu entry=%p offset=0x%lx\n",
                            image->mapping, i, (void *)array[i],
                            (unsigned long)((uintptr_t)array[i] - image->bias));
                    _exit(87);
                }
                os_set_custom_x18_abi_enabled(false);
#endif
            }
    }
    puts("NVML_ELF_INITIALIZERS_COMPLETED");
    fflush(stdout);
}

#if defined(VULKAN_ELF_PROBE) && !defined(TLS_ELF_PROBE)
/* Every call into the ELF ICD runs in the custom x18 mode it was built for. */
#define VK_ELF_CALL(stage, expression) ({                                   \
    os_set_custom_x18_abi_enabled(true);                                    \
    __auto_type vk_elf_value__ = (expression);                              \
    if (!os_custom_x18_abi_enabled()) {                                     \
        fprintf(stderr, "VULKAN_ELF_LOST_X18_MODE stage=%s\n", stage);      \
        _exit(87);                                                          \
    }                                                                       \
    os_set_custom_x18_abi_enabled(false);                                   \
    vk_elf_value__; })
#define VK_ELF_VOID(stage, expression) ({                                   \
    os_set_custom_x18_abi_enabled(true);                                    \
    (expression);                                                           \
    if (!os_custom_x18_abi_enabled()) {                                     \
        fprintf(stderr, "VULKAN_ELF_LOST_X18_MODE stage=%s\n", stage);      \
        _exit(87);                                                          \
    }                                                                       \
    os_set_custom_x18_abi_enabled(false); })

/* Physical device, queue, GPU fill of a host-visible buffer, and readback. */
static int vulkan_device_readback(PFN_vkGetInstanceProcAddr get_proc, VkInstance instance)
{
#define INSTANCE_PROC(name) PFN_##name name = (PFN_##name)VK_ELF_CALL(#name, get_proc(instance, #name))
    INSTANCE_PROC(vkDestroyInstance);
    INSTANCE_PROC(vkEnumeratePhysicalDevices);
    INSTANCE_PROC(vkGetPhysicalDeviceProperties2);
    INSTANCE_PROC(vkGetPhysicalDeviceQueueFamilyProperties);
    INSTANCE_PROC(vkGetPhysicalDeviceMemoryProperties);
    INSTANCE_PROC(vkCreateDevice);
    INSTANCE_PROC(vkGetDeviceProcAddr);
#undef INSTANCE_PROC
    if (!vkDestroyInstance || !vkEnumeratePhysicalDevices || !vkGetPhysicalDeviceProperties2 ||
        !vkGetPhysicalDeviceQueueFamilyProperties || !vkGetPhysicalDeviceMemoryProperties ||
        !vkCreateDevice || !vkGetDeviceProcAddr) {
        fprintf(stderr, "VULKAN_ELF_INSTANCE_PROC_MISSING\n");
        return 1;
    }
    int result = 1;
    uint32_t count = 0;
    VkResult status = VK_ELF_CALL("enumerate", vkEnumeratePhysicalDevices(instance, &count, NULL));
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    if (status == VK_SUCCESS && count) {
        count = 1;
        status = VK_ELF_CALL("enumerate", vkEnumeratePhysicalDevices(instance, &count, &physical));
        if (status == VK_INCOMPLETE) status = VK_SUCCESS;
    }
    printf("VULKAN_ELF_PHYSICAL_DEVICES status=%d count=%u device=%p\n", status, count, (void *)physical);
    if (status != VK_SUCCESS || !physical) goto destroy_instance;

    VkPhysicalDeviceDriverProperties driver = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
    VkPhysicalDeviceProperties2 properties = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
                                              .pNext = &driver};
    VK_ELF_VOID("properties", vkGetPhysicalDeviceProperties2(physical, &properties));
    printf("VULKAN_ELF_PHYSICAL_DEVICE vendor=0x%04x device=0x%04x type=%d api=%u.%u.%u name=\"%s\" "
           "driver_id=%d driver=\"%s\" info=\"%s\"\n",
           properties.properties.vendorID, properties.properties.deviceID,
           properties.properties.deviceType, VK_API_VERSION_MAJOR(properties.properties.apiVersion),
           VK_API_VERSION_MINOR(properties.properties.apiVersion),
           VK_API_VERSION_PATCH(properties.properties.apiVersion), properties.properties.deviceName,
           driver.driverID, driver.driverName, driver.driverInfo);

    VkQueueFamilyProperties families[16];
    uint32_t family_count = 16;
    VK_ELF_VOID("queue_families", vkGetPhysicalDeviceQueueFamilyProperties(physical, &family_count, families));
    uint32_t family = UINT32_MAX;
    for (uint32_t i = 0; i < family_count && family == UINT32_MAX; ++i)
        if (families[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT))
            family = i;
    VkPhysicalDeviceMemoryProperties memory;
    VK_ELF_VOID("memory_properties", vkGetPhysicalDeviceMemoryProperties(physical, &memory));
    printf("VULKAN_ELF_QUEUES families=%u selected=%u memory_types=%u heaps=%u\n",
           family_count, family, memory.memoryTypeCount, memory.memoryHeapCount);
    if (family == UINT32_MAX) goto destroy_instance;

    const float priority = 1.0f;
    const VkDeviceQueueCreateInfo queue_info = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = family,
        .queueCount = 1, .pQueuePriorities = &priority};
    const VkDeviceCreateInfo device_info = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &queue_info};
    VkDevice device = VK_NULL_HANDLE;
    status = VK_ELF_CALL("create_device", vkCreateDevice(physical, &device_info, NULL, &device));
    printf("VULKAN_ELF_CREATE_DEVICE status=%d device=%p\n", status, (void *)device);
    if (status != VK_SUCCESS) goto destroy_instance;

#define DEVICE_PROC(name) PFN_##name name = (PFN_##name)VK_ELF_CALL(#name, vkGetDeviceProcAddr(device, #name))
    DEVICE_PROC(vkDestroyDevice);
    DEVICE_PROC(vkGetDeviceQueue);
    DEVICE_PROC(vkCreateBuffer);
    DEVICE_PROC(vkDestroyBuffer);
    DEVICE_PROC(vkGetBufferMemoryRequirements);
    DEVICE_PROC(vkAllocateMemory);
    DEVICE_PROC(vkFreeMemory);
    DEVICE_PROC(vkBindBufferMemory);
    DEVICE_PROC(vkMapMemory);
    DEVICE_PROC(vkCreateCommandPool);
    DEVICE_PROC(vkDestroyCommandPool);
    DEVICE_PROC(vkAllocateCommandBuffers);
    DEVICE_PROC(vkBeginCommandBuffer);
    DEVICE_PROC(vkCmdFillBuffer);
    DEVICE_PROC(vkEndCommandBuffer);
    DEVICE_PROC(vkCreateFence);
    DEVICE_PROC(vkDestroyFence);
    DEVICE_PROC(vkQueueSubmit);
    DEVICE_PROC(vkWaitForFences);
    DEVICE_PROC(vkDeviceWaitIdle);
#undef DEVICE_PROC
    VkQueue queue = VK_NULL_HANDLE;
    VK_ELF_VOID("get_queue", vkGetDeviceQueue(device, family, 0, &queue));

    const VkDeviceSize bytes = 256;
    const VkBufferCreateInfo buffer_info = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = bytes,
        .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT, .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory buffer_memory = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    status = VK_ELF_CALL("create_buffer", vkCreateBuffer(device, &buffer_info, NULL, &buffer));
    VkMemoryRequirements requirements = {0};
    if (status == VK_SUCCESS)
        VK_ELF_VOID("buffer_requirements", vkGetBufferMemoryRequirements(device, buffer, &requirements));
    uint32_t type = UINT32_MAX;
    const VkMemoryPropertyFlags wanted = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    for (uint32_t i = 0; i < memory.memoryTypeCount && type == UINT32_MAX; ++i)
        if ((requirements.memoryTypeBits & (1u << i)) && (memory.memoryTypes[i].propertyFlags & wanted) == wanted)
            type = i;
    printf("VULKAN_ELF_BUFFER status=%d size=%llu type=%u\n", status,
           (unsigned long long)requirements.size, type);
    if (status != VK_SUCCESS || type == UINT32_MAX) goto destroy_device;
    const VkMemoryAllocateInfo allocate_info = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = requirements.size,
        .memoryTypeIndex = type};
    status = VK_ELF_CALL("allocate_memory", vkAllocateMemory(device, &allocate_info, NULL, &buffer_memory));
    if (status == VK_SUCCESS)
        status = VK_ELF_CALL("bind_memory", vkBindBufferMemory(device, buffer, buffer_memory, 0));
    volatile uint32_t *mapped = NULL;
    if (status == VK_SUCCESS)
        status = VK_ELF_CALL("map_memory", vkMapMemory(device, buffer_memory, 0, bytes, 0, (void **)&mapped));
    printf("VULKAN_ELF_MEMORY status=%d mapped=%p\n", status, (void *)mapped);
    if (status != VK_SUCCESS || !mapped) goto destroy_device;
    for (unsigned i = 0; i < bytes / 4; ++i) mapped[i] = 0;

    const VkCommandPoolCreateInfo pool_info = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = family};
    status = VK_ELF_CALL("command_pool", vkCreateCommandPool(device, &pool_info, NULL, &pool));
    VkCommandBuffer commands = VK_NULL_HANDLE;
    const VkCommandBufferAllocateInfo command_info = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    if (status == VK_SUCCESS)
        status = VK_ELF_CALL("command_buffer", vkAllocateCommandBuffers(device, &command_info, &commands));
    const VkCommandBufferBeginInfo begin = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    if (status == VK_SUCCESS) status = VK_ELF_CALL("begin", vkBeginCommandBuffer(commands, &begin));
    const uint32_t pattern = 0x52454459u; /* "READ" from the GPU */
    if (status == VK_SUCCESS) {
        VK_ELF_VOID("fill", vkCmdFillBuffer(commands, buffer, 0, bytes, pattern));
        status = VK_ELF_CALL("end", vkEndCommandBuffer(commands));
    }
    const VkFenceCreateInfo fence_info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (status == VK_SUCCESS) status = VK_ELF_CALL("fence", vkCreateFence(device, &fence_info, NULL, &fence));
    const VkSubmitInfo submit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &commands};
    if (status == VK_SUCCESS) status = VK_ELF_CALL("submit", vkQueueSubmit(queue, 1, &submit, fence));
    printf("VULKAN_ELF_SUBMIT status=%d\n", status);
    if (status == VK_SUCCESS)
        status = VK_ELF_CALL("wait", vkWaitForFences(device, 1, &fence, VK_TRUE, 5000000000ull));
    unsigned matched = 0;
    if (status == VK_SUCCESS)
        for (unsigned i = 0; i < bytes / 4; ++i) matched += mapped[i] == pattern;
    printf("VULKAN_ELF_READBACK status=%d matched_words=%u of=%u first=0x%08x\n",
           status, matched, (unsigned)(bytes / 4), mapped[0]);
    if (status == VK_SUCCESS && matched == bytes / 4) result = 0;

destroy_device:
    (void)VK_ELF_CALL("idle", vkDeviceWaitIdle(device));
    if (fence) VK_ELF_VOID("destroy_fence", vkDestroyFence(device, fence, NULL));
    if (pool) VK_ELF_VOID("destroy_pool", vkDestroyCommandPool(device, pool, NULL));
    if (buffer) VK_ELF_VOID("destroy_buffer", vkDestroyBuffer(device, buffer, NULL));
    if (buffer_memory) VK_ELF_VOID("free_memory", vkFreeMemory(device, buffer_memory, NULL));
    VK_ELF_VOID("destroy_device", vkDestroyDevice(device, NULL));
    printf("VULKAN_ELF_DEVICE_DESTROYED\n");
destroy_instance:
    VK_ELF_VOID("destroy_instance", vkDestroyInstance(instance, NULL));
    printf("VULKAN_ELF_INSTANCE_DESTROYED result=%d\n", result);
    return result;
}
#endif

#if defined(VULKAN_ELF_PROBE) && !defined(TLS_ELF_PROBE)
static struct loaded_elf rmapi, glsi, gpucomp, eglcore, glvkspirv, rtcore, cuda, ptxjit, nvvm, libdrm_image;
static struct loaded_elf nvcuvid, nvencode, nvcuextend, opticalflow;
static struct loaded_elf libva_image, libva_drm_image, va_driver_image;
#endif
/* Map, relocate and seal @path and the NVIDIA libraries it needs.
 * Initializers run separately so the caller can arm its recovery first. */
#ifdef READY_ICD_BACKEND
/* Optional NVML beside the ICD (READY_NVML_SAMPLE_MS): same loader, same
 * Linux kernel, loaded before the import thunks are sealed. */
static struct loaded_elf nvml_image;
static bool nvml_loaded;
#endif
static bool nvidia_icd;
/* An optional library is there to be loaded. */
__attribute__((unused)) static bool elf_installed(const char *path)
{
#ifdef READY_ELF_AOT
    return elf_aot_find(path) != NULL;
#else
    return access(path, R_OK) == 0;
#endif
}
static int elf_load_image(const char *path, struct loaded_elf *image)
{
#ifdef NVML_EMBEDDED
    identity_refresh(); /* program_invocation_name before any initializer runs */
#endif
#if defined(VULKAN_ELF_PROBE) && !defined(READY_ELF_AOT)
    host_veneer_bytes = 8192 * 256;
    if (!elf_dual_map(host_veneer_bytes, &host_veneers_rw, &host_veneers))
        return 1;
#endif
    linux_stderr = stderr;
    linux_stdout = stdout;
#ifdef NVML_EMBEDDED
    linux_stdin = stdin;
#endif
#ifndef READY_ELF_AOT
    thunk_bytes = (MAX_IMPORTS * 32 + (size_t)getpagesize() - 1) &
                  ~((size_t)getpagesize() - 1);
    if (!elf_dual_map(thunk_bytes, &thunks_rw, &thunks)) return 1;
#endif
#if defined(VULKAN_ELF_PROBE) && !defined(TLS_ELF_PROBE)
    const char *slash = strrchr(path, '/');
    if (!slash) return 1;
    size_t dir_bytes = (size_t)(slash - path + 1);
    /* NVIDIA's ICD dlopens its siblings by name; other ICDs (Mesa built
     * self-contained) need only the C library. */
    nvidia_icd = strncmp(slash + 1, "libEGL_nvidia.so", 16) == 0 || strncmp(slash + 1, "libGLX_nvidia.so", 16) == 0;
    char library[1024];
    if (dir_bytes + 64 > sizeof(library)) return 1;
    memcpy(library, path, dir_bytes);
    /* NVIDIA's libraries carry the driver version as their suffix
     * (libnvidia-glsi.so.<version>); take it from the ICD's own name so any
     * driver release loads its own siblings. */
    const char *driver_version = strstr(slash + 1, ".so.");
    driver_version = driver_version ? driver_version + 4 : "";
#define NVIDIA_SIBLING(base) \
    snprintf(library + dir_bytes, sizeof(library) - dir_bytes, "%s.so.%s", (base), driver_version)
    if (nvidia_icd) {
    package_share_from(library, dir_bytes);
    NVIDIA_SIBLING("libnvidia-rmapi-tegra");
    if (load_elf(library, &rmapi) != 0) return 1;
    register_exports(&rmapi);
    NVIDIA_SIBLING("libnvidia-glsi");
    if (load_elf(library, &glsi) != 0) return 1;
    register_exports(&glsi);
    NVIDIA_SIBLING("libnvidia-gpucomp");
    if (load_elf(library, &gpucomp) != 0) return 1;
    register_exports(&gpucomp);
    NVIDIA_SIBLING("libnvidia-eglcore");
    if (load_elf(library, &eglcore) != 0) return 1;
    register_exports(&eglcore);
    /* vkCreateInstance dlopens the SPIR-V compiler. */
    NVIDIA_SIBLING("libnvidia-glvkspirv");
    if (load_elf(library, &glvkspirv) != 0) return 1;
    register_exports(&glvkspirv);
    /* Ray tracing (VK_KHR_ray_tracing_pipeline, ray queries): the device
     * dlopens its RT compiler when created with those extensions enabled. */
    NVIDIA_SIBLING("libnvidia-rtcore");
    if (elf_installed(library)) {
        if (load_elf(library, &rtcore) == 0) { register_exports(&rtcore); rtcore_loaded = true; }
        else fprintf(stderr, "READY_ELF rtcore load_failed errno=%d\n", errno);
    }
    /* CUDA (libcuda) and its JIT compilers: the Vulkan driver dlopens libcuda
     * for ray tracing pipelines and CUDA interop; applications use it too. */
    NVIDIA_SIBLING("libnvidia-ptxjitcompiler");
    if (elf_installed(library) && load_elf(library, &ptxjit) == 0) { register_exports(&ptxjit); ptxjit_loaded = true; }
    NVIDIA_SIBLING("libnvidia-nvvm");
    if (elf_installed(library) && load_elf(library, &nvvm) == 0) { register_exports(&nvvm); nvvm_loaded = true; }
    NVIDIA_SIBLING("libcuda");
    if (elf_installed(library)) {
        if (load_elf(library, &cuda) == 0) { register_exports(&cuda); cuda_loaded = true; }
        else fprintf(stderr, "READY_ELF libcuda load_failed errno=%d\n", errno);
    }
    /* NVIDIA's video codecs: NVDEC (libnvcuvid) and NVENC (libnvidia-encode,
     * which dlopens libnvcuvid). They work on CUDA contexts and reach libcuda by
     * dlopen/dlsym, so they come only with it. Optional, like the compilers;
     * applications use them through linux_elf_nvcodec_symbol. Optical flow
     * (libnvidia-opticalflow) is left out: the owner refuses its engine. */
    if (cuda_loaded) {
        const unsigned stubs = unresolved_count;
        NVIDIA_SIBLING("libnvcuvid");
        if (elf_installed(library)) {
            if (load_elf(library, &nvcuvid) == 0) { register_exports(&nvcuvid); nvcuvid_loaded = true; }
            else fprintf(stderr, "READY_ELF libnvcuvid load_failed errno=%d\n", errno);
        }
        NVIDIA_SIBLING("libnvidia-encode");
        if (nvcuvid_loaded && elf_installed(library)) {
            if (load_elf(library, &nvencode) == 0) { register_exports(&nvencode); nvencode_loaded = true; }
            else fprintf(stderr, "READY_ELF libnvidia-encode load_failed errno=%d\n", errno);
        }
        /* Every import of theirs has a host answer: a stub here is a missing one. */
        for (unsigned i = stubs; i < unresolved_count; ++i)
            fprintf(stderr, "READY_ELF nvcodec stub=%s\n", unresolved_names[i]);
        fprintf(stderr, "READY_ELF nvcodec cuvid=%d encode=%d stubs=%u\n",
                nvcuvid_loaded, nvencode_loaded, unresolved_count - stubs);
        /* Optical flow (NvOFAPICreateInstanceCuda/Vk): NEEDED libnvcuvid, the OFA engine of the card
         * (admitted like NVDEC and NVENC). Optional, like the codecs. */
        NVIDIA_SIBLING("libnvidia-opticalflow");
        if (nvcuvid_loaded && elf_installed(library)) {
            const unsigned before = unresolved_count;
            if (load_elf(library, &opticalflow) == 0) { register_exports(&opticalflow); opticalflow_loaded = true; }
            else fprintf(stderr, "READY_ELF libnvidia-opticalflow load_failed errno=%d\n", errno);
            for (unsigned i = before; i < unresolved_count; ++i)
                fprintf(stderr, "READY_ELF opticalflow stub=%s\n", unresolved_names[i]);
            fprintf(stderr, "READY_ELF opticalflow loaded=%d stubs=%u\n", opticalflow_loaded, unresolved_count - before);
        }
        /* libnvcuextend (cuExtendInit and the rest, 146 KiB in NVIDIA's package): libcuda opens
         * "libnvcuextend.so.<version>" when it makes its first context and goes on without it. A Linux with
         * the whole driver installed has it; here it comes only when the profile has the file. */
        const unsigned before = unresolved_count;
        NVIDIA_SIBLING("libnvcuextend");
        if (elf_installed(library)) {
            if (load_elf(library, &nvcuextend) == 0) { register_exports(&nvcuextend); nvcuextend_loaded = true; }
            else fprintf(stderr, "READY_ELF libnvcuextend load_failed errno=%d\n", errno);
            for (unsigned i = before; i < unresolved_count; ++i)
                fprintf(stderr, "READY_ELF nvcuextend stub=%s\n", unresolved_names[i]);
            fprintf(stderr, "READY_ELF nvcuextend loaded=%d stubs=%u\n", nvcuextend_loaded, unresolved_count - before);
        }
    }
    /* libdrm: the driver finds the DRM device nvidia-drm created for the GPU
     * through it (VK_EXT_physical_device_drm, dma-buf export). Optional. */
    snprintf(library + dir_bytes, sizeof(library) - dir_bytes, "libdrm.so.2");
    if (elf_installed(library)) {
        if (load_elf(library, &libdrm_image) == 0) { register_exports(&libdrm_image); libdrm_loaded = true; }
        else fprintf(stderr, "READY_ELF libdrm load_failed errno=%d\n", errno);
    }
    fprintf(stderr, "READY_ELF nvidia rtcore=%d cuda=%d ptxjit=%d nvvm=%d libdrm=%d\n", rtcore_loaded, cuda_loaded, ptxjit_loaded, nvvm_loaded, libdrm_loaded);
    }
    /* VA-API beside RADV (ReadyVaApi.h): libva, libva-drm and Mesa's radeonsi VA driver
     * (libgallium_drv_video.so, libva's radeonsi_drv_video.so), from va/ beside the ICD.
     * Optional: without va/libva.so.2 nothing here happens. Each needs the one before:
     * libva-drm imports libva's display constructors, and libva dlopens the driver,
     * which shim_dlopen admits once it is loaded. The VCE encoder of Polaris and Vega
     * is reached only this way; RADV drives UVD and VCN through Vulkan Video. */
    snprintf(library + dir_bytes, sizeof(library) - dir_bytes, "va/libva.so.2");
    if (!nvidia_icd && elf_installed(library)) {
        const unsigned stubs = unresolved_count;
        if (load_elf(library, &libva_image) == 0) { register_exports(&libva_image); libva_loaded = true; }
        else fprintf(stderr, "READY_ELF libva load_failed errno=%d\n", errno);
        snprintf(library + dir_bytes, sizeof(library) - dir_bytes, "va/libva-drm.so.2");
        if (libva_loaded && elf_installed(library)) {
            if (load_elf(library, &libva_drm_image) == 0) { register_exports(&libva_drm_image); libva_drm_loaded = true; }
            else fprintf(stderr, "READY_ELF libva-drm load_failed errno=%d\n", errno);
        }
        snprintf(library + dir_bytes, sizeof(library) - dir_bytes, "va/libgallium_drv_video.so");
        if (libva_drm_loaded && elf_installed(library)) {
            if (load_elf(library, &va_driver_image) == 0) { register_exports(&va_driver_image); va_driver_loaded = true; }
            else fprintf(stderr, "READY_ELF libgallium_drv_video load_failed errno=%d\n", errno);
        }
        /* Every import of theirs has a host answer: a stub here is a missing one. */
        for (unsigned i = stubs; i < unresolved_count; ++i)
            fprintf(stderr, "READY_ELF va stub=%s\n", unresolved_names[i]);
        fprintf(stderr, "READY_ELF va libva=%d drm=%d driver=%d stubs=%u\n",
                libva_loaded, libva_drm_loaded, va_driver_loaded, unresolved_count - stubs);
    }
#ifdef READY_ICD_BACKEND
    /* NVML: Ready's live counters and card tuning, or the diagnostic
     * sampler's log lines. The resident Direct Display loads the driver when
     * the library starts, before a session names its telemetry file, so NVML
     * comes with every NVIDIA ICD; READY_NVML=0 leaves it out. */
    const char *nvml_setting = getenv("READY_NVML");
    if (nvidia_icd && !(nvml_setting && !strcmp(nvml_setting, "0"))) {
        NVIDIA_SIBLING("libnvidia-ml");
#ifdef READY_ELF_AOT
        if (!elf_installed(library)) fprintf(stderr, "READY_NVML not installed\n");
        else
#endif
        if (load_elf(library, &nvml_image) == 0) nvml_loaded = true;
        else fprintf(stderr, "READY_NVML load_failed errno=%d\n", errno);
    }
#endif
#endif
    if (load_elf(path, image) != 0) {
        fprintf(stderr, "NVML_ELF_LOAD_FAILED errno=%d\n", errno);
        return 1;
    }
#ifdef VULKAN_ELF_PROBE
    register_exports(image);
#endif
#ifndef READY_ELF_AOT
    __builtin___clear_cache((char *)thunks, (char *)thunks + thunk_bytes);
    thunks_sealed = true;
#ifdef VULKAN_ELF_PROBE
    __builtin___clear_cache((char *)host_veneers,
                            (char *)host_veneers + host_veneer_bytes);
    host_veneers_sealed = true;
#ifdef LEGACY_X18
    printf("ELF_HOST_VENEERS count=%u legacy_x18_macho_sdk=11.0\n",
           host_veneer_count);
#else
    printf("ELF_HOST_VENEERS count=%u custom_x18_before=%d\n",
           host_veneer_count, os_custom_x18_abi_enabled());
#endif
#endif
#endif
    return 0;
}
static void elf_run_initializers(struct loaded_elf *image)
{
#if defined(VULKAN_ELF_PROBE) && !defined(TLS_ELF_PROBE)
    if (nvidia_icd) {
        call_initializers(&rmapi);
        call_initializers(&glsi);
        call_initializers(&gpucomp);
        call_initializers(&eglcore);
        call_initializers(&glvkspirv);
        if (rtcore_loaded) call_initializers(&rtcore);
        if (ptxjit_loaded) call_initializers(&ptxjit);
        if (nvvm_loaded) call_initializers(&nvvm);
        if (cuda_loaded) call_initializers(&cuda);
        if (nvcuvid_loaded) call_initializers(&nvcuvid);
        if (nvencode_loaded) call_initializers(&nvencode);
        if (nvcuextend_loaded) call_initializers(&nvcuextend);
        if (opticalflow_loaded) call_initializers(&opticalflow);
    }
    if (libva_loaded) call_initializers(&libva_image);
    if (libva_drm_loaded) call_initializers(&libva_drm_image);
    if (va_driver_loaded) call_initializers(&va_driver_image);
#endif
#ifdef READY_ICD_BACKEND
    if (nvml_loaded) call_initializers(&nvml_image);
#endif
    call_initializers(image);
}

int nvml_elf_query(const char *path)
{
    if (!path) return 2;
    struct loaded_elf image = {0};
    int loaded = elf_load_image(path, &image);
    if (loaded) return loaded;
#ifdef NVML_EMBEDDED
    if (setjmp(unresolved_jump) != 0) {
        unresolved_jump_armed = false;
        close_tracked_fds();
        return 86;
    }
    unresolved_jump_armed = true;
#endif
    elf_run_initializers(&image);
#ifdef TLS_ELF_PROBE
    long (*read_tls)(void) = elf_symbol(&image, "read_tls");
    void (*write_tls)(long) = elf_symbol(&image, "write_tls");
    if (!read_tls || !write_tls) return 1;
    os_set_custom_x18_abi_enabled(true);
    long first = read_tls();
    write_tls(0x5678);
    long second = read_tls();
    os_set_custom_x18_abi_enabled(false);
    printf("ELF_TLSDESC_SMOKE first=0x%lx second=0x%lx\n", first, second);
    return first == 0x1234 && second == 0x5678 ? 0 : 1;
#elif defined(VULKAN_ELF_PROBE)
    int (*negotiate)(uint32_t *) =
        elf_symbol(&image, "vk_icdNegotiateLoaderICDInterfaceVersion");
    PFN_vkGetInstanceProcAddr get_proc =
        elf_symbol(&image, "vk_icdGetInstanceProcAddr");
    if (!negotiate || !get_proc) {
        fprintf(stderr, "VULKAN_ELF_ICD_EXPORT_MISSING\n");
        return 1;
    }
    uint32_t version = 7;
    os_set_custom_x18_abi_enabled(true);
    int vk_status = negotiate(&version);
    if (!os_custom_x18_abi_enabled()) {
        fprintf(stderr, "VULKAN_ELF_LOST_X18_MODE stage=negotiate\n");
        _exit(87);
    }
    os_set_custom_x18_abi_enabled(false);
    printf("VULKAN_ELF_NEGOTIATE status=%d interface=%u get_proc=%p\n",
           vk_status, version, (void *)get_proc);
    os_set_custom_x18_abi_enabled(true);
    PFN_vkCreateInstance create_instance =
        (PFN_vkCreateInstance)get_proc(VK_NULL_HANDLE, "vkCreateInstance");
    if (!os_custom_x18_abi_enabled()) {
        fprintf(stderr, "VULKAN_ELF_LOST_X18_MODE stage=get_proc\n");
        _exit(87);
    }
    os_set_custom_x18_abi_enabled(false);
    printf("VULKAN_ELF_CREATE_INSTANCE_PROC address=%p\n",
           (void *)create_instance);
    if (vk_status != VK_SUCCESS || !create_instance) {
#ifdef NVML_EMBEDDED
        close_tracked_fds();
#endif
        return 1;
    }
    const VkApplicationInfo app = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "OpenPCI native probe",
        .apiVersion = VK_API_VERSION_1_0,
    };
    const VkInstanceCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &app,
    };
    VkInstance instance = VK_NULL_HANDLE;
    os_set_custom_x18_abi_enabled(true);
    VkResult create_status = create_instance(&info, NULL, &instance);
    if (!os_custom_x18_abi_enabled()) {
        fprintf(stderr, "VULKAN_ELF_LOST_X18_MODE stage=create_instance\n");
        _exit(87);
    }
    os_set_custom_x18_abi_enabled(false);
    printf("VULKAN_ELF_CREATE_INSTANCE status=%d instance=%p\n",
           create_status, (void *)instance);
    int device_result = create_status == VK_SUCCESS ?
        vulkan_device_readback(get_proc, instance) : 1;
#ifdef NVML_EMBEDDED
    close_tracked_fds(); /* the instance is destroyed: release every Linux fd and view */
#endif
    return device_result;
#else
    int (*version)(char *, unsigned) = elf_symbol(&image, "nvmlSystemGetNVMLVersion");
    int (*init)(void) = elf_symbol(&image, "nvmlInit_v2");
    if (!version || !init) return 1;
    char text[96] = {0};
    int status = version(text, sizeof(text));
    printf("NVML_ELF_VERSION status=%d text=%s\n", status, text);
    fflush(stdout);
    status = init();
    printf("NVML_ELF_INIT status=%d\n", status);
#ifdef NVML_EMBEDDED
    if (status == 0) {
        int (*handle_by_index)(unsigned, void **) =
            elf_symbol(&image, "nvmlDeviceGetHandleByIndex_v2");
        int (*get_name)(void *, char *, unsigned) =
            elf_symbol(&image, "nvmlDeviceGetName");
        int (*get_uuid)(void *, char *, unsigned) =
            elf_symbol(&image, "nvmlDeviceGetUUID");
        void *gpu = NULL;
        int handle_status = handle_by_index ? handle_by_index(0, &gpu) : -1;
        printf("NVML_ELF_HANDLE status=%d handle=%p\n", handle_status, gpu);
        if (handle_status == 0 && gpu) {
            char name[128] = {0}, uuid[128] = {0};
            int name_status = get_name ? get_name(gpu, name, sizeof(name)) : -1;
            int uuid_status = get_uuid ? get_uuid(gpu, uuid, sizeof(uuid)) : -1;
            printf("NVML_ELF_NAME status=%d model=%s\n", name_status, name);
            printf("NVML_ELF_UUID status=%d uuid=%s\n", uuid_status, uuid);
        }
        int (*shutdown)(void) = elf_symbol(&image, "nvmlShutdown");
        if (shutdown) printf("NVML_ELF_SHUTDOWN status=%d\n", shutdown());
    }
    unresolved_jump_armed = false;
    fprintf(stderr, "NVML_ELF_OPEN_FDS_REMAINING count=%u\n", tracked_count);
    close_tracked_fds();
    fflush(stdout);
    return status == 0 ? 0 : 1;
#else
    return 0;
#endif
#endif
}

#ifndef NVML_EMBEDDED


int main(int argc, char **argv)
{
    if (argc != 2) { fprintf(stderr, "usage: nvml_elf_probe LIBNVML.so\n"); return 2; }
    return nvml_elf_query(argv[1]);
}
#endif

#ifdef READY_ICD_BACKEND
/* Long-lived use: load the Vulkan ICD once and hand out its entry points. */
int linux_elf_vulkan_icd_open(const char *path, void **negotiate, void **get_instance_proc,
                              void **get_physical_device_proc)
{
    if (!path || !negotiate || !get_instance_proc || !get_physical_device_proc) return 2;
    unresolved_soft = true;
#ifndef READY_ELF_AOT /* the translation answers for the register, and the program's handlers stay as they are */
    linux_cpu_install(); /* after Ready's crash rescue, which it chains to */
#endif
    int loaded = elf_load_image(path, &backend_icd);
    if (loaded) return loaded;
#ifndef READY_ELF_AOT
    ready_driver_pin_image(host_veneers_rw, host_veneer_count * 256u, "host-veneers");
    ready_driver_pin_image(thunks_rw, unresolved_count * 32u, "thunks");
#endif
    atomic_store(&sync_resident, ready_driver_pin_image(&sync_table, sizeof(sync_table), "icd-sync"));
    ready_driver_pin_static(native_keys, sizeof(native_keys));
    ready_driver_pin_static(&backend_icd, sizeof(backend_icd));
    elf_run_initializers(&backend_icd);
    ready_driver_verify_images();
    ready_driver_memory_report();
    *negotiate = elf_symbol(&backend_icd, "vk_icdNegotiateLoaderICDInterfaceVersion");
    *get_instance_proc = elf_symbol(&backend_icd, "vk_icdGetInstanceProcAddr");
    *get_physical_device_proc = elf_symbol(&backend_icd, "vk_icdGetPhysicalDeviceProcAddr");
    fprintf(stderr, "READY_ELF_ICD negotiate=%p gipa=%p gpdpa=%p\n",
            *negotiate, *get_instance_proc, *get_physical_device_proc);
    return *negotiate && *get_instance_proc ? 0 : 1;
}
/* After every Vulkan object is destroyed: drop the ICD's Linux views and fds
 * so the kernel module can be unloaded. The image itself stays mapped. */
void linux_elf_vulkan_icd_release(void)
{
    atomic_store(&sync_resident, false);
    close_tracked_fds();
}
/* NVML entry points when loaded (READY_NVML_SAMPLE_MS), else NULL. */
void *linux_elf_nvml_symbol(const char *name) { return nvml_loaded ? elf_symbol(&nvml_image, name) : NULL; }
/* CUDA driver API entry points of the loaded libcuda sibling, else NULL
 * (Wine's nvcuda resolves through this: see ready_linux_cuda_symbol_v1). */
void *linux_elf_cuda_symbol(const char *name) { return cuda_loaded && name ? elf_symbol(&cuda, name) : NULL; }
/* NVENC (NvEncodeAPI*) and NVDEC (cuvid*) entry points of the loaded codec
 * siblings, else NULL (see ready_linux_nvcodec_symbol_v1). */
void *linux_elf_nvcodec_symbol(const char *name)
{
    if (!name) return NULL;
    void *found = nvencode_loaded ? elf_symbol(&nvencode, name) : NULL;
    if (!found && nvcuvid_loaded) found = elf_symbol(&nvcuvid, name);
    if (!found && opticalflow_loaded) found = elf_symbol(&opticalflow, name); /* NvOF* */
    return found;
}
/* 1 when libnvcuvid and libnvidia-encode are loaded. */
int linux_elf_nvcodec_loaded(void) { return nvcuvid_loaded && nvencode_loaded; }

/* --- VA-API beside RADV (ReadyVaApi.h) -------------------------------------- */
/* 1 when libva, libva-drm and the radeonsi VA driver are loaded. */
int linux_elf_va_loaded(void) { return libva_loaded && libva_drm_loaded && va_driver_loaded; }
/* The functions of libva-drm (vaGetDisplayDRM), libva (va*) and the driver's entry
 * (__vaDriverInit_1_24), else NULL. */
void *linux_elf_va_symbol(const char *name)
{
    if (!name || !linux_elf_va_loaded()) return NULL;
    void *found = elf_symbol(&libva_drm_image, name);
    if (!found) found = elf_symbol(&libva_image, name);
    if (!found) found = elf_symbol(&va_driver_image, name);
    return found;
}
/* A VADisplay on a render node file of its own. Not RADV's: RADV and the VA driver
 * each link their own libdrm_amdgpu, so each keeps its own GPU address allocator, and
 * two allocators on one file (one GPU VM) would hand out the same addresses. A second
 * open is a second Linux file, with its own VM (amdgpu gives every open one). In a
 * client the open goes to the owner like RADV's (control_open, AMDClient.inc). The
 * caller ends the display with vaTerminate, then linux_elf_va_display_close(). */
void *linux_elf_va_display(int *linux_fd)
{
    if (!linux_fd || !linux_elf_va_loaded()) return NULL;
    *linux_fd = -1;
    void *(*get_display)(int) = (void *(*)(int))elf_symbol(&libva_drm_image, "vaGetDisplayDRM");
    if (!get_display) return NULL;
    const int fd = shim_open("/dev/dri/renderD128", LKL_O_RDWR | LKL_O_CLOEXEC, 0);
    if (fd < 0) {
        fprintf(stderr, "READY_ELF va render_open=%d errno=%d\n", fd, linux_errno);
        return NULL;
    }
    void *display = get_display(fd);
    fprintf(stderr, "READY_ELF va display=%d fd=%d\n", display != NULL, fd);
    if (!display) { (void)shim_close(fd); return NULL; }
    *linux_fd = fd;
    return display;
}
int linux_elf_va_display_close(int linux_fd)
{
    if (linux_fd < 0 || !linux_elf_va_loaded()) return -1;
    return shim_close(linux_fd);
}
#endif

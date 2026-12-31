/* SPDX-License-Identifier: GPL-3.0-only
 * Isolated loader boundary. This executable has neither liblkl nor an
 * OpenPCI backend. There is deliberately no general syscall forwarding. */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include "lab_service.h"
#include <lkl.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <os/arch/arm64.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>

extern int linux_elf_vulkan_icd_open(const char *, void **, void **, void **);
extern void linux_elf_vulkan_icd_release(void);
static atomic_uint denied, unknown, devices, maps, controls;
static atomic_uint mode_lost;
static atomic_long initial = -1;
static atomic_uint seen;
static void boundary(int stage)
{
    printf("BOUNDARY stage=%d first_syscall=%ld refused=%u unimplemented=%u opens=%u ioctls=%u maps=%u "
           "node_mask=%u mode_lost=%u\n", stage, atomic_load(&initial), denied, unknown, devices,
           controls, maps, seen, mode_lost);
}
void lab_icd_refused(int ioctl_call)
{
    if (ioctl_call) ++controls;
    else ++maps;
    ++denied;
}
typedef int (*request_node)(unsigned);
static request_node broker;
static unsigned node_class(long address)
{
    char path[96] = {0};
    for (unsigned i = 0; i + 1 < sizeof(path); ++i) {
        mach_vm_size_t n = 0;
        if ((uint64_t)address > UINT64_MAX - i || mach_vm_read_overwrite(mach_task_self(),
            (uint64_t)address + i, 1, (mach_vm_address_t)(path + i), &n) || n != 1) return NO_NODE;
        if (!path[i]) break;
    }
    if (!strcmp(path, "/dev/nvidiactl")) return CONTROL;
    if (!strncmp(path, "/dev/nvidia-uvm", 15)) return UVM;
    if (!strcmp(path, "/dev/nvidia-modeset")) return MODESET;
    if (!strncmp(path, "/dev/nvidia", 11) && path[11] >= '0' && path[11] <= '9') return GPU;
    if (!strncmp(path, "/dev/dri/renderD", 16)) return RENDER;
    if (!strncmp(path, "/dev/dri/card", 13)) return PRIMARY;
    if (!strcmp(path, "/dev/mods")) return MODS;
    if (!strcmp(path, "/proc/driver/nvidia/params")) return PARAMS;
    if (!strcmp(path, "/sys/module/nvidia/initstate")) return INITSTATE;
    return NO_NODE;
}

/* Linux ABI error numbers. The optional shared service intercepts only
 * its typed requests. The older discovery test can only check paths. */
long lkl_syscall(long number, long *args)
{
#ifdef READY_SHARED_LKL_LAB
    /* Each operation is decoded locally. There is no syscall forwarding. */
    extern bool rk_elf_try(long, const long *, long *);
    long result;
    if (rk_elf_try(number, args, &result)) return result;
#endif
    ++denied;
    long absent = -1;
    atomic_compare_exchange_strong(&initial, &absent, number);
#ifdef READY_SHARED_LKL_LAB
    /* READY_ELF_UNSERVED=1: every Linux call that neither the owner nor this process serves, with the name it was
     * for, before the answer below (no such file, or no such call). The inventory of Docs/SHARED_LKL.md. */
    static atomic_int trace;
#ifdef READY_ELF_UNSERVED_ALWAYS /* a test build: the owner of the simulation starts its clients with a fixed environment */
    trace = 1;
#endif
    if (!trace) trace = getenv("READY_ELF_UNSERVED") && getenv("READY_ELF_UNSERVED")[0] == '1' ? 1 : 2;
    if (trace == 1) {
        const bool named = number == __lkl__NR_openat || number == __lkl__NR_newfstatat || number == __lkl__NR_faccessat ||
            number == __lkl__NR_readlinkat || number == __lkl__NR_statx || number == __lkl__NR_mkdirat || number == __lkl__NR_unlinkat ||
            number == __lkl__NR_mknodat || number == __lkl__NR_renameat || number == __lkl__NR_fchmodat || number == __lkl__NR_fchownat ||
            number == __lkl__NR_utimensat;
        const char *name = number == __lkl__NR_symlinkat ? (const char *)args[2] :
                           number == __lkl__NR_chdir || number == __lkl__NR_statfs ? (const char *)args[0] : named ? (const char *)args[1] : NULL;
        fprintf(stderr, "RK_UNSERVED number=%ld a0=%ld a1=%#lx a2=%#lx path=%s\n", number, args[0], args[1], args[2], name ? name : "-");
    }
#endif
    if (number == __lkl__NR_openat || number == __lkl__NR_newfstatat ||
        number == __lkl__NR_faccessat || number == __lkl__NR_readlinkat ||
        number == __lkl__NR_statx) {
        unsigned node = node_class(args[1]);
        if (node) {
            unsigned mask = 1u << node;
            if (!(atomic_fetch_or(&seen, mask) & mask))
                printf("NODE class=%u syscall=%ld\n", node, number);
            if (number == __lkl__NR_openat) ++devices;
            if (broker) return broker(node);
        }
        return -2;
    }
    if (number == __lkl__NR_ioctl) { ++controls; return -25; }
    if (number == __lkl__NR_mmap || number == __lkl__NR_munmap) { ++maps; return -13; }
#ifdef READY_SHARED_LKL_LAB
    static atomic_bool missing[1024];
    if ((unsigned long)number < 1024 && !atomic_exchange(&missing[number], true)) {
        /* Which file a path call wanted, to tell a cache from a device. */
        const bool path = number == __lkl__NR_mkdirat || number == __lkl__NR_unlinkat || number == __lkl__NR_symlinkat;
        char name[96] = "";
        if (path) (void)snprintf(name, sizeof(name), "%s", (const char *)args[number == __lkl__NR_symlinkat ? 2 : 1]);
        printf("RK_MISSING number=%ld%s%s\n", number, path ? " path=" : "", name);
    }
#endif
    ++unknown;
    return -38;
}

int ready_linux_gpu_emergency_release_v1(void) { return -1; }
long ready_nvkms_modeset_ioctl(int fd, const void *argument) { return -25; }
/* No host range can be adopted by a kernel in another task. */
int lkl_darwin_mmu_adopt(void *base, size_t length) { return -1; }
void lkl_darwin_mmu_disown(void *base, size_t length) {}

static PFN_vkGetInstanceProcAddr get;
static PFN_vkEnumerateInstanceVersion version_query;
static VkResult negotiated = VK_ERROR_INITIALIZATION_FAILED;
#if defined(LEGACY_X18) || defined(READY_ELF_AOT)
#define DRIVER_CALL(expr) (expr)
#define DRIVER_VOID(expr) (expr)
#else
/* FEX's diagnostic 16 KiB host uses the current SDK. Cross into the
 * Linux ABI only for the native vendor call, as in nvml_elf_probe.c. */
extern bool ready_lab_x18_swap(bool);
#define DRIVER_CALL(expr) ({ \
    bool prior__ = ready_lab_x18_swap(true); \
    __auto_type value__ = (expr); \
    if (!ready_lab_x18_swap(prior__)) ++mode_lost; \
    value__; \
})
#define DRIVER_VOID(expr) do { \
    bool prior__ = ready_lab_x18_swap(true); \
    (expr); \
    if (!ready_lab_x18_swap(prior__)) ++mode_lost; \
} while (0)
#endif

int lab_prepare_icd(const char *path, request_node open_node)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    broker = open_node;
    void *first = NULL, *second = NULL, *third = NULL;
    int loaded = linux_elf_vulkan_icd_open(path, &first, &second, &third);
    printf("ICD loaded=%d negotiate_symbol=%d instance_symbol=%d physical_symbol=%d\n",
           loaded, first != NULL, second != NULL, third != NULL);
    if (loaded || !first || !second) { boundary(1); return 1; }
    int (*negotiate)(uint32_t *) = first;
    get = second;
    uint32_t version = 7;
    negotiated = DRIVER_CALL(negotiate(&version));
    printf("NEGOTIATE status=%d version=%u\n", negotiated, version);
    // Keep an actual driver failure. If a nominal success lost the ABI,
    // close this diagnostic path before touching another entry point.
    if (!negotiated && mode_lost) negotiated = VK_ERROR_INITIALIZATION_FAILED;
    return negotiated ? 2 : 0;
}

int32_t lab_icd_query(uint32_t *version)
{
    if (negotiated) return negotiated;
    if (!version_query)
        version_query = (PFN_vkEnumerateInstanceVersion)DRIVER_CALL(get(NULL, "vkEnumerateInstanceVersion"));
    if (!version_query || mode_lost) return VK_ERROR_EXTENSION_NOT_PRESENT;
    VkResult result = DRIVER_CALL(version_query(version));
    return mode_lost && !result ? VK_ERROR_INITIALIZATION_FAILED : result;
}

#if defined(READY_SHARED_LKL_LAB) && defined(LEGACY_X18)
int rk_load_linux_cpu(const char *path, PFN_vkGetInstanceProcAddr *resolve)
{
    int status = lab_prepare_icd(path, NULL);
    if (!status) *resolve = get;
    return status;
}
#endif

void lab_icd_done(int stage)
{
    linux_elf_vulkan_icd_release();
    boundary(stage);
}

int lab_icd(const char *path, request_node open_node)
{
    const int opened = lab_prepare_icd(path, open_node);
    if (opened == 1) return opened;
    int status = negotiated;
    int stage = 2;
    if (status) goto done;
    PFN_vkCreateInstance create = (PFN_vkCreateInstance)DRIVER_CALL(get(NULL, "vkCreateInstance"));
    if (!create) goto done;
    const VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "Ready isolated CPU lab", .apiVersion = VK_API_VERSION_1_0};
    VkInstanceCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
    VkInstance instance = NULL;
    status = DRIVER_CALL(create(&ci, NULL, &instance));
    printf("INSTANCE status=%d created=%d\n", status, instance != NULL);
    stage = 3;
    if (!status && instance) {
        stage = 4;
        PFN_vkEnumeratePhysicalDevices enumerate =
            (PFN_vkEnumeratePhysicalDevices)DRIVER_CALL(get(instance, "vkEnumeratePhysicalDevices"));
        uint32_t count = 0;
        if (enumerate) {
            status = DRIVER_CALL(enumerate(instance, &count, NULL));
            printf("ADAPTER status=%d count=%u\n", status, count);
            if (!status && count) stage = 5; /* the discovery labs stop before a device */
#ifdef READY_LKL_CONTROL_LAB
            extern int rk_client_device(PFN_vkGetInstanceProcAddr, VkInstance, unsigned);
            extern unsigned rk_client_role;
            extern bool rk_client_bench;
            extern int rk_client_path_bench(PFN_vkGetInstanceProcAddr, unsigned);
            if (stage == 5 && !(rk_client_bench ? rk_client_path_bench(get, rk_client_role) :
                                rk_client_device(get, instance, rk_client_role))) stage = 6;
#endif
        }
        PFN_vkDestroyInstance destroy = (PFN_vkDestroyInstance)DRIVER_CALL(get(instance, "vkDestroyInstance"));
        if (destroy) DRIVER_VOID(destroy(instance, NULL));
    }
done:
    lab_icd_done(stage);
    return stage;
}

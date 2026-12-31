/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * ReadyGPU.dylib for a process that does not own the card. It has the entry
 * points of the ordinary one, so the engine, Wine and the presentation stay
 * the same. The Linux driver runs here. Its kernel calls go to the owner that
 * started this process. Nothing in this image can claim a PCI function. */
#include "Peer.h"
#include "DriverClient.h"
#include "ReadyDirectVulkanHandoff.h"
#include "ready_radv_vram.h"
#include "ready_radv_video.h"
#include <signal.h>
#include <stdatomic.h>
#include <pthread.h>

#define PUBLIC __attribute__((visibility("default")))
extern int linux_elf_vulkan_icd_open(const char *, void **, void **, void **);
extern bool rk_quiet;
extern bool rk_amd_client;

/* lab_icd.c, the isolated syscall boundary, names these. Unused here. */
unsigned rk_client_role;
bool rk_client_bench;
int rk_client_device(PFN_vkGetInstanceProcAddr get, VkInstance instance, unsigned role) { return -1; }
int rk_client_path_bench(PFN_vkGetInstanceProcAddr get, unsigned member) { return -1; }

static RKClient connection = {.socket = -1};
static void *negotiate, *instance_proc, *device_proc;

static PFN_vkVoidFunction resolve(VkInstance instance, const char *name)
{
    if (!name) return NULL;
    if (!strcmp(name, "vk_icdNegotiateLoaderICDInterfaceVersion")) return (PFN_vkVoidFunction)negotiate;
    if (!strcmp(name, "vk_icdGetPhysicalDeviceProcAddr")) return (PFN_vkVoidFunction)device_proc;
    if (!strcmp(name, "vk_icdGetInstanceProcAddr")) return (PFN_vkVoidFunction)resolve;
    return ((PFN_vk_icdGetInstanceProcAddr)instance_proc)(instance, name);
}

#ifdef READY_ELF_AOT
/* 2: the driver was translated ahead of time (elf_aot.inc). Its functions are the driver's own and any thread of a
 * process with the present macOS ABI can call them. */
PUBLIC uint32_t ready_vulkan_modern_abi_v1(void);
PUBLIC uint32_t ready_vulkan_modern_abi_v1(void) { return 2; }
#endif

static void done(void *context)
{
    (void)context; /* The owner takes everything back when this process ends. */
}

/* One admission and one driver for the process, whichever asks first: Vulkan
 * (acquire below) or CUDA alone (ready_linux_cuda_open_v1). */
static unsigned card_vendor, card_device;
static VkResult driver_status = VK_ERROR_INCOMPATIBLE_DRIVER;
static void open_driver(void)
{
    const char *card = getenv("READY_SHARED_GPU");
    if (!card || sscanf(card, "%x:%x", &card_vendor, &card_device) != 2) return;
    /* The user-space driver of the card's vendor: RADV for AMD (AMDClient.inc). */
    const char *icd = getenv(card_vendor == 0x1002 ? "READY_AMD_ICD" : "READY_NVIDIA_ICD");
    if (!icd) return;
    rk_amd_client = card_vendor == 0x1002;
    if (rk_amd_client) {
        const char *role = getenv("READY_SHARED_ROLE"); /* from the service: what the program is */
        ready_radv_video_defaults();
        ready_radv_vram_defaults(card_device, role && !strcmp(role, "game"));
    }
    const char *quiet = getenv("READY_SHARED_QUIET");
    rk_quiet = quiet && *quiet == '1';
    const int rc = rk_join(&connection);
    fprintf(stderr, "READY_SHARED_CLIENT join=%d page=%d gpu=%04x:%04x\n", rc, getpagesize(), card_vendor, card_device);
    if (rc) { driver_status = VK_ERROR_INITIALIZATION_FAILED; return; }
    rk_elf_start(&connection);
    if (linux_elf_vulkan_icd_open(icd, &negotiate, &instance_proc, &device_proc) || !negotiate || !instance_proc) return;
    driver_status = VK_SUCCESS;
}
static VkResult driver(void)
{
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, open_driver);
    return driver_status;
}

PUBLIC VkResult ready_direct_vulkan_acquire_backend_v1(ReadyDirectVulkanBackendV1 *out)
{
    static atomic_bool used;
    if (!out || out->version != READY_DIRECT_VULKAN_BACKEND_VERSION || out->size != sizeof(*out) || atomic_exchange(&used, true))
        return VK_ERROR_INCOMPATIBLE_DRIVER;
    const VkResult status = driver();
    if (status != VK_SUCCESS) return status;
    const unsigned vendor = card_vendor, device = card_device;
    out->vendor_id = vendor;
    out->device_id = device;
    out->pci_address = (ReadyDirectVulkanPCIAddress){0};
    out->icd_resolver = resolve;
    out->context = NULL;
    out->release = done;
    return VK_SUCCESS;
}

/* The card's outputs belong to the owner. This process shows its frames on the
 * Mac, so it has no monitor to name and no link to bring up or down. */
PUBLIC unsigned ready_linux_gpu_display_states_v1(void *out, unsigned capacity, int ddcci) { return 0; }
PUBLIC void ready_display_library_link(int enabled) {}

/* No BAR is completed here, no Linux code runs here and no device is claimed. The one
 * fault taken here is on CUDA's managed memory, whose pages the owner lends (ManagedClient.inc). */
extern bool rk_elf_managed_fault(int signal, siginfo_t *info, void *context);
PUBLIC bool ready_linux_gpu_user_fault_v1(int signal, siginfo_t *info, void *context) { return rk_elf_managed_fault(signal, info, context); }
PUBLIC bool ready_linux_gpu_crash_v1(int signal, siginfo_t *info, void *context) { return false; }
/* libcuda is loaded beside the ICD, in this process. Its kernel calls take the
 * same typed way to the owner (UvmClient.inc). */
extern void *linux_elf_cuda_symbol(const char *name);
PUBLIC void *ready_linux_cuda_symbol_v1(const char *name) { return linux_elf_cuda_symbol(name); }
/* For a process that uses CUDA before Vulkan, or only CUDA: admission and driver now,
 * the same ones a later Vulkan acquisition gets. 0 when libcuda is there. */
PUBLIC int ready_linux_cuda_open_v1(void)
{
    /* CUDA is NVIDIA's: an AMD card's process gets no admission for it. */
    const char *card = getenv("READY_SHARED_GPU");
    unsigned vendor = 0, device = 0;
    if (!card || sscanf(card, "%x:%x", &vendor, &device) != 2 || vendor == 0x1002) return -1;
    return driver() == VK_SUCCESS && linux_elf_cuda_symbol("cuInit") ? 0 : -1;
}
/* NVIDIA's video codecs, loaded with libcuda beside the ICD (ReadyNvCodec.h):
 * NVENC (NvEncodeAPI*) and NVDEC (cuvid*). Their kernel calls take the same
 * typed way as libcuda's. NULL when not loaded. */
extern void *linux_elf_nvcodec_symbol(const char *name);
extern int linux_elf_nvcodec_loaded(void);
PUBLIC void *ready_linux_nvcodec_symbol_v1(const char *name) { return linux_elf_nvcodec_symbol(name); }
/* As ready_linux_cuda_open_v1, for a process that encodes or decodes before
 * Vulkan, or only that: 0 when libcuda, libnvcuvid and libnvidia-encode are there. */
PUBLIC int ready_linux_nvcodec_open_v1(void)
{
    return !ready_linux_cuda_open_v1() && linux_elf_nvcodec_loaded() ? 0 : -1;
}
/* VA-API on an AMD card (ReadyVaApi.h): libva, libva-drm and Mesa's radeonsi VA
 * driver, loaded beside RADV when the profile has them. Their render node calls
 * take the same typed way to the owner as RADV's (AMDClient.inc). */
extern void *linux_elf_va_symbol(const char *name);
extern int linux_elf_va_loaded(void);
extern void *linux_elf_va_display(int *linux_fd);
extern int linux_elf_va_display_close(int linux_fd);
PUBLIC void *ready_linux_va_symbol_v1(const char *name) { return rk_amd_client ? linux_elf_va_symbol(name) : NULL; }
/* For a process that decodes or encodes before Vulkan, or only that: admission and
 * driver now, the same ones a later Vulkan acquisition gets. 0 when the VA libraries
 * are loaded; -1 on an NVIDIA card or without them. */
PUBLIC int ready_linux_va_open_v1(void)
{
    const char *card = getenv("READY_SHARED_GPU");
    unsigned vendor = 0, device = 0;
    if (!card || sscanf(card, "%x:%x", &vendor, &device) != 2 || vendor != 0x1002) return -1;
    return driver() == VK_SUCCESS && rk_amd_client && linux_elf_va_loaded() ? 0 : -1;
}
/* A VADisplay on a render node file of this process's own, separate from RADV's:
 * the owner opens a second Linux file for it, with its own GPU VM. */
PUBLIC void *ready_linux_va_display_v1(int *linux_fd)
{
    if (linux_fd) *linux_fd = -1;
    return rk_amd_client ? linux_elf_va_display(linux_fd) : NULL;
}
PUBLIC int ready_linux_va_display_close_v1(int linux_fd) { return rk_amd_client ? linux_elf_va_display_close(linux_fd) : -1; }
/* Only the kernel touches those registers, and it is elsewhere. */
bool ready_linux_kernel_sysreg_access(int signal, ucontext_t *context) { return false; }
/* Wine must not close the connection with the descriptors it does not know. */
PUBLIC bool ready_linux_gpu_protected_fd_v1(int fd) { return fd >= 0 && fd == connection.socket; }

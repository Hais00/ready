// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
#ifndef READY_DIRECT_VULKAN_H
#define READY_DIRECT_VULKAN_H

#include <vulkan/vk_icd.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t domain;
    uint32_t bus;
    uint32_t device;
    uint32_t function;
} ReadyDirectVulkanPCIAddress;

enum { READY_DIRECT_VULKAN_NVIDIA_VENDOR = 0x10de, READY_DIRECT_VULKAN_AMD_VENDOR = 0x1002, READY_DIRECT_VULKAN_APPLE_VENDOR = 0x106b };

/* Vendors whose Linux driver Ready runs in process: NVIDIA's proprietary
 * Vulkan ICD and Mesa's RADV for AMD. */
static inline int ready_direct_vulkan_vendor_supported(uint32_t vendor_id)
{
    return vendor_id == READY_DIRECT_VULKAN_NVIDIA_VENDOR || vendor_id == READY_DIRECT_VULKAN_AMD_VENDOR;
}

/* The one driver expected for a GPU: those two, and Mesa's KosmicKrisp for the Mac's own. 0: none. */
static inline uint32_t ready_direct_vulkan_driver(uint32_t vendor_id)
{
    return vendor_id == READY_DIRECT_VULKAN_NVIDIA_VENDOR ? VK_DRIVER_ID_NVIDIA_PROPRIETARY :
           vendor_id == READY_DIRECT_VULKAN_AMD_VENDOR ? VK_DRIVER_ID_MESA_RADV :
           vendor_id == READY_DIRECT_VULKAN_APPLE_VENDOR ? VK_DRIVER_ID_MESA_KOSMICKRISP : 0;
}

typedef struct {
    /* NVIDIA (proprietary ICD), AMD (Mesa RADV) or Apple (KosmicKrisp, which says no device: a Mac has one GPU). */
    uint32_t vendor_id;
    uint32_t device_id;
    /* If present, require a match reported via VK_EXT_pci_bus_info. */
    const ReadyDirectVulkanPCIAddress *pci_address;
} ReadyDirectVulkanSelector;

typedef struct {
    PFN_vkGetInstanceProcAddr get_instance_proc_addr;
    VkInstance instance;
    VkPhysicalDevice physical_device;
    PFN_vkDestroyInstance destroy_instance;
    VkAllocationCallbacks allocator;
    VkBool32 has_allocator;
} ReadyDirectVulkanBinding;

/*
 * Pass a conforming native loader and the native entry point of one trusted
 * ICD. The caller keeps both backends alive until close. Initialize the
 * binding to zero before first use. Success owns one Vulkan 1.3 instance
 * and its selected physical device. The device handle belongs to that
 * instance, including when a VKD3D adapter consumes the binding.
 *
 * Any non-success result leaves an empty binding unchanged. A missing
 * device returns VK_ERROR_FEATURE_NOT_PRESENT. Ambiguity or re-opening
 * an active binding returns VK_ERROR_INITIALIZATION_FAILED. This module
 * does not open a device, load an ICD library or create a logical device.
 */
VkResult ready_direct_vulkan_open(PFN_vkGetInstanceProcAddr loader_resolver,
                                  PFN_vk_icdGetInstanceProcAddr icd_resolver,
                                  const ReadyDirectVulkanSelector *selector,
                                  ReadyDirectVulkanBinding *binding);

/* Preserve the caller's instance creation parameters while forcing the
 * trusted exclusive ICD and at least Vulkan 1.3 on the host instance. */
VkResult ready_direct_vulkan_open_with_info(PFN_vkGetInstanceProcAddr loader_resolver,
                                            PFN_vk_icdGetInstanceProcAddr icd_resolver,
                                            const ReadyDirectVulkanSelector *selector,
                                            const VkInstanceCreateInfo *create_info,
                                            const VkAllocationCallbacks *allocator,
                                            ReadyDirectVulkanBinding *binding);

/* Release any child Vulkan objects before closing the instance. */
void ready_direct_vulkan_close(ReadyDirectVulkanBinding *binding);

#ifdef __cplusplus
}
#endif

#endif

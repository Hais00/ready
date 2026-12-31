// SPDX-License-Identifier: GPL-3.0-only
#ifndef READY_DIRECT_VULKAN_LOADER_H
#define READY_DIRECT_VULKAN_LOADER_H

#include "ReadyDirectVulkan.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    PFN_vkGetInstanceProcAddr get_instance_proc_addr;
    PFN_vkGetDeviceProcAddr get_device_proc_addr;
} ReadyDirectVulkanLoaderFunctions;

/*
 * Install one trusted native loader and ICD before Wine initializes its
 * host Vulkan function table. Keep both loaded until successful retirement.
 * The selected PCI address is copied on success.
 *
 * The adapter owns only instances created through its resolver. Those
 * instances and their physical device handles are native loader handles.
 * The device resolver delegates to the native one and requires a device created
 * through one of these instances. No system driver discovery is used for
 * global extension queries. Unlike an SDK loader, the adapter advertises
 * no instance layers.
 */
VkResult ready_direct_vulkan_install_loader(PFN_vkGetInstanceProcAddr loader_resolver,
                                             PFN_vkGetDeviceProcAddr device_resolver,
                                             PFN_vk_icdGetInstanceProcAddr icd_resolver,
                                             const ReadyDirectVulkanSelector *selector,
                                             ReadyDirectVulkanLoaderFunctions *functions);

/* The caller has stopped all Wine Vulkan threads and retired their cached
 * native command pointers. Destroy devices before their owning instances.
 * Return VK_NOT_READY with dispatch intact while instances or calls are
 * active. A retired installation cannot be reactivated in this image. */
VkResult ready_direct_vulkan_retire_loader(void);

#ifdef __cplusplus
}
#endif

#endif

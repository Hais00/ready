// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <vulkan/vulkan.h>

#ifdef __cplusplus
extern "C" {
#endif

// The native Vulkan upload path owns one otherwise unused queue. The original
// device request is used unchanged when the driver or application is ineligible.
VkResult ready_upload_create_device(VkInstance instance, PFN_vkGetInstanceProcAddr gipa,
                                    PFN_vkCreateDevice create, VkPhysicalDevice physical,
                                    const VkDeviceCreateInfo *info, const VkAllocationCallbacks *allocator,
                                    VkDevice *device, const char *engine, uint32_t apiVersion);
void ready_upload_release_device(VkDevice device);

// Place these outside the normal application dispatch. Keep presentation,
// profiling, the game port and any driver-specific wrappers downstream.
PFN_vkVoidFunction ready_upload_device_proc(VkDevice device, const char *name, PFN_vkVoidFunction next);
uint32_t ready_upload_open_instance(const char *engine, uint32_t apiVersion);
void ready_upload_close_instance(uint32_t slot);
PFN_vkVoidFunction ready_upload_instance_proc(uint32_t slot, const char *name, PFN_vkVoidFunction next);
void ready_upload_present_resolver(VkDevice device, PFN_vkGetDeviceProcAddr resolver);
// The Linux guest resolves device commands through a single per-device table.
PFN_vkGetDeviceProcAddr ready_upload_linux_resolver(VkDevice device, PFN_vkGetDeviceProcAddr original);

// Host-only interface for the Linux decoder. It enumerates upload reads on
// the dispatch thread before handing a submission to the rendering thread.
// No guest pointer or dispatch callback crosses the Windows/Linux wire.
typedef VkResult (*ReadyVulkanUploadRead)(void *context, VkDeviceMemory memory,
                                          VkDeviceSize first, VkDeviceSize end);
typedef struct ReadyVulkanGuestUploads {
    VkBool32 (*managed)(VkDevice device, VkDeviceMemory memory);
    VkResult (*ranges)(VkDevice device, VkQueue queue, uint32_t count,
                       const VkSubmitInfo *legacy, const VkSubmitInfo2 *modern,
                       void *context, ReadyVulkanUploadRead read);
} ReadyVulkanGuestUploads;
const ReadyVulkanGuestUploads *ready_upload_guest_api(VkDevice device);

#ifdef __cplusplus
}
#endif

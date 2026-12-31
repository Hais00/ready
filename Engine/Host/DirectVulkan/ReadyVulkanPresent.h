// SPDX-License-Identifier: GPL-3.0-only
#ifndef READY_VULKAN_PRESENT_H
#define READY_VULKAN_PRESENT_H

#ifndef VK_USE_PLATFORM_METAL_EXT
#define VK_USE_PLATFORM_METAL_EXT 1
#endif
#include <vulkan/vulkan.h>
#include "ReadyScanoutPort.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Presentation on the Mac display for a Vulkan driver that has no macOS WSI
 * (the NVIDIA Linux ICD, Mesa's Linux drivers).
 *
 * This is a layer in function form placed above Ready's loader adapter. It
 * publishes VK_KHR_surface, VK_EXT_metal_surface and VK_KHR_swapchain, strips
 * them before the driver sees them, and implements surfaces and swapchains
 * itself: swapchain images are ordinary device images; vkQueuePresentKHR
 * copies the image on a private queue into host memory and shows it in the
 * surface's CAMetalLayer. Every other command goes to the next level.
 *
 * Install once with the next level's resolvers; call the returned resolvers.
 */
typedef struct {
    PFN_vkGetInstanceProcAddr get_instance_proc_addr;
    PFN_vkGetDeviceProcAddr get_device_proc_addr;
} ReadyVulkanPresentFunctions;

__attribute__((visibility("default")))
VkResult ready_vulkan_present_install(PFN_vkGetInstanceProcAddr next_instance,
                                      PFN_vkGetDeviceProcAddr next_device,
                                      ReadyVulkanPresentFunctions *functions);

/* Frames shown and the time spent copying and presenting them. */
typedef struct {
    uint64_t presented;
    uint64_t copy_ns;
    uint64_t display_ns;
    uint32_t last_pixel; /* first pixel of the last framebuffer frame, as stored */
    uint64_t pyrowave_frames; /* frames that crossed as PyroWave packets */
    uint64_t pyrowave_bytes;
} ReadyVulkanPresentStatistics;

__attribute__((visibility("default")))
void ready_vulkan_present_statistics(ReadyVulkanPresentStatistics *statistics);

/* The monitor of a card that another process owns: 0, or -19 (ENODEV) without one.
 * 1 when this process is no client of such an owner. */
__attribute__((visibility("default")))
int ready_vulkan_present_monitor(unsigned wait_ms, ReadyScanoutMode *mode, ReadyScanoutOutputs *outputs);

#ifdef __cplusplus
}
#endif

#endif

// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <stdbool.h>
#include <vulkan/vulkan_core.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ReadyNativeDisplay ReadyNativeDisplay;

// Caller holds the runtime's presenting-queue lock across every call. Both
// libraries and the Vulkan device must outlive the display.
ReadyNativeDisplay *ready_native_display_create(void *presentLib, void *clientLib,
    VkInstance instance, VkPhysicalDevice physical, VkDevice device,
    PFN_vkGetInstanceProcAddr gipa, PFN_vkGetDeviceProcAddr gdpa, VkQueue queue, uint32_t family);

// Source is a completed BGRA8 UNORM 2D image with TRANSFER_SRC usage,
// one mip and one layer. The caller retains it until return. A failure
// ends this route. Destroy the display before tearing the device down.
bool ready_native_display_present(ReadyNativeDisplay *, VkImage source, VkImageLayout homeLayout,
                                  uint32_t width, uint32_t height);
void ready_native_display_destroy(ReadyNativeDisplay *);

#ifdef __cplusplus
}
#endif

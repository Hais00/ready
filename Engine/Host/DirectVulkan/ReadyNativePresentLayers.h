// SPDX-License-Identifier: GPL-3.0-only
#ifndef READY_NATIVE_PRESENT_LAYERS_H
#define READY_NATIVE_PRESENT_LAYERS_H

#include <stdbool.h>
#include <vulkan/vulkan.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ReadyNativePresentLayers ReadyNativePresentLayers;

ReadyNativePresentLayers *ready_native_present_layers_create(
    const char *path, VkDevice device, PFN_vkGetDeviceProcAddr resolve,
    const VkPhysicalDeviceMemoryProperties *memory, VkSwapchainKHR swapchain,
    VkFormat format, VkExtent2D extent, uint32_t family,
    const VkImage *images, uint32_t image_count);
void ready_native_present_layers_destroy(ReadyNativePresentLayers *layers);

struct ReadyKmsSwapchain;
__attribute__((visibility("default"))) void ready_native_bind_hud_v1(
    ReadyNativePresentLayers *, struct ReadyKmsSwapchain *);

/* Optional native-only, same-device BGRA8 transfer. The producer owns
 * the image through completion of timeline value ready + 1. */
typedef struct {
    VkImage image;
    VkImageLayout layout;
    VkSemaphore timeline;
    uint64_t ready;
    int32_t x, y;
    uint32_t width, height;
} ReadyHUDImage;
__attribute__((visibility("default"))) VkResult ready_native_paint_hud_v1(
    ReadyNativePresentLayers *, VkQueue, uint32_t index, const ReadyHUDImage *, bool *copied);

/* The resident owner submits its scanout fence immediately after this
 * paint on the same queue. No separate binary semaphore is needed. */
VkResult ready_native_present_layers_paint(ReadyNativePresentLayers *layers, VkQueue queue, uint32_t index);

/* For a caller that submits the paint with its own commands. The former paint of
 * this image has finished. NULL: nothing to paint. recorded() follows a successful
 * submission. Both calls have one caller at a time. */
VkCommandBuffer ready_native_present_layers_record(ReadyNativePresentLayers *layers, uint32_t index);
void ready_native_present_layers_recorded(ReadyNativePresentLayers *layers);

/* The caller owns the queue for the duration of this call. On success a
 * non-null signal replaces the application's present waits. */
VkResult ready_native_present_layers_submit(ReadyNativePresentLayers *layers,
    VkQueue queue, const VkPresentInfoKHR *present, VkSemaphore *signal);

#ifdef __cplusplus
}
#endif
#endif

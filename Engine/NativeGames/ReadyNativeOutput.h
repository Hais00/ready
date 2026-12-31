// SPDX-License-Identifier: GPL-3.0-only
// Only the renderer uses this ABI, in its own process (ReadyNativeGPU) or in the
// game's (ReadyNativeLocal), under the runtime's queue lock.
// Images are borrowed until the callback returns. No guest can pass a Vulkan handle.
#pragma once
#include <vulkan/vulkan_core.h>
#include <stdint.h>
#include <stddef.h>

struct ReadyNativeOutput {
    uint32_t mode; // 0 = window framebuffer, 1 = owner display, 2 = PyroWave
    void *context;
    bool (*start)(void *, VkInstance, VkPhysicalDevice, VkDevice,
                  PFN_vkGetInstanceProcAddr, PFN_vkGetDeviceProcAddr, VkQueue, uint32_t,
                  const char *const *extensions, uint32_t count);
    bool (*frame)(void *, VkImage, VkImageLayout, uint32_t, uint32_t, const void **, size_t *);
    void (*stop)(void *);
    // The same encode as frame in two parts, for PyroWave only. submit runs under
    // the queue lock, records and submits on a free slot and names it. collect runs
    // on any other single thread, in submission order, and waits for that slot: with
    // a null bytes that is all, otherwise it also answers the packet, valid until
    // the next collect, and the encode's GPU time (0 when unknown). The slot is
    // free again once bytes were asked for, or after any failure.
    bool (*submit)(void *, VkImage, VkImageLayout, uint32_t w, uint32_t h, uint32_t *slot);
    bool (*collect)(void *, uint32_t slot, const void **bytes, size_t *size, uint64_t *gpuNS);
};

struct ReadyNativeDisplay;
struct ReadyNativeWave;
struct ReadyOutputContext {
    void *library, *client;
    uint32_t mode;
    ReadyNativeDisplay *display = nullptr;
    ReadyNativeWave *wave = nullptr;
};

ReadyNativeOutput ready_native_output(ReadyOutputContext *context);

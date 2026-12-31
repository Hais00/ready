// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "ReadyVulkanPresentPyroWave.h"

// Native-only. The Linux guest cannot name a layer or a native queue.
struct ReadyLinuxStreamAPI {
    decltype(&ready_pyrowave_prepare_device) prepare;
    decltype(&ready_pyrowave_restore_device) restore;
    decltype(&ready_pyrowave_release_features) release;
    void *(*create)(const ReadyPyroWaveNative *, void *layer, uint32_t refresh, bool compressed);
    void (*configure)(void *, uint32_t mbps, uint32_t chroma);
    VkResult (*present)(void *, VkImage, VkFormat, VkExtent2D);
    void (*destroy)(void *);
};
extern "C" __attribute__((visibility("default"))) const ReadyLinuxStreamAPI *ready_linux_stream_api_v1();

// Optional host-only entry for the pre-encode mailbox. The original v1
// table and Linux guest message layout remain unchanged.
class ReadyLinuxImageRead;
extern "C" __attribute__((visibility("default"))) VkResult ready_linux_stream_mark_v1(void *);
extern "C" __attribute__((visibility("default"))) VkResult ready_linux_stream_selected_v1(
    void *, VkImage, VkFormat, VkExtent2D, uint64_t entered, ReadyLinuxImageRead *, bool deferWhenBusy);
// Optional: the mode Ready uses for the next frames (ReadyAutoPresent.h). Only automatic
// presentation follows it; a mode chosen in the settings stays as it is.
extern "C" __attribute__((visibility("default"))) void ready_linux_stream_mode_v1(void *, VkPresentModeKHR);

extern "C" __attribute__((visibility("default"))) void ready_linux_gpu_clock_v1(
    void *title, VkInstance instance, VkPhysicalDevice physical, VkDevice device, uint32_t family, VkQueue queue,
    PFN_vkGetInstanceProcAddr gipa, PFN_vkGetDeviceProcAddr gdpa);

// Native, per-title counters. The paths never enter guest memory or the
// launch request. A previous display module can continue using stream v1.
#include "ReadyNativePresentLayers.h"
#include "ReadyKmsSwapchain.h"
struct ReadyLinuxStatsAPI {
    void *(*begin)(void *stream, const char *path, uint32_t refreshMilliHz);
    void (*accepted)(void *, VkExtent2D);
    void (*end)(void *);
    decltype(&ready_native_present_layers_create) createLayers;
    decltype(&ready_native_present_layers_destroy) destroyLayers;
    decltype(&ready_native_present_layers_paint) paint;
    void (*observe)(void *, ReadyKmsSwapchain *);
    // The monitor of another owner (ReadyPortPresent.h): as accepted(), and a flip.
    void (*presented)(void *, VkExtent2D game, VkExtent2D monitor, uint32_t refreshMilliHz);
    void (*flipped)(void *, uint64_t presented, uint64_t flip);
};
extern "C" __attribute__((visibility("default"))) const ReadyLinuxStatsAPI *ready_linux_stats_api_v1();

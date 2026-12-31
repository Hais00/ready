// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "ReadyTelemetry.h"
#include <vulkan/vulkan.h>

#ifdef __cplusplus
extern "C" {
#endif
typedef struct ReadyGPUFrameClock ReadyGPUFrameClock;
void ready_gpu_frame_mark(ReadyGPUFrameClock **clock, ReadyTelemetryShared *mapping,
    VkInstance instance, VkPhysicalDevice physical, VkDevice device, uint32_t family, VkQueue queue,
    PFN_vkGetInstanceProcAddr gipa, PFN_vkGetDeviceProcAddr gdpa);
void ready_gpu_frame_destroy(ReadyGPUFrameClock *clock);
#ifdef __cplusplus
}
#endif

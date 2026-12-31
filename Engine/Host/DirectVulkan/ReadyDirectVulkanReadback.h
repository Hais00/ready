// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
#ifndef READY_DIRECT_VULKAN_READBACK_H
#define READY_DIRECT_VULKAN_READBACK_H

#include "ReadyDirectVulkan.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ReadyDirectVulkanReadback ReadyDirectVulkanReadback;

typedef struct {
    uint32_t expected_word;
    uint32_t observed_word;
    uint32_t bytes_verified;
} ReadyDirectVulkanReadbackReport;

/* Submit a short fill/copy on the binding's selected physical device.
 * The caller initializes *readback to NULL. Success owns one pending
 * submission and requires finish before closing the binding or its ICD. */
VkResult ready_direct_vulkan_readback_start(const ReadyDirectVulkanBinding *binding,
                                            ReadyDirectVulkanReadback **readback);

/* Wait at most one second per call, then verify every copied word. Timeout
 * and wait errors other than VK_ERROR_DEVICE_LOST keep *readback alive.
 * Call again to drain it before destroying the instance or unloading its ICD.
 * A completed operation or device loss frees it and sets *readback to NULL.
 * Reports are cleared each call, and only verification returns VK_SUCCESS. */
VkResult ready_direct_vulkan_readback_finish(ReadyDirectVulkanReadback **readback,
                                             uint64_t timeout_ns, ReadyDirectVulkanReadbackReport *report);

#ifdef __cplusplus
}
#endif

#endif

// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <stdlib.h>
#include <vulkan/vulkan.h>

// A CPU store through an external card's BAR crosses PCIe, even for small
// unaligned writes. When coherent system memory exists, steer CPU access
// there in both Wine backends.
static inline unsigned ready_vulkan_filter_bar(VkPhysicalDeviceMemoryProperties *properties)
{
    const VkMemoryPropertyFlags coherent = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    unsigned host = 0, hidden = 0;
    for (uint32_t i = 0; i < properties->memoryTypeCount; ++i) {
        VkMemoryPropertyFlags flags = properties->memoryTypes[i].propertyFlags;
        if (!(flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) && (flags & coherent) == coherent) ++host;
    }
    if (!host) return 0;
    for (uint32_t i = 0; i < properties->memoryTypeCount; ++i) {
        VkMemoryPropertyFlags *flags = &properties->memoryTypes[i].propertyFlags;
        if ((*flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) && (*flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) {
            *flags &= ~(VkMemoryPropertyFlags)(coherent | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
            ++hidden;
        }
    }
    return hidden;
}

// Only the application's view has a diagnostic override. The codec writes
// unaligned uniforms and must use system memory on discrete devices.
static inline unsigned ready_vulkan_hide_bar(VkPhysicalDeviceMemoryProperties *properties)
{
    const char *setting = getenv("READY_HIDE_BAR_MEMORY");
    if (setting && setting[0] == '0') return 0;
    return ready_vulkan_filter_bar(properties);
}

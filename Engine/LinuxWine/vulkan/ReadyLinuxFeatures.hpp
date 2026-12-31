// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <vulkan/vulkan.h>
#include <algorithm>
#include <cstring>
#include <vector>

// Configured before Qt adopts the device. Only the optional Vulkan 1.3
// guest profile requests these features. Its chain is also the upper bound
// for feature queries and device creation in the guest.
struct ReadyLinuxFeatures {
    VkPhysicalDeviceMapMemoryPlacedFeaturesEXT placement{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAP_MEMORY_PLACED_FEATURES_EXT};
    VkPhysicalDeviceFeatures2 features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    VkPhysicalDeviceVulkan11Features v11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
    VkPhysicalDeviceVulkan12Features v12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    VkPhysicalDeviceVulkan13Features v13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDeviceRobustness2FeaturesEXT robustness{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT};
    VkPhysicalDeviceDepthClipEnableFeaturesEXT depthClip{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_ENABLE_FEATURES_EXT};
    VkPhysicalDeviceMaintenance5FeaturesKHR maintenance5{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES_KHR};
    VkPhysicalDeviceMaintenance6FeaturesKHR maintenance6{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_6_FEATURES_KHR};
    VkPhysicalDeviceTransformFeedbackFeaturesEXT transform{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_FEATURES_EXT};
    VkPhysicalDeviceVertexAttributeDivisorFeaturesEXT divisors{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_EXT};
    VkPhysicalDeviceDescriptorHeapFeaturesEXT heap{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_HEAP_FEATURES_EXT};
    VkPhysicalDeviceShaderUntypedPointersFeaturesKHR untyped{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_UNTYPED_POINTERS_FEATURES_KHR};
    // Direct3D binds with memory instead of calls, and vkd3d-proton and DXVK can keep that
    // memory on the card. Set before prepare(), and only where each device of the guest is a
    // native one: NVIDIA's driver still writes to the heap of a device that the guest closed.
    bool heaps = false;
    // Shaders that DXVK and vkd3d-proton compile when a game loads them, and only link when it
    // draws. Without them the whole pipeline is compiled in the middle of a picture.
    VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT library{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT};
    bool libraries = false; // set before prepare(). After it, whether the card has them
    std::vector<VkExtensionProperties> extensions;
    std::vector<const char *> deviceNames;

    template<typename T> void link(T &entry) {
        entry.pNext = features.pNext;
        features.pNext = &entry;
    }

    bool supports(const char *name) const {
        return std::any_of(extensions.begin(), extensions.end(),
                           [name](const auto &entry) { return !std::strcmp(entry.extensionName, name); });
    }

    VkResult prepare(VkPhysicalDevice physical, PFN_vkEnumerateDeviceExtensionProperties enumerate,
                     PFN_vkGetPhysicalDeviceFeatures2 query, VkDeviceCreateInfo &device) {
        uint32_t count = 0;
        if (auto result = enumerate(physical, nullptr, &count, nullptr)) return result;
        std::vector<VkExtensionProperties> available(count);
        if (auto result = enumerate(physical, nullptr, &count, available.data())) return result;
        deviceNames.clear();
        if (device.enabledExtensionCount)
            deviceNames.assign(device.ppEnabledExtensionNames, device.ppEnabledExtensionNames + device.enabledExtensionCount);
        const auto find = [&](const char *name) {
            return std::find_if(available.begin(), available.end(),
                [name](const auto &item) { return !std::strcmp(name, item.extensionName); });
        };
        const auto has = [&](const char *name) { return find(name) != available.end(); };
        auto enable = [&](const char *name) {
            const auto it = find(name);
            if (it == available.end()) return false;
            extensions.push_back(*it);
            deviceNames.push_back(name);
            return true;
        };
        link(v11);
        link(v12);
        link(v13);
        if (enable(VK_EXT_ROBUSTNESS_2_EXTENSION_NAME)) link(robustness);
        if (enable(VK_EXT_DEPTH_CLIP_ENABLE_EXTENSION_NAME)) link(depthClip);
        if (enable(VK_KHR_MAINTENANCE_5_EXTENSION_NAME)) link(maintenance5);
        if (enable(VK_KHR_MAINTENANCE_6_EXTENSION_NAME)) link(maintenance6);
        if (enable(VK_EXT_TRANSFORM_FEEDBACK_EXTENSION_NAME)) link(transform);
        if (enable(VK_EXT_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME)) link(divisors);
        if (heaps && enable(VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME)) link(heap);
        if (heaps && enable(VK_KHR_SHADER_UNTYPED_POINTERS_EXTENSION_NAME)) link(untyped);
        libraries = libraries && has(VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME) && enable(VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME) &&
            enable(VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME);
        if (libraries) link(library);
        enable(VK_KHR_LOAD_STORE_OP_NONE_EXTENSION_NAME);
        enable(VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME);
        // Wine reserves the low pages in Linux. Only the guest library places
        // its shadow there, so neither name nor feature enters the native chain.
        extensions.push_back({VK_KHR_MAP_MEMORY_2_EXTENSION_NAME, VK_KHR_MAP_MEMORY_2_SPEC_VERSION});
        extensions.push_back({VK_EXT_MAP_MEMORY_PLACED_EXTENSION_NAME, VK_EXT_MAP_MEMORY_PLACED_SPEC_VERSION});
        placement.memoryMapPlaced = placement.memoryUnmapReserve = VK_TRUE;
        query(physical, &features);
        // The Ready queue does not implement sparse binds or protected work.
        auto &f = features.features;
        f.sparseBinding = f.sparseResidencyBuffer = f.sparseResidencyImage2D = f.sparseResidencyImage3D = VK_FALSE;
        f.sparseResidency2Samples = f.sparseResidency4Samples = f.sparseResidency8Samples = VK_FALSE;
        f.sparseResidency16Samples = f.sparseResidencyAliased = f.shaderResourceResidency = VK_FALSE;
        v11.protectedMemory = VK_FALSE;
        v12.bufferDeviceAddressCaptureReplay = v12.bufferDeviceAddressMultiDevice = VK_FALSE;
        heap.descriptorHeapCaptureReplay = VK_FALSE;
        device.pNext = &features;
        device.enabledExtensionCount = uint32_t(deviceNames.size());
        device.ppEnabledExtensionNames = deviceNames.data();
        return VK_SUCCESS;
    }
};

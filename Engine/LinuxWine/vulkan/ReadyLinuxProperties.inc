// SPDX-License-Identifier: GPL-3.0-only
#include "../../Host/DirectVulkan/ReadyVulkanMemory.h"

// Guest feature queries see only the features enabled on the shared device.
// The only pointer in each supported result structure is its pNext link.
namespace {
template<typename T>
T *outputRecord(Arguments &args, uint64_t address, VkStructureType expected)
{
    T *entry = args.copy<T>(address);
    VALID(entry->sType == expected);
    return entry;
}

struct OutputChain {
    struct Link {
        uint64_t address;
        VkBaseOutStructure *storage;
        VkBaseOutStructure *original;
        size_t bytes;
    };
    std::vector<Link> links;
    VkBaseOutStructure *head{};

    template<typename T>
    void add(Arguments &args, uint64_t address, VkStructureType type) {
        auto *entry = reinterpret_cast<VkBaseOutStructure *>(args.copy<T>(address));
        VALID(entry->sType == type);
        links.push_back({address, entry, entry->pNext, sizeof(T)});
        entry->pNext = head;
        head = entry;
    }

    void collect(Arguments &args, void *chain) {
        size_t depth = 0;
        for (auto *next = static_cast<VkBaseOutStructure *>(chain); next;) {
            VALID(++depth <= 64);
            const auto *header = args.copy(next);
            const uint64_t address = uintptr_t(next);
            switch (header->sType) {
#define LINK(type, name) case VK_STRUCTURE_TYPE_##name: add<Vk##type>(args, address, header->sType); break
            LINK(PhysicalDeviceVulkan11Properties, PHYSICAL_DEVICE_VULKAN_1_1_PROPERTIES);
            LINK(PhysicalDeviceVulkan12Properties, PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES);
            LINK(PhysicalDeviceVulkan13Properties, PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES);
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAP_MEMORY_PLACED_PROPERTIES_EXT: {
                // Answer for the guest address space, independently of the ICD.
                auto *entry = outputRecord<VkPhysicalDeviceMapMemoryPlacedPropertiesEXT>(args, address, header->sType);
                entry->minPlacedMemoryMapAlignment = 4096;
                links.push_back({address, reinterpret_cast<VkBaseOutStructure *>(entry), header->pNext, sizeof(*entry)});
                break;
            }
            LINK(PhysicalDeviceIDProperties, PHYSICAL_DEVICE_ID_PROPERTIES);
            LINK(PhysicalDeviceDriverProperties, PHYSICAL_DEVICE_DRIVER_PROPERTIES);
            LINK(PhysicalDeviceSubgroupProperties, PHYSICAL_DEVICE_SUBGROUP_PROPERTIES);
            LINK(PhysicalDeviceSubgroupSizeControlProperties, PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_PROPERTIES);
            LINK(PhysicalDeviceDescriptorIndexingProperties, PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_PROPERTIES);
            LINK(PhysicalDeviceRobustness2PropertiesEXT, PHYSICAL_DEVICE_ROBUSTNESS_2_PROPERTIES_EXT);
            LINK(PhysicalDevicePushDescriptorPropertiesKHR, PHYSICAL_DEVICE_PUSH_DESCRIPTOR_PROPERTIES_KHR);
            LINK(PhysicalDeviceMaintenance3Properties, PHYSICAL_DEVICE_MAINTENANCE_3_PROPERTIES);
            LINK(PhysicalDeviceMaintenance4Properties, PHYSICAL_DEVICE_MAINTENANCE_4_PROPERTIES);
            LINK(PhysicalDeviceMaintenance5PropertiesKHR, PHYSICAL_DEVICE_MAINTENANCE_5_PROPERTIES_KHR);
            LINK(PhysicalDeviceMaintenance6PropertiesKHR, PHYSICAL_DEVICE_MAINTENANCE_6_PROPERTIES_KHR);
            LINK(PhysicalDeviceTransformFeedbackPropertiesEXT, PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_PROPERTIES_EXT);
            LINK(PhysicalDeviceVertexAttributeDivisorPropertiesEXT, PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_PROPERTIES_EXT);
            LINK(PhysicalDeviceDescriptorHeapPropertiesEXT, PHYSICAL_DEVICE_DESCRIPTOR_HEAP_PROPERTIES_EXT);
            LINK(PhysicalDeviceGraphicsPipelineLibraryPropertiesEXT, PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_PROPERTIES_EXT);
            LINK(PhysicalDeviceFloatControlsProperties, PHYSICAL_DEVICE_FLOAT_CONTROLS_PROPERTIES);
            LINK(PhysicalDeviceTimelineSemaphoreProperties, PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_PROPERTIES);
            LINK(PhysicalDeviceDepthStencilResolveProperties, PHYSICAL_DEVICE_DEPTH_STENCIL_RESOLVE_PROPERTIES);
            LINK(PhysicalDeviceMultiviewProperties, PHYSICAL_DEVICE_MULTIVIEW_PROPERTIES);
            LINK(PhysicalDevicePointClippingProperties, PHYSICAL_DEVICE_POINT_CLIPPING_PROPERTIES);
            LINK(PhysicalDeviceSamplerFilterMinmaxProperties, PHYSICAL_DEVICE_SAMPLER_FILTER_MINMAX_PROPERTIES);
            LINK(PhysicalDeviceTexelBufferAlignmentProperties, PHYSICAL_DEVICE_TEXEL_BUFFER_ALIGNMENT_PROPERTIES);
            LINK(FormatProperties3, FORMAT_PROPERTIES_3);
            LINK(MemoryDedicatedRequirements, MEMORY_DEDICATED_REQUIREMENTS);
            LINK(DescriptorSetVariableDescriptorCountLayoutSupport, DESCRIPTOR_SET_VARIABLE_DESCRIPTOR_COUNT_LAYOUT_SUPPORT);
            LINK(SamplerYcbcrConversionImageFormatProperties, SAMPLER_YCBCR_CONVERSION_IMAGE_FORMAT_PROPERTIES);
            LINK(FilterCubicImageViewImageFormatPropertiesEXT, FILTER_CUBIC_IMAGE_VIEW_IMAGE_FORMAT_PROPERTIES_EXT);
#undef LINK
            default:
                // Skip unknown output extensions without ever passing them
                // or their embedded pointers to the native implementation.
                break;
            }
            next = header->pNext;
        }
    }

    void store(Arguments &args) {
        for (auto &entry : links) {
            entry.storage->pNext = entry.original;
            VALID(!args.write(entry.address, entry.storage, entry.bytes));
        }
    }
};

template<typename T, typename F>
VkResult queryOutput(Arguments &args, uint64_t address, VkStructureType kind, F fn)
{
    T *out = outputRecord<T>(args, address, kind);
    auto *next = out->pNext;
    OutputChain chain;
    chain.collect(args, next);
    out->pNext = chain.head;
    const auto result = fn(out);
    if (result == VK_SUCCESS) {
        out->pNext = next;
        chain.store(args);
        args.put(address, *out);
    }
    return result;
}
}

void ReadyLinuxVulkan::State::features(Arguments &args, uint64_t record, bool validate)
{
    const ReadyLinuxFeatures empty{};
    const auto &active = profile ? *profile : empty;
    unsigned depth = 0;
    while (record) {
        VALID(++depth <= 64);
        auto *header = args.copy<VkBaseOutStructure>(record);
        auto visit = [&](const auto &feature, const auto &lastMember) {
            // Vulkan feature payloads are VkBool32 arrays. The final ABI
            // padding may contain arbitrary bytes in both guest and host.
            constexpr size_t offset = sizeof(VkBaseOutStructure);
            const auto *allowed = reinterpret_cast<const unsigned char *>(&feature) + offset;
            const auto *end = reinterpret_cast<const unsigned char *>(&lastMember) + sizeof(lastMember);
            const size_t bytes = size_t(end - allowed);
            VALID(record <= UINT64_MAX - offset);
            if (!validate) {
                VALID(!args.write(record + offset, allowed, bytes));
                return;
            }
            auto *requested = args.copy<unsigned char>(record + offset, bytes);
            for (size_t i = 0; i < bytes; i += sizeof(VkBool32)) {
                uint32_t want = 0, have = 0;
                std::memcpy(&want, requested + i, sizeof(want));
                std::memcpy(&have, allowed + i, sizeof(have));
                if (want && !have) {
                    std::fprintf(stderr, "READY_LINUX_VK feature-mismatch type=%u member=%zu\n",
                                 unsigned(header->sType), i / sizeof(VkBool32));
                    throw Invalid{VK_ERROR_FEATURE_NOT_PRESENT, __LINE__};
                }
            }
        };
        switch (header->sType) {
#define FEATURE(tag, field, last) case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_##tag: visit(active.field, active.field.last); break
        FEATURE(FEATURES_2, features, features);
        FEATURE(VULKAN_1_1_FEATURES, v11, shaderDrawParameters);
        FEATURE(VULKAN_1_2_FEATURES, v12, subgroupBroadcastDynamicId);
        FEATURE(VULKAN_1_3_FEATURES, v13, maintenance4);
        FEATURE(ROBUSTNESS_2_FEATURES_EXT, robustness, nullDescriptor);
        FEATURE(DEPTH_CLIP_ENABLE_FEATURES_EXT, depthClip, depthClipEnable);
        FEATURE(MAINTENANCE_5_FEATURES_KHR, maintenance5, maintenance5);
        FEATURE(MAINTENANCE_6_FEATURES_KHR, maintenance6, maintenance6);
        FEATURE(TRANSFORM_FEEDBACK_FEATURES_EXT, transform, geometryStreams);
        FEATURE(VERTEX_ATTRIBUTE_DIVISOR_FEATURES_EXT, divisors, vertexAttributeInstanceRateZeroDivisor);
        FEATURE(DESCRIPTOR_HEAP_FEATURES_EXT, heap, descriptorHeapCaptureReplay);
        FEATURE(SHADER_UNTYPED_POINTERS_FEATURES_KHR, untyped, shaderUntypedPointers);
        FEATURE(GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT, library, graphicsPipelineLibrary);
        FEATURE(MAP_MEMORY_PLACED_FEATURES_EXT, placement, memoryUnmapReserve);
#undef FEATURE
        default:
            if (validate) std::fprintf(stderr, "READY_LINUX_VK feature-chain type=%u\n", unsigned(header->sType));
            SUPPORTED(!validate);
            break;
        }
        record = uintptr_t(header->pNext);
    }
}

void ReadyLinuxVulkan::State::modifiers(Arguments &args, VkFormat format, uint64_t record)
{
    unsigned depth = 0;
    for (auto next = uintptr_t(args.structure<VkFormatProperties2>(record, VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2)->pNext); next;) {
        VALID(++depth <= 64);
        const auto *base = args.copy<VkBaseInStructure>(next);
        if (base->sType == VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT) {
            auto *list = args.copy<VkDrmFormatModifierPropertiesListEXT>(next);
            std::vector<VkDrmFormatModifierPropertiesEXT> all;
            if (tiled && planesOf(format) == 1) {
                VkDrmFormatModifierPropertiesListEXT offered{VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT};
                VkFormatProperties2 properties{VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, &offered};
                INSTANCE(vkGetPhysicalDeviceFormatProperties2)(physical, format, &properties);
                all.resize(offered.drmFormatModifierCount);
                offered.pDrmFormatModifierProperties = all.data();
                INSTANCE(vkGetPhysicalDeviceFormatProperties2)(physical, format, &properties);
                all.resize(offered.drmFormatModifierCount);
                // A picture is one piece of memory with one layout.
                all.erase(std::remove_if(all.begin(), all.end(), [](const auto &one) { return one.drmFormatModifierPlaneCount != 1; }), all.end());
            } else if (planesOf(format)) {
                VkFormatProperties properties{};
                INSTANCE(vkGetPhysicalDeviceFormatProperties)(physical, format, &properties);
                all.push_back({0, planesOf(format), properties.linearTilingFeatures});
            }
            const auto total = uint32_t(all.size());
            const auto count = list->pDrmFormatModifierProperties ? std::min(total, list->drmFormatModifierCount) : total;
            if (list->pDrmFormatModifierProperties)
                for (uint32_t i = 0; i < count; ++i)
                    args.put(uintptr_t(list->pDrmFormatModifierProperties) + i * sizeof all[i], all[i]);
            list->drmFormatModifierCount = count;
            args.put(next, *list);
        }
        next = uintptr_t(base->pNext);
    }
}

VkResult ReadyLinuxVulkan::State::properties(Arguments &args, uint32_t op)
{
    const auto *a = args.a;
    if (op == RVK_GetDeviceQueue2) {
        VALID(deviceID && a[0] == deviceID);
        auto *info = args.infos<VkDeviceQueueInfo2>(a[1], VK_STRUCTURE_TYPE_DEVICE_QUEUE_INFO_2);
        SUPPORTED(!info->queueIndex && !info->flags);
        args.put(a[2], guestQueue(info->queueFamilyIndex));
        return VK_SUCCESS;
    }
    if (op == RVK_EnumeratePhysicalDeviceGroups) {
        VALID(instances.count(a[0]));
        if (a[2]) {
            if (!*args.copy<uint32_t>(a[1])) return VK_INCOMPLETE;
            auto *out = args.infos<VkPhysicalDeviceGroupProperties>(a[2], VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GROUP_PROPERTIES);
            out->physicalDeviceCount = 1;
            out->physicalDevices[0] = reinterpret_cast<VkPhysicalDevice>(instances.at(a[0]).card);
            out->subsetAllocation = VK_FALSE;
            args.put(a[2], *out);
        }
        args.put(a[1], uint32_t(1));
        return VK_SUCCESS;
    }
    ask(a[0]);
    switch (op) {
    case RVK_GetPhysicalDeviceFeatures2:
        features(args, a[1], false);
        return VK_SUCCESS;
    case RVK_GetPhysicalDeviceProperties2:
        return queryOutput<VkPhysicalDeviceProperties2>(args, a[1], VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
            [&](auto *out) {
                INSTANCE(vkGetPhysicalDeviceProperties2)(physical, out);
                if (profile) out->properties.apiVersion = std::min(out->properties.apiVersion, uint32_t(VK_API_VERSION_1_3));
                return VK_SUCCESS;
            });
    case RVK_GetPhysicalDeviceMemoryProperties2:
        return queryOutput<VkPhysicalDeviceMemoryProperties2>(args, a[1], VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2,
            [&](auto *out) {
                INSTANCE(vkGetPhysicalDeviceMemoryProperties2)(physical, out);
                // Keep budget data from the driver, and the same memory types
                // as the legacy query on the per-process game device.
                if (open) ready_vulkan_hide_bar(&out->memoryProperties);
                return VK_SUCCESS;
            });
    case RVK_GetPhysicalDeviceQueueFamilyProperties2:
    {
        const auto own = guestFamilies();
        auto count = uint32_t(own.size());
        if (a[2]) {
            count = std::min(count, *args.copy<uint32_t>(a[1]));
            for (uint32_t i = 0; i < count; ++i) {
                const auto address = a[2] + i * sizeof(VkQueueFamilyProperties2);
                auto *out = outputRecord<VkQueueFamilyProperties2>(args, address, VK_STRUCTURE_TYPE_QUEUE_FAMILY_PROPERTIES_2);
                out->queueFamilyProperties = own[i];
                args.put(address, *out);
            }
        }
        args.put(a[1], count);
        return VK_SUCCESS;
    }
    case RVK_GetPhysicalDeviceFormatProperties2:
        if (find) modifiers(args, VkFormat(a[1]), a[2]);
        return queryOutput<VkFormatProperties2>(args, a[2], VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2,
            [&](auto *out) { INSTANCE(vkGetPhysicalDeviceFormatProperties2)(physical, VkFormat(a[1]), out); return VK_SUCCESS; });
    case RVK_GetPhysicalDeviceImageFormatProperties2: {
        auto *info = args.copy<VkPhysicalDeviceImageFormatInfo2>(a[1]);
        VALID(info->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2);
        bool external = false, known = true, linear = true;
        unsigned depth = 0;
        const void *chain = nullptr;
        for (auto next = uintptr_t(info->pNext); next && known;) {
            VALID(++depth <= 64);
            const auto *base = args.copy<VkBaseInStructure>(next);
            if (base->sType == VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO) {
                auto *list = args.copy<VkImageFormatListCreateInfo>(next);
                list->pViewFormats = args.copy(list->pViewFormats, list->viewFormatCount);
                list->pNext = chain;
                chain = list;
            } else if (find && base->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO) {
                external = args.copy<VkPhysicalDeviceExternalImageFormatInfo>(next)->handleType == VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
                known = external;
            } else if (find && base->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT) {
                auto *drm = args.copy<VkPhysicalDeviceImageDrmFormatModifierInfoEXT>(next);
                if (drm->drmFormatModifier) {
                    known = tiled && planesOf(info->format) == 1 && drm->sharingMode == VK_SHARING_MODE_EXCLUSIVE;
                    drm->queueFamilyIndexCount = 0;
                    drm->pQueueFamilyIndices = nullptr;
                    drm->pNext = chain;
                    chain = drm;
                    linear = false;
                }
            } else if (base->sType != VkStructureType(0)) known = false; // ANGLE leaves an empty one here
            next = uintptr_t(base->pNext);
        }
        if (!known || (external && !planesOf(info->format))) return VK_ERROR_FORMAT_NOT_SUPPORTED;
        info->pNext = chain;
        if (find && linear && info->tiling == VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT) info->tiling = VK_IMAGE_TILING_LINEAR;
        const auto result = queryOutput<VkImageFormatProperties2>(args, a[2], VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2,
            [&](auto *out) { return INSTANCE(vkGetPhysicalDeviceImageFormatProperties2)(physical, info, out); });
        if (result == VK_SUCCESS && external) {
            // The driver was asked about an ordinary image, without this
            // structure: only the owner of the pictures can answer.
            for (auto next = args.copy<VkImageFormatProperties2>(a[2])->pNext; next;) {
                const auto address = uintptr_t(next);
                const auto *base = args.copy<VkBaseInStructure>(address);
                if (base->sType == VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES) {
                    auto *properties = args.copy<VkExternalImageFormatProperties>(address);
                    properties->externalMemoryProperties = {VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT, 0,
                                                            VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
                    args.put(address, *properties);
                }
                next = const_cast<VkBaseInStructure *>(base->pNext);
            }
        }
        return result;
    }
    default: return VK_ERROR_EXTENSION_NOT_PRESENT;
    }
}

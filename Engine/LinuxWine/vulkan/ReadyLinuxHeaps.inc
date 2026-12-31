// SPDX-License-Identifier: GPL-3.0-only
// VK_EXT_descriptor_heap. The heaps are ordinary memory of the guest, which
// shaders read by address: once a descriptor is written, neither copying it
// nor using it passes through here. The driver never gets a guest pointer.
// It writes into private storage, and exactly the bytes of the descriptor go
// to the guest, which can keep data of its own right behind them.

VkImageViewCreateInfo *ReadyLinuxVulkan::State::viewInfo(Arguments &args, uint64_t address)
{
    auto *info = args.structure<VkImageViewCreateInfo>(address, VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO);
    info->pNext = args.inputChain(info->pNext, [&](VkStructureType type, uint64_t input) -> void * {
        if (type == VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO) return args.copy<VkImageViewUsageCreateInfo>(input);
        if (type == VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_INFO) {
            auto *conversion = args.copy<VkSamplerYcbcrConversionInfo>(input);
            conversion->conversion = translate(conversion->conversion);
            return conversion;
        }
        return nullptr;
    });
    info->image = native<VkImage>(uintptr_t(info->image));
    return info;
}

VkSamplerCreateInfo *ReadyLinuxVulkan::State::samplerInfos(Arguments &args, uint64_t address, uint32_t count)
{
    auto *infos = args.copy<VkSamplerCreateInfo>(address, count);
    for (uint32_t i = 0; i < count; ++i) {
        VALID(infos[i].sType == VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO);
        infos[i].pNext = args.inputChain(infos[i].pNext, [&](VkStructureType type, uint64_t input) -> void * {
            if (type == VK_STRUCTURE_TYPE_SAMPLER_REDUCTION_MODE_CREATE_INFO)
                return args.copy<VkSamplerReductionModeCreateInfo>(input);
            if (type == VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_INFO) {
                auto *conversion = args.copy<VkSamplerYcbcrConversionInfo>(input);
                conversion->conversion = translate(conversion->conversion);
                return conversion;
            }
            return nullptr;
        });
    }
    return infos;
}

const VkShaderDescriptorSetAndBindingMappingInfoEXT *ReadyLinuxVulkan::State::mappings(Arguments &args, uint64_t address)
{
    SUPPORTED(profile && profile->heap.descriptorHeap);
    auto *info = args.copy<VkShaderDescriptorSetAndBindingMappingInfoEXT>(address);
    VALID(info->mappingCount <= 65536);
    auto *list = args.infos<VkDescriptorSetAndBindingMappingEXT>(uintptr_t(info->pMappings),
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_AND_BINDING_MAPPING_EXT, info->mappingCount);
    const auto embedded = [&](const VkSamplerCreateInfo *&sampler) {
        if (sampler) sampler = samplerInfos(args, uintptr_t(sampler), 1);
    };
    for (uint32_t i = 0; i < info->mappingCount; ++i) {
        auto &data = list[i].sourceData;
        switch (list[i].source) {
        case VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_CONSTANT_OFFSET_EXT: embedded(data.constantOffset.pEmbeddedSampler); break;
        case VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_PUSH_INDEX_EXT: embedded(data.pushIndex.pEmbeddedSampler); break;
        case VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_INDIRECT_INDEX_EXT: embedded(data.indirectIndex.pEmbeddedSampler); break;
        case VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_INDIRECT_INDEX_ARRAY_EXT: embedded(data.indirectIndexArray.pEmbeddedSampler); break;
        case VK_DESCRIPTOR_MAPPING_SOURCE_RESOURCE_HEAP_DATA_EXT:
        case VK_DESCRIPTOR_MAPPING_SOURCE_PUSH_DATA_EXT:
        case VK_DESCRIPTOR_MAPPING_SOURCE_PUSH_ADDRESS_EXT:
        case VK_DESCRIPTOR_MAPPING_SOURCE_INDIRECT_ADDRESS_EXT: break;
        default: SUPPORTED(false); // shader records belong to ray tracing
        }
    }
    info->pMappings = list;
    return info;
}

VkPipelineLayout ReadyLinuxVulkan::State::pipelineLayout(VkPipelineLayout id, VkPipelineCreateFlags2 flags)
{
    if (!(flags & VK_PIPELINE_CREATE_2_DESCRIPTOR_HEAP_BIT_EXT)) return native<VkPipelineLayout>(uintptr_t(id));
    SUPPORTED(profile && profile->heap.descriptorHeap);
    return translate(id);
}

size_t ReadyLinuxVulkan::State::heapDescriptorBytes(VkDescriptorType type)
{
    switch (type) {
    case VK_DESCRIPTOR_TYPE_SAMPLER:
    case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
    case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
    case VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT:
    case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
    case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
    case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
    case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER: break;
    default: SUPPORTED(false);
    }
    auto &bytes = descriptorSizes[type];
    if (!bytes) bytes = INSTANCE(vkGetPhysicalDeviceDescriptorSizeEXT)(physical, type);
    VALID(bytes && bytes <= 4096);
    return bytes;
}

VkResult ReadyLinuxVulkan::State::heaps(Arguments &args, uint32_t op)
{
    auto *a = args.a;
    if (op == RVK_GetPhysicalDeviceDescriptorSizeEXT) ask(a[0]);
    SUPPORTED(profile && profile->heap.descriptorHeap);
    if (op == RVK_GetPhysicalDeviceDescriptorSizeEXT) {
        a[0] = heapDescriptorBytes(VkDescriptorType(a[1]));
        return VK_SUCCESS;
    }
    VALID(deviceID);
    if (op == RVK_WriteResourceDescriptorsEXT || op == RVK_WriteSamplerDescriptorsEXT) {
        VALID(a[0] == deviceID && a[1] && a[1] <= 65536);
        const auto count = uint32_t(a[1]);
        const auto *targets = args.copy<VkHostAddressRangeEXT>(a[3], count);
        auto *storage = args.temporary<VkHostAddressRangeEXT>(count * sizeof(VkHostAddressRangeEXT));
        const auto reserve = [&](uint32_t i, VkDescriptorType type) {
            const auto bytes = heapDescriptorBytes(type);
            VALID(targets[i].address && targets[i].size >= bytes);
            // Aligned as in a heap, which the guest's own address is.
            const auto start = uintptr_t(args.temporary<uint8_t>(bytes + 63));
            storage[i] = {reinterpret_cast<void *>((start + 63) & ~uintptr_t(63)), bytes};
            std::memset(storage[i].address, 0, bytes);
        };
        VkResult result;
        if (op == RVK_WriteSamplerDescriptorsEXT) {
            const auto *samplers = samplerInfos(args, a[2], count);
            for (uint32_t i = 0; i < count; ++i) reserve(i, VK_DESCRIPTOR_TYPE_SAMPLER);
            result = DEVICE(vkWriteSamplerDescriptorsEXT)(gpu.device, count, samplers, storage);
        } else {
            auto *resources = args.infos<VkResourceDescriptorInfoEXT>(a[2], VK_STRUCTURE_TYPE_RESOURCE_DESCRIPTOR_INFO_EXT, count);
            for (uint32_t i = 0; i < count; ++i) {
                auto &data = resources[i].data;
                switch (resources[i].type) {
                case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
                case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
                case VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT:
                    if (data.pImage) {
                        auto *image = args.infos<VkImageDescriptorInfoEXT>(uintptr_t(data.pImage),
                            VK_STRUCTURE_TYPE_IMAGE_DESCRIPTOR_INFO_EXT);
                        const auto *view = viewInfo(args, uintptr_t(image->pView));
                        // The driver writes one descriptor per plane then, more than its size says.
                        for (auto *next = static_cast<const VkBaseInStructure *>(view->pNext); next; next = next->pNext)
                            SUPPORTED(next->sType != VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_INFO);
                        image->pView = view;
                        image->layout = backingLayout(image->layout);
                        data.pImage = image;
                    }
                    break;
                case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
                case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
                    data.pTexelBuffer = args.optional(data.pTexelBuffer, VK_STRUCTURE_TYPE_TEXEL_BUFFER_DESCRIPTOR_INFO_EXT);
                    break;
                case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
                case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
                    if (data.pAddressRange) data.pAddressRange = args.copy(data.pAddressRange);
                    break;
                default: SUPPORTED(false);
                }
                reserve(i, resources[i].type);
            }
            result = DEVICE(vkWriteResourceDescriptorsEXT)(gpu.device, count, resources, storage);
        }
        if (result == VK_SUCCESS)
            for (uint32_t i = 0; i < count; ++i)
                VALID(!args.write(uintptr_t(targets[i].address), storage[i].address, storage[i].size));
        return result;
    }
    const auto cmd = native<VkCommandBuffer>(a[0]);
    if (op == RVK_CmdPushDataEXT) {
        auto *info = args.infos<VkPushDataInfoEXT>(a[1], VK_STRUCTURE_TYPE_PUSH_DATA_INFO_EXT);
        VALID(info->data.size && info->data.size <= 65536);
        info->data.address = args.copy<uint8_t>(uintptr_t(info->data.address), info->data.size);
        DEVICE(vkCmdPushDataEXT)(cmd, info);
        return VK_SUCCESS;
    }
    const auto *info = args.infos<VkBindHeapInfoEXT>(a[1], VK_STRUCTURE_TYPE_BIND_HEAP_INFO_EXT);
    if (op == RVK_CmdBindResourceHeapEXT) DEVICE(vkCmdBindResourceHeapEXT)(cmd, info);
    else DEVICE(vkCmdBindSamplerHeapEXT)(cmd, info);
    return VK_SUCCESS;
}

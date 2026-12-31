// SPDX-License-Identifier: GPL-3.0-only

namespace {
size_t descriptorBytes(VkDescriptorType type)
{
    switch (type) {
    case VK_DESCRIPTOR_TYPE_SAMPLER:
    case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:
    case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
    case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
    case VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT: return sizeof(VkDescriptorImageInfo);
    case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
    case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER: return sizeof(VkBufferView);
    case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
    case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
    case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC:
    case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC: return sizeof(VkDescriptorBufferInfo);
    case VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK: return 1;
    default: throw Invalid{VK_ERROR_FEATURE_NOT_PRESENT, __LINE__};
    }
}
}

void ReadyLinuxVulkan::State::convertDescriptor(VkDescriptorType type, uint8_t *bytes)
{
    switch (type) {
    case VK_DESCRIPTOR_TYPE_SAMPLER:
    case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:
    case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
    case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
    case VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT: {
        VkDescriptorImageInfo value;
        std::memcpy(&value, bytes, sizeof(value));
        if (type == VK_DESCRIPTOR_TYPE_SAMPLER || type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER)
            value.sampler = translate(value.sampler);
        else value.sampler = VK_NULL_HANDLE;
        value.imageView = type == VK_DESCRIPTOR_TYPE_SAMPLER ? VK_NULL_HANDLE : translate(value.imageView);
        std::memcpy(bytes, &value, sizeof(value));
        break;
    }
    case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
    case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER: {
        VkBufferView value;
        std::memcpy(&value, bytes, sizeof(value));
        value = translate(value);
        std::memcpy(bytes, &value, sizeof(value));
        break;
    }
    case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
    case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
    case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC:
    case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC: {
        VkDescriptorBufferInfo value;
        std::memcpy(&value, bytes, sizeof(value));
        if (value.buffer) {
            const bool uniform = type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER || type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
            value.buffer = uniform ? readBuffer(uintptr_t(value.buffer)) : translate(value.buffer);
        }
        std::memcpy(bytes, &value, sizeof(value));
        break;
    }
    default: SUPPORTED(type == VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK);
    }
}

VkWriteDescriptorSet *ReadyLinuxVulkan::State::writes(Arguments &args, uint64_t addr, uint32_t count, bool push)
{
    auto *writes = args.copy<VkWriteDescriptorSet>(addr, count);
    for (size_t i = 0; i < count; ++i) {
        auto &w = writes[i];
        VALID(w.sType == VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
        w.dstSet = push ? VK_NULL_HANDLE : native<VkDescriptorSet>(uintptr_t(w.dstSet));
        const auto type = w.descriptorType;
        const auto stride = descriptorBytes(type);
        uint8_t *data = nullptr;
        const auto *texel = w.pTexelBufferView;
        const auto *image = w.pImageInfo;
        const auto *buffer = w.pBufferInfo;
        w.pTexelBufferView = nullptr;
        w.pImageInfo = nullptr;
        w.pBufferInfo = nullptr;
        if (type == VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK) {
            auto *block = args.infos<VkWriteDescriptorSetInlineUniformBlock>(uintptr_t(w.pNext),
                VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_INLINE_UNIFORM_BLOCK);
            VALID(block->dataSize == w.descriptorCount);
            block->pData = args.copy<uint8_t>(uintptr_t(block->pData), block->dataSize);
            w.pNext = block;
            continue;
        }
        SUPPORTED(!w.pNext);
        if (type == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER || type == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER) {
            auto *views = args.copy(texel, w.descriptorCount);
            data = reinterpret_cast<uint8_t *>(views);
            w.pTexelBufferView = views;
        } else if (type >= VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER && type <= VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC) {
            auto *infos = args.copy(buffer, w.descriptorCount);
            data = reinterpret_cast<uint8_t *>(infos);
            w.pBufferInfo = infos;
        } else {
            auto *infos = args.copy(image, w.descriptorCount);
            data = reinterpret_cast<uint8_t *>(infos);
            w.pImageInfo = infos;
        }
        for (size_t j = 0; j < w.descriptorCount; ++j) convertDescriptor(type, data + j * stride);
    }
    return writes;
}

VkResult ReadyLinuxVulkan::State::descriptors(Arguments &args, uint32_t op)
{
    auto *a = args.a;
    VALID(a[0] == deviceID);
    VkDevice device = gpu.device;
    switch (op) {
    case RVK_CreateDescriptorSetLayout:
    case RVK_GetDescriptorSetLayoutSupport: {
        auto *info = args.structure<VkDescriptorSetLayoutCreateInfo>(a[1], VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO);
        if (info->pNext) {
            auto *flags = args.infos<VkDescriptorSetLayoutBindingFlagsCreateInfo>(uintptr_t(info->pNext),
                VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO);
            VALID(!flags->bindingCount || flags->bindingCount == info->bindingCount);
            flags->pBindingFlags = args.copy(flags->pBindingFlags, flags->bindingCount);
            info->pNext = flags;
        }
        auto *list = args.copy(info->pBindings, info->bindingCount);
        for (size_t i = 0; i < info->bindingCount; ++i) {
            auto &binding = list[i];
            if (binding.pImmutableSamplers && (binding.descriptorType == VK_DESCRIPTOR_TYPE_SAMPLER ||
                binding.descriptorType == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER))
                binding.pImmutableSamplers = handles(args, binding.pImmutableSamplers, binding.descriptorCount);
            else binding.pImmutableSamplers = nullptr;
        }
        info->pBindings = list;
        if (op == RVK_GetDescriptorSetLayoutSupport)
            return queryOutput<VkDescriptorSetLayoutSupport>(args, a[2], VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_SUPPORT,
                [&](auto *out) { DEVICE(vkGetDescriptorSetLayoutSupport)(device, info, out); return VK_SUCCESS; });
        return create<VkDescriptorSetLayout>(args, a[3], info, DEVICE(vkCreateDescriptorSetLayout));
    }
    case RVK_CreateDescriptorPool: {
        auto *info = args.structure<VkDescriptorPoolCreateInfo>(a[1], VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO);
        if (info->pNext) info->pNext = args.infos<VkDescriptorPoolInlineUniformBlockCreateInfo>(uintptr_t(info->pNext),
            VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_INLINE_UNIFORM_BLOCK_CREATE_INFO);
        info->pPoolSizes = args.copy(info->pPoolSizes, info->poolSizeCount);
        return create<VkDescriptorPool>(args, a[3], info, DEVICE(vkCreateDescriptorPool));
    }
    case RVK_ResetDescriptorPool: {
        auto result = DEVICE(vkResetDescriptorPool)(device, native<VkDescriptorPool>(a[1]), a[2]);
        if (!result) retireChildren(a[1]);
        return result;
    }
    case RVK_AllocateDescriptorSets: {
        // DXVK 3.1.1 retries the same layout on a different pool. Match
        // only consecutive single-set requests on this dispatch thread.
        const auto thread = std::this_thread::get_id();
        auto previous = poolRetries.extract(thread);
        auto *info = args.structure<VkDescriptorSetAllocateInfo>(a[1], VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO);
        auto pool = uintptr_t(info->descriptorPool);
        info->descriptorPool = native<VkDescriptorPool>(pool);
        VALID(info->descriptorSetCount && info->descriptorSetCount <= 65536 && a[2]);
        auto *layouts = args.copy(info->pSetLayouts, info->descriptorSetCount);
        const uint64_t single = info->descriptorSetCount == 1 && !info->pNext ? uintptr_t(layouts[0]) : 0;
        for (uint32_t i = 0; i < info->descriptorSetCount; ++i) layouts[i] = translate(layouts[i]);
        info->pSetLayouts = layouts;
        if (info->pNext) {
            auto *counts = args.infos<VkDescriptorSetVariableDescriptorCountAllocateInfo>(uintptr_t(info->pNext),
                VK_STRUCTURE_TYPE_DESCRIPTOR_SET_VARIABLE_DESCRIPTOR_COUNT_ALLOCATE_INFO);
            VALID(!counts->descriptorSetCount || counts->descriptorSetCount == info->descriptorSetCount);
            counts->pDescriptorCounts = args.copy(counts->pDescriptorCounts, counts->descriptorSetCount);
            info->pNext = counts;
        }
        std::vector<VkDescriptorSet> sets(info->descriptorSetCount);
        auto result = DEVICE(vkAllocateDescriptorSets)(device, info, sets.data());
        if (!result) {
            for (auto &set : sets) set = reinterpret_cast<VkDescriptorSet>(add(set, pool));
        } else {
            // Vulkan requires a null handle for every output on failure.
            std::fill(sets.begin(), sets.end(), VK_NULL_HANDLE);
        }
        VALID(!args.write(a[2], sets.data(), sets.size() * sizeof(sets[0])));
        if (single && poolMiss(result) && poolRetries.size() < 128)
            poolRetries.emplace(thread, PoolMiss{pool, single});
        if (single && result == VK_SUCCESS && previous && previous.mapped().layout == single &&
            previous.mapped().pool != pool) ++stats.poolRecovered;
        return result;
    }
    case RVK_FreeDescriptorSets: {
        VALID(a[2] <= 65536);
        auto *ids = args.copy<uint64_t>(a[3], a[2]);
        std::vector<VkDescriptorSet> sets;
        for (size_t i = 0; i < a[2]; ++i) {
            if (ids[i]) VALID(object<VkDescriptorSet>(ids[i]).parent == a[1]);
            sets.push_back(ids[i] ? native<VkDescriptorSet>(ids[i]) : VK_NULL_HANDLE);
        }
        auto result = DEVICE(vkFreeDescriptorSets)(device, native<VkDescriptorPool>(a[1]), a[2], sets.data());
        if (!result) for (size_t i = 0; i < a[2]; ++i) objects.erase(ids[i]);
        stats.outstanding = uint32_t(objects.size());
        return result;
    }
    case RVK_UpdateDescriptorSets: {
        VALID(a[1] <= 65536 && a[3] <= 65536);
        auto *translated = writes(args, a[2], a[1], false);
        auto *copies = args.infos<VkCopyDescriptorSet>(a[4], VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET, a[3]);
        for (size_t i = 0; i < a[3]; ++i) {
            copies[i].srcSet = native<VkDescriptorSet>(uintptr_t(copies[i].srcSet));
            copies[i].dstSet = native<VkDescriptorSet>(uintptr_t(copies[i].dstSet));
        }
        DEVICE(vkUpdateDescriptorSets)(device, a[1], translated, a[3], copies);
        break;
    }
    case RVK_CreateDescriptorUpdateTemplate: {
        auto *info = args.infos<VkDescriptorUpdateTemplateCreateInfo>(a[1], VK_STRUCTURE_TYPE_DESCRIPTOR_UPDATE_TEMPLATE_CREATE_INFO);
        SUPPORTED(info->templateType == VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_DESCRIPTOR_SET);
        info->descriptorSetLayout = native<VkDescriptorSetLayout>(uintptr_t(info->descriptorSetLayout));
        info->pipelineLayout = VK_NULL_HANDLE;
        const auto count = info->descriptorUpdateEntryCount;
        VALID(count && count <= 65536);
        auto *entries = args.copy(info->pDescriptorUpdateEntries, count);
        info->pDescriptorUpdateEntries = entries;
        for (size_t i = 0; i < count; ++i) {
            auto &e = entries[i];
            auto bytes = descriptorBytes(e.descriptorType);
            VALID(e.descriptorCount && e.descriptorCount <= 65536 && e.offset < (1u << 24) && e.stride < (1u << 24));
            if (e.descriptorType == VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK) e.stride = 1;
            VALID(e.offset + e.stride * (e.descriptorCount - 1) + bytes <= (64u << 20));
        }
        auto status = create<VkDescriptorUpdateTemplate>(args, a[3], info, DEVICE(vkCreateDescriptorUpdateTemplate));
        if (!status) templates[last].assign(entries, entries + count);
        return status;
    }
    case RVK_UpdateDescriptorSetWithTemplate: {
        auto entry = templates.find(a[2]);
        VALID(entry != templates.end());
        size_t bytes = 0;
        for (auto &e : entry->second)
            bytes = std::max(bytes, e.offset + e.stride * (e.descriptorCount - 1) + descriptorBytes(e.descriptorType));
        auto *data = args.copy<uint8_t>(a[3], bytes);
        for (auto &e : entry->second) {
            if (e.descriptorType == VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK) continue;
            for (size_t j = 0; j < e.descriptorCount; ++j)
                convertDescriptor(e.descriptorType, data + e.offset + e.stride * j);
        }
        DEVICE(vkUpdateDescriptorSetWithTemplate)(device, native<VkDescriptorSet>(a[1]),
                                                  native<VkDescriptorUpdateTemplate>(a[2]), data);
        break;
    }
    case RVK_DestroyDescriptorPool: drop(a[1], VK_OBJECT_TYPE_DESCRIPTOR_POOL); break;
    case RVK_DestroyDescriptorSetLayout: drop(a[1], VK_OBJECT_TYPE_DESCRIPTOR_SET_LAYOUT); break;
    case RVK_DestroyDescriptorUpdateTemplate: drop(a[1], VK_OBJECT_TYPE_DESCRIPTOR_UPDATE_TEMPLATE); break;
    default: return VK_ERROR_EXTENSION_NOT_PRESENT;
    }
    return VK_SUCCESS;
}

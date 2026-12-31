// SPDX-License-Identifier: GPL-3.0-only

VkCommandBufferBeginInfo *ReadyLinuxVulkan::State::beginInfo(Arguments &args, const Resource &buffer, Recording &record)
{
    auto *info = args.structure<VkCommandBufferBeginInfo>(args.a[1], VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO);
    if (info->pNext) {
        auto *group = args.infos<VkDeviceGroupCommandBufferBeginInfo>(uintptr_t(info->pNext),
            VK_STRUCTURE_TYPE_DEVICE_GROUP_COMMAND_BUFFER_BEGIN_INFO);
        SUPPORTED(group->deviceMask == 1);
        info->pNext = group;
    }
    record.usage = info->flags;
    VALID(!(info->flags & ~(VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT | VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT |
                            VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT)));
    if (!buffer.secondary) {
        VALID(!(info->flags & VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT) ||
              !(info->flags & VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT));
        // Vulkan ignores this pointer for primary command buffers.
        info->pInheritanceInfo = nullptr;
        return info;
    }

    auto *inherit = args.structure<VkCommandBufferInheritanceInfo>(uintptr_t(info->pInheritanceInfo),
        VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO);
    info->pInheritanceInfo = inherit;
    bool rendering = false;
    inherit->pNext = args.inputChain(inherit->pNext, [&](VkStructureType type, uint64_t address) -> void * {
        if (type != VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_RENDERING_INFO) return nullptr;
        VALID(!rendering);
        rendering = true;
        auto *dynamic = args.copy<VkCommandBufferInheritanceRenderingInfo>(address);
        VALID(dynamic->colorAttachmentCount <= 65536);
        dynamic->pColorAttachmentFormats = args.copy(dynamic->pColorAttachmentFormats, dynamic->colorAttachmentCount);
        record.renderingFlags = dynamic->flags;
        record.colors = dynamic->colorAttachmentCount;
        record.viewMask = dynamic->viewMask;
        return dynamic;
    });
    if (!(info->flags & VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT)) {
        inherit->renderPass = VK_NULL_HANDLE;
        inherit->framebuffer = VK_NULL_HANDLE;
        inherit->subpass = 0;
    } else {
        VALID(!buffer.copies);
        if (inherit->renderPass) {
            const auto &pass = object<VkRenderPass>(uintptr_t(inherit->renderPass));
            VALID(inherit->subpass < pass.subpasses);
            record.scope = Recording::RenderPass;
            record.subpass = inherit->subpass;
            record.framebuffer = uintptr_t(inherit->framebuffer);
            inherit->renderPass = reinterpret_cast<VkRenderPass>(pass.native);
            inherit->framebuffer = translate(inherit->framebuffer);
        } else {
            SUPPORTED(profile && profile->v13.dynamicRendering);
            VALID(rendering && !inherit->framebuffer);
            record.scope = Recording::Dynamic;
        }
    }
    return info;
}

void ReadyLinuxVulkan::State::execute(Arguments &args, VkCommandBuffer cmd, Resource &buffer)
{
    const auto *a = args.a;
    VALID(!buffer.secondary && a[1] && a[1] <= 65536);
    auto &record = *buffer.recording;
    VALID(record.scope == Recording::Outside || record.acceptsSecondaries);
    auto *list = args.copy<VkCommandBuffer>(a[2], a[1]);
    auto **exclusive = args.temporary<Recording *>(sizeof(Recording *) * a[1]);
    size_t count = 0;
    for (size_t i = 0; i < a[1]; ++i) {
        const auto id = uintptr_t(list[i]);
        auto &child = object<VkCommandBuffer>(id);
        VALID(child.secondary && child.copies == buffer.copies);
        auto &nested = current(child);
        VALID(nested.executable && !nested.consumed && nested.scope == record.scope);
        if (record.scope == Recording::RenderPass) {
            VALID(nested.subpass == record.subpass && (!nested.framebuffer || nested.framebuffer == record.framebuffer));
        } else if (record.scope == Recording::Dynamic) {
            VALID(nested.renderingFlags == record.renderingFlags && nested.colors == record.colors && nested.viewMask == record.viewMask);
        }
        const bool shared = nested.usage & VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT;
        const auto [it, added] = record.secondaries.emplace(id, nested.serial);
        VALID(added || (shared && it->second == nested.serial));
        if (!shared) exclusive[count++] = &nested;
        list[i] = reinterpret_cast<VkCommandBuffer>(child.native);
    }
    DEVICE(vkCmdExecuteCommands)(cmd, a[1], list);
    for (size_t i = 0; i < count; ++i) exclusive[i]->primary = record.serial;
}

VkResult ReadyLinuxVulkan::State::recording(Arguments &args, uint32_t op)
{
    const auto *a = args.a;
    auto &buffer = object<VkCommandBuffer>(a[0]);
    auto &record = writing(buffer);
    const auto cmd = reinterpret_cast<VkCommandBuffer>(buffer.native);
    const auto scalar = [](uint64_t bits) {
        float value;
        const uint32_t low = uint32_t(bits);
        std::memcpy(&value, &low, sizeof(value));
        return value;
    };
    auto barriers = [&](VkDependencyInfo &info) {
        auto *m = args.infos<VkMemoryBarrier2>(uintptr_t(info.pMemoryBarriers),
            VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, info.memoryBarrierCount);
        auto *b = args.infos<VkBufferMemoryBarrier2>(uintptr_t(info.pBufferMemoryBarriers),
            VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2, info.bufferMemoryBarrierCount);
        auto *images = args.infos<VkImageMemoryBarrier2>(uintptr_t(info.pImageMemoryBarriers),
            VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, info.imageMemoryBarrierCount);
        for (size_t j = 0; j < info.bufferMemoryBarrierCount; ++j) {
            b[j].buffer = readBuffer(uintptr_t(b[j].buffer));
            families(b[j].srcQueueFamilyIndex, b[j].dstQueueFamilyIndex);
        }
        for (size_t j = 0; j < info.imageMemoryBarrierCount; ++j) {
            auto &image = images[j];
            image.image = native<VkImage>(uintptr_t(image.image));
            families(image.srcQueueFamilyIndex, image.dstQueueFamilyIndex);
            image.oldLayout = backingLayout(image.oldLayout);
            image.newLayout = backingLayout(image.newLayout);
        }
        info.pMemoryBarriers = m;
        info.pBufferMemoryBarriers = b;
        info.pImageMemoryBarriers = images;
    };
    switch (op) {
    case RVK_CmdBeginRendering: {
        auto *info = args.infos<VkRenderingInfo>(a[1], VK_STRUCTURE_TYPE_RENDERING_INFO);
        auto attachments = [&](const VkRenderingAttachmentInfo *guest, uint32_t count) {
            auto *list = args.infos<VkRenderingAttachmentInfo>(uintptr_t(guest), VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, count);
            for (size_t j = 0; j < count; ++j) {
                list[j].imageView = translate(list[j].imageView);
                list[j].resolveImageView = list[j].resolveMode ? translate(list[j].resolveImageView) : VK_NULL_HANDLE;
            }
            return list;
        };
        info->pColorAttachments = attachments(info->pColorAttachments, info->colorAttachmentCount);
        if (info->pDepthAttachment) info->pDepthAttachment = attachments(info->pDepthAttachment, 1);
        if (info->pStencilAttachment) info->pStencilAttachment = attachments(info->pStencilAttachment, 1);
        VALID(!buffer.copies && record.scope == Recording::Outside);
        VALID(!buffer.secondary || !(info->flags & VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT));
        record.scope = Recording::Dynamic;
        record.renderingFlags = info->flags & ~VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT;
        record.colors = info->colorAttachmentCount;
        record.viewMask = info->viewMask;
        record.acceptsSecondaries = info->flags & VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT;
        DEVICE(vkCmdBeginRendering)(cmd, info);
        break;
    }
    case RVK_CmdEndRendering:
        VALID(record.scope == Recording::Dynamic &&
              !(buffer.secondary && (record.usage & VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT)));
        record.scope = Recording::Outside;
        DEVICE(vkCmdEndRendering)(cmd);
        break;
    case RVK_CmdBindDescriptorSets: {
        VALID(a[4] <= 65536);
        auto *sets = handles(args, reinterpret_cast<const VkDescriptorSet *>(a[5]), a[4]);
        DEVICE(vkCmdBindDescriptorSets)(cmd, VkPipelineBindPoint(a[1]), native<VkPipelineLayout>(a[2]), a[3],
            a[4], sets, a[6], args.copy<uint32_t>(a[7], a[6]));
        break;
    }
    case RVK_CmdBindDescriptorSets2: {
        auto *info = args.infos<VkBindDescriptorSetsInfoKHR>(a[1], VK_STRUCTURE_TYPE_BIND_DESCRIPTOR_SETS_INFO_KHR);
        info->layout = native<VkPipelineLayout>(uintptr_t(info->layout));
        info->pDescriptorSets = handles(args, info->pDescriptorSets, info->descriptorSetCount);
        info->pDynamicOffsets = args.copy(info->pDynamicOffsets, info->dynamicOffsetCount);
        DEVICE(vkCmdBindDescriptorSets2KHR)(cmd, info);
        break;
    }
    case RVK_CmdPushConstants2: {
        auto *info = args.infos<VkPushConstantsInfoKHR>(a[1], VK_STRUCTURE_TYPE_PUSH_CONSTANTS_INFO_KHR);
        info->layout = native<VkPipelineLayout>(uintptr_t(info->layout));
        info->pValues = args.copy<uint8_t>(uintptr_t(info->pValues), info->size);
        DEVICE(vkCmdPushConstants2KHR)(cmd, info);
        break;
    }
    case RVK_CmdBindIndexBuffer:
        DEVICE(vkCmdBindIndexBuffer)(cmd, native<VkBuffer>(a[1]), a[2], VkIndexType(a[3]));
        break;
    case RVK_CmdBindIndexBuffer2:
        DEVICE(vkCmdBindIndexBuffer2KHR)(cmd, translate(reinterpret_cast<VkBuffer>(a[1])), a[2], a[3], VkIndexType(a[4]));
        break;
    case RVK_CmdBindVertexBuffers:
    case RVK_CmdBindVertexBuffers2:
    case RVK_CmdBindTransformFeedbackBuffersEXT: {
        VALID(a[2] <= 65536);
        auto *buffers = handles(args, reinterpret_cast<const VkBuffer *>(a[3]), a[2]);
        auto *offsets = args.copy<VkDeviceSize>(a[4], a[2]);
        auto *sizes = a[5] ? args.copy<VkDeviceSize>(a[5], a[2]) : nullptr;
        if (op == RVK_CmdBindVertexBuffers) DEVICE(vkCmdBindVertexBuffers)(cmd, a[1], a[2], buffers, offsets);
        else if (op == RVK_CmdBindTransformFeedbackBuffersEXT)
            DEVICE(vkCmdBindTransformFeedbackBuffersEXT)(cmd, a[1], a[2], buffers, offsets, sizes);
        else DEVICE(vkCmdBindVertexBuffers2)(cmd, a[1], a[2], buffers, offsets, sizes,
            a[6] ? args.copy<VkDeviceSize>(a[6], a[2]) : nullptr);
        break;
    }
    case RVK_CmdPipelineBarrier2:
    case RVK_CmdSetEvent2:
    case RVK_CmdWaitEvents2: {
        uint64_t count = op == RVK_CmdWaitEvents2 ? a[1] : 1;
        VALID(count && count <= 65536);
        auto *list = args.infos<VkDependencyInfo>(a[op == RVK_CmdWaitEvents2 ? 3 : op == RVK_CmdSetEvent2 ? 2 : 1],
            VK_STRUCTURE_TYPE_DEPENDENCY_INFO, count);
        for (size_t i = 0; i < count; ++i) barriers(list[i]);
        if (op == RVK_CmdPipelineBarrier2) DEVICE(vkCmdPipelineBarrier2)(cmd, list);
        else if (op == RVK_CmdSetEvent2) DEVICE(vkCmdSetEvent2)(cmd, native<VkEvent>(a[1]), list);
        else DEVICE(vkCmdWaitEvents2)(cmd, count, handles(args, reinterpret_cast<const VkEvent *>(a[2]), count), list);
        break;
    }
    case RVK_CmdResetEvent2: DEVICE(vkCmdResetEvent2)(cmd, native<VkEvent>(a[1]), a[2]); break;
    case RVK_CmdCopyBuffer2: {
        auto *info = args.infos<VkCopyBufferInfo2>(a[1], VK_STRUCTURE_TYPE_COPY_BUFFER_INFO_2);
        info->srcBuffer = readBuffer(uintptr_t(info->srcBuffer));
        info->pRegions = args.infos<VkBufferCopy2>(uintptr_t(info->pRegions), VK_STRUCTURE_TYPE_BUFFER_COPY_2, info->regionCount);
        info->dstBuffer = copyDestination(uintptr_t(info->dstBuffer), info->pRegions, info->regionCount);
        DEVICE(vkCmdCopyBuffer2)(cmd, info);
        break;
    }
    case RVK_CmdCopyBufferToImage2: {
        auto *info = args.infos<VkCopyBufferToImageInfo2>(a[1], VK_STRUCTURE_TYPE_COPY_BUFFER_TO_IMAGE_INFO_2);
        info->srcBuffer = readBuffer(uintptr_t(info->srcBuffer));
        info->dstImage = native<VkImage>(uintptr_t(info->dstImage));
        info->pRegions = args.infos<VkBufferImageCopy2>(uintptr_t(info->pRegions), VK_STRUCTURE_TYPE_BUFFER_IMAGE_COPY_2, info->regionCount);
        DEVICE(vkCmdCopyBufferToImage2)(cmd, info);
        break;
    }
    case RVK_CmdCopyImageToBuffer2: {
        auto *info = args.infos<VkCopyImageToBufferInfo2>(a[1], VK_STRUCTURE_TYPE_COPY_IMAGE_TO_BUFFER_INFO_2);
        info->pRegions = args.infos<VkBufferImageCopy2>(uintptr_t(info->pRegions), VK_STRUCTURE_TYPE_BUFFER_IMAGE_COPY_2, info->regionCount);
        info->dstBuffer = imageDestination(uintptr_t(info->dstBuffer), uintptr_t(info->srcImage),
                                           info->pRegions, info->regionCount);
        info->srcImage = native<VkImage>(uintptr_t(info->srcImage));
        DEVICE(vkCmdCopyImageToBuffer2)(cmd, info);
        break;
    }
    case RVK_CmdCopyImage2: {
        auto *info = args.infos<VkCopyImageInfo2>(a[1], VK_STRUCTURE_TYPE_COPY_IMAGE_INFO_2);
        info->srcImage = native<VkImage>(uintptr_t(info->srcImage));
        info->dstImage = native<VkImage>(uintptr_t(info->dstImage));
        info->pRegions = args.infos<VkImageCopy2>(uintptr_t(info->pRegions), VK_STRUCTURE_TYPE_IMAGE_COPY_2, info->regionCount);
        DEVICE(vkCmdCopyImage2)(cmd, info);
        break;
    }
    case RVK_CmdBlitImage2: {
        auto *info = args.infos<VkBlitImageInfo2>(a[1], VK_STRUCTURE_TYPE_BLIT_IMAGE_INFO_2);
        info->srcImage = native<VkImage>(uintptr_t(info->srcImage));
        info->dstImage = native<VkImage>(uintptr_t(info->dstImage));
        info->pRegions = args.infos<VkImageBlit2>(uintptr_t(info->pRegions), VK_STRUCTURE_TYPE_IMAGE_BLIT_2, info->regionCount);
        DEVICE(vkCmdBlitImage2)(cmd, info);
        break;
    }
    case RVK_CmdResolveImage2: {
        auto *info = args.infos<VkResolveImageInfo2>(a[1], VK_STRUCTURE_TYPE_RESOLVE_IMAGE_INFO_2);
        info->srcImage = native<VkImage>(uintptr_t(info->srcImage));
        info->dstImage = native<VkImage>(uintptr_t(info->dstImage));
        info->pRegions = args.infos<VkImageResolve2>(uintptr_t(info->pRegions), VK_STRUCTURE_TYPE_IMAGE_RESOLVE_2, info->regionCount);
        DEVICE(vkCmdResolveImage2)(cmd, info);
        break;
    }
    case RVK_CmdResolveImage:
        DEVICE(vkCmdResolveImage)(cmd, native<VkImage>(a[1]), VkImageLayout(a[2]), native<VkImage>(a[3]), VkImageLayout(a[4]),
            a[5], args.copy<VkImageResolve>(a[6], a[5]));
        break;
    case RVK_CmdClearDepthStencilImage:
        DEVICE(vkCmdClearDepthStencilImage)(cmd, native<VkImage>(a[1]), VkImageLayout(a[2]),
            args.copy<VkClearDepthStencilValue>(a[3]), a[4], args.copy<VkImageSubresourceRange>(a[5], a[4]));
        break;
    case RVK_CmdClearAttachments:
        DEVICE(vkCmdClearAttachments)(cmd, a[1], args.copy<VkClearAttachment>(a[2], a[1]),
            a[3], args.copy<VkClearRect>(a[4], a[3]));
        break;
    case RVK_CmdUpdateBuffer: {
        const auto capacity = object<VkBuffer>(a[1]).bytes;
        VALID(a[3] && a[3] <= 65536 && !((a[2] | a[3]) & 3) && a[2] <= capacity &&
              a[3] <= capacity - a[2] && a[4] && a[4] <= UINT64_MAX - a[3]);
        DEVICE(vkCmdUpdateBuffer)(cmd, writeBuffer(a[1], a[2], a[3]), a[2], a[3], args.copy<uint8_t>(a[4], a[3]));
        break;
    }
    case RVK_CmdDrawIndexed:
        draw(cmd, a, op);
        break;
    case RVK_CmdDrawIndirect:
    case RVK_CmdDrawIndexedIndirect:
        if (op == RVK_CmdDrawIndirect) DEVICE(vkCmdDrawIndirect)(cmd, native<VkBuffer>(a[1]), a[2], a[3], a[4]);
        else DEVICE(vkCmdDrawIndexedIndirect)(cmd, native<VkBuffer>(a[1]), a[2], a[3], a[4]);
        ++stats.draws;
        break;
    case RVK_CmdDrawIndirectCount:
    case RVK_CmdDrawIndexedIndirectCount: {
        auto buffer = native<VkBuffer>(a[1]);
        auto count = native<VkBuffer>(a[3]);
        if (op == RVK_CmdDrawIndirectCount)
            DEVICE(vkCmdDrawIndirectCount)(cmd, buffer, a[2], count, a[4], a[5], a[6]);
        else DEVICE(vkCmdDrawIndexedIndirectCount)(cmd, buffer, a[2], count, a[4], a[5], a[6]);
        ++stats.draws;
        break;
    }
    case RVK_CmdDispatch: DEVICE(vkCmdDispatch)(cmd, a[1], a[2], a[3]); break;
    case RVK_CmdDispatchIndirect: DEVICE(vkCmdDispatchIndirect)(cmd, native<VkBuffer>(a[1]), a[2]); break;
    case RVK_CmdWriteTimestamp:
        DEVICE(vkCmdWriteTimestamp)(cmd, VkPipelineStageFlagBits(a[1]), native<VkQueryPool>(a[2]), a[3]); break;
    case RVK_CmdWriteTimestamp2:
        DEVICE(vkCmdWriteTimestamp2)(cmd, a[1], native<VkQueryPool>(a[2]), a[3]); break;
    case RVK_CmdCopyQueryPoolResults:
        DEVICE(vkCmdCopyQueryPoolResults)(cmd, native<VkQueryPool>(a[1]), a[2], a[3], native<VkBuffer>(a[4]), a[5], a[6], a[7]);
        break;
    case RVK_CmdResetQueryPool: DEVICE(vkCmdResetQueryPool)(cmd, native<VkQueryPool>(a[1]), a[2], a[3]); break;
    case RVK_CmdBeginQuery: DEVICE(vkCmdBeginQuery)(cmd, native<VkQueryPool>(a[1]), a[2], a[3]); break;
    case RVK_CmdEndQuery: DEVICE(vkCmdEndQuery)(cmd, native<VkQueryPool>(a[1]), a[2]); break;
    case RVK_CmdBeginQueryIndexedEXT:
        DEVICE(vkCmdBeginQueryIndexedEXT)(cmd, native<VkQueryPool>(a[1]), a[2], a[3], a[4]); break;
    case RVK_CmdEndQueryIndexedEXT:
        DEVICE(vkCmdEndQueryIndexedEXT)(cmd, native<VkQueryPool>(a[1]), a[2], a[3]); break;
    case RVK_CmdBeginTransformFeedbackEXT:
    case RVK_CmdEndTransformFeedbackEXT: {
        VALID(a[2] <= 65536);
        auto buffers = a[3] ? handles(args, reinterpret_cast<const VkBuffer *>(a[3]), a[2]) : nullptr;
        auto offsets = a[4] ? args.copy<VkDeviceSize>(a[4], a[2]) : nullptr;
        if (op == RVK_CmdBeginTransformFeedbackEXT)
            DEVICE(vkCmdBeginTransformFeedbackEXT)(cmd, a[1], a[2], buffers, offsets);
        else DEVICE(vkCmdEndTransformFeedbackEXT)(cmd, a[1], a[2], buffers, offsets);
        break;
    }
    case RVK_CmdDrawIndirectByteCountEXT:
        DEVICE(vkCmdDrawIndirectByteCountEXT)(cmd, a[1], a[2], native<VkBuffer>(a[3]), a[4], a[5], a[6]); break;
    case RVK_CmdSetViewportWithCount: DEVICE(vkCmdSetViewportWithCount)(cmd, a[1], args.copy<VkViewport>(a[2], a[1])); break;
    case RVK_CmdSetScissorWithCount: DEVICE(vkCmdSetScissorWithCount)(cmd, a[1], args.copy<VkRect2D>(a[2], a[1])); break;
    case RVK_CmdSetBlendConstants: DEVICE(vkCmdSetBlendConstants)(cmd, args.copy<float>(a[1], 4)); break;
    case RVK_CmdSetCullMode: DEVICE(vkCmdSetCullMode)(cmd, a[1]); break;
    case RVK_CmdSetDepthBias: DEVICE(vkCmdSetDepthBias)(cmd, scalar(a[1]), scalar(a[2]), scalar(a[3])); break;
    case RVK_CmdSetDepthBiasEnable: DEVICE(vkCmdSetDepthBiasEnable)(cmd, a[1]); break;
    case RVK_CmdSetDepthBounds: DEVICE(vkCmdSetDepthBounds)(cmd, scalar(a[1]), scalar(a[2])); break;
    case RVK_CmdSetDepthBoundsTestEnable: DEVICE(vkCmdSetDepthBoundsTestEnable)(cmd, a[1]); break;
    case RVK_CmdSetDepthCompareOp: DEVICE(vkCmdSetDepthCompareOp)(cmd, VkCompareOp(a[1])); break;
    case RVK_CmdSetDepthTestEnable: DEVICE(vkCmdSetDepthTestEnable)(cmd, a[1]); break;
    case RVK_CmdSetDepthWriteEnable: DEVICE(vkCmdSetDepthWriteEnable)(cmd, a[1]); break;
    case RVK_CmdSetFrontFace: DEVICE(vkCmdSetFrontFace)(cmd, VkFrontFace(a[1])); break;
    case RVK_CmdSetStencilCompareMask: DEVICE(vkCmdSetStencilCompareMask)(cmd, a[1], a[2]); break;
    case RVK_CmdSetStencilOp:
        DEVICE(vkCmdSetStencilOp)(cmd, a[1], VkStencilOp(a[2]), VkStencilOp(a[3]), VkStencilOp(a[4]), VkCompareOp(a[5]));
        break;
    case RVK_CmdSetStencilReference: DEVICE(vkCmdSetStencilReference)(cmd, a[1], a[2]); break;
    case RVK_CmdSetStencilTestEnable: DEVICE(vkCmdSetStencilTestEnable)(cmd, a[1]); break;
    case RVK_CmdSetStencilWriteMask: DEVICE(vkCmdSetStencilWriteMask)(cmd, a[1], a[2]); break;
    case RVK_CmdSetPrimitiveTopology: DEVICE(vkCmdSetPrimitiveTopology)(cmd, VkPrimitiveTopology(a[1])); break;
    case RVK_CmdSetPrimitiveRestartEnable: DEVICE(vkCmdSetPrimitiveRestartEnable)(cmd, a[1]); break;
    case RVK_CmdSetRasterizerDiscardEnable: DEVICE(vkCmdSetRasterizerDiscardEnable)(cmd, a[1]); break;
    case RVK_CmdSetLineWidth: DEVICE(vkCmdSetLineWidth)(cmd, scalar(a[1])); break;
    case RVK_CmdExecuteCommands:
        execute(args, cmd, buffer);
        break;
    default: return VK_ERROR_EXTENSION_NOT_PRESENT;
    }
    return VK_SUCCESS;
}

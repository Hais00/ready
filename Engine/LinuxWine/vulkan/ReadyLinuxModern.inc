// SPDX-License-Identifier: GPL-3.0-only

VkResult ReadyLinuxVulkan::State::modern(Arguments &args, uint32_t op)
{
    auto *a = args.a;
    if (op == RVK_QueueSubmit2) {
        VALID(a[1] <= 65536);
        const auto target = nativeQueue(a[0]);
        Submission batch;
        auto *submits = args.infos<VkSubmitInfo2>(a[2], VK_STRUCTURE_TYPE_SUBMIT_INFO_2, a[1]);
        auto semaphores = [&](const VkSemaphoreSubmitInfo *guest, uint32_t count) {
            auto *list = args.infos<VkSemaphoreSubmitInfo>(uintptr_t(guest), VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, count);
            for (uint32_t j = 0; j < count; ++j) list[j].semaphore = native<VkSemaphore>(uintptr_t(list[j].semaphore));
            return list;
        };
        for (uint32_t i = 0; i < a[1]; ++i) {
            auto &s = submits[i];
            SUPPORTED(!s.flags);
            s.pWaitSemaphoreInfos = semaphores(s.pWaitSemaphoreInfos, s.waitSemaphoreInfoCount);
            s.pSignalSemaphoreInfos = semaphores(s.pSignalSemaphoreInfos, s.signalSemaphoreInfoCount);
            auto *commands = args.infos<VkCommandBufferSubmitInfo>(uintptr_t(s.pCommandBufferInfos),
                VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, s.commandBufferInfoCount);
            for (uint32_t j = 0; j < s.commandBufferInfoCount; ++j) {
                SUPPORTED(commands[j].deviceMask <= 1);
                commands[j].commandBuffer = commandBuffer(uintptr_t(commands[j].commandBuffer), a[0], batch);
            }
            s.pCommandBufferInfos = commands;
        }
        VkFence fence = a[3] ? native<VkFence>(a[3]) : VK_NULL_HANDLE;
        sync(args.access, true, target, uint32_t(a[1]), nullptr, submits);
        const auto fn = DEVICE(vkQueueSubmit2);
        auto result = VkResult(queue([&] { return fn(target, a[1], submits, fence); }));
        if (result == VK_SUCCESS) { batch.accepted = true; ++stats.submits; }
        return result;
    }

    VALID(a[0] == deviceID);
    auto device = gpu.device;
    switch (op) {
    case RVK_GetDeviceImageSubresourceLayout:
    case RVK_GetImageSubresourceLayout2:
        return queryOutput<VkSubresourceLayout2KHR>(args, op == RVK_GetImageSubresourceLayout2 ? a[3] : a[2],
            VK_STRUCTURE_TYPE_SUBRESOURCE_LAYOUT_2_KHR, [&](auto *out) {
                if (op == RVK_GetDeviceImageSubresourceLayout) {
                    auto *info = args.infos<VkDeviceImageSubresourceInfoKHR>(a[1], VK_STRUCTURE_TYPE_DEVICE_IMAGE_SUBRESOURCE_INFO_KHR);
                    info->pCreateInfo = imageInfo(args, gpu, uintptr_t(info->pCreateInfo));
                    info->pSubresource = args.infos<VkImageSubresource2KHR>(uintptr_t(info->pSubresource), VK_STRUCTURE_TYPE_IMAGE_SUBRESOURCE_2_KHR);
                    DEVICE(vkGetDeviceImageSubresourceLayoutKHR)(device, info, out);
                } else {
                    auto *sub = args.infos<VkImageSubresource2KHR>(a[2], VK_STRUCTURE_TYPE_IMAGE_SUBRESOURCE_2_KHR);
                    DEVICE(vkGetImageSubresourceLayout2KHR)(device, native<VkImage>(a[1]), sub, out);
                }
                return VK_SUCCESS;
            });
    case RVK_GetBufferMemoryRequirements2:
    case RVK_GetImageMemoryRequirements2:
    case RVK_GetDeviceBufferMemoryRequirements:
    case RVK_GetDeviceImageMemoryRequirements:
        return queryOutput<VkMemoryRequirements2>(args, a[2], VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2, [&](auto *out) {
            if (op == RVK_GetBufferMemoryRequirements2) {
                auto *info = args.infos<VkBufferMemoryRequirementsInfo2>(a[1], VK_STRUCTURE_TYPE_BUFFER_MEMORY_REQUIREMENTS_INFO_2);
                info->buffer = readBuffer(uintptr_t(info->buffer));
                DEVICE(vkGetBufferMemoryRequirements2)(device, info, out);
            } else if (op == RVK_GetImageMemoryRequirements2) {
                auto *info = args.infos<VkImageMemoryRequirementsInfo2>(a[1], VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2);
                info->image = native<VkImage>(uintptr_t(info->image));
                DEVICE(vkGetImageMemoryRequirements2)(device, info, out);
            } else if (op == RVK_GetDeviceBufferMemoryRequirements) {
                auto *info = args.infos<VkDeviceBufferMemoryRequirements>(a[1], VK_STRUCTURE_TYPE_DEVICE_BUFFER_MEMORY_REQUIREMENTS);
                info->pCreateInfo = bufferInfo(args, gpu, uintptr_t(info->pCreateInfo));
                DEVICE(vkGetDeviceBufferMemoryRequirements)(device, info, out);
            } else {
                auto *info = args.infos<VkDeviceImageMemoryRequirements>(a[1], VK_STRUCTURE_TYPE_DEVICE_IMAGE_MEMORY_REQUIREMENTS);
                Planes planes;
                planes.tiled = tiled;
                info->pCreateInfo = imageInfo(args, gpu, uintptr_t(info->pCreateInfo), find ? &planes : nullptr);
                DEVICE(vkGetDeviceImageMemoryRequirements)(device, info, out);
            }
            return VK_SUCCESS;
        });
    case RVK_BindBufferMemory2: {
        VALID(a[1] && a[1] <= 65536);
        auto *list = args.infos<VkBindBufferMemoryInfo>(a[2], VK_STRUCTURE_TYPE_BIND_BUFFER_MEMORY_INFO, a[1]);
        for (size_t i = 0; i < a[1]; ++i) {
            bindBuffer(uintptr_t(list[i].buffer), uintptr_t(list[i].memory), list[i].memoryOffset);
            list[i].buffer = readBuffer(uintptr_t(list[i].buffer));
            list[i].memory = native<VkDeviceMemory>(uintptr_t(list[i].memory));
        }
        return DEVICE(vkBindBufferMemory2)(device, a[1], list);
    }
    case RVK_BindImageMemory2: {
        VALID(a[1] && a[1] <= 65536);
        auto *list = args.infos<VkBindImageMemoryInfo>(a[2], VK_STRUCTURE_TYPE_BIND_IMAGE_MEMORY_INFO, a[1]);
        for (size_t i = 0; i < a[1]; ++i) {
            auto &block = object<VkDeviceMemory>(uintptr_t(list[i].memory));
            list[i].memoryOffset = place(uintptr_t(list[i].image), block, list[i].memoryOffset);
            list[i].image = native<VkImage>(uintptr_t(list[i].image));
            block.writes.all();
            list[i].memory = native<VkDeviceMemory>(uintptr_t(list[i].memory));
        }
        return DEVICE(vkBindImageMemory2)(device, a[1], list);
    }
    case RVK_GetBufferDeviceAddress: {
        auto *info = args.infos<VkBufferDeviceAddressInfo>(a[1], VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO);
        info->buffer = readBuffer(uintptr_t(info->buffer));
        a[0] = DEVICE(vkGetBufferDeviceAddress)(device, info);
        break;
    }
    case RVK_CreateBufferView: {
        auto *info = args.structure<VkBufferViewCreateInfo>(a[1], VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO);
        info->pNext = bufferUsageChain(args, info->pNext);
        info->buffer = native<VkBuffer>(uintptr_t(info->buffer));
        return create<VkBufferView>(args, a[3], info, DEVICE(vkCreateBufferView));
    }
    case RVK_CreateSampler: {
        return create<VkSampler>(args, a[3], samplerInfos(args, a[1], 1), DEVICE(vkCreateSampler));
    }
    case RVK_CreateEvent:
        return create<VkEvent>(args, a[3], args.infos<VkEventCreateInfo>(a[1], VK_STRUCTURE_TYPE_EVENT_CREATE_INFO), DEVICE(vkCreateEvent));
    case RVK_GetEventStatus: return DEVICE(vkGetEventStatus)(device, native<VkEvent>(a[1]));
    case RVK_ResetEvent: return DEVICE(vkResetEvent)(device, native<VkEvent>(a[1]));
    case RVK_SetEvent: {
        const auto event = native<VkEvent>(a[1]);
        sync(args.access, true);
        return DEVICE(vkSetEvent)(device, event);
    }
    case RVK_CreatePipelineCache: {
        auto *info = args.infos<VkPipelineCacheCreateInfo>(a[1], VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO);
        info->pInitialData = args.copy<uint8_t>(uintptr_t(info->pInitialData), info->initialDataSize);
        return create<VkPipelineCache>(args, a[3], info, DEVICE(vkCreatePipelineCache));
    }
    case RVK_GetPipelineCacheData: {
        size_t bytes = a[3] ? *args.copy<size_t>(a[2]) : 0;
        VALID(bytes <= (64u << 20));
        std::vector<uint8_t> data(bytes);
        auto result = DEVICE(vkGetPipelineCacheData)(device, native<VkPipelineCache>(a[1]), &bytes, a[3] ? data.data() : nullptr);
        if (result >= 0) {
            args.put(a[2], bytes);
            if (a[3] && bytes) VALID(bytes <= data.size() && !args.write(a[3], data.data(), bytes));
        }
        return result;
    }
    case RVK_MergePipelineCaches: {
        VALID(a[2] <= 65536);
        auto list = handles(args, reinterpret_cast<const VkPipelineCache *>(a[3]), a[2]);
        return DEVICE(vkMergePipelineCaches)(device, native<VkPipelineCache>(a[1]), a[2], list);
    }
    case RVK_GetSemaphoreCounterValue: {
        uint64_t value = 0;
        auto result = DEVICE(vkGetSemaphoreCounterValue)(device, native<VkSemaphore>(a[1]), &value);
        if (!result) {
            sync(args.access, false);
            args.put(a[2], value);
        }
        return result;
    }
    case RVK_WaitSemaphores: {
        auto *info = args.infos<VkSemaphoreWaitInfo>(a[1], VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO);
        info->pSemaphores = handles(args, info->pSemaphores, info->semaphoreCount);
        info->pValues = args.copy(info->pValues, info->semaphoreCount);
        auto fn = DEVICE(vkWaitSemaphores);
        // A different DXVK thread can submit the value being waited on.
        const auto result = waitDriver(args, a[2], [&](uint64_t ns) {
            return fn(device, info, ns);
        });
        if (!result) sync(args.access, false);
        return result;
    }
    case RVK_SignalSemaphore: {
        auto *info = args.infos<VkSemaphoreSignalInfo>(a[1], VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO);
        info->semaphore = native<VkSemaphore>(uintptr_t(info->semaphore));
        sync(args.access, true);
        return DEVICE(vkSignalSemaphore)(device, info);
    }
    case RVK_CreateQueryPool:
        return create<VkQueryPool>(args, a[3], args.infos<VkQueryPoolCreateInfo>(a[1],
            VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO), DEVICE(vkCreateQueryPool));
    case RVK_ResetQueryPool:
        DEVICE(vkResetQueryPool)(device, native<VkQueryPool>(a[1]), a[2], a[3]);
        break;
    case RVK_GetQueryPoolResults: {
        VALID(a[4] && a[4] <= (64u << 20));
        auto *data = args.copy<uint8_t>(a[5], a[4]);
        auto result = DEVICE(vkGetQueryPoolResults)(device, native<VkQueryPool>(a[1]), a[2], a[3], a[4], data, a[6], a[7]);
        if (result >= 0) VALID(!args.write(a[5], data, a[4]));
        return result;
    }
    case RVK_DestroyBufferView: drop(a[1], VK_OBJECT_TYPE_BUFFER_VIEW); break;
    case RVK_DestroySampler: drop(a[1], VK_OBJECT_TYPE_SAMPLER); break;
    case RVK_DestroyEvent: drop(a[1], VK_OBJECT_TYPE_EVENT); break;
    case RVK_DestroyPipelineCache: settle(args, a[1]); drop(a[1], VK_OBJECT_TYPE_PIPELINE_CACHE); break;
    case RVK_DestroyQueryPool: drop(a[1], VK_OBJECT_TYPE_QUERY_POOL); break;
    default: return VK_ERROR_EXTENSION_NOT_PRESENT;
    }
    return VK_SUCCESS;
}

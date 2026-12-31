// SPDX-License-Identifier: GPL-3.0-only
// WSI for Wine's headless host surfaces. The only display swapchain belongs
// to Qt. A guest swapchain consists of sampleable Vulkan images on its device.

void ReadyLinuxVulkan::State::releaseRetainedImage(bool detach)
{
    if (!retainedImage) return;
    // Both paths run only after Qt's last submission using the old image
    // completed. Do not flash the library between two DXGI swapchains.
    if (detach) queue([&] { return present(VK_NULL_HANDLE, VK_FORMAT_UNDEFINED, {}); });
    if (retainedScanout) {
        queue([&] { retainedScanout.reset(); return VK_SUCCESS; });
    } else {
        if (gpu.encoderRead) gpu.encoderRead->wait(retainedImage, UINT64_MAX);
        if (gpu.pictureRead) (*gpu.pictureRead)(retainedImage);
        DEVICE(vkDestroyImage)(gpu.device, retainedImage, nullptr);
        DEVICE(vkFreeMemory)(gpu.device, retainedMemory, nullptr);
    }
    retainedImage = VK_NULL_HANDLE;
    retainedMemory = VK_NULL_HANDLE;
}

void ReadyLinuxVulkan::State::releaseChain(uint64_t id)
{
    auto it = chains.find(id);
    VALID(it != chains.end());
    if (it->second.scanout) {
        auto &chain = it->second;
        if (displayedChain == id) {
            VALID(!retainedImage && chain.displayed < chain.images.size());
            retainedImage = native<VkImage>(chain.images[chain.displayed]);
            retainedScanout = std::move(chain.scanout);
            displayedChain = 0;
        } else {
            queue([&] { chain.scanout.reset(); return VK_SUCCESS; });
        }
        for (auto image : chain.images) objects.erase(image);
        stats.outstanding = uint32_t(objects.size());
        chains.erase(it);
        return;
    }
    if (displayedChain == id) {
        const auto i = it->second.displayed;
        VALID(!retainedImage && i < it->second.images.size() && i < it->second.memory.size());
        auto &image = it->second.images[i];
        auto &memory = it->second.memory[i];
        retainedImage = native<VkImage>(image);
        retainedMemory = native<VkDeviceMemory>(memory);
        objects.erase(image);
        objects.erase(memory);
        stats.outstanding = uint32_t(objects.size());
        image = memory = 0;
        displayedChain = 0;
    }
    for (auto image : it->second.images) {
        if (image && gpu.encoderRead) gpu.encoderRead->wait(native<VkImage>(image), UINT64_MAX);
        if (image && gpu.pictureRead) (*gpu.pictureRead)(native<VkImage>(image));
        drop(image, VK_OBJECT_TYPE_IMAGE);
    }
    for (auto block : it->second.memory) drop(block, VK_OBJECT_TYPE_DEVICE_MEMORY);
    chains.erase(it);
}

VkResult ReadyLinuxVulkan::State::wsi(Arguments &args, uint32_t op)
{
    if (!present) return VK_ERROR_EXTENSION_NOT_PRESENT;
    const auto *a = args.a;
    constexpr VkSurfaceFormatKHR all[] = {
        {VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR},
        {VK_FORMAT_R8G8B8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR},
        {VK_FORMAT_B8G8R8A8_SRGB, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR},
        {VK_FORMAT_R8G8B8A8_SRGB, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR},
    };
    constexpr VkSurfaceFormatKHR plane[] = {all[0], all[2]};
    const auto *formats = planeFormat ? plane : all;
    const uint32_t formatCount = planeFormat ? std::size(plane) : std::size(all);
    constexpr VkImageUsageFlags usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    constexpr uint32_t limit = 8192;
    VkPresentModeKHR modes[3] = {VK_PRESENT_MODE_FIFO_KHR};
    uint32_t modeCount = 1;
    if (allowImmediate) modes[modeCount++] = VK_PRESENT_MODE_IMMEDIATE_KHR;
    if (allowMailbox) modes[modeCount++] = VK_PRESENT_MODE_MAILBOX_KHR;
    if (op == RVK_CreateHeadlessSurfaceEXT) {
        VALID(instances.count(a[0]) && !a[2]);
        const auto *info = args.infos<VkHeadlessSurfaceCreateInfoEXT>(a[1], VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT);
        SUPPORTED(!info->flags);
        surfaces.insert(++last);
        args.put(a[3], last);
        return VK_SUCCESS;
    }
    if (op == RVK_DestroySurfaceKHR) {
        VALID(instances.count(a[0]));
        if (a[1]) VALID(surfaces.erase(a[1]));
        return VK_SUCCESS;
    }
    const bool version2 = op == RVK_GetPhysicalDeviceSurfaceCapabilities2KHR || op == RVK_GetPhysicalDeviceSurfaceFormats2KHR;
    if (version2 || (op >= RVK_GetPhysicalDeviceSurfaceSupportKHR && op <= RVK_GetPhysicalDeviceSurfacePresentModesKHR)) {
        owner(a[0]);
        auto surface = a[op == RVK_GetPhysicalDeviceSurfaceSupportKHR ? 2 : 1];
        if (version2) {
            const auto *info = args.infos<VkPhysicalDeviceSurfaceInfo2KHR>(a[1], VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SURFACE_INFO_2_KHR);
            surface = uintptr_t(info->surface);
        }
        if (!surfaces.count(surface)) return VK_ERROR_SURFACE_LOST_KHR;
        if (op == RVK_GetPhysicalDeviceSurfaceSupportKHR) args.put(a[3], VkBool32(a[1] == 0));
        if (op == RVK_GetPhysicalDeviceSurfaceCapabilitiesKHR || op == RVK_GetPhysicalDeviceSurfaceCapabilities2KHR) {
            VkSurfaceCapabilitiesKHR caps{};
            caps.minImageCount = policy.images > 3 ? policy.images - 1 : 2;
            caps.maxImageCount = policy.images ? policy.images : 8;
            caps.currentExtent = {UINT32_MAX, UINT32_MAX};
            caps.minImageExtent = {1, 1};
            caps.maxImageExtent = {limit, limit};
            caps.maxImageArrayLayers = 1;
            caps.supportedTransforms = caps.currentTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
            caps.supportedCompositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
            caps.supportedUsageFlags = usage;
            if (version2) {
                auto *out = args.structure<VkSurfaceCapabilities2KHR>(a[2], VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_2_KHR);
                out->surfaceCapabilities = caps;
                args.put(a[2], *out);
            } else args.put(a[2], caps);
        }
        if (op == RVK_GetPhysicalDeviceSurfaceFormats2KHR) {
            uint32_t count = formatCount;
            if (a[3]) {
                count = std::min(count, *args.copy<uint32_t>(a[2]));
                auto *out = args.copy<VkSurfaceFormat2KHR>(a[3], count);
                for (uint32_t i = 0; i < count; ++i) {
                    VALID(out[i].sType == VK_STRUCTURE_TYPE_SURFACE_FORMAT_2_KHR);
                    out[i].surfaceFormat = formats[i];
                }
                if (count) VALID(!args.write(a[3], out, count * sizeof(*out)));
            }
            args.put(a[2], count);
            return count == formatCount ? VK_SUCCESS : VK_INCOMPLETE;
        }
        if (op == RVK_GetPhysicalDeviceSurfaceFormatsKHR)
            return enumerate(args, a[2], a[3], formats, formatCount);
        if (op == RVK_GetPhysicalDeviceSurfacePresentModesKHR)
            return enumerate(args, a[2], a[3], modes, modeCount);
        return VK_SUCCESS;
    }
    VALID(deviceID);
    if (op == RVK_QueuePresentKHR) {
        VALID(queueID && a[0] == queueID);
        auto *info = args.infos<VkPresentInfoKHR>(a[1], VK_STRUCTURE_TYPE_PRESENT_INFO_KHR);
        SUPPORTED(info->swapchainCount == 1);
        auto id = uintptr_t(*args.copy(info->pSwapchains));
        auto it = chains.find(id);
        if (it == chains.end() || !surfaces.count(it->second.surface)) return VK_ERROR_SURFACE_LOST_KHR;
        auto &chain = it->second;
        uint32_t index = *args.copy(info->pImageIndices);
        VALID(index < chain.images.size() && chain.acquired[index]);
        auto image = native<VkImage>(chain.images[index]);
        VkSubmitInfo wait{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        wait.waitSemaphoreCount = info->waitSemaphoreCount;
        wait.pWaitSemaphores = handles(args, info->pWaitSemaphores, wait.waitSemaphoreCount);
        std::vector<VkPipelineStageFlags> stages(wait.waitSemaphoreCount, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
        wait.pWaitDstStageMask = stages.data();
        const auto submit = DEVICE(vkQueueSubmit);
        const auto mode = chain.mode;
        const auto format = chain.format;
        const auto extent = chain.extent;
        const auto show = [&] {
            auto status = VkResult(queue([&] {
                if (wait.waitSemaphoreCount) {
                    if (auto result = submit(gpu.queue, 1, &wait, VK_NULL_HANDLE)) return result;
                }
                presenting = mode;
                return present(image, format, extent);
            }));
            // A busy monitor image is temporary. Keep the guest image acquired
            // and retry composition on the owner without consuming semaphores
            // twice or sleeping on the Qt event thread.
            if (status == VK_NOT_READY) {
                using namespace std::chrono;
                const auto deadline = steady_clock::now() + milliseconds(350);
                while (status == VK_NOT_READY && steady_clock::now() < deadline) {
                    std::this_thread::sleep_for(milliseconds(2));
                    status = VkResult(queue([&] { presenting = mode; return present(image, format, extent); }));
                }
                if (status == VK_NOT_READY) status = VK_ERROR_OUT_OF_DATE_KHR;
            }
            return status;
        };
        // The Mac's window can make this wait for its next image, up to a frame. Metal has no way to
        // only ask for one, so the guest's other threads go on recording meanwhile.
        const auto status = gpu.pictureRead ? build(args, {chain.images[index]}, show) : show();
        if (status != VK_SUCCESS && chain.access.release)
            queue([&] { chain.access.release(index); return VK_SUCCESS; });
        chain.acquired[index] = false;
        if (status == VK_SUCCESS) {
            releaseRetainedImage(false);
            if (displayedChain && displayedChain != id) chains.at(displayedChain).displayed = UINT32_MAX;
            displayedChain = id;
            chain.displayed = index;
            ++stats.presented;
        }
        if (info->pResults) args.put(uintptr_t(info->pResults), status);
        return status;
    }
    VALID(a[0] == deviceID);
    if (op == RVK_CreateSwapchainKHR) {
        auto *info = args.infos<VkSwapchainCreateInfoKHR>(a[1], VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR);
        const auto surface = uintptr_t(info->surface);
        if (!surfaces.count(surface)) return VK_ERROR_SURFACE_LOST_KHR;
        SUPPORTED(!a[2] && !info->flags && info->imageArrayLayers == 1 &&
            (info->presentMode == VK_PRESENT_MODE_FIFO_KHR ||
             (allowImmediate && info->presentMode == VK_PRESENT_MODE_IMMEDIATE_KHR) ||
             (allowMailbox && info->presentMode == VK_PRESENT_MODE_MAILBOX_KHR)) &&
            !(info->imageUsage & ~usage) &&
            info->compositeAlpha == VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR &&
            info->preTransform == VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR);
        sharing(args, gpu, *info, info->imageSharingMode); // the families are the card's from here on
        VALID(info->minImageCount >= 2 && info->minImageCount <= 8 && info->imageExtent.width &&
            info->imageExtent.width <= limit && info->imageExtent.height && info->imageExtent.height <= limit);
        if (std::none_of(formats, formats + formatCount, [&](auto candidate) {
                return candidate.format == info->imageFormat && candidate.colorSpace == info->imageColorSpace;
            })) return VK_ERROR_FORMAT_NOT_SUPPORTED;
        if (info->oldSwapchain) {
            auto old = chains.find(uintptr_t(info->oldSwapchain));
            VALID(old != chains.end() && old->second.surface == surface && !old->second.retired);
            old->second.retired = true;
        }
        const uint64_t id = ++last;
        auto &chain = chains[id];
        chain.surface = surface;
        chain.extent = info->imageExtent;
        chain.format = info->imageFormat;
        // A Vulkan request is a minimum, even when a user prefers fewer images.
        const uint32_t imageCount = ready_policy_images(policy, info->minImageCount);
        chain.acquired.resize(imageCount);
        chain.mode = ready_auto_present_mode(policy.mode, info->presentMode, lowLatency, canTear);
        std::fprintf(stderr, "READY_LINUX_WSI requested=%u images=%u guest_mode=%u policy=%s game=%s ready=%s low_latency=%d\n",
                     info->minImageCount, imageCount, unsigned(info->presentMode), ready_policy_mode_name(policy.mode),
                     ready_present_mode_name(info->presentMode), ready_present_mode_name(chain.mode), lowLatency);
        try {
            if (scanout) {
                std::vector<VkImage> frames;
                // Pass a fresh native description, never guest pNext, surface
                // or old-swapchain identifiers.
                VkSwapchainCreateInfoKHR request{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
                request.minImageCount = imageCount;
                request.presentMode = chain.mode;
                request.imageExtent = info->imageExtent;
                request.imageArrayLayers = 1;
                request.imageUsage = info->imageUsage | VK_IMAGE_USAGE_SAMPLED_BIT;
                request.imageFormat = info->imageFormat;
                request.imageColorSpace = info->imageColorSpace;
                request.imageSharingMode = info->imageSharingMode;
                request.queueFamilyIndexCount = info->queueFamilyIndexCount;
                request.pQueueFamilyIndices = info->pQueueFamilyIndices;
                const auto status = queue([&] {
                    chain.scanout = scanout(request, frames, chain.access);
                    return VK_SUCCESS;
                });
                REQUIRE(status == VK_SUCCESS, VkResult(status));
                if (chain.scanout) {
                    VALID(frames.size() >= imageCount && frames.size() <= 8 && bool(chain.access.acquire) == bool(chain.access.release));
                    chain.acquired.resize(frames.size());
                    for (auto image : frames) {
                        chain.images.push_back(add(image, id));
                        objects.at(chain.images.back()).format = chain.format;
                    }
                    args.put(a[3], id);
                    return VK_SUCCESS;
                }
            }
            std::vector<uint32_t> users(info->pQueueFamilyIndices, info->pQueueFamilyIndices + info->queueFamilyIndexCount);
            if (gpu.encoderFamily != VK_QUEUE_FAMILY_IGNORED && gpu.encoderFamily != gpu.family) {
                if (users.empty()) users.push_back(gpu.family);
                users.push_back(gpu.encoderFamily);
            }
            for (uint32_t i = 0; i < imageCount; ++i) {
                VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
                if (!users.empty()) {
                    ci.sharingMode = VK_SHARING_MODE_CONCURRENT;
                    ci.queueFamilyIndexCount = uint32_t(users.size());
                    ci.pQueueFamilyIndices = users.data();
                }
                ci.imageType = VK_IMAGE_TYPE_2D;
                ci.extent = {chain.extent.width, chain.extent.height, 1};
                ci.mipLevels = ci.arrayLayers = 1;
                ci.samples = VK_SAMPLE_COUNT_1_BIT;
                ci.format = chain.format;
                ci.usage = info->imageUsage | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
                if (ci.format == VK_FORMAT_B8G8R8A8_SRGB || ci.format == VK_FORMAT_R8G8B8A8_SRGB)
                    ci.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
                VkImage image{};
                auto result = DEVICE(vkCreateImage)(gpu.device, &ci, nullptr, &image);
                REQUIRE(result == VK_SUCCESS, result);
                chain.images.push_back(add(image, id));
                objects.at(chain.images.back()).format = chain.format;
                VkMemoryRequirements req{};
                DEVICE(vkGetImageMemoryRequirements)(gpu.device, image, &req);
                VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
                alloc.allocationSize = req.size;
                for (; alloc.memoryTypeIndex < gpu.memory.memoryTypeCount; ++alloc.memoryTypeIndex) {
                    if ((req.memoryTypeBits & (1u << alloc.memoryTypeIndex)) &&
                        (gpu.memory.memoryTypes[alloc.memoryTypeIndex].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) break;
                }
                REQUIRE(alloc.memoryTypeIndex < gpu.memory.memoryTypeCount, VK_ERROR_OUT_OF_DEVICE_MEMORY);
                VkDeviceMemory memory{};
                result = DEVICE(vkAllocateMemory)(gpu.device, &alloc, nullptr, &memory);
                REQUIRE(result == VK_SUCCESS, result);
                chain.memory.push_back(add(memory, id));
                result = DEVICE(vkBindImageMemory)(gpu.device, image, memory, 0);
                REQUIRE(result == VK_SUCCESS, result);
            }
            args.put(a[3], id);
        } catch (...) {
            releaseChain(id);
            throw;
        }
        return VK_SUCCESS;
    }
    if (op == RVK_DestroySwapchainKHR) {
        if (const auto it = chains.find(a[1]); it != chains.end())
            for (const auto image : std::vector<uint64_t>(it->second.images)) settle(args, image); // a present that still waits
        if (a[1]) releaseChain(a[1]);
        return VK_SUCCESS;
    }
    auto it = chains.find(a[1]);
    VALID(it != chains.end());
    auto &chain = it->second;
    if (op == RVK_GetSwapchainImagesKHR)
        return enumerate(args, a[2], a[3], chain.images.data(), uint32_t(chain.images.size()));
    if (op != RVK_AcquireNextImageKHR) return VK_ERROR_EXTENSION_NOT_PRESENT;
    if (chain.retired) return VK_ERROR_OUT_OF_DATE_KHR;
    VALID((a[3] || a[4]) && a[5]);
    VkSemaphore available = a[3] ? native<VkSemaphore>(a[3]) : VK_NULL_HANDLE;
    VkFence fence = a[4] ? native<VkFence>(a[4]) : VK_NULL_HANDLE;
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.signalSemaphoreCount = available ? 1 : 0;
    submit.pSignalSemaphores = available ? &available : nullptr;
    const auto fn = DEVICE(vkQueueSubmit);
    uint32_t index = UINT32_MAX;
    if (!chain.access.acquire) {
        uint32_t held = UINT32_MAX;
        for (uint32_t i = 0; i < chain.images.size(); ++i) {
            if (chain.acquired[i] || chain.displayed == i) continue;
            if (gpu.encoderRead && !gpu.encoderRead->wait(native<VkImage>(chain.images[i]), 0)) {
                held = i;
                continue;
            }
            index = i;
            break;
        }
        if (index == UINT32_MAX && held != UINT32_MAX &&
            gpu.encoderRead->wait(native<VkImage>(chain.images[held]), a[2])) index = held;
        if (index == UINT32_MAX) return a[2] ? VK_TIMEOUT : VK_NOT_READY;
    }
    const bool waits = bool(chain.access.wait);
    if (waits) {
        const auto lease = chain.scanout;
        const auto wait = chain.access.wait;
        if (const auto result = waitDriver(args, a[2], wait)) return result;
        VALID(chains.count(a[1]));
    }
    const auto status = VkResult(queue([&] {
        if (chain.access.acquire) {
            auto result = chain.access.acquire(waits ? 0 : a[2], chain.displayed, index);
            if (result != VK_SUCCESS) return result;
            if (index >= chain.images.size() || chain.acquired[index] || (!waits && index == chain.displayed))
                return VK_ERROR_OUT_OF_DATE_KHR;
        }
        // Signal the guest only once KMS has relinquished this exact image.
        auto result = fn(gpu.queue, 1, &submit, fence);
        if (result != VK_SUCCESS && chain.access.release) chain.access.release(index);
        return result;
    }));
    if (status != VK_SUCCESS) return status;
    try {
        args.put(a[5], index);
    } catch (...) {
        if (chain.access.release) queue([&] { chain.access.release(index); return VK_SUCCESS; });
        throw;
    }
    chain.acquired[index] = true;
    return VK_SUCCESS;
}

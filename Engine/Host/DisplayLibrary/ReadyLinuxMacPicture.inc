// SPDX-License-Identifier: GPL-3.0-only
// Part of DisplayLibrary.cpp, before Output: the picture of a Linux title that draws on the
// Mac's own GPU. The title's device and the layer in Ready's window are of the same GPU, so a
// frame reaches the layer without a codec and without a copy in memory: one blit into the next
// drawable, taken only when the frame is complete. All of it runs on the queue's owner, except
// the thread that waits until a frame is on the screen, for the statistics.
class ReadyLinuxMacPicture {
public:
    using Shown = std::function<void(uint64_t presented, uint64_t flip)>;

    static constexpr const char *extensions[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_KHR_PRESENT_ID_EXTENSION_NAME,
                                                 VK_KHR_PRESENT_WAIT_EXTENSION_NAME};
    // Before the device: what the statistics need of it.
    struct Features {
        VkPhysicalDevicePresentIdFeaturesKHR id{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR, nullptr, VK_TRUE};
        VkPhysicalDevicePresentWaitFeaturesKHR wait{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR, nullptr, VK_TRUE};
        void enable(VkDeviceCreateInfo &device)
        {
            wait.pNext = const_cast<void *>(device.pNext);
            id.pNext = &wait;
            device.pNext = &id;
        }
    };

    ReadyLinuxMacPicture(const ReadyDirectVulkanBinding &binding, VkDevice device, PFN_vkGetDeviceProcAddr resolve,
                         VkQueue queue, uint32_t family, void *layer, Shown shown)
        : binding(binding), device(device), resolve(resolve), queue(queue), shown(std::move(shown))
    {
        VkMetalSurfaceCreateInfoEXT target{VK_STRUCTURE_TYPE_METAL_SURFACE_CREATE_INFO_EXT};
        target.pLayer = static_cast<const CAMetalLayer *>(layer);
        check(instance<PFN_vkCreateMetalSurfaceEXT>("vkCreateMetalSurfaceEXT")(binding.instance, &target, nullptr, &surface),
              "surface of the Mac window");
        try {
            VkCommandPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr,
                VK_COMMAND_POOL_CREATE_TRANSIENT_BIT | VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, family};
            check(proc<PFN_vkCreateCommandPool>("vkCreateCommandPool")(device, &poolInfo, nullptr, &pool), "Mac picture commands");
            for (auto &frame : frames) {
                const VkCommandBufferAllocateInfo one{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, pool,
                                                      VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
                const VkFenceCreateInfo signaled{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, VK_FENCE_CREATE_SIGNALED_BIT};
                const VkSemaphoreCreateInfo semaphore{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
                const auto create = proc<PFN_vkCreateSemaphore>("vkCreateSemaphore");
                check(proc<PFN_vkAllocateCommandBuffers>("vkAllocateCommandBuffers")(device, &one, &frame.commands), "Mac picture commands");
                check(proc<PFN_vkCreateFence>("vkCreateFence")(device, &signaled, nullptr, &frame.done), "Mac picture fence");
                check(create(device, &semaphore, nullptr, &frame.ready), "Mac picture semaphore");
                check(create(device, &semaphore, nullptr, &frame.drawn), "Mac picture semaphore");
            }
            watcher = std::thread([this] { watch(); });
        } catch (...) {
            release();
            throw;
        }
    }

    ~ReadyLinuxMacPicture()
    {
        {
            std::lock_guard guard(lock);
            ended = true;
        }
        changed.notify_all();
        watcher.join();
        if (count) std::fprintf(stderr, "READY_LINUX_MAC frames=%llu shown=%llu\n", (unsigned long long)count, (unsigned long long)seen);
        release();
    }

    // Called in turn with show(), before an image it was given ends (ReadyLinuxTransfer::pictureRead).
    const std::function<void(VkImage)> read = [this](VkImage image) {
        for (const auto &frame : frames)
            if (frame.source == image) proc<PFN_vkWaitForFences>("vkWaitForFences")(device, 1, &frame.done, VK_TRUE, 5000000000ull);
    };

    // The guest's work for `image` is on the queue already. VK_NOT_READY: the window takes no picture now.
    VkResult show(VkImage image, VkFormat format, VkExtent2D size, VkPresentModeKHR mode)
    {
        const uint64_t entered = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        // As the guest wrote it: a blit between a linear and an sRGB format would convert the values.
        const bool srgb = format == VK_FORMAT_B8G8R8A8_SRGB || format == VK_FORMAT_R8G8B8A8_SRGB;
        const auto layerFormat = srgb ? VK_FORMAT_B8G8R8A8_SRGB : VK_FORMAT_B8G8R8A8_UNORM;
        // Metal has no mailbox. macOS composes a window, so without display sync the newest frame wins and nothing tears.
        const auto layerMode = ready_present_mode_waits(mode) ? VK_PRESENT_MODE_FIFO_KHR : VK_PRESENT_MODE_IMMEDIATE_KHR;
        if (!chain || layerFormat != chainFormat || layerMode != chainMode || size.width != extent.width || size.height != extent.height)
            if (const auto result = open(layerFormat, size, layerMode)) return result;
        auto &frame = frames[count % std::size(frames)];
        auto result = proc<PFN_vkWaitForFences>("vkWaitForFences")(device, 1, &frame.done, VK_TRUE, 5000000000ull);
        frame.source = VK_NULL_HANDLE;
        if (result) return result == VK_TIMEOUT ? VK_ERROR_DEVICE_LOST : result;
        uint32_t index = 0;
        result = acquire(device, chain, 0, frame.ready, VK_NULL_HANDLE, &index);
        if (result == VK_TIMEOUT) result = VK_NOT_READY;
        if (result == VK_NOT_READY) return result;
        if (result && result != VK_SUBOPTIMAL_KHR) return lost(result);
        if ((result = draw(frame, image, images[index], size))) return result;
        const uint64_t number = ++last;
        const VkPresentIdKHR id{VK_STRUCTURE_TYPE_PRESENT_ID_KHR, nullptr, 1, &number};
        const VkPresentInfoKHR info{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, &id, 1, &frame.drawn, 1, &chain, &index, nullptr};
        result = present(queue, &info);
        if (result && result != VK_SUBOPTIMAL_KHR) return lost(result); // suboptimal: the layer scales the picture to the window
        ++count;
        {
            std::lock_guard guard(lock);
            waiting.push_back({number, entered});
        }
        changed.notify_all();
        return VK_SUCCESS;
    }

private:
    struct Frame {
        VkCommandBuffer commands;
        VkFence done;
        VkSemaphore ready, drawn;
        VkImage source; // read by `commands`
    } frames[3]{};
    struct Entry { uint64_t number, entered; };
    const ReadyDirectVulkanBinding &binding;
    const VkDevice device;
    const PFN_vkGetDeviceProcAddr resolve;
    const VkQueue queue;
    const Shown shown;
    VkSurfaceKHR surface{};
    VkCommandPool pool{};
    VkSwapchainKHR chain{};
    VkFormat chainFormat{};
    VkPresentModeKHR chainMode{};
    VkExtent2D extent{};
    std::vector<VkImage> images;
    PFN_vkAcquireNextImageKHR acquire{};
    PFN_vkQueuePresentKHR present{};
    uint64_t count = 0, last = 0;
    std::thread watcher;
    std::mutex lock;                 // the rest
    std::condition_variable changed;
    std::deque<Entry> waiting;       // of `chain`
    bool ended = false, busy = false;
    uint64_t seen = 0;

    template<typename Fn> Fn instance(const char *name) const
    {
        return require(reinterpret_cast<Fn>(binding.get_instance_proc_addr(binding.instance, name)), name);
    }
    template<typename Fn> Fn proc(const char *name) const { return require(reinterpret_cast<Fn>(resolve(device, name)), name); }

    VkResult open(VkFormat format, VkExtent2D size, VkPresentModeKHR mode)
    {
        close();
        VkSwapchainCreateInfoKHR info{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
        info.surface = surface;
        info.minImageCount = 3;
        info.imageFormat = format;
        info.imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
        info.imageExtent = size;
        info.imageArrayLayers = 1;
        info.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        info.preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
        info.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
        info.presentMode = mode;
        info.clipped = VK_TRUE;
        if (const auto result = proc<PFN_vkCreateSwapchainKHR>("vkCreateSwapchainKHR")(device, &info, nullptr, &chain)) return result;
        const auto list = proc<PFN_vkGetSwapchainImagesKHR>("vkGetSwapchainImagesKHR");
        uint32_t number = 0;
        list(device, chain, &number, nullptr);
        images.resize(number);
        if (const auto result = list(device, chain, &number, images.data())) return result;
        acquire = proc<PFN_vkAcquireNextImageKHR>("vkAcquireNextImageKHR");
        present = proc<PFN_vkQueuePresentKHR>("vkQueuePresentKHR");
        chainFormat = format;
        chainMode = mode;
        extent = size;
        last = 0;
        std::fprintf(stderr, "READY_LINUX_MAC extent=%ux%u format=%u mode=%s images=%u\n", size.width, size.height, unsigned(format),
                     ready_present_mode_name(mode), number);
        return VK_SUCCESS;
    }

    // The next picture opens the window's images again.
    VkResult lost(VkResult result)
    {
        close();
        return result;
    }

    void close()
    {
        if (!chain) return;
        {
            std::unique_lock guard(lock); // the thread waits in slices
            waiting.clear();
            changed.wait(guard, [this] { return !busy; });
        }
        proc<PFN_vkQueueWaitIdle>("vkQueueWaitIdle")(queue);
        proc<PFN_vkDestroySwapchainKHR>("vkDestroySwapchainKHR")(device, chain, nullptr);
        chain = VK_NULL_HANDLE;
    }

    void release()
    {
        close();
        if (pool) proc<PFN_vkQueueWaitIdle>("vkQueueWaitIdle")(queue);
        for (auto &frame : frames) {
            if (frame.done) proc<PFN_vkDestroyFence>("vkDestroyFence")(device, frame.done, nullptr);
            for (auto semaphore : {frame.ready, frame.drawn})
                if (semaphore) proc<PFN_vkDestroySemaphore>("vkDestroySemaphore")(device, semaphore, nullptr);
        }
        if (pool) proc<PFN_vkDestroyCommandPool>("vkDestroyCommandPool")(device, pool, nullptr);
        instance<PFN_vkDestroySurfaceKHR>("vkDestroySurfaceKHR")(binding.instance, surface, nullptr);
    }

    VkResult draw(Frame &frame, VkImage image, VkImage target, VkExtent2D size)
    {
        const VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        if (const auto result = proc<PFN_vkBeginCommandBuffer>("vkBeginCommandBuffer")(frame.commands, &begin)) return result;
        const auto transition = proc<PFN_vkCmdPipelineBarrier>("vkCmdPipelineBarrier");
        VkImageMemoryBarrier barriers[2]{{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER}, {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER}};
        for (auto &barrier : barriers) {
            barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        }
        barriers[0].image = image; // the layout in which ReadyLinuxVulkan leaves a presented picture
        barriers[0].oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        barriers[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        barriers[0].srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        barriers[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        barriers[1].image = target;
        barriers[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        barriers[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        transition(frame.commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 2, barriers);
        VkImageBlit whole{};
        whole.srcSubresource = whole.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        whole.srcOffsets[1] = whole.dstOffsets[1] = {int32_t(size.width), int32_t(size.height), 1};
        proc<PFN_vkCmdBlitImage>("vkCmdBlitImage")(frame.commands, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, target,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &whole, VK_FILTER_NEAREST); // also from RGBA to the layer's BGRA
        std::swap(barriers[0].oldLayout, barriers[0].newLayout);
        barriers[0].srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        barriers[0].dstAccessMask = VK_ACCESS_MEMORY_READ_BIT;
        barriers[1].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        barriers[1].newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        barriers[1].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        barriers[1].dstAccessMask = 0;
        transition(frame.commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 2, barriers);
        if (const auto result = proc<PFN_vkEndCommandBuffer>("vkEndCommandBuffer")(frame.commands)) return result;
        const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
        const VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 1, &frame.ready, &stage, 1, &frame.commands, 1, &frame.drawn};
        proc<PFN_vkResetFences>("vkResetFences")(device, 1, &frame.done);
        frame.source = image;
        return proc<PFN_vkQueueSubmit>("vkQueueSubmit")(queue, 1, &submit, frame.done);
    }

    void watch()
    {
        pthread_setname_np("Ready picture shown");
        const auto wait = proc<PFN_vkWaitForPresentKHR>("vkWaitForPresentKHR");
        std::unique_lock guard(lock);
        while (!ended) {
            if (waiting.empty()) { changed.wait(guard); continue; }
            const auto entry = waiting.front();
            const auto current = chain; // close() waits for `busy` before it ends
            busy = true;
            guard.unlock();
            const auto result = wait(device, current, entry.number, 100000000);
            const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            if (result == VK_SUCCESS && shown) shown(entry.entered, now);
            guard.lock();
            busy = false;
            seen += result == VK_SUCCESS;
            if (result != VK_TIMEOUT && !waiting.empty() && waiting.front().number == entry.number) waiting.pop_front();
            changed.notify_all();
        }
    }
};

// SPDX-License-Identifier: GPL-3.0-only
// Part of Output: a Linux title on the monitor of the card's owner. The pictures go
// through ReadyPortPresent.h. Only the Qt thread submits and presents. The waits for the
// GPU and for the monitor are on the port's threads and on the guest's.

    ReadyPort *port = nullptr;
    struct PortPlane { ReadyPortChain *chain; uint32_t index; VkPresentModeKHR mode; };
    std::mutex portLock;
    std::map<VkImage, PortPlane> ports; // who acquired an image last. Two swapchains can have the same ones

    // False while there is no monitor.
    bool portMode()
    {
        ReadyScanoutMode mode{};
        const int status = runtime.portApi->mode(port, 0, &mode, nullptr);
        extent = mode.width ? VkExtent2D{mode.width, mode.height} : VkExtent2D{1920, 1080};
        refreshMilliHz = mode.refresh_millihz ? mode.refresh_millihz : 60000;
        return !status;
    }

    void startPort()
    {
        port = runtime.portApi->create(runtime.scanoutPort);
        if (!port) throw std::runtime_error("the monitor of the card's owner");
        start();
        std::fprintf(stderr, "READY_DISPLAY_LIBRARY monitor=%d mode=%ux%u@%u owner=shared\n", portMode(), extent.width, extent.height, refreshMilliHz);
    }

    ReadyLinuxVulkan::Scanout portScanout()
    {
        const auto policy = ready_linux_kms_policy();
        return [this, policy](const VkSwapchainCreateInfoKHR &info, std::vector<VkImage> &frames,
                              ReadyLinuxVulkan::ScanoutAccess &access) -> std::shared_ptr<void> {
            const auto *api = runtime.portApi;
            const ReadyPortDevice target{runtime.binding.instance, runtime.binding.physical_device, device,
                runtime.binding.get_instance_proc_addr, resolve, render, family, nullptr, nullptr, nullptr};
            const ReadyPortEvents events{this, nullptr, nullptr, [](void *context, uint32_t, uint64_t presented, uint64_t flip) {
                auto &self = *static_cast<Output *>(context);
                std::lock_guard guard(self.flipLock);
                if (flip && self.titleCounters) self.runtime.statsApi->flipped(self.titleCounters, presented, flip);
            }};
            ReadyPortChain *chain = nullptr;
            check(api->swapchain(port, &target, &info, policy, &events, &chain), "swapchain on the owner's monitor");
            std::shared_ptr<void> lease(chain, [this](ReadyPortChain *old) {
                {
                    std::lock_guard guard(portLock);
                    for (auto it = ports.begin(); it != ports.end();) it = it->second.chain == old ? ports.erase(it) : std::next(it);
                }
                runtime.portApi->release(old);
            });
            const VkImage *images;
            frames.assign(api->images(chain, &images), VK_NULL_HANDLE); // one more than asked for, where the library needs it
            if (frames.size() < info.minImageCount) throw VulkanFailure(VK_ERROR_INITIALIZATION_FAILED, "swapchain images");
            std::copy_n(images, frames.size(), frames.begin());
            access.wait = [api, chain](uint64_t timeout) { return api->wait(chain, timeout); };
            access.acquire = [this, api, chain, frames, mode = info.presentMode](uint64_t timeout, uint32_t, uint32_t &index) {
                const auto result = api->acquire(chain, timeout, &index);
                if (result != VK_SUCCESS) return result;
                std::lock_guard guard(portLock);
                ports[frames[index]] = {chain, index, mode};
                return result;
            };
            access.release = [api, chain](uint32_t index) { api->cancel(chain, index); };
            return lease;
        };
    }

    // The title's waits and drawing are on the queue already.
    VkResult presentPort(VkImage image, VkExtent2D size)
    {
        PortPlane plane;
        {
            std::lock_guard guard(portLock);
            const auto found = ports.find(image);
            if (found == ports.end()) return VK_ERROR_OUT_OF_DATE_KHR;
            plane = found->second;
        }
        (void)portMode();
        const auto result = runtime.portApi->present(plane.chain, plane.index, plane.mode, 0, nullptr,
                                                     clock_gettime_nsec_np(CLOCK_UPTIME_RAW), false);
        if (!result && titleCounters) runtime.statsApi->presented(titleCounters, size, extent, refreshMilliHz);
        return result;
    }

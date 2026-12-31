// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "../bridge/ReadyLinuxResident.h"
#include "../bridge/ReadyLinuxTransfer.hpp"
#include <functional>
#include <memory>
#include <string>
#include <vector>

struct ReadyLinuxFeatures;

// Host-only Vulkan state. Queue operations run on the resident render
// thread. Other calls run in the calling guest's native dispatch frame.
class ReadyLinuxVulkan {
public:
    // Available only on an owner guest thread. No host address crosses the wire.
    using Alias = int (*)(uint64_t guest, uint64_t bytes, void *native, int attach);
    using QueueWork = std::function<int32_t()>;
    using QueueOwner = std::function<int32_t(QueueWork)>;
    // A native KMS lease owns the images, memory and framebuffers as a unit.
    // With deferred flips KMS, not the guest, decides which image is writable.
    // These callbacks run on the queue owner and borrow the chain lease.
    struct ScanoutAccess {
        std::function<VkResult(uint64_t timeout, uint32_t previous, uint32_t &index)> acquire;
        std::function<void(uint32_t index)> release;
        // Optional, for a lease that any thread can wait for: the owner's queue stays
        // free meanwhile. acquire then decides alone which image is writable.
        std::function<VkResult(uint64_t timeout)> wait;
    };
    using Scanout = std::function<std::shared_ptr<void>(const VkSwapchainCreateInfoKHR &,
                                                       std::vector<VkImage> &, ScanoutAccess &)>;
    using Present = std::function<VkResult(VkImage, VkFormat, VkExtent2D)>;
    struct Stats { uint32_t draws, submits, reads, allocations, outstanding, failures, presented, poolMisses, poolRecovered; };
    ReadyLinuxVulkan(VkInstance instance, PFN_vkGetInstanceProcAddr resolve, VkPhysicalDevice physical,
                     const ReadyLinuxTransfer &gpu, QueueOwner queue, Present present = {},
                     const ReadyLinuxFeatures *features = nullptr, ReadyLinuxSnapshot snapshot = nullptr,
                     std::function<bool()> cancelled = {}, ReadyLinuxGuard guard = nullptr, Alias alias = nullptr,
                     Scanout scanout = {}, bool immediate = false,
                     bool planeFormat = false); // offer only BGRA8, what the shared owner's plane reads
    ~ReadyLinuxVulkan();
    int32_t dispatch(ReadyLinuxMessage &message, const ReadyLinuxMemory &memory) noexcept;
    // Memory that the owner made and a guest names by number, as Linux names a
    // dma-buf by its descriptor. The lease keeps it while the guest has it.
    // Without imports() the guest sees none of the extensions about it.
    // `tiled`: the device has VK_EXT_image_drm_format_modifier, so BGRA images
    // are not only linear, and the guest hears what the driver offers.
    struct Import {
        VkDeviceMemory memory{};
        uint64_t bytes = 0;
        uint32_t types = 0;
        std::shared_ptr<void> lease;
    };
    void imports(std::function<Import(uint64_t)> find, bool tiled = false);
    // Who calls Vulkan, as the guest's instance says it. A driver can go by this:
    // NVIDIA's gives vkd3d descriptors and samplers that DXVK cannot use.
    struct Application {
        std::string name, engine;
        uint32_t version = 0, engineVersion = 0, api = 0;
        bool operator==(const Application &other) const {
            return name == other.name && engine == other.engine && version == other.version &&
                engineVersion == other.engineVersion && api == other.api;
        }
    };
    struct Native {
        VkInstance instance{};
        PFN_vkGetInstanceProcAddr resolve{};
        VkPhysicalDevice physical{};
        ReadyLinuxTransfer gpu{};
        const ReadyLinuxFeatures *features = nullptr;
    };
    // For an owner that serves one process alone. The guest then has what it has on
    // Linux: an instance that says its name, and for each vkCreateDevice a device that
    // nothing used before. The owner opens them on its queue thread, first only the
    // instance. It keeps the last ones until the next call, which ends them.
    using Open = std::function<VkResult(const Application &, bool device, Native &)>;
    void opens(Open open);
    Stats statistics() const;
    // Inside a Present callback: the mode Ready uses for that frame. A game's VSync
    // decides it in automatic presentation (Host/DirectVulkan/ReadyAutoPresent.h).
    static VkPresentModeKHR presentMode();

private:
    struct State;
    std::unique_ptr<State> state;
};

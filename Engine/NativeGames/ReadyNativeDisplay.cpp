// SPDX-License-Identifier: GPL-3.0-only
#include "ReadyNativeDisplay.h"
#include "ReadyTelemetry.h"
#include <chrono>
#include <cstdio>
#include "../Host/DirectVulkan/ReadyPortPresent.h"
#include <condition_variable>
#include <dlfcn.h>
#include <memory>
#include <mutex>

// A game client of the existing monitor owner. ReadyPort handles scaling,
// presentation behind the library's menu and the final handoff to the owner.
// Its record callback runs inline in present(), before its one queue submit.
struct ReadyNativeDisplay {
    const ReadyPortAPI *api = nullptr;
    ReadyPort *port = nullptr;
    ReadyPortDevice gpu{};
    ReadyPortChain *chain = nullptr;
    const VkImage *images = nullptr;
    uint32_t count = 0, epoch = 0;
    VkExtent2D extent{};
    PFN_vkCmdPipelineBarrier barrier = nullptr;
    PFN_vkCmdCopyImage copy = nullptr;
    VkImage source = VK_NULL_HANDLE;
    VkImageLayout home = VK_IMAGE_LAYOUT_UNDEFINED;
    std::mutex lock;
    std::condition_variable done;
    uint64_t submitted = 0, completed = 0;
    VkResult status = VK_NOT_READY;
    ReadyTelemetryShared *counters = ready_telemetry_shared();
    uint64_t flips = 0, discarded = 0, first = 0, last = 0;
    uint32_t refresh = 0;

    static void ended(void *context, uint32_t, uint64_t, uint64_t stamp)
    {
        auto &d = *static_cast<ReadyNativeDisplay *>(context);
        std::lock_guard guard(d.lock);
        if (!stamp) {
            ++d.discarded;
            return;
        }
        if (!d.first) d.first = stamp;
        ++d.flips;
        d.last = stamp;
        if (d.counters) {
            ready_telemetry_record_frame(d.counters, stamp);
            ReadyTelemetryStreamFrame entry{};
            entry.shown_ns = stamp;
            ready_telemetry_record_stream(d.counters, &entry);
        }
    }

    ~ReadyNativeDisplay()
    {
        if (chain) api->release(chain); // drains all callbacks
        if (submitted) {
            const double rate = last > first ? (flips - 1) * 1.0e9 / double(last - first) : 0.;
            fprintf(stderr, "READY_NATIVE_DISPLAY submitted=%llu flips=%llu unseen=%llu measured_hz=%.3f\n",
                    (unsigned long long)submitted, (unsigned long long)flips, (unsigned long long)discarded, rate);
        }
        if (port) {
            api->device_gone(port, gpu.device);
            api->destroy(port);
        }
    }

    static void record(void *context, VkCommandBuffer cmd, uint32_t index, bool after)
    {
        if (after) return;
        auto &d = *static_cast<ReadyNativeDisplay *>(context);
        VkImageMemoryBarrier move[2]{};
        for (auto &step : move) {
            step.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            step.srcQueueFamilyIndex = step.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            step.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        }
        auto &read = move[0];
        read.image = d.source;
        read.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        read.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        read.oldLayout = d.home;
        read.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        auto &write = move[1];
        write.image = d.images[index];
        write.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        write.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        write.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        d.barrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                  0, 0, nullptr, 0, nullptr, 2, move);

        const VkImageSubresourceLayers layer{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        const VkImageCopy region{layer, {}, layer, {}, {d.extent.width, d.extent.height, 1}};
        d.copy(cmd, read.image, read.newLayout, write.image, write.newLayout, 1, &region);

        // Restore the runtime's layout before it can use the texture again.
        // The port expects PRESENT_SRC, then releases to EXTERNAL itself.
        read.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        read.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        read.oldLayout = read.newLayout;
        read.newLayout = d.home;
        write.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        write.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT;
        write.oldLayout = write.newLayout;
        write.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        d.barrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                  0, 0, nullptr, 0, nullptr, 2, move);
    }

    static void drawn(void *context, uint32_t, uint64_t tag, VkResult result)
    {
        auto &d = *static_cast<ReadyNativeDisplay *>(context);
        std::lock_guard guard(d.lock);
        d.completed = tag;
        d.status = result;
        d.done.notify_one();
    }

    bool resize(uint32_t width, uint32_t height, uint32_t current)
    {
        if (chain && extent.width == width && extent.height == height && epoch == current) return true;
        if (chain) api->release(chain);
        chain = nullptr;
        extent = {width, height};
        epoch = current;
        VkSwapchainCreateInfoKHR info{};
        info.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
        info.minImageCount = 3;
        info.imageFormat = VK_FORMAT_B8G8R8A8_UNORM;
        info.imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
        info.imageExtent = extent;
        info.imageArrayLayers = 1;
        info.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
        info.presentMode = VK_PRESENT_MODE_FIFO_KHR;
        auto policy = ready_presentation_policy();
        if (!policy.images) policy.images = 3;
        if (!policy.queue) policy.queue = 1;
        if (!policy.flight) policy.flight = 2;
        if (!policy.mode) policy.mode = READY_MODE_FIFO;
        if (!policy.async_mode) policy.async_mode = READY_ASYNC_ON;
        const ReadyPortEvents events{this, record, drawn, ended};
        if (api->swapchain(port, &gpu, &info, policy, &events, &chain) != VK_SUCCESS || !chain) return false;
        count = api->images(chain, &images);
        if (!images || !count) return false;
        if (counters) {
            const ReadyTelemetryStreamInfo info{READY_STREAM_DISPLAY, 0, width, height, width, height,
                refresh / 1000., 0, 0};
            ready_telemetry_publish_stream_info(counters, &info);
        }
        return true;
    }

    bool present(VkImage image, VkImageLayout layout, uint32_t width, uint32_t height)
    {
        if (!image || !width || !height || width > 16384 || height > 16384 ||
            layout == VK_IMAGE_LAYOUT_UNDEFINED || layout == VK_IMAGE_LAYOUT_PREINITIALIZED) return false;
        ReadyScanoutMode mode{};
        if (api->mode(port, 0, &mode, nullptr) || mode.compositor || !mode.width || !mode.height) return false;
        refresh = mode.refresh_millihz;
        if (!resize(width, height, mode.epoch)) return false;
        uint32_t index = 0;
        if (api->acquire(chain, 2000000000, &index) != VK_SUCCESS) return false;
        if (index >= count || !images[index] || images[index] == image) {
            api->cancel(chain, index);
            return false;
        }
        source = image;
        home = layout;
        const auto tag = ++submitted;
        if (api->present(chain, index, VK_PRESENT_MODE_FIFO_KHR, 0, nullptr, tag, true) != VK_SUCCESS) {
            api->cancel(chain, index);
            // An asynchronous error can race a successful queue submission.
            // Drain the port before allowing the caller to drop the texture.
            api->release(chain);
            chain = nullptr;
            source = VK_NULL_HANDLE;
            return false;
        }
        // The port owns the fence, handles timeout/device loss, and calls
        // drawn before showing. Do not retain the game image for a vblank.
        std::unique_lock guard(lock);
        if (!done.wait_for(guard, std::chrono::seconds(5), [this, tag] { return completed == tag; })) {
            guard.unlock();
            api->release(chain);
            chain = nullptr;
            source = VK_NULL_HANDLE;
            return false;
        }
        source = VK_NULL_HANDLE;
        return status == VK_SUCCESS;
    }
};

extern "C" ReadyNativeDisplay *ready_native_display_create(void *presentLib, void *clientLib,
    VkInstance instance, VkPhysicalDevice physical, VkDevice device, PFN_vkGetInstanceProcAddr gipa,
    PFN_vkGetDeviceProcAddr gdpa, VkQueue queue, uint32_t family)
{
    if (!presentLib || !clientLib || !instance || !physical || !device || !gipa || !gdpa || !queue) return nullptr;
    const auto get = reinterpret_cast<decltype(&ready_port_api_v1)>(dlsym(presentLib, "ready_port_api_v1"));
    const auto open = reinterpret_cast<ReadyOpenScanoutPort>(dlsym(clientLib, READY_SCANOUT_PORT_SYMBOL));
    if (!get || !open) return nullptr;
    auto d = std::make_unique<ReadyNativeDisplay>();
    d->api = get();
    d->gpu = {instance, physical, device, gipa, gdpa, queue, family, nullptr, nullptr, nullptr};
    d->barrier = reinterpret_cast<PFN_vkCmdPipelineBarrier>(gdpa(device, "vkCmdPipelineBarrier"));
    d->copy = reinterpret_cast<PFN_vkCmdCopyImage>(gdpa(device, "vkCmdCopyImage"));
    if (!d->barrier || !d->copy || !d->api || !(d->port = d->api->create(open))) return nullptr;
    ReadyScanoutMode mode{};
    if (d->api->mode(d->port, 1000, &mode, nullptr) || mode.compositor || !mode.width || !mode.height) return nullptr;
    return d.release();
}

extern "C" bool ready_native_display_present(ReadyNativeDisplay *d, VkImage source, VkImageLayout homeLayout,
                                             uint32_t width, uint32_t height)
{
    return d && d->present(source, homeLayout, width, height);
}

extern "C" void ready_native_display_destroy(ReadyNativeDisplay *d) { delete d; }

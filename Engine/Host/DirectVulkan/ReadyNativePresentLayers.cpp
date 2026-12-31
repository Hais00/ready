// SPDX-License-Identifier: GPL-3.0-only
#include "ReadyNativePresentLayers.h"
#include "ReadyPresentPainter.h"
#include "ReadyKmsSwapchain.h"
#include "ReadyHUDMailbox.hpp"

#include <array>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <string>
#include <sys/event.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

namespace {
struct Update {
    std::vector<uint8_t> bytes;
    ReadyPresentLayers layers = {};
    uint64_t revision = 0;
    bool visible = false;
};

// The publisher replaces the file atomically. Only this worker touches the
// filesystem. Present can skip an update while the worker is publishing it.
class LayerReader {
public:
    explicit LayerReader(const char *file) : path(file) {}
    ~LayerReader()
    {
        if (worker.joinable()) {
            struct kevent stop;
            EV_SET(&stop, 1, EVFILT_USER, 0, NOTE_TRIGGER, 0, nullptr);
            while (kevent(events, &stop, 1, nullptr, 0, nullptr) < 0 && errno == EINTR) {}
            worker.join();
        }
        if (events >= 0) close(events);
        if (directory >= 0) close(directory);
    }

    bool start()
    {
        const auto slash = path.rfind('/');
        std::string parent = ".";
        if (slash != std::string::npos) parent = path.substr(0, slash ? slash : 1);
        directory = open(parent.c_str(), O_EVTONLY | O_DIRECTORY | O_CLOEXEC);
        if (directory < 0) return false;
        events = kqueue();
        if (events < 0 || fcntl(events, F_SETFD, FD_CLOEXEC) < 0) return false;
        struct kevent changes[2];
        EV_SET(&changes[0], static_cast<uintptr_t>(directory), EVFILT_VNODE, EV_ADD | EV_CLEAR,
               NOTE_WRITE | NOTE_DELETE | NOTE_RENAME | NOTE_REVOKE, 0, nullptr);
        EV_SET(&changes[1], 1, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, nullptr);
        if (kevent(events, changes, 2, nullptr, 0, nullptr) < 0) return false;
        worker = std::thread([this] { run(); });
        return true;
    }

    void update(std::shared_ptr<const Update> &current)
    {
        if (seen == generation.load(std::memory_order_acquire)) return;
        std::unique_lock lock(mutex, std::try_to_lock);
        if (!lock.owns_lock()) return;
        current = latest;
        seen = generation.load(std::memory_order_relaxed);
    }

private:
    void run()
    {
        for (;;) {
            publishUpdate();
            struct kevent event;
            int count;
            do { count = kevent(events, nullptr, 0, &event, 1, nullptr); } while (count < 0 && errno == EINTR);
            if (count != 1 || event.filter == EVFILT_USER) break;
        }
    }

    void publishUpdate()
    {
        std::shared_ptr<const Update> next;
        try { next = readUpdate(); }
        catch (const std::bad_alloc &) { return; }
        if (!next) return;
        std::lock_guard lock(mutex);
        latest = std::move(next);
        generation.fetch_add(1, std::memory_order_release);
    }

    std::shared_ptr<const Update> readUpdate()
    {
        const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
        if (fd < 0) {
            if (errno != ENOENT || !published) return {};
            published = false;
            inode = 0;
            return std::make_shared<Update>();
        }
        struct File { int fd; ~File() { close(fd); } } file{fd};
        struct stat info = {};
        if (fstat(file.fd, &info) || !S_ISREG(info.st_mode) || info.st_size <= 0 ||
            info.st_size > READY_PRESENT_LAYER_PACKET_LIMIT ||
            (inode == info.st_ino && modified.tv_sec == info.st_mtimespec.tv_sec &&
             modified.tv_nsec == info.st_mtimespec.tv_nsec)) return {};
        auto next = std::make_shared<Update>();
        next->bytes.resize(static_cast<size_t>(info.st_size));
        size_t used = 0;
        while (used < next->bytes.size()) {
            const ssize_t count = read(file.fd, next->bytes.data() + used, next->bytes.size() - used);
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) break;
            used += static_cast<size_t>(count);
        }
        inode = info.st_ino;
        modified = info.st_mtimespec;
        if (used != next->bytes.size() ||
            !ready_present_layers_decode(next->bytes.data(), used, &next->layers)) return {};
        for (uint32_t index = 0; index < next->layers.count && !next->visible; ++index) {
            ReadyPresentLayerRect rect;
            next->visible = ready_present_layer_clip(&next->layers.layers[index], next->layers.width,
                                                     next->layers.height, &rect);
        }
        published = true;
        next->revision = ++revision;
        return next;
    }

    std::string path;
    std::mutex mutex;
    std::shared_ptr<const Update> latest;
    std::atomic_uint64_t generation{0};
    uint64_t seen = 0;
    int events = -1;
    int directory = -1;
    bool published = false;
    ino_t inode = 0;
    timespec modified = {};
    uint64_t revision = 0;
    std::thread worker;
};
}

struct ReadyNativePresentLayers {
    struct Frame {
        VkCommandBuffer commands = VK_NULL_HANDLE;
        VkSemaphore ready = VK_NULL_HANDLE;
        VkFence finished = VK_NULL_HANDLE;
        uint64_t reusableRevision = 0;
    };

    ReadyNativePresentLayers(const char *path, VkDevice device, PFN_vkGetDeviceProcAddr resolve,
                            const VkPhysicalDeviceMemoryProperties &memory, VkSwapchainKHR swapchain,
                            VkFormat format, VkExtent2D extent)
        : device(device), resolve(resolve), memory(memory), swapchain(swapchain), format(format), extent(extent), sceneKey(path), reader(path), tracing(std::getenv("READY_PRESENT_LAYERS_TRACE") != nullptr) {}

    ~ReadyNativePresentLayers()
    {
        if (submitted) proc<PFN_vkDeviceWaitIdle>("vkDeviceWaitIdle")(device);
        if (channel && (draws || channel->failed)) {
            std::fprintf(stderr, "READY_HUD_ATLAS draws=%llu uploads=%llu glyph_uploads=%llu bytes=%llu cached=%llu skipped=%llu failed=%u\n",
                (unsigned long long)draws, (unsigned long long)uploads, (unsigned long long)atlasUploads,
                (unsigned long long)bytes, (unsigned long long)reused, (unsigned long long)skips, unsigned(channel->failed.load()));
        }
        atlasPainter.reset();
        painter.reset();
        for (const auto &frame : frames) {
            if (frame.finished) proc<PFN_vkDestroyFence>("vkDestroyFence")(device, frame.finished, nullptr);
            if (frame.ready) proc<PFN_vkDestroySemaphore>("vkDestroySemaphore")(device, frame.ready, nullptr);
        }
        if (pool) proc<PFN_vkDestroyCommandPool>("vkDestroyCommandPool")(device, pool, nullptr);
    }

    template<typename Fn> Fn proc(const char *name) const { return reinterpret_cast<Fn>(resolve(device, name)); }

    // Initialize bookkeeping only. Upload buffers and the painter are built
    // when the first visible packet arrives.
    bool initialize(uint32_t family, const VkImage *targets, uint32_t count)
    {
        fenceStatus = proc<PFN_vkGetFenceStatus>("vkGetFenceStatus");
        resetFences = proc<PFN_vkResetFences>("vkResetFences");
        if (!fenceStatus || !resetFences || !reader.start()) return false;
        if (targets) {
            images.assign(targets, targets + count);
        } else {
            const auto getImages = proc<PFN_vkGetSwapchainImagesKHR>("vkGetSwapchainImagesKHR");
            if (!getImages || getImages(device, swapchain, &count, nullptr) != VK_SUCCESS || !count) return false;
            images.resize(count);
            if (getImages(device, swapchain, &count, images.data()) != VK_SUCCESS) return false;
            images.resize(count);
        }
        if (!count) return false;
        frames.resize(count);
        const VkCommandPoolCreateInfo poolInfo = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr,
            VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, family};
        if (proc<PFN_vkCreateCommandPool>("vkCreateCommandPool")(device, &poolInfo, nullptr, &pool) != VK_SUCCESS) return false;
        const VkCommandBufferAllocateInfo allocation = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr,
            pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, count};
        std::vector<VkCommandBuffer> commands(count);
        if (proc<PFN_vkAllocateCommandBuffers>("vkAllocateCommandBuffers")(device, &allocation, commands.data()) != VK_SUCCESS) return false;
        const VkFenceCreateInfo fence = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, VK_FENCE_CREATE_SIGNALED_BIT};
        const VkSemaphoreCreateInfo semaphore = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        for (uint32_t image = 0; image < count; ++image) {
            auto &frame = frames[image];
            frame.commands = commands[image];
            if (proc<PFN_vkCreateFence>("vkCreateFence")(device, &fence, nullptr, &frame.finished) != VK_SUCCESS ||
                proc<PFN_vkCreateSemaphore>("vkCreateSemaphore")(device, &semaphore, nullptr, &frame.ready) != VK_SUCCESS) return false;
        }
        return true;
    }

    // Into the image's own command buffer. Its former paint has finished.
    VkResult recordLayers(uint32_t image, bool atlas, const ReadyHUDImage *source, ReadyPresentLayers &next,
                          uint64_t &version, bool &recorded)
    {
        auto &frame = frames[image];
        if (!painter) {
            painter = std::make_unique<ReadyPresentPainter>(device, resolve, memory, extent);
            if (!painter->initialize(format, images.data(), static_cast<uint32_t>(images.size()))) {
                painter.reset();
                failed = true;
                return VK_SUCCESS;
            }
        }
        frame.reusableRevision = 0;
        if (proc<PFN_vkResetCommandBuffer>("vkResetCommandBuffer")(frame.commands, 0) != VK_SUCCESS)
            return VK_ERROR_DEVICE_LOST;
        const VkCommandBufferBeginInfo begin = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr,
            VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        if (proc<PFN_vkBeginCommandBuffer>("vkBeginCommandBuffer")(frame.commands, &begin) != VK_SUCCESS)
            return VK_ERROR_DEVICE_LOST;
        VkImageMemoryBarrier transition = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        transition.oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        transition.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        transition.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        transition.srcQueueFamilyIndex = transition.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        transition.image = images[image];
        transition.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        const auto barrier = proc<PFN_vkCmdPipelineBarrier>("vkCmdPipelineBarrier");
        barrier(frame.commands, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                0, 0, nullptr, 0, nullptr, 1, &transition);
        if (source) {
            next.width = extent.width;
            next.height = extent.height;
            next.count = 1;
            next.layers[0] = {source->x, source->y, source->width, source->height, 0};
            next.pixel_bytes = source->width * source->height * 4;
        }
        version = source ? hudVersion + 1 : hudVersion;
        recorded = painter->record(frame.commands, image, atlas ? next : packet->layers,
            atlas ? version : packet->revision, source ? source->image : VK_NULL_HANDLE,
            source ? source->layout : VK_IMAGE_LAYOUT_UNDEFINED);
        transition.oldLayout = transition.newLayout;
        transition.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        transition.srcAccessMask = transition.dstAccessMask;
        transition.dstAccessMask = 0;
        barrier(frame.commands, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                0, 0, nullptr, 0, nullptr, 1, &transition);
        return proc<PFN_vkEndCommandBuffer>("vkEndCommandBuffer")(frame.commands);
    }

    // The packet's layers, for a submission of the caller.
    VkCommandBuffer recordPacket(uint32_t image)
    {
        reader.update(packet);
        if (failed || !packet || !packet->visible || packet->layers.width != extent.width ||
            packet->layers.height != extent.height || image >= frames.size()) {
            trace(false);
            return VK_NULL_HANDLE;
        }
        uint64_t version = 0;
        bool recorded = false;
        if (recordLayers(image, false, nullptr, cached, version, recorded) || !recorded) return VK_NULL_HANDLE;
        return frames[image].commands;
    }

    VkResult submit(VkQueue queue, const VkPresentInfoKHR &present, VkSemaphore &signal, bool signalReady = true,
                    const ReadyHUDImage *source = nullptr, bool *copied = nullptr)
    {
        if (channel && channel->writer.load(std::memory_order_acquire) && !channel->failed)
            return VK_SUCCESS;
        if (!copied) reader.update(packet);
        if (failed || (copied ? !source && !cached.count :
            !packet || !packet->visible || packet->layers.width != extent.width ||
            packet->layers.height != extent.height)) {
            trace(false);
            return VK_SUCCESS;
        }
        if (present.swapchainCount != 1 || present.waitSemaphoreCount > 16) return VK_SUCCESS;
        const uint32_t image = present.pImageIndices[0];
        if (image >= frames.size()) return VK_SUCCESS;
        auto &frame = frames[image];
        // The driver can hand Acquire an index before its GPU work completes.
        // If a former draw still owns the staging buffer, skip this paint.
        const VkResult previous = fenceStatus(device, frame.finished);
        if (previous != VK_SUCCESS) return previous == VK_NOT_READY ? VK_SUCCESS : previous;
        auto next = cached;
        uint64_t version = 0;
        bool recorded = false;
        VkResult result = recordLayers(image, copied != nullptr, source, next, version, recorded);
        if (result != VK_SUCCESS || !recorded) return result;
        result = resetFences(device, 1, &frame.finished);
        if (result != VK_SUCCESS) return result;
        std::array<VkPipelineStageFlags, 16> stages;
        stages.fill(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
        VkSubmitInfo submit = {VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, present.waitSemaphoreCount,
            present.pWaitSemaphores, stages.data(), 1, &frame.commands, signalReady ? 1u : 0u, signalReady ? &frame.ready : nullptr};
        VkTimelineSemaphoreSubmitInfo point{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
        const uint64_t done = source ? source->ready + 1 : 0;
        if (source) {
            point.waitSemaphoreValueCount = point.signalSemaphoreValueCount = 1;
            point.pWaitSemaphoreValues = &source->ready;
            point.pSignalSemaphoreValues = &done;
            submit.pNext = &point;
            submit.waitSemaphoreCount = submit.signalSemaphoreCount = 1;
            submit.pWaitSemaphores = submit.pSignalSemaphores = &source->timeline;
        }
        result = proc<PFN_vkQueueSubmit>("vkQueueSubmit")(queue, 1, &submit, frame.finished);
        if (result == VK_SUCCESS) {
            painter->submitted();
            if (source) {
                hudVersion = version;
                cached = next;
                *copied = true;
            } else if (!copied) cached = {};
            if (signalReady) signal = frame.ready;
            submitted = true;
            trace(true);
        }
        return result;
    }

    VkCommandBuffer recordHUD(uint32_t image, VkFence *finished)
    {
        if (channel->failed || image >= frames.size()) return VK_NULL_HANDLE;
        channel->read(seenScene, scene);
        if (!scene) return VK_NULL_HANDLE;
        auto &frame = frames[image];
        const auto previous = fenceStatus(device, frame.finished);
        if (previous != VK_SUCCESS) {
            if (previous != VK_NOT_READY) channel->failed = true;
            ++skips;
            return VK_NULL_HANDLE;
        }
        if (!atlasPainter) {
            atlasPainter = std::make_unique<ReadyPresentPainter>(device, resolve, memory, extent);
            if (!atlasPainter->initialize(format, images.data(), uint32_t(images.size()), true)) {
                channel->failed = true;
                return VK_NULL_HANDLE;
            }
        }
        // Never replay an upload. Each image keeps an immutable draw-only
        // recording between revisions. Re-record only after its fence.
        if (frame.reusableRevision != seenScene) {
            auto cmd = frame.commands;
            frame.reusableRevision = 0;
            const VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            if (proc<PFN_vkResetCommandBuffer>("vkResetCommandBuffer")(cmd, 0) ||
                proc<PFN_vkBeginCommandBuffer>("vkBeginCommandBuffer")(cmd, &begin)) {
                channel->failed = true;
                return VK_NULL_HANDLE;
            }
            VkImageMemoryBarrier move{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            move.oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
            move.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            move.srcQueueFamilyIndex = move.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            move.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
            move.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            move.image = images[image];
            move.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            const auto barrier = proc<PFN_vkCmdPipelineBarrier>("vkCmdPipelineBarrier");
            barrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                    0, 0, nullptr, 0, nullptr, 1, &move);
            const bool ok = atlasPainter->recordHUD(cmd, image, scene->scene, seenScene, scene->atlasRevision);
            std::swap(move.oldLayout, move.newLayout);
            move.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            move.dstAccessMask = 0;
            barrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                    0, 0, nullptr, 0, nullptr, 1, &move);
            if (proc<PFN_vkEndCommandBuffer>("vkEndCommandBuffer")(cmd) || !ok) {
                channel->failed = true;
                return VK_NULL_HANDLE;
            }
            if (uploadedScene == seenScene) frame.reusableRevision = seenScene;
        } else ++reused;
        if (resetFences(device, 1, &frame.finished)) {
            channel->failed = true;
            return VK_NULL_HANDLE;
        }
        *finished = frame.finished;
        return frame.commands;
    }

    void hudSubmitted()
    {
        atlasPainter->submitted();
        submitted = true;
        if (uploadedScene != seenScene) {
            uploadedScene = seenScene;
            ++uploads;
            bytes += scene->scene.count * sizeof(ReadyHUDItem);
            if (uploadedAtlas != scene->atlasRevision) {
                uploadedAtlas = scene->atlasRevision;
                ++atlasUploads;
                bytes += scene->scene.atlasBytes;
            }
        }
        if (!draws++) std::fprintf(stderr,
            "READY_HUD_ATLAS first=%ux%u items=%u coverage=%u inline=1 composition=0\n",
            scene->scene.width, scene->scene.height, scene->scene.count, scene->scene.atlasBytes);
        trace(true);
    }

    void trace(bool painted)
    {
        if (!tracing || (reported && painted == painting)) return;
        painting = painted;
        reported = true;
        std::fprintf(stderr, "READY_PRESENT native-scanout hud=%d full-frame-copy=0 composition=0\n", painted);
    }

    VkDevice device;
    PFN_vkGetDeviceProcAddr resolve;
    PFN_vkGetFenceStatus fenceStatus = nullptr;
    PFN_vkResetFences resetFences = nullptr;
    VkPhysicalDeviceMemoryProperties memory;
    VkSwapchainKHR swapchain;
    VkFormat format;
    VkExtent2D extent;
    ReadyPresentLayers cached{};
    uint64_t hudVersion = UINT64_C(1) << 63;
    std::string sceneKey;
    std::shared_ptr<ready_hud::Channel> channel;
    std::shared_ptr<const ready_hud::Snapshot> scene;
    std::unique_ptr<ReadyPresentPainter> atlasPainter;
    uint64_t seenScene = 0, uploadedScene = 0, uploadedAtlas = 0;
    uint64_t draws = 0, uploads = 0, atlasUploads = 0, bytes = 0, reused = 0, skips = 0;
    LayerReader reader;
    std::shared_ptr<const Update> packet;
    std::vector<VkImage> images;
    std::vector<Frame> frames;
    std::unique_ptr<ReadyPresentPainter> painter;
    VkCommandPool pool = VK_NULL_HANDLE;
    bool submitted = false;
    bool failed = false;
    const bool tracing;
    bool reported = false;
    bool painting = false;
};

extern "C" ReadyNativePresentLayers *ready_native_present_layers_create(
    const char *path, VkDevice device, PFN_vkGetDeviceProcAddr resolve,
    const VkPhysicalDeviceMemoryProperties *memory, VkSwapchainKHR swapchain,
    VkFormat format, VkExtent2D extent, uint32_t family,
    const VkImage *images, uint32_t image_count)
{
    try {
        auto layers = std::make_unique<ReadyNativePresentLayers>(path, device, resolve, *memory, swapchain, format, extent);
        return layers->initialize(family, images, image_count) ? layers.release() : nullptr;
    } catch (const std::exception &) {
        return nullptr;
    }
}

extern "C" void ready_native_present_layers_destroy(ReadyNativePresentLayers *layers)
{
    delete layers;
}

extern "C" VkResult ready_native_present_layers_submit(ReadyNativePresentLayers *layers,
    VkQueue queue, const VkPresentInfoKHR *present, VkSemaphore *signal)
{
    if (!layers) return VK_SUCCESS;
    try {
        return layers->submit(queue, *present, *signal);
    } catch (const std::exception &) {
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
}

extern "C" VkCommandBuffer ready_native_present_layers_record(ReadyNativePresentLayers *layers, uint32_t index)
{
    if (!layers) return VK_NULL_HANDLE;
    try { return layers->recordPacket(index); }
    catch (const std::exception &) { return VK_NULL_HANDLE; }
}

extern "C" void ready_native_present_layers_recorded(ReadyNativePresentLayers *layers)
{
    layers->painter->submitted();
    layers->trace(true);
}

extern "C" VkResult ready_native_present_layers_paint(ReadyNativePresentLayers *layers, VkQueue queue, uint32_t index)
{
    if (!layers) return VK_SUCCESS;
    VkPresentInfoKHR info{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    info.swapchainCount = 1;
    info.pImageIndices = &index;
    VkSemaphore unused{};
    try { return layers->submit(queue, info, unused, false); }
    catch (const std::exception &) { return VK_ERROR_OUT_OF_HOST_MEMORY; }
}

extern "C" VkResult ready_native_paint_hud_v1(ReadyNativePresentLayers *layers, VkQueue queue, uint32_t index,
                                               const ReadyHUDImage *source, bool *copied)
{
    if (!layers || !copied) return VK_ERROR_INITIALIZATION_FAILED;
    *copied = false;
    if (source && (!source->image || !source->timeline || !source->ready ||
        !source->width || !source->height || source->width > READY_PRESENT_LAYER_DIMENSION_LIMIT ||
        source->height > READY_PRESENT_LAYER_DIMENSION_LIMIT ||
        uint64_t(source->width) * source->height * 4 > READY_PRESENT_LAYER_PIXEL_BYTES_LIMIT))
        return VK_ERROR_INITIALIZATION_FAILED;
    VkPresentInfoKHR info{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    info.swapchainCount = 1;
    info.pImageIndices = &index;
    VkSemaphore unused{};
    try { return layers->submit(queue, info, unused, false, source, copied); }
    catch (const std::exception &) { return VK_ERROR_OUT_OF_HOST_MEMORY; }
}

extern "C" const ReadyHUDPublisherAPI *ready_native_hud_publisher_v1() { return ready_hud::api(); }

extern "C" void ready_native_bind_hud_v1(ReadyNativePresentLayers *layers, ReadyKmsSwapchain *chain)
{
    if (!layers || !chain) return;
    try {
        layers->channel = ready_hud::channel(layers->sceneKey.c_str());
        ready_kms_attach_hud(chain, {
            layers,
            [](void *ctx, uint32_t image, VkFence *fence) -> VkCommandBuffer {
                auto *p = static_cast<ReadyNativePresentLayers *>(ctx);
                try { return p->recordHUD(image, fence); }
                catch (...) { p->channel->failed = true; return VK_NULL_HANDLE; }
            },
            [](void *ctx) { static_cast<ReadyNativePresentLayers *>(ctx)->hudSubmitted(); }
        });
    } catch (...) {
        layers->channel.reset();
    }
}

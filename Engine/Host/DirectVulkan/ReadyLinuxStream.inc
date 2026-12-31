// SPDX-License-Identifier: GPL-3.0-only
// Included by ReadyVulkanPresentPyroWave.mm. All recording and queue
// submissions run on the resident owner. No second Vulkan device or ICD.
#include "ReadyLinuxStream.h"
#include "ReadyLinuxMailbox.hpp"
#include "ReadyLinuxOutputQueue.hpp"
#include "ReadyAutoPresent.h"
#include "ReadyTelemetry.h"
#include "ReadyStreamTiming.h"
#include "ReadyVulkanMemory.h"
#import <QuartzCore/CAMetalLayer.h>
#include <atomic>
#include <mutex>

namespace {
// One producer for game accepts (the resident queue owner). A drawable
// callback may finish after the next title starts. Keep its original mapping
// alive and never let it write to a later generation.
struct FrameCounters {
    ReadyTelemetryShared *mapping;
    ReadyTelemetryStreamInfo info{};
    ReadyAVClock *av;
    const bool trace = readyStreamTrace();
    explicit FrameCounters(const char *path) : mapping(ready_telemetry_writer_open(path)), av(readyAVClockMap(path)) {}
    ~FrameCounters() { readyAVClockUnmap(av); ready_telemetry_writer_close(mapping); }

    void publish(VkExtent2D extent, uint32_t transport, double hz, uint32_t chroma, uint32_t mbps, size_t budget) {
        publish(extent, extent, transport, hz, chroma, mbps, budget);
    }
    void publish(VkExtent2D extent, VkExtent2D output, uint32_t transport, double hz, uint32_t chroma, uint32_t mbps, size_t budget) {
        if (info.transport == transport && info.source_width == extent.width &&
            info.source_height == extent.height && info.refresh_hz == hz &&
            info.output_width == output.width && info.output_height == output.height &&
            info.chroma == chroma && info.target_mbps == mbps && info.budget_bytes == budget) return;
        info = {transport, chroma, extent.width, extent.height, output.width, output.height, hz, double(mbps), budget};
        ready_telemetry_publish_stream_info(mapping, &info);
    }
};

// The drawable callback and completion of Metal decode may arrive in
// either order. The second arrival publishes their independent fields.
// No lambda retains a reference to a reusable LinuxOutputFrame.
struct LinuxPresented {
    std::shared_ptr<FrameCounters> owner;
    ReadyStreamTiming timing;
    std::atomic<bool> arrived{false};

    LinuxPresented(const std::shared_ptr<FrameCounters> &frame, ReadyStreamTiming t) : owner(frame), timing(t) {}
    void finish() {
        if (!arrived.exchange(true, std::memory_order_acq_rel)) return;
        if (!readyStreamOwner(owner->mapping)) return;
        auto frame = readyStreamFinish(owner->av, &timing);
        ready_telemetry_metal_result(owner->mapping, &frame);
    }
};
struct TitleCounters {
    std::shared_ptr<FrameCounters> frames;
    uint32_t refresh;
    bool stream;
    ReadyGPUFrameClock *clock = nullptr;
    ~TitleCounters() { ready_gpu_frame_destroy(clock); }
};

struct ResidentStream;
std::atomic<ResidentStream *> encoderOwner{nullptr};
PFN_vkVoidFunction streamGet(VkInstance instance, const char *name);

// These slots own all data needed after the Vulkan readback. They never
// hold guest addresses, Vulkan images or borrowed encoder output buffers.
struct LinuxOutputFrame {
    std::shared_ptr<FrameCounters> sample;
    VkExtent2D size{};
    VkFormat format{};
    ReadyStreamTiming timing{};
    bool measure = false;
    ReadyLinuxImageRead *lease = nullptr;
    bool sync = true;   // shown at the display's refresh
    size_t length = 0, stride = 0, capacity = 0;
    ReadyPyroWavePacket packet;
    id<MTLBuffer> staging = nil;
};

struct ResidentStream {
    ReadyPyroWaveNative gpu;
    PFN_vkGetDeviceProcAddr gdpa;
    PFN_vkGetPhysicalDeviceMemoryProperties memory;
    PFN_vkGetPhysicalDeviceMemoryProperties2 memory2;
    CAMetalLayer *layer;
    id<MTLCommandQueue> metalQueue;
    ReadyPyroWave *encoder = nullptr;
    VkCommandPool pool{};
    VkCommandBuffer cmd{};
    VkFence fence{};
    VkSemaphore graphicsReady{};
    uint64_t marked = 0;
    bool useTimeline = false;
    bool timelineAttempted = false;
    VkQueryPool timestamps{};
    PFN_vkCmdResetQueryPool resetQueries = nullptr;
    PFN_vkCmdWriteTimestamp timestamp = nullptr;
    PFN_vkGetQueryPoolResults queryResults = nullptr;
    uint64_t timestampMask = 0;
    double timestampNs = 0;
    unsigned samples = 0;
    VkBuffer buffer{};
    VkDeviceMemory allocation{};
    void *mapped = nullptr;
    size_t capacity = 0;
    uint32_t rate = 0, chroma = 444, hz = 60;
    uint64_t frames = 0, bytes = 0;
    std::shared_ptr<FrameCounters> counters;
    std::shared_ptr<std::atomic<uint64_t>> shown = std::make_shared<std::atomic<uint64_t>>(0);
    std::recursive_mutex queueLock;
    const ReadyPresentationPolicy settings{ready_presentation_policy()};
    ReadyLinuxOutputPolicy policy{settings};
    // Automatic presentation follows the game's VSync (ReadyAutoPresent.h): FIFO as
    // configured, Mailbox through the output queue (started when first needed),
    // Immediate without display sync. A mode chosen in the settings stays fixed.
    const bool automatic = settings.mode == READY_MODE_AUTO;
    const bool mailboxAllowed = settings.async_mode != READY_ASYNC_OFF && settings.flight != 1;
    std::atomic<uint32_t> wanted{VK_PRESENT_MODE_FIFO_KHR};
    uint32_t shownMode = UINT32_MAX;
    ReadyLinuxOutputQueue<LinuxOutputFrame> output;
    LinuxOutputFrame synchronous;
    uint64_t attempts = 0;

    explicit ResidentStream(const ReadyPyroWaveNative &n, CAMetalLayer *target) : gpu(n), layer(target) {
        gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(gpu.gipa(gpu.instance, "vkGetDeviceProcAddr"));
        memory = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(gpu.gipa(gpu.instance, "vkGetPhysicalDeviceMemoryProperties"));
        memory2 = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties2>(gpu.gipa(gpu.instance, "vkGetPhysicalDeviceMemoryProperties2"));
    }
#define STREAM_PROC(fn) reinterpret_cast<PFN_##fn>(gdpa(gpu.device, #fn))
    void prepareTimestamps() {
        const auto families = reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(
            gpu.gipa(gpu.instance, "vkGetPhysicalDeviceQueueFamilyProperties"));
        const auto properties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(
            gpu.gipa(gpu.instance, "vkGetPhysicalDeviceProperties"));
        resetQueries = STREAM_PROC(vkCmdResetQueryPool);
        timestamp = STREAM_PROC(vkCmdWriteTimestamp);
        queryResults = STREAM_PROC(vkGetQueryPoolResults);
        auto create = STREAM_PROC(vkCreateQueryPool);
        if (!create || !STREAM_PROC(vkDestroyQueryPool) || !families || !properties ||
            !resetQueries || !timestamp || !queryResults) return;
        VkQueueFamilyProperties groups[32]{};
        uint32_t count = 32;
        families(gpu.physical, &count, groups);
        if (gpu.queue_family >= count) return;
        const auto bits = groups[gpu.queue_family].timestampValidBits;
        if (!bits || bits > 64) return;
        VkPhysicalDeviceProperties device{};
        properties(gpu.physical, &device);
        if (!(device.limits.timestampPeriod > 0)) return;
        timestampMask = bits == 64 ? UINT64_MAX : (UINT64_C(1) << bits) - 1;
        timestampNs = device.limits.timestampPeriod;
        VkQueryPoolCreateInfo info{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        info.queryType = VK_QUERY_TYPE_TIMESTAMP;
        info.queryCount = 2;
        if (create(gpu.device, &info, nullptr, &timestamps) != VK_SUCCESS) timestamps = VK_NULL_HANDLE;
    }

    uint32_t encodeDuration() {
        uint64_t ticks[2]{};
        if (queryResults(gpu.device, timestamps, 0, 2, sizeof(ticks), ticks, sizeof(uint64_t),
                         VK_QUERY_RESULT_64_BIT) != VK_SUCCESS) return 0;
        const double us = double((ticks[1] - ticks[0]) & timestampMask) * timestampNs / 1000.;
        if (!(us > 0 && us < 5000000)) return 0;
        ++samples;
        return uint32_t(us + 0.5);
    }

    bool setup(uint32_t refresh, bool compressed) {
        if (!setupDevice(refresh, compressed)) return false;
        layer.displaySyncEnabled = policy.mode != READY_MODE_IMMEDIATE;
        auto downstream = policy;
        if (compressed && policy.mode == READY_MODE_MAILBOX &&
            policy.flight > 1 && (!std::getenv("READY_LINUX_PREENCODE") ||
                std::strcmp(std::getenv("READY_LINUX_PREENCODE"), "0")))
            downstream.mode = READY_MODE_FIFO; // only the owner replaces unencoded images
        if (policy.asynchronous && !startOutput(downstream)) return false;
        std::fprintf(stderr, "READY_LINUX_STREAM policy mode=%s async=%u flight=%u sync=%u\n",
            ready_policy_mode_name(policy.mode), unsigned(policy.asynchronous), policy.flight,
            unsigned(layer.displaySyncEnabled));
        return true;
    }

    bool startOutput(const ReadyLinuxOutputPolicy &queue) {
        return output.start(queue,
            [this](LinuxOutputFrame &frame) { return packetize(frame); },
            [this](LinuxOutputFrame &frame) { return show(frame); });
    }

    bool setupDevice(uint32_t refresh, bool compressed) {
        if (!gdpa || !memory || !memory2 || !layer.device || layer.framebufferOnly ||
            layer.pixelFormat != MTLPixelFormatBGRA8Unorm) return false;
        hz = std::clamp(refresh, 1u, 1000u);
        VkCommandPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        poolInfo.queueFamilyIndex = gpu.queue_family;
        if (STREAM_PROC(vkCreateCommandPool)(gpu.device, &poolInfo, nullptr, &pool)) return false;
        VkCommandBufferAllocateInfo alloc{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        alloc.commandPool = pool;
        alloc.commandBufferCount = 1;
        if (STREAM_PROC(vkAllocateCommandBuffers)(gpu.device, &alloc, &cmd)) return false;
        VkFenceCreateInfo info{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        if (STREAM_PROC(vkCreateFence)(gpu.device, &info, nullptr, &fence)) return false;
        if (!compressed) {
            metalQueue = [layer.device newCommandQueue];
            return metalQueue != nil;
        }
        // A single encoder submission can be outstanding. Its existing
        // fence also guarantees the binary wait is consumed before reuse.
        if (gpu.graphics_queue && gpu.queue != gpu.graphics_queue) {
            VkSemaphoreCreateInfo createInfo{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
            if (STREAM_PROC(vkCreateSemaphore)(gpu.device, &createInfo, nullptr, &graphicsReady)) return false;
        }
        ResidentStream *empty = nullptr;
        if (!encoderOwner.compare_exchange_strong(empty, this)) return false;
        auto native = gpu;
        native.gipa = streamGet;
        native.metal_device = (__bridge void *)layer.device;
        native.lock_context = &queueLock;
        native.lock = [](void *ctx) { static_cast<std::recursive_mutex *>(ctx)->lock(); };
        native.unlock = [](void *ctx) { static_cast<std::recursive_mutex *>(ctx)->unlock(); };
        encoder = ready_pyrowave_create(&native);
        if (encoder) prepareTimestamps();
        return encoder != nullptr;
    }

    void resetBuffer() {
        if (mapped) STREAM_PROC(vkUnmapMemory)(gpu.device, allocation);
        if (buffer) STREAM_PROC(vkDestroyBuffer)(gpu.device, buffer, nullptr);
        if (allocation) STREAM_PROC(vkFreeMemory)(gpu.device, allocation, nullptr);
        buffer = VK_NULL_HANDLE;
        allocation = VK_NULL_HANDLE;
        mapped = nullptr;
        capacity = 0;
    }

    ~ResidentStream() {
        if (output.running()) {
            const auto stats = output.shutdown();
            std::fprintf(stderr, "READY_LINUX_STREAM pipeline submitted=%llu delivered=%llu replaced=%llu peak=%u status=%d\n",
                (unsigned long long)stats.submitted, (unsigned long long)stats.delivered,
                (unsigned long long)stats.replaced, stats.peak, int(stats.status));
        }
        if (pool) STREAM_PROC(vkDeviceWaitIdle)(gpu.device);
        if (frames) std::fprintf(stderr, "READY_LINUX_STREAM transport=%s frames=%llu bytes=%llu shown=%llu\n",
            encoder ? "pyrowave" : "framebuffer", (unsigned long long)frames, (unsigned long long)bytes,
            (unsigned long long)shown->load());
        ready_pyrowave_destroy(encoder);
        auto *owner = this;
        encoderOwner.compare_exchange_strong(owner, nullptr);
        resetBuffer();
        if (timestamps) {
            STREAM_PROC(vkDestroyQueryPool)(gpu.device, timestamps, nullptr);
            if (samples) std::fprintf(stderr, "READY_LINUX_STATS encoder_samples=%u\n", samples);
        }
        if (graphicsReady) STREAM_PROC(vkDestroySemaphore)(gpu.device, graphicsReady, nullptr);
        if (fence) STREAM_PROC(vkDestroyFence)(gpu.device, fence, nullptr);
        if (pool) STREAM_PROC(vkDestroyCommandPool)(gpu.device, pool, nullptr);
    }

    bool ensureBuffer(size_t length) {
        if (capacity >= length) return true;
        resetBuffer();
        VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        info.size = length;
        info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        if (STREAM_PROC(vkCreateBuffer)(gpu.device, &info, nullptr, &buffer)) return false;
        VkMemoryRequirements needs{};
        STREAM_PROC(vkGetBufferMemoryRequirements)(gpu.device, buffer, &needs);
        VkPhysicalDeviceMemoryProperties props{};
        memory(gpu.physical, &props);
        VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        alloc.allocationSize = needs.size;
        uint32_t best = UINT32_MAX;
        constexpr auto required = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        for (uint32_t i = 0; i < props.memoryTypeCount; ++i) {
            const auto flags = props.memoryTypes[i].propertyFlags;
            if (!(needs.memoryTypeBits & (1u << i)) || (flags & required) != required ||
                (flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) continue;
            best = i;
            if (flags & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) break;
        }
        if (best == UINT32_MAX) return false;
        alloc.memoryTypeIndex = best;
        if (STREAM_PROC(vkAllocateMemory)(gpu.device, &alloc, nullptr, &allocation) ||
            STREAM_PROC(vkBindBufferMemory)(gpu.device, buffer, allocation, 0) ||
            STREAM_PROC(vkMapMemory)(gpu.device, allocation, 0, length, 0, &mapped)) return false;
        capacity = length;
        return true;
    }

    // Place the signal at offer time, right after WSI consumed guest waits.
    // The most recent signal always belongs to the one pending candidate.
    // A later game submission cannot extend that candidate's dependency.
    VkResult mark() {
        if (!graphicsReady) return VK_SUCCESS;
        if (!timelineAttempted) {
            timelineAttempted = true;
            VkSemaphoreTypeCreateInfo type{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
            type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
            VkSemaphoreCreateInfo createInfo{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &type};
            VkSemaphore timeline{};
            if (STREAM_PROC(vkCreateSemaphore)(gpu.device, &createInfo, nullptr, &timeline) == VK_SUCCESS) {
                STREAM_PROC(vkDestroySemaphore)(gpu.device, graphicsReady, nullptr);
                graphicsReady = timeline;
                useTimeline = true;
            }
            std::fprintf(stderr, "READY_LINUX_COMPUTE timeline=%d\n", useTimeline);
        }
        if (!useTimeline) return VK_SUCCESS;
        ++marked;
        VkTimelineSemaphoreSubmitInfo point{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
        point.signalSemaphoreValueCount = 1;
        point.pSignalSemaphoreValues = &marked;
        VkSubmitInfo release{VK_STRUCTURE_TYPE_SUBMIT_INFO, &point};
        release.signalSemaphoreCount = 1;
        release.pSignalSemaphores = &graphicsReady;
        std::lock_guard lock(queueLock);
        return STREAM_PROC(vkQueueSubmit)(gpu.graphics_queue, 1, &release, VK_NULL_HANDLE);
    }

    VkResult frame(VkImage image, VkFormat format, VkExtent2D size,
                   uint64_t arrival = 0, ReadyLinuxImageRead *lease = nullptr, bool deferWhenBusy = false) {
        // WSI sends a null image before releasing the last retained image.
        if (!image) return output.drain().status;
        const auto entered = arrival ? arrival : counters ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) : 0;
        bool async = policy.asynchronous, sync = policy.mode != READY_MODE_IMMEDIATE;
        if (automatic) {
            const auto mode = VkPresentModeKHR(wanted.load(std::memory_order_relaxed));
            const bool mailbox = mode == VK_PRESENT_MODE_MAILBOX_KHR && mailboxAllowed;
            sync = mode != VK_PRESENT_MODE_IMMEDIATE_KHR;
            async = policy.asynchronous || mailbox;
            if (async && !output.running()) {
                auto queue = settings;
                queue.mode = READY_MODE_MAILBOX;
                queue.async_mode = READY_ASYNC_ON;
                if (!queue.flight) queue.flight = 2;
                if (!startOutput(ReadyLinuxOutputPolicy(queue))) async = policy.asynchronous;
            }
            // A frame that comes with a lease was already chosen: none is replaced after its encode.
            if (output.running()) output.setMailbox(mailbox && !lease);
            if (uint32_t(mode) != shownMode) {
                shownMode = uint32_t(mode);
                std::fprintf(stderr, "READY_LINUX_STREAM automatic mode=%s mailbox=%d sync=%d async=%d chosen=%s\n",
                    ready_present_mode_name(mode), mailbox, sync, async, lease ? "before-encode" : "after-encode");
            }
            // The encoder and decoder serve one path at a time.
            if (!async && output.running()) {
                const auto drained = output.drain().status;
                if (drained != VK_SUCCESS) return drained;
            }
        }
        if (async)
            return output.submit([&](LinuxOutputFrame &job) {
                if (lease && !lease->begin(image)) return VK_ERROR_INITIALIZATION_FAILED;
                job.lease = lease;
                job.sync = sync;
                VkResult status;
                try { status = record(job, image, format, size, entered); }
                catch (...) { if (lease) lease->end(); throw; }
                if (status && lease) lease->end();
                return status;
            }, deferWhenBusy);
        synchronous.sync = sync;
        auto result = record(synchronous, image, format, size, entered);
        if (result != VK_SUCCESS) return result;
        result = packetize(synchronous);
        return result == VK_SUCCESS ? show(synchronous) : result;
    }

    VkResult record(LinuxOutputFrame &job, VkImage image, VkFormat format, VkExtent2D size, uint64_t entered) {
        @autoreleasepool {
            if (!size.width || !size.height || size.width > 8192 || size.height > 8192 ||
                uint64_t(size.width) * size.height > 8192u * 4320u) return VK_ERROR_FORMAT_NOT_SUPPORTED;
            job.timing = {};
            job.timing.begin = entered;
            job.sample = counters;
            job.size = size;
            job.format = format;
            const size_t stride = (size.width * 4u + 255u) & ~255u;
            job.stride = stride;
            if (!encoder && !ensureBuffer(stride * size.height)) return VK_ERROR_OUT_OF_HOST_MEMORY;
            VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            VkResult result = STREAM_PROC(vkResetCommandPool)(gpu.device, pool, 0);
            if (result) return result;
            if ((result = STREAM_PROC(vkBeginCommandBuffer)(cmd, &begin))) return result;
            // Sample one out of sixteen encodes on the existing command
            // buffer. Use the same completion fence as packetization.
            const bool measure = job.measure = encoder && counters && timestamps &&
                (counters->trace || attempts++ % 16 == 0);
            if (measure) resetQueries(cmd, timestamps, 0, 2);
            VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            barrier.image = image;
            barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            barrier.newLayout = encoder ? barrier.oldLayout : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            barrier.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
            barrier.dstAccessMask = encoder ? VK_ACCESS_SHADER_READ_BIT : VK_ACCESS_TRANSFER_READ_BIT;
            auto transition = STREAM_PROC(vkCmdPipelineBarrier);
            transition(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                encoder ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT : VK_PIPELINE_STAGE_TRANSFER_BIT,
                0, 0, nullptr, 0, nullptr, 1, &barrier);
            if (encoder) {
                const auto preset = ready_stream_preset(size.width, size.height, rate, chroma);
                ready_pyrowave_set_chroma(encoder, preset.chroma);
                size_t budget = uint64_t(preset.mbps) * 125000 / hz;
                if (counters) counters->publish(size, READY_STREAM_PYROWAVE, hz, preset.chroma,
                    preset.mbps, std::clamp<size_t>(budget, 64 * 1024, 8 * 1024 * 1024));
                if (measure) timestamp(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, timestamps, 0);
                if (!ready_pyrowave_record(encoder, cmd, image, format, size, size, budget))
                    return VK_ERROR_FORMAT_NOT_SUPPORTED;
                if (measure) timestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, timestamps, 1);
            } else {
                if (counters) counters->publish(size, READY_STREAM_FRAMEBUFFER, hz, 0, 0, 0);
                VkBufferImageCopy copy{};
                copy.bufferRowLength = uint32_t(stride / 4);
                copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                copy.imageExtent = {size.width, size.height, 1};
                STREAM_PROC(vkCmdCopyImageToBuffer)(cmd, image, barrier.newLayout, buffer, 1, &copy);
                std::swap(barrier.oldLayout, barrier.newLayout);
                barrier.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
                barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
                VkMemoryBarrier host{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
                host.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                host.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
                transition(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                    VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                    0, 1, &host, 0, nullptr, 1, &barrier);
            }
            if ((result = STREAM_PROC(vkEndCommandBuffer)(cmd))) return result;
            VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
            submit.commandBufferCount = 1;
            submit.pCommandBuffers = &cmd;
            if ((result = STREAM_PROC(vkResetFences)(gpu.device, 1, &fence))) return result;
            {
                std::lock_guard lock(queueLock);
                auto send = STREAM_PROC(vkQueueSubmit);
                const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
                VkTimelineSemaphoreSubmitInfo point{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
                if (graphicsReady) {
                    if (useTimeline) {
                        point.waitSemaphoreValueCount = 1;
                        point.pWaitSemaphoreValues = &marked;
                        submit.pNext = &point;
                    } else {
                        VkSubmitInfo release{VK_STRUCTURE_TYPE_SUBMIT_INFO};
                        release.signalSemaphoreCount = 1;
                        release.pSignalSemaphores = &graphicsReady;
                        if ((result = send(gpu.graphics_queue, 1, &release, VK_NULL_HANDLE))) return result;
                    }
                    submit.waitSemaphoreCount = 1;
                    submit.pWaitSemaphores = &graphicsReady;
                    submit.pWaitDstStageMask = &stage;
                }
                if (job.sample) job.timing.submit = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
                if ((result = send(gpu.queue, 1, &submit, fence))) return result;
            }
            return VK_SUCCESS;
        }
    }

    // Only the fence thread reads the Vulkan encoder's completed bitstream.
    // The owner cannot reset the command pool/fence, remap a buffer or
    // reconfigure the encoder until this function has returned.
    VkResult packetize(LinuxOutputFrame &job) {
        @autoreleasepool {
            const auto result = STREAM_PROC(vkWaitForFences)(gpu.device, 1, &fence, VK_TRUE, 5000000000ull);
            // Do not race a queue submission with a device-wide wait. Retire
            // this particular read before reporting a timed-out device.
            if (result == VK_TIMEOUT && job.lease)
                STREAM_PROC(vkWaitForFences)(gpu.device, 1, &fence, VK_TRUE, UINT64_MAX);
            if (job.lease) job.lease->end();
            if (result) return result == VK_TIMEOUT ? VK_ERROR_DEVICE_LOST : result;
            if (job.sample) {
                job.timing.fence = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
                job.timing.encodeUs = job.measure ? encodeDuration() : 0;
                job.timing.packetStart = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            }
            const auto size = job.size;
            const auto length = encoder ? finishPacket(encoder, job.packet) : size.width * size.height * 4u;
            if (!length) return VK_ERROR_INITIALIZATION_FAILED;
            job.length = length;
            if (!encoder) {
                const auto format = job.format;
                const auto stride = job.stride;
                const auto needed = stride * size.height;
                if (job.capacity < needed) {
                    id<MTLBuffer> storage = [layer.device newBufferWithLength:needed options:MTLResourceStorageModeShared];
                    if (!storage) return VK_ERROR_OUT_OF_HOST_MEMORY;
                    job.staging = storage;
                    job.capacity = needed;
                }
                id<MTLBuffer> staging = job.staging;
                for (uint32_t y = 0; y < size.height; ++y) {
                    auto *dst = reinterpret_cast<uint32_t *>(static_cast<uint8_t *>(staging.contents) + y * stride);
                    auto *src = reinterpret_cast<const uint32_t *>(static_cast<const uint8_t *>(mapped) + y * stride);
                    if (format == VK_FORMAT_B8G8R8A8_UNORM || format == VK_FORMAT_B8G8R8A8_SRGB)
                        std::memcpy(dst, src, size.width * 4u);
                    else if (format == VK_FORMAT_R8G8B8A8_UNORM || format == VK_FORMAT_R8G8B8A8_SRGB)
                        for (uint32_t x = 0; x < size.width; ++x) {
                            const auto pixel = src[x];
                            dst[x] = (pixel & 0xff00ff00u) | ((pixel & 255u) << 16) | ((pixel >> 16) & 255u);
                        }
                    else return VK_ERROR_FORMAT_NOT_SUPPORTED;
                }
            }
            if (job.sample) {
                job.timing.packetEnd = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
                job.timing.bytes = encoder ? uint32_t(length) : 0u;
                job.timing.trace = job.sample->trace;
            }
            bytes += length;
            if (++frames == 1) std::fprintf(stderr, "READY_LINUX_STREAM first=%s extent=%ux%u bytes=%zu\n",
                encoder ? "pyrowave" : "framebuffer", size.width, size.height, length);
            return VK_SUCCESS;
        }
    }

    VkResult show(LinuxOutputFrame &job) {
        // The output queue has now taken the previous packet. The next
        // encode can overlap its decode without waiting for another Present.
        if (job.lease) job.lease->ready();
        @autoreleasepool {
            const auto size = job.size;
            const auto length = job.length;
            const CGSize extent = CGSizeMake(size.width, size.height);
            if (!CGSizeEqualToSize(layer.drawableSize, extent)) layer.drawableSize = extent;
            if (automatic && layer.displaySyncEnabled != job.sync) layer.displaySyncEnabled = job.sync;
            if (job.sample) job.timing.acquire = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            id<CAMetalDrawable> drawable = [layer nextDrawable];
            if (!drawable) return VK_NOT_READY;
            auto count = shown;
            std::shared_ptr<LinuxPresented> sample;
            if (job.sample) {
                job.timing.drawable = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
                sample = std::make_shared<LinuxPresented>(job.sample, job.timing);
            }
            [drawable addPresentedHandler:^(id<MTLDrawable> displayed) {
                if (sample) {
                    sample->timing.callback = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
                    const auto time = displayed.presentedTime;
                    sample->timing.shown = time > 0 ? uint64_t(time * 1.0e9) : 0;
                    sample->finish();
                }
                if (displayed.presentedTime > 0 && count->fetch_add(1) == 0)
                    std::fprintf(stderr, "READY_LINUX_STREAM first-drawable=presented\n");
            }];
            if (encoder) {
                void *target = (__bridge void *)drawable;
                const double at = sample ? readyStreamTarget(job.sample->av, job.timing.begin, job.timing.drawable,
                    1000000000ull / hz, job.sync && readyStreamMayWait(settings) && !ready_low_latency_mode()) : 0;
                void *decoded = job.packet.decode(encoder->decoder, length, target, at);
                id<MTLTexture> tex = (__bridge_transfer id<MTLTexture>)decoded;
                if (!tex || tex != drawable.texture) return VK_ERROR_SURFACE_LOST_KHR;
            } else {
                const auto stride = job.stride;
                id<MTLBuffer> staging = job.staging;
                id<MTLCommandBuffer> batch = [metalQueue commandBuffer];
                id<MTLBlitCommandEncoder> blit = [batch blitCommandEncoder];
                if (!blit) return VK_ERROR_OUT_OF_HOST_MEMORY;
                [blit copyFromBuffer:staging sourceOffset:0 sourceBytesPerRow:stride
                    sourceBytesPerImage:stride*size.height sourceSize:MTLSizeMake(size.width,size.height,1)
                    toTexture:drawable.texture destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
                [blit endEncoding];
                [batch presentDrawable:drawable];
                [batch commit];
                [batch waitUntilCompleted];
                if (batch.status != MTLCommandBufferStatusCompleted) return VK_ERROR_SURFACE_LOST_KHR;
            }
            if (sample) {
                sample->timing.decoded = encoder ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) : job.timing.drawable;
                sample->finish();
            }
            return VK_SUCCESS;
        }
    }
#undef STREAM_PROC
};

// As on the Darwin path, keep Granite's unaligned CPU accesses in system
// RAM. Never change which memory types the guest or Qt can see.
void streamMemory(VkPhysicalDevice physical, VkPhysicalDeviceMemoryProperties *props) {
    auto *owner = encoderOwner.load();
    if (!owner) { *props = {}; return; }
    owner->memory(physical, props);
    ready_vulkan_filter_bar(props);
}
void streamMemory2(VkPhysicalDevice physical, VkPhysicalDeviceMemoryProperties2 *props) {
    auto *owner = encoderOwner.load();
    if (!owner) { props->memoryProperties = {}; return; }
    owner->memory2(physical, props);
    ready_vulkan_filter_bar(&props->memoryProperties);
}
PFN_vkVoidFunction streamGet(VkInstance instance, const char *name) {
    auto *owner = encoderOwner.load();
    if (!owner || !name) return nullptr;
    auto fn = owner->gpu.gipa(instance, name);
    if (!fn) return nullptr;
    if (!strcmp(name, "vkGetInstanceProcAddr")) return reinterpret_cast<PFN_vkVoidFunction>(streamGet);
    if (!strcmp(name, "vkGetPhysicalDeviceMemoryProperties")) return reinterpret_cast<PFN_vkVoidFunction>(streamMemory);
    if (!strcmp(name, "vkGetPhysicalDeviceMemoryProperties2") || !strcmp(name, "vkGetPhysicalDeviceMemoryProperties2KHR"))
        return reinterpret_cast<PFN_vkVoidFunction>(streamMemory2);
    return fn;
}
}
extern "C" __attribute__((visibility("default"))) VkResult ready_linux_stream_mark_v1(void *stream)
{
    return static_cast<ResidentStream *>(stream)->mark();
}

extern "C" __attribute__((visibility("default"))) VkResult ready_linux_stream_selected_v1(
    void *stream, VkImage image, VkFormat format, VkExtent2D size, uint64_t entered, ReadyLinuxImageRead *lease, bool deferWhenBusy)
{
    if (!stream || !image || !lease) return VK_ERROR_INITIALIZATION_FAILED;
    return static_cast<ResidentStream *>(stream)->frame(image, format, size, entered, lease, deferWhenBusy);
}

extern "C" __attribute__((visibility("default"))) void ready_linux_stream_mode_v1(void *stream, VkPresentModeKHR mode)
{
    if (stream) static_cast<ResidentStream *>(stream)->wanted.store(uint32_t(mode), std::memory_order_relaxed);
}

extern "C" __attribute__((visibility("default"))) const ReadyLinuxStreamAPI *ready_linux_stream_api_v1() {
    static const ReadyLinuxStreamAPI api = {
        ready_pyrowave_prepare_device, ready_pyrowave_restore_device, ready_pyrowave_release_features,
        [](const ReadyPyroWaveNative *native, void *target, uint32_t hz, bool compressed) -> void * {
            if (!native || !target) return nullptr;
            try {
                auto stream = std::make_unique<ResidentStream>(*native, (__bridge CAMetalLayer *)target);
                if (stream->setup(hz, compressed)) return stream.release();
            } catch (...) {}
            return nullptr;
        },
        [](void *stream, uint32_t mbps, uint32_t chroma) {
            auto &s = *static_cast<ResidentStream *>(stream);
            s.rate = mbps;
            s.chroma = chroma;
        },
        [](void *stream, VkImage image, VkFormat format, VkExtent2D extent) -> VkResult {
            return static_cast<ResidentStream *>(stream)->frame(image, format, extent);
        },
        [](void *stream) { delete static_cast<ResidentStream *>(stream); }
    };
    return &api;
}

extern "C" __attribute__((visibility("default"))) void ready_linux_gpu_clock_v1(
    void *title, VkInstance instance, VkPhysicalDevice physical, VkDevice device, uint32_t family, VkQueue queue,
    PFN_vkGetInstanceProcAddr gipa, PFN_vkGetDeviceProcAddr gdpa)
{
    auto &counters = *static_cast<TitleCounters *>(title);
    ready_gpu_frame_mark(&counters.clock, counters.frames->mapping, instance, physical, device, family, queue, gipa, gdpa);
}

extern "C" __attribute__((visibility("default"))) const ReadyLinuxStatsAPI *ready_linux_stats_api_v1()
{
    static const ReadyLinuxStatsAPI api = {
        [](void *stream, const char *path, uint32_t refresh) -> void * {
            try {
                auto frames = std::make_shared<FrameCounters>(path);
                if (!frames->mapping) return nullptr;
                __atomic_store_n(&frames->mapping->frame_writer_pid, uint32_t(getpid()), __ATOMIC_RELEASE);
                auto *title = new TitleCounters{frames, refresh, stream != nullptr};
                if (stream) static_cast<ResidentStream *>(stream)->counters = frames;
                return title;
            } catch (...) { return nullptr; }
        },
        [](void *opaque, VkExtent2D size) {
            auto &title = *static_cast<TitleCounters *>(opaque);
            if (!title.stream)
                title.frames->publish(size, READY_STREAM_DISPLAY, title.refresh / 1000., 0, 0, 0);
            ready_telemetry_record_frame(title.frames->mapping, clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
        },
        [](void *opaque) { delete static_cast<TitleCounters *>(opaque); },
        ready_native_present_layers_create, ready_native_present_layers_destroy, ready_native_present_layers_paint,
        [](void *opaque, ReadyKmsSwapchain *chain) {
            auto *t = opaque ? static_cast<TitleCounters *>(opaque)->frames->mapping : nullptr;
            ready_kms_observe(chain, t, t ? ready_telemetry_kms_flip : nullptr);
        },
        [](void *opaque, VkExtent2D game, VkExtent2D monitor, uint32_t refresh) {
            auto &frames = *static_cast<TitleCounters *>(opaque)->frames;
            frames.publish(game, monitor, READY_STREAM_DISPLAY, refresh / 1000., 0, 0, 0);
            ready_telemetry_record_frame(frames.mapping, clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
        },
        [](void *opaque, uint64_t presented, uint64_t flip) {
            ready_telemetry_kms_flip(static_cast<TitleCounters *>(opaque)->frames->mapping, presented, flip);
        }
    };
    return &api;
}

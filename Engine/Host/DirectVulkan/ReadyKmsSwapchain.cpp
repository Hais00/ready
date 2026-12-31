// SPDX-License-Identifier: GPL-3.0-only
#include "ReadyKmsSwapchain.h"
#include "ReadyKmsTiming.hpp"
#include "ReadyPresentationPolicy.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <system_error>
#include <memory>
#include <mutex>
#include <new>
#include <thread>
#include <vector>

namespace {
using Clock = std::chrono::steady_clock;
using Nanoseconds = std::chrono::nanoseconds;
constexpr uint64_t shutdownWait = 5000000000;

uint64_t flipTime()
{
#ifdef __APPLE__
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
#else
    return std::chrono::duration_cast<Nanoseconds>(Clock::now().time_since_epoch()).count();
#endif
}

enum class FrameState { available, acquired, pending, visible };
struct Frame {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkSemaphore exportSemaphore = VK_NULL_HANDLE;
    uint32_t framebuffer = 0;
    void *observer = nullptr;
    ReadyKmsObserved observed = nullptr;
    uint64_t started = 0;
    FrameState state = FrameState::available;
};

struct Flip {
    ReadyKmsSwapchain *swapchain = nullptr;
    Frame *frame = nullptr;
};

// A single blocking atomic flip may overlap recording and rendering the
// next image. Only the owner touches Vulkan, frame states and descriptor
// ownership. The worker borrows one immutable framebuffer and sync fd.
class ImmediateWorker {
    std::mutex mutex;
    std::condition_variable changed;
    const ReadyKmsOutput &output;
    ReadyKmsImmediate submit = nullptr;
    ReadyKmsFlight *flight = nullptr;
    Clock::time_point entered{};
    uint32_t framebuffer = 0;
    int fence = -1;
    int result = 0;
    uint64_t finished = 0;
    bool stopping = false;
    bool done = false;
    std::thread worker;

    void run()
    {
        std::unique_lock lock(mutex);
        for (;;) {
            changed.wait(lock, [&] { return stopping || submit; });
            if (!submit) return;
            lock.unlock();
            const int status = flight ? flight->measure(submit, output, framebuffer, fence, entered)
                                      : submit(&output, framebuffer, fence);
            const auto time = flipTime();
            lock.lock();
            finished = time;
            result = status;
            submit = nullptr;
            done = true;
            changed.notify_one();
        }
    }

public:
    explicit ImmediateWorker(const ReadyKmsOutput &target) : output(target), worker([this] { run(); }) {}
    ~ImmediateWorker()
    {
        {
            std::lock_guard lock(mutex);
            stopping = true;
            changed.notify_one();
        }
        worker.join();
        if (done) output.close_fd(fence);
    }

    void start(ReadyKmsImmediate fn, uint32_t fb, int fd, ReadyKmsFlight *sample, Clock::time_point arrival)
    {
        std::lock_guard lock(mutex);
        flight = sample;
        entered = arrival;
        framebuffer = fb;
        fence = fd;
        submit = fn;
        changed.notify_one();
    }

    bool take(uint64_t timeout, int &status, int &fd, uint64_t &time)
    {
        std::unique_lock lock(mutex);
        if (!done) {
            if (!timeout) return false;
            if (timeout >= uint64_t(Nanoseconds::max().count()))
                changed.wait(lock, [&] { return done; });
            else if (!changed.wait_for(lock, Nanoseconds(timeout), [&] { return done; })) return false;
        }
        done = false;
        status = result;
        time = finished;
        fd = fence;
        fence = -1;
        return true;
    }
};

uint64_t timeLeft(Clock::time_point deadline)
{
    const auto now = Clock::now();
    return now >= deadline ? 0 : uint64_t(std::chrono::duration_cast<Nanoseconds>(deadline - now).count());
}
}

struct ReadyKmsPresenter {
    const ReadyKmsOutput output;
    std::mutex lock;
    std::condition_variable changed;
    Flip visible, pending;
    int completion = -1;

    explicit ReadyKmsPresenter(const ReadyKmsOutput &output) : output(output) {}

    // A regular atomic flip is irrevocable once submitted. Only the next
    // software slot may be replaced. The worker never calls into Vulkan.
    std::thread mailboxWorker;
    Flip queued{};
    int queuedFence = -1;
    bool stopping = false, flipping = false, mailboxFailed = false;
    uint64_t mailboxSubmitted = 0, mailboxReplaced = 0, mailboxCompleted = 0;
    bool busy() const { return flipping || queued.frame; }
    void runMailbox();
    VkResult enqueue(Flip next, int fence);
    bool drain(std::unique_lock<std::mutex> &guard, uint64_t timeout);
    std::unique_ptr<ImmediateWorker> worker;
    bool submittedImmediate = false;
    bool failedImmediate = false;
    uint64_t dispatched = 0, completed = 0, waitedNs = 0;

    VkResult settle(uint64_t timeout);
    int regular(uint32_t framebuffer, int fence);
    ~ReadyKmsPresenter()
    {
        if (mailboxWorker.joinable()) {
            {
                std::lock_guard guard(lock);
                stopping = true;
                changed.notify_all();
            }
            mailboxWorker.join();
            std::fprintf(stderr, "READY_KMS_MAILBOX submitted=%llu completed=%llu replaced=%llu failed=%u\n",
                         (unsigned long long)mailboxSubmitted, (unsigned long long)mailboxCompleted,
                         (unsigned long long)mailboxReplaced, unsigned(mailboxFailed));
        }
        if (dispatched)
            std::fprintf(stderr, "READY_LINUX_KMS pipeline queued=%llu completed=%llu owner_wait_ns=%llu\n",
                         (unsigned long long)dispatched, (unsigned long long)completed, (unsigned long long)waitedNs);
    }

    void finishFlip(uint64_t time = 0)
    {
        if (visible.frame) visible.frame->state = FrameState::available;
        visible = pending;
        pending = {};
        if (visible.frame) {
            visible.frame->state = FrameState::visible;
            if (visible.frame->observed)
                visible.frame->observed(visible.frame->observer, visible.frame->started, time ? time : flipTime());
        }
        changed.notify_all();
    }
};

struct ReadyKmsSwapchain {
    ReadyKmsPresenter &presenter;
    const VkPhysicalDevice physical;
    const VkDevice device;
    const VkInstance instance;
    const PFN_vkGetInstanceProcAddr gipa;
    const PFN_vkGetDeviceProcAddr gdpa;
    std::vector<Frame> frames;
    ReadyKmsHUD hud{};
    ReadyKmsImmediate immediate = nullptr;
    bool reportedImmediate = false;
    bool mailbox = false, synchronous = false;
    unsigned flightLimit = 0;
    std::unique_ptr<ReadyKmsTiming> timing;
    std::unique_ptr<ReadyKmsFlight> flight;

    ReadyKmsSwapchain(ReadyKmsPresenter &presenter, VkPhysicalDevice physical, VkDevice device, VkInstance instance,
                      PFN_vkGetInstanceProcAddr gipa, PFN_vkGetDeviceProcAddr gdpa)
        : presenter(presenter), physical(physical), device(device), instance(instance), gipa(gipa), gdpa(gdpa) {}

    template<typename Fn> Fn instanceProc(const char *name) const
    { return reinterpret_cast<Fn>(gipa(instance, name)); }

    template<typename Fn> Fn deviceProc(const char *name) const
    { return reinterpret_cast<Fn>(gdpa(device, name)); }

    void destroyFrame(Frame &frame)
    {
        const auto &output = presenter.output;
        if (frame.framebuffer) (void)output.close_framebuffer(output.context, frame.framebuffer);
        if (frame.exportSemaphore) deviceProc<PFN_vkDestroySemaphore>("vkDestroySemaphore")(device, frame.exportSemaphore, nullptr);
        if (frame.image) deviceProc<PFN_vkDestroyImage>("vkDestroyImage")(device, frame.image, nullptr);
        if (frame.memory) deviceProc<PFN_vkFreeMemory>("vkFreeMemory")(device, frame.memory, nullptr);
        frame = {};
    }

    VkResult allocate(Frame &frame, const VkSwapchainCreateInfoKHR &info, uint32_t fourcc,
                      const VkDrmFormatModifierPropertiesEXT &modifier)
    {
        const auto &output = presenter.output;
        VkImageDrmFormatModifierListCreateInfoEXT modifiers = {VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT};
        modifiers.drmFormatModifierCount = 1;
        modifiers.pDrmFormatModifiers = &modifier.drmFormatModifier;
        VkExternalMemoryImageCreateInfo external = {VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO, &modifiers};
        external.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        VkImageCreateInfo image = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, &external};
        image.imageType = VK_IMAGE_TYPE_2D;
        image.format = info.imageFormat;
        image.extent = {info.imageExtent.width, info.imageExtent.height, 1};
        image.mipLevels = image.arrayLayers = 1;
        image.samples = VK_SAMPLE_COUNT_1_BIT;
        image.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
        image.usage = info.imageUsage;
        image.sharingMode = info.imageSharingMode;
        image.queueFamilyIndexCount = info.queueFamilyIndexCount;
        image.pQueueFamilyIndices = info.pQueueFamilyIndices;
        VkResult result = deviceProc<PFN_vkCreateImage>("vkCreateImage")(device, &image, nullptr, &frame.image);
        if (result != VK_SUCCESS) return result;
        VkMemoryRequirements requirements;
        deviceProc<PFN_vkGetImageMemoryRequirements>("vkGetImageMemoryRequirements")(device, frame.image, &requirements);
        VkPhysicalDeviceMemoryProperties types;
        instanceProc<PFN_vkGetPhysicalDeviceMemoryProperties>("vkGetPhysicalDeviceMemoryProperties")(physical, &types);
        uint32_t memoryType = types.memoryTypeCount;
        for (uint32_t i = 0; i < types.memoryTypeCount; ++i) {
            if (!(requirements.memoryTypeBits & (1u << i))) continue;
            const auto flags = types.memoryTypes[i].propertyFlags;
            if (!(flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) continue;
            memoryType = i;
            if (!(flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) break;
        }
        if (memoryType == types.memoryTypeCount) return VK_ERROR_FORMAT_NOT_SUPPORTED;
        VkMemoryDedicatedAllocateInfo dedicated = {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
        dedicated.image = frame.image;
        VkExportMemoryAllocateInfo exportInfo = {VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, &dedicated};
        exportInfo.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        const VkMemoryAllocateInfo allocation = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &exportInfo, requirements.size, memoryType};
        result = deviceProc<PFN_vkAllocateMemory>("vkAllocateMemory")(device, &allocation, nullptr, &frame.memory);
        if (result != VK_SUCCESS) return result;
        result = deviceProc<PFN_vkBindImageMemory>("vkBindImageMemory")(device, frame.image, frame.memory, 0);
        if (result != VK_SUCCESS) return result;
        int fd = -1;
        const VkMemoryGetFdInfoKHR exportMemory = {VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR, nullptr,
            frame.memory, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
        result = deviceProc<PFN_vkGetMemoryFdKHR>("vkGetMemoryFdKHR")(device, &exportMemory, &fd);
        if (result != VK_SUCCESS) return result;
        ReadyKmsImage scanout = {info.imageExtent.width, info.imageExtent.height, fourcc, modifier.drmFormatModifierPlaneCount};
        scanout.modifier = modifier.drmFormatModifier;
        const auto getLayout = deviceProc<PFN_vkGetImageSubresourceLayout>("vkGetImageSubresourceLayout");
        for (uint32_t i = 0; i < scanout.plane_count; ++i) {
            const VkImageSubresource subresource = {VkImageAspectFlags(VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT << i), 0, 0};
            VkSubresourceLayout layout;
            getLayout(device, frame.image, &subresource, &layout);
            if (!layout.rowPitch || layout.offset > UINT32_MAX || layout.rowPitch > UINT32_MAX) {
                output.close_fd(fd);
                return VK_ERROR_FORMAT_NOT_SUPPORTED;
            }
            scanout.fd[i] = fd;
            scanout.offset[i] = uint32_t(layout.offset);
            scanout.pitch[i] = uint32_t(layout.rowPitch);
        }
        const int imported = output.import_image(output.context, &scanout, &frame.framebuffer);
        output.close_fd(fd);
        if (imported != 0) return VK_ERROR_FORMAT_NOT_SUPPORTED;
        const VkExportSemaphoreCreateInfo exportSemaphore = {VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO, nullptr,
            VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT};
        const VkSemaphoreCreateInfo semaphoreInfo = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &exportSemaphore};
        return deviceProc<PFN_vkCreateSemaphore>("vkCreateSemaphore")(device, &semaphoreInfo, nullptr, &frame.exportSemaphore);
    }

    VkResult initialize(const VkSwapchainCreateInfoKHR &info, uint32_t fourcc)
    {
        if (!deviceProc<PFN_vkGetMemoryFdKHR>("vkGetMemoryFdKHR") ||
            !deviceProc<PFN_vkGetSemaphoreFdKHR>("vkGetSemaphoreFdKHR")) return VK_ERROR_EXTENSION_NOT_PRESENT;
        const auto queryFormat = instanceProc<PFN_vkGetPhysicalDeviceFormatProperties2>("vkGetPhysicalDeviceFormatProperties2");
        const auto queryImage = instanceProc<PFN_vkGetPhysicalDeviceImageFormatProperties2>("vkGetPhysicalDeviceImageFormatProperties2");
        if (!queryFormat || !queryImage) return VK_ERROR_EXTENSION_NOT_PRESENT;
        const auto &output = presenter.output;
        std::vector<uint64_t> kmsModifiers(output.modifiers(output.context, fourcc, nullptr, 0));
        output.modifiers(output.context, fourcc, kmsModifiers.data(), kmsModifiers.size());
        VkDrmFormatModifierPropertiesListEXT list = {VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT};
        VkFormatProperties2 properties = {VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, &list};
        queryFormat(physical, info.imageFormat, &properties);
        std::vector<VkDrmFormatModifierPropertiesEXT> modifiers(list.drmFormatModifierCount);
        list.pDrmFormatModifierProperties = modifiers.data();
        queryFormat(physical, info.imageFormat, &properties);
        modifiers.resize(list.drmFormatModifierCount);
        // Try a tiled scanout allocation first. Linear remains a valid choice on a plane that needs it.
        std::stable_partition(modifiers.begin(), modifiers.end(), [](const auto &m) { return m.drmFormatModifier != 0; });
        frames.resize(std::max(info.minImageCount, 2u));
        for (const auto &m : modifiers) {
            if (m.drmFormatModifierPlaneCount == 0 || m.drmFormatModifierPlaneCount > READY_KMS_MAX_PLANES ||
                std::find(kmsModifiers.begin(), kmsModifiers.end(), m.drmFormatModifier) == kmsModifiers.end()) continue;
            VkPhysicalDeviceImageDrmFormatModifierInfoEXT tiling = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT,
                nullptr, m.drmFormatModifier, info.imageSharingMode, info.queueFamilyIndexCount, info.pQueueFamilyIndices};
            VkPhysicalDeviceExternalImageFormatInfo external = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO,
                &tiling, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
            VkPhysicalDeviceImageFormatInfo2 requested = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2, &external,
                info.imageFormat, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT, info.imageUsage, 0};
            VkExternalImageFormatProperties exportable = {VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES};
            VkImageFormatProperties2 supported = {VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2, &exportable};
            if (queryImage(physical, &requested, &supported) != VK_SUCCESS ||
                !(exportable.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT) ||
                supported.imageFormatProperties.maxExtent.width < info.imageExtent.width ||
                supported.imageFormatProperties.maxExtent.height < info.imageExtent.height) continue;
            VkResult result = VK_SUCCESS;
            for (auto &frame : frames) {
                result = allocate(frame, info, fourcc, m);
                if (result != VK_SUCCESS) break;
            }
            if (result == VK_SUCCESS) {
                std::fprintf(stderr, "READY_PRESENT resident KMS swapchain %ux%u images=%zu fourcc=%#x modifier=%#llx\n",
                             info.imageExtent.width, info.imageExtent.height, frames.size(), fourcc,
                             (unsigned long long)m.drmFormatModifier);
                return VK_SUCCESS;
            }
            for (auto &frame : frames) destroyFrame(frame);
            if (result != VK_ERROR_FORMAT_NOT_SUPPORTED) return result;
        }
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    }

    ~ReadyKmsSwapchain()
    {
        // All application uses have already finished by the WSI destroy contract.
        for (auto &frame : frames) destroyFrame(frame);
    }
};

extern "C" void ready_kms_attach_hud(ReadyKmsSwapchain *chain, ReadyKmsHUD hud)
{
    std::lock_guard lock(chain->presenter.lock);
    chain->hud = hud;
}

extern "C" void ready_kms_observe(ReadyKmsSwapchain *chain, void *owner, ReadyKmsObserved callback)
{
    std::lock_guard lock(chain->presenter.lock);
    for (auto &frame : chain->frames) {
        frame.observer = owner;
        frame.observed = callback;
    }
}

bool ReadyKmsPresenter::drain(std::unique_lock<std::mutex> &guard, uint64_t timeout)
{
    if (!busy()) return true;
    if (timeout == UINT64_MAX) changed.wait(guard, [&]{ return !busy(); });
    else if (!changed.wait_for(guard, Nanoseconds(timeout), [&]{ return !busy(); })) return false;
    return true;
}

VkResult ReadyKmsPresenter::enqueue(Flip next, int fence)
{
    if (queued.frame) {
        // Consuming a semaphore is not permission to recycle the image.
        // Discard only the software candidate and wait for its own render
        // fence before making that image available to another acquisition.
        int ready = queuedFence < 0 ? 1 : output.wait_fence(queuedFence, shutdownWait);
        if (ready != 1) {
            output.close_fd(fence);
            return VK_ERROR_SURFACE_LOST_KHR;
        }
        output.close_fd(queuedFence);
        queued.frame->state = FrameState::available;
        ++mailboxReplaced;
    }
    queued = next;
    queued.frame->state = FrameState::pending;
    queuedFence = fence;
    ++mailboxSubmitted;
    changed.notify_all();
    return VK_SUCCESS;
}

void ReadyKmsPresenter::runMailbox()
{
    std::unique_lock guard(lock);
    for (;;) {
        changed.wait(guard, [&]{ return stopping || queued.frame; });
        if (!queued.frame) return;
        flipping = true;
        pending = queued;
        queued = {};
        const int fence = queuedFence;
        queuedFence = -1;
        const int status = regular(pending.frame->framebuffer, fence);
        const int out = completion;
        completion = -1;
        guard.unlock();
        output.close_fd(fence);
        const int ready = status || out < 0 ? -1 : output.wait_fence(out, shutdownWait);
        const auto timestamp = flipTime();
        if (out >= 0) output.close_fd(out);
        guard.lock();
        if (ready == 1) {
            ++mailboxCompleted;
            finishFlip(timestamp);
        } else {
            // Terminal: no image from this failed chain may be reused.
            mailboxFailed = true;
            if (queuedFence >= 0) output.close_fd(queuedFence);
            queuedFence = -1;
            pending = {};
            queued = {};
        }
        flipping = false;
        changed.notify_all();
    }
}

int ReadyKmsPresenter::regular(uint32_t framebuffer, int renderFence)
{
    int submitted = output.submit(output.context, framebuffer, renderFence, &completion);
    if (submitted == READY_KMS_BUSY) {
        /* Qt may have just queued its last overlay frame. Leave that image
         * on screen and retry the same game framebuffer after the flip. */
        const auto deadline = Clock::now() + std::chrono::milliseconds(100);
        do {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            submitted = output.submit(output.context, framebuffer, renderFence, &completion);
        } while (submitted == READY_KMS_BUSY && Clock::now() < deadline);
    }
    return submitted;
}

VkResult ReadyKmsPresenter::settle(uint64_t timeout)
{
    if (failedImmediate || mailboxFailed) return VK_ERROR_SURFACE_LOST_KHR;
    if (submittedImmediate) {
        const auto start = Clock::now();
        int status, fence;
        uint64_t finished;
        if (!worker->take(timeout, status, fence, finished)) return VK_TIMEOUT;
        submittedImmediate = false;
        const auto elapsed = uint64_t(std::chrono::duration_cast<Nanoseconds>(Clock::now() - start).count());
        waitedNs += elapsed;
        if (!status) {
            output.close_fd(fence);
            ++completed;
            finishFlip(finished);
            return VK_SUCCESS;
        }
        // Only a rejected operation may be retried. Keep the same input
        // fence alive until the synchronous owner has submitted the fallback.
        if (status == READY_KMS_UNSUPPORTED || status == READY_KMS_BUSY) {
            std::fprintf(stderr, "READY_LINUX_KMS pipeline fallback=%d\n", status);
            if (status == READY_KMS_UNSUPPORTED) pending.swapchain->immediate = nullptr;
            status = regular(pending.frame->framebuffer, fence);
        }
        output.close_fd(fence);
        if (status) {
            failedImmediate = true;
            return VK_ERROR_SURFACE_LOST_KHR;
        }
        if (timeout != UINT64_MAX) timeout -= std::min(timeout, elapsed);
    }
    if (completion < 0) return VK_SUCCESS;
    const int ready = output.wait_fence(completion, timeout);
    if (ready == 0) return VK_TIMEOUT;
    if (ready < 0) return VK_ERROR_SURFACE_LOST_KHR;
    output.close_fd(completion);
    completion = -1;
    finishFlip();
    return VK_SUCCESS;
}

extern "C" ReadyKmsPresenter *ready_kms_presenter_create(const ReadyKmsOutput *output)
{
    if (!output || output->version != READY_KMS_OUTPUT_VERSION || output->size != sizeof(*output) ||
        !output->context || !output->width || !output->height || !output->modifiers || !output->import_image ||
        !output->close_framebuffer || !output->submit || !output->wait_fence || !output->close_fd) return nullptr;
    return new (std::nothrow) ReadyKmsPresenter(*output);
}

extern "C" void ready_kms_presenter_destroy(ReadyKmsPresenter *presenter)
{
    delete presenter;
}

static uint32_t scanoutFormat(ReadyKmsPresenter *presenter, VkFormat format)
{
    uint32_t fourcc = 0;
    if (format == VK_FORMAT_B8G8R8A8_UNORM || format == VK_FORMAT_B8G8R8A8_SRGB)
        fourcc = READY_DRM_FOURCC('X', 'R', '2', '4');
    else if (format == VK_FORMAT_R8G8B8A8_UNORM || format == VK_FORMAT_R8G8B8A8_SRGB)
        fourcc = READY_DRM_FOURCC('X', 'B', '2', '4');
    return fourcc && presenter->output.modifiers(presenter->output.context, fourcc, nullptr, 0) ? fourcc : 0;
}

extern "C" VkResult ready_kms_swapchain_create(ReadyKmsPresenter *presenter, VkPhysicalDevice physical, VkDevice device,
    VkInstance instance, PFN_vkGetInstanceProcAddr gipa, PFN_vkGetDeviceProcAddr gdpa,
    const VkSwapchainCreateInfoKHR *info, ReadyKmsSwapchain **value)
{
    *value = nullptr;
    const auto &output = presenter->output;
    if (info->imageExtent.width != output.width || info->imageExtent.height != output.height) return VK_ERROR_OUT_OF_DATE_KHR;
    const uint32_t fourcc = scanoutFormat(presenter, info->imageFormat);
    if (!fourcc || info->imageArrayLayers != 1 || info->flags || info->imageColorSpace != VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    try {
        auto swapchain = std::make_unique<ReadyKmsSwapchain>(*presenter, physical, device, instance, gipa, gdpa);
        const VkResult result = swapchain->initialize(*info, fourcc);
        if (result == VK_SUCCESS) *value = swapchain.release();
        return result;
    } catch (const std::bad_alloc &) {
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
}

extern "C" void ready_kms_swapchain_configure(ReadyKmsSwapchain *chain, ReadyKmsImmediate driver)
{
    auto &presenter = chain->presenter;
    // Only a game chain is configured. The library chain stays untouched.
    const auto p = ready_linux_kms_policy();
    const bool direct = p.mode == READY_MODE_IMMEDIATE && driver && !driver(&presenter.output, 0, -1);
    chain->flightLimit = p.flight;
    chain->synchronous = p.async_mode == READY_ASYNC_OFF || p.flight == 1;
    if (p.mode == READY_MODE_MAILBOX && !chain->synchronous && chain->frames.size() >= 3) {
        std::lock_guard guard(presenter.lock);
        try {
            if (!presenter.mailboxWorker.joinable())
                presenter.mailboxWorker = std::thread([&presenter]{ presenter.runMailbox(); });
            chain->mailbox = true;
        } catch (const std::system_error &) {}
    }
    if (direct) ready_kms_swapchain_set_immediate(chain, driver);
    if (p.mode || p.async_mode || p.flight || p.images) {
        std::fprintf(stderr, "READY_KMS_POLICY requested=%s path=%s images=%zu flight=%u sync=%d\n",
                     ready_policy_mode_name(p.mode), chain->mailbox ? "mailbox" :
                     direct ? "immediate" : p.mode ? "fifo" : "auto", chain->frames.size(),
                     chain->synchronous ? 1u : chain->flightLimit, int(chain->synchronous));
    }
}

extern "C" void ready_kms_swapchain_set_immediate(ReadyKmsSwapchain *swapchain, ReadyKmsImmediate submit)
{
    std::lock_guard lock(swapchain->presenter.lock);
    swapchain->immediate = submit;
    swapchain->reportedImmediate = false;
    const auto *enabled = std::getenv("READY_LINUX_KMS_PIPELINE");
    auto &presenter = swapchain->presenter;
    const auto policy = ready_presentation_policy();
    const bool pipeline = enabled && *enabled ? !std::strcmp(enabled, "1") :
        policy.async_mode == READY_ASYNC_ON || policy.flight > 1 || swapchain->flightLimit > 1;
    if (submit && !presenter.worker && !swapchain->synchronous && pipeline) {
        try {
            presenter.worker = std::make_unique<ImmediateWorker>(presenter.output);
        } catch (const std::exception &) {
            std::fprintf(stderr, "READY_LINUX_KMS pipeline fallback=worker-unavailable\n");
        }
    }
}

extern "C" void ready_kms_swapchain_destroy(ReadyKmsSwapchain *swapchain)
{
    auto &presenter = swapchain->presenter;
    {
        std::unique_lock lock(presenter.lock);
        presenter.drain(lock, UINT64_MAX);
        if (presenter.pending.swapchain == swapchain) {
            // The worker must return before any framebuffer can be destroyed.
            if (presenter.settle(presenter.submittedImmediate ? UINT64_MAX : shutdownWait) != VK_SUCCESS) {
                if (presenter.completion >= 0) presenter.output.close_fd(presenter.completion);
                presenter.completion = -1;
                presenter.pending = {};
            }
        }
        if (presenter.visible.swapchain == swapchain) presenter.visible = {};
    }
    delete swapchain;
}

extern "C" VkResult ready_kms_swapchain_images(ReadyKmsSwapchain *swapchain, uint32_t *count, VkImage *images)
{
    const uint32_t available = uint32_t(swapchain->frames.size());
    if (!images) { *count = available; return VK_SUCCESS; }
    *count = std::min(*count, available);
    for (uint32_t i = 0; i < *count; ++i) images[i] = swapchain->frames[i].image;
    return *count == available ? VK_SUCCESS : VK_INCOMPLETE;
}

extern "C" VkResult ready_kms_swapchain_acquire(ReadyKmsSwapchain *swapchain, uint64_t timeout, uint32_t *index)
{
    auto &presenter = swapchain->presenter;
    const bool forever = timeout == UINT64_MAX;
    const auto start = Clock::now();
    const auto availableTime = std::chrono::duration_cast<Nanoseconds>(Clock::time_point::max() - start).count();
    const auto deadline = start + Nanoseconds(std::min(timeout, uint64_t(availableTime)));
    std::unique_lock lock(presenter.lock);
    for (;;) {
        VkResult result = presenter.busy() ? VK_NOT_READY : presenter.settle(0);
        if (result < 0) return result;
        const unsigned used = unsigned(std::count_if(swapchain->frames.begin(), swapchain->frames.end(),
            [](const Frame &f) { return f.state == FrameState::acquired || f.state == FrameState::pending; }));
        const bool capped = swapchain->flightLimit && used >= swapchain->flightLimit;
        for (uint32_t i = 0; !capped && i < swapchain->frames.size(); ++i) {
            if (swapchain->frames[i].state != FrameState::available) continue;
            swapchain->frames[i].state = FrameState::acquired;
            *index = i;
            return VK_SUCCESS;
        }
        if (timeout == 0) return VK_NOT_READY;
        const uint64_t left = forever ? UINT64_MAX : timeLeft(deadline);
        if (left == 0) return VK_TIMEOUT;
        if (presenter.completion >= 0 || presenter.submittedImmediate) {
            result = presenter.settle(left);
            if (result != VK_SUCCESS) return result;
        } else if (forever) {
            presenter.changed.wait(lock);
        } else if (presenter.changed.wait_until(lock, deadline) == std::cv_status::timeout) {
            return VK_TIMEOUT;
        }
    }
}

extern "C" void ready_kms_swapchain_release_image(ReadyKmsSwapchain *swapchain, uint32_t index)
{
    auto &presenter = swapchain->presenter;
    std::unique_lock lock(presenter.lock);
    if (index >= swapchain->frames.size() || swapchain->frames[index].state != FrameState::acquired) return;
    swapchain->frames[index].state = FrameState::available;
    presenter.changed.notify_all();
}

extern "C" VkResult ready_kms_swapchain_present(ReadyKmsSwapchain *swapchain, VkQueue queue, uint32_t index)
{
    auto &presenter = swapchain->presenter;
    const auto &output = presenter.output;
    std::unique_lock lock(presenter.lock);
    if (index >= swapchain->frames.size() || swapchain->frames[index].state != FrameState::acquired) return VK_ERROR_OUT_OF_DATE_KHR;
    auto &frame = swapchain->frames[index];
    const bool mail = swapchain->mailbox && presenter.visible.swapchain == swapchain;
    if (!mail && !presenter.drain(lock, shutdownWait)) return VK_ERROR_SURFACE_LOST_KHR;
    if (frame.observed) frame.started = flipTime();
    const auto entered = swapchain->flight ? Clock::now() : Clock::time_point{};
    VkResult result = presenter.settle(shutdownWait);
    if (result != VK_SUCCESS) return VK_ERROR_SURFACE_LOST_KHR;
    // The queue already holds the application's waits and rendering. This
    // submit signals KMS. Insert the HUD here without a second one.
    const auto &hud = swapchain->hud;
    VkFence finished = VK_NULL_HANDLE;
    VkCommandBuffer paint = hud.record ? hud.record(hud.context, index, &finished) : VK_NULL_HANDLE;
    const VkSubmitInfo submit = {VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr,
        paint ? 1u : 0u, &paint, 1, &frame.exportSemaphore};
    result = swapchain->deviceProc<PFN_vkQueueSubmit>("vkQueueSubmit")(queue, 1, &submit, paint ? finished : VK_NULL_HANDLE);
    if (result != VK_SUCCESS) return result;
    if (paint) hud.submitted(hud.context);
    const VkSemaphoreGetFdInfoKHR sync = {VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR, nullptr,
        frame.exportSemaphore, VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT};
    int renderFence = -1;
    result = swapchain->deviceProc<PFN_vkGetSemaphoreFdKHR>("vkGetSemaphoreFdKHR")(swapchain->device, &sync, &renderFence);
    if (result != VK_SUCCESS) return result;
    if (mail) return presenter.enqueue({swapchain, &frame}, renderFence);
    // Another chain can change plane format or modifier. Only pure flips on
    // this same chain may skip vblank. Never retry a successful commit.
    if (swapchain->immediate && presenter.visible.swapchain == swapchain) {
        // Confirm driver acceptance synchronously on each new chain first.
        if (swapchain->reportedImmediate && presenter.worker && !swapchain->synchronous) {
            frame.state = FrameState::pending;
            presenter.pending = {swapchain, &frame};
            presenter.submittedImmediate = true;
            ++presenter.dispatched;
            presenter.worker->start(swapchain->immediate, frame.framebuffer, renderFence,
                                    swapchain->flight.get(), entered);
            return VK_SUCCESS;
        }
        const auto status = swapchain->timing
            ? swapchain->timing->measure(swapchain->immediate, output, frame.framebuffer, renderFence)
            : swapchain->flight
                ? swapchain->flight->measure(swapchain->immediate, output, frame.framebuffer, renderFence, entered)
                : swapchain->immediate(&output, frame.framebuffer, renderFence);
        if (!status) {
            output.close_fd(renderFence);
            presenter.pending = {swapchain, &frame};
            presenter.finishFlip();
            if (!swapchain->reportedImmediate) {
                swapchain->reportedImmediate = true;
                const auto *timing = std::getenv("READY_LINUX_KMS_TIMING");
                if (!presenter.worker && timing && !std::strcmp(timing, "1"))
                    swapchain->timing.reset(new (std::nothrow) ReadyKmsTiming);
                if (timing && !std::strcmp(timing, "flight"))
                    swapchain->flight.reset(new (std::nothrow) ReadyKmsFlight);
                std::fprintf(stderr, "READY_LINUX_KMS vsync=off immediate=accepted\n");
            }
            return VK_SUCCESS;
        }
        if (status == READY_KMS_UNSUPPORTED) {
            swapchain->immediate = nullptr;
            std::fprintf(stderr, "READY_LINUX_KMS vsync=on fallback=driver-rejected\n");
        } else if (status != READY_KMS_BUSY) {
            output.close_fd(renderFence);
            return VK_ERROR_SURFACE_LOST_KHR;
        }
    }
    const int submitted = presenter.regular(frame.framebuffer, renderFence);
    output.close_fd(renderFence);
    if (submitted != 0) {
        std::fprintf(stderr, "READY_PRESENT resident scanout submit failed fb=%u error=%d\n",
                     frame.framebuffer, submitted);
        return VK_ERROR_SURFACE_LOST_KHR;
    }
    frame.state = FrameState::pending;
    presenter.pending = {swapchain, &frame};
    presenter.changed.notify_all();
    if (swapchain->synchronous && presenter.settle(shutdownWait) != VK_SUCCESS) return VK_ERROR_SURFACE_LOST_KHR;
    return VK_SUCCESS;
}

extern "C" VkResult ready_kms_swapchain_complete(ReadyKmsSwapchain *swapchain)
{
    auto &presenter = swapchain->presenter;
    std::unique_lock lock(presenter.lock);
    if (!presenter.drain(lock, shutdownWait)) return VK_ERROR_SURFACE_LOST_KHR;
    return presenter.settle(shutdownWait) == VK_SUCCESS ? VK_SUCCESS : VK_ERROR_SURFACE_LOST_KHR;
}

extern "C" VkResult ready_kms_swapchain_present_selected(ReadyKmsSwapchain *swapchain, VkQueue queue, uint32_t index)
{
    auto &presenter = swapchain->presenter;
    {
        std::unique_lock lock(presenter.lock);
        if (!presenter.drain(lock, shutdownWait)) return VK_ERROR_SURFACE_LOST_KHR;
        if (presenter.settle(shutdownWait) != VK_SUCCESS) return VK_ERROR_SURFACE_LOST_KHR;
        if (index >= swapchain->frames.size() ||
            swapchain->frames[index].state != FrameState::available) return VK_ERROR_OUT_OF_DATE_KHR;
        swapchain->frames[index].state = FrameState::acquired;
    }
    const auto status = ready_kms_swapchain_present(swapchain, queue, index);
    if (status != VK_SUCCESS) {
        ready_kms_swapchain_release_image(swapchain, index);
        return status;
    }
    return ready_kms_swapchain_complete(swapchain);
}

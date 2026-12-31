// SPDX-License-Identifier: GPL-3.0-only
// CPU-only adapter for the direct Vulkan probe. SwiftShader provides the
// actual Vulkan objects, copies, synchronization and readback. Its single
// memory type and queue are exposed as two types and three queue handles to
// the upload layer. This cannot measure bandwidth or exercise hardware races.
#pragma once
#include "../ReadyVulkanUploads.h"
#include "../ReadyVulkanMemory.h"
#include "../ReadyVulkanUploadPolicy.hpp"
#include <dlfcn.h>

namespace cpu
{
inline PFN_vkGetInstanceProcAddr driver;
inline PFN_vkGetDeviceProcAddr deviceProc;
inline VkInstance instance;
inline PFN_vkGetInstanceProcAddr frontInstance{};
inline PFN_vkGetDeviceProcAddr frontDevice{};
inline uint32_t slot;
inline VkDevice device;
inline VkQueue queue;
inline VkDriverId model = VK_DRIVER_ID_NVIDIA_PROPRIETARY;
inline size_t invalidFrees{};
inline VkDeviceMemory poisoned()
{
    return reinterpret_cast<VkDeviceMemory>(&invalidFrees);
}
inline bool failLocal = false, failQueue = false, failSlot = false, linuxGuest = false;
inline size_t uploads = 0, ring = 0, waits = 0, wraps = 0, local = 0;
inline VkQueue copyQueue()
{
    return reinterpret_cast<VkQueue>(&queue);
}

#define RAW(fn) (reinterpret_cast<PFN_vk##fn>(deviceProc(device, "vk" #fn)))
#define INSTANCE(fn) (reinterpret_cast<PFN_vk##fn>(driver(instance, "vk" #fn)))

inline void VKAPI_CALL properties(VkPhysicalDevice gpu, VkPhysicalDeviceProperties2 *props)
{
    INSTANCE(GetPhysicalDeviceProperties2)(gpu, props);
    props->properties.deviceType = VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU;
    for (auto *p = static_cast<VkBaseOutStructure *>(props->pNext); p; p = p->pNext)
        if (p->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES)
            reinterpret_cast<VkPhysicalDeviceDriverProperties *>(p)->driverID = model;
}

inline void VKAPI_CALL memory(VkPhysicalDevice gpu, VkPhysicalDeviceMemoryProperties *props)
{
    INSTANCE(GetPhysicalDeviceMemoryProperties)(gpu, props);
    REQUIRE(props->memoryTypeCount == 1);
    props->memoryTypeCount = 2;
    props->memoryTypes[0].propertyFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    props->memoryTypes[1] = {VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0};
}

inline void VKAPI_CALL families(VkPhysicalDevice gpu, uint32_t *count, VkQueueFamilyProperties *props)
{
    // The real presentation front end supplies a fixed-size output
    // array. The software ICD fills up to its input count.
    if (props) {
        if (!*count) return;
        *count = 1;
    }
    INSTANCE(GetPhysicalDeviceQueueFamilyProperties)(gpu, count, props);
    REQUIRE(*count == 1);
    if (props) props->queueCount = frontInstance ? 4 : 3;
}

inline void VKAPI_CALL requirements(VkDevice dev, const VkBufferMemoryRequirementsInfo2 *info,
                                    VkMemoryRequirements2 *out)
{
    RAW(GetBufferMemoryRequirements2)(dev, info, out);
    out->memoryRequirements.memoryTypeBits |= 2;
}

inline VkResult VKAPI_CALL allocate(VkDevice dev, const VkMemoryAllocateInfo *info,
                                    const VkAllocationCallbacks *allocator, VkDeviceMemory *out)
{
    auto copy = *info;
    if (copy.memoryTypeIndex == 1) {
        if (failLocal) {
            *out = poisoned();
            return VK_ERROR_OUT_OF_DEVICE_MEMORY;
        }
        ++local;
    } else if (copy.allocationSize == ready_upload::SlotBytes) {
        if (failSlot) {
            *out = poisoned();
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
        ++ring;
    }
    copy.memoryTypeIndex = 0;
    return RAW(AllocateMemory)(dev, &copy, allocator, out);
}

// Model a wait-before-signal pair on two independent queues with one
// physical SwiftShader queue. Keep the consumer pending until the producer
// has submitted or a host signal has published the late bytes.
inline VkQueue secondQueue()
{
    return reinterpret_cast<VkQueue>(&device);
}
inline VkSemaphore gate{};
inline bool defer = false;
struct Deferred {
    VkSubmitInfo2 submitted[8]{};
    VkCommandBufferSubmitInfo command[8]{};
    VkSemaphoreSubmitInfo wait[8]{}, signal[8]{};
    VkFence fence{};
    uint32_t count = 0;
    void put(uint32_t n, const VkSubmitInfo2 *incoming, VkFence f)
    {
        REQUIRE(!count && n <= 8);
        fence = f;
        count = n;
        for (unsigned i = 0; i < n; ++i) {
            auto &dst = submitted[i];
            dst = incoming[i];
            REQUIRE(!dst.pNext && dst.commandBufferInfoCount <= 1 && dst.signalSemaphoreInfoCount <= 1 &&
                    dst.waitSemaphoreInfoCount <= 1);
            if (dst.commandBufferInfoCount) {
                command[i] = *dst.pCommandBufferInfos;
                dst.pCommandBufferInfos = &command[i];
            }
            if (dst.waitSemaphoreInfoCount) {
                wait[i] = *dst.pWaitSemaphoreInfos;
                dst.pWaitSemaphoreInfos = &wait[i];
            }
            if (dst.signalSemaphoreInfoCount) {
                signal[i] = *dst.pSignalSemaphoreInfos;
                dst.pSignalSemaphoreInfos = &signal[i];
            }
        }
    }
    void run()
    {
        REQUIRE(count);
        CHECK(RAW(QueueSubmit2)(queue, count, submitted, fence));
        count = 0;
    }
};
inline Deferred saved{};
inline VkResult VKAPI_CALL submit2(VkQueue q, uint32_t count, const VkSubmitInfo2 *infos, VkFence fence)
{
    if (q == queue && defer) {
        saved.put(count, infos, fence);
        return VK_SUCCESS;
    }
    if (q == secondQueue()) q = queue;
    return RAW(QueueSubmit2)(q, count, infos, fence);
}

inline void VKAPI_CALL getQueue(VkDevice dev, uint32_t family, uint32_t index, VkQueue *out)
{
    RAW(GetDeviceQueue)(dev, family, 0, &queue);
    // With presentation, queue two belongs to the presenter. There is no
    // swapchain in this probe so that handle never receives a submission.
    if (frontInstance && index == 2) *out = reinterpret_cast<VkQueue>(&frontInstance);
    else *out = index >= 2 ? copyQueue() : index ? secondQueue() : queue;
}

inline VkResult VKAPI_CALL submit(VkQueue q, uint32_t count, const VkSubmitInfo *infos, VkFence fence)
{
    if (q == copyQueue()) {
        ++uploads;
        q = queue;
    } else if (failQueue) {
        failQueue = false;
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    } else if (count > 1) {
        ++wraps;
        if (infos[0].waitSemaphoreCount) ++waits;
    }
    return RAW(QueueSubmit)(q, count, infos, fence);
}

inline void VKAPI_CALL release(VkDevice dev, VkDeviceMemory handle, const VkAllocationCallbacks *allocator)
{
    if (handle == poisoned()) {
        ++invalidFrees;
        return;
    }
    RAW(FreeMemory)(dev, handle, allocator);
}
inline PFN_vkVoidFunction VKAPI_CALL gdpa(VkDevice dev, const char *name)
{
#define REPLACE(entry, fn)                                                                                             \
    if (!std::strcmp(name, "vk" #entry)) return reinterpret_cast<PFN_vkVoidFunction>(fn)
    REPLACE(GetDeviceQueue, getQueue);
    REPLACE(GetBufferMemoryRequirements2, requirements);
    REPLACE(AllocateMemory, allocate);
    REPLACE(FreeMemory, release);
    REPLACE(QueueSubmit, submit);
    REPLACE(QueueSubmit2, submit2);
    return deviceProc(dev, name);
}

inline VkResult VKAPI_CALL create(VkPhysicalDevice gpu, const VkDeviceCreateInfo *info,
                                  const VkAllocationCallbacks *allocator, VkDevice *out)
{
    REQUIRE(info->queueCreateInfoCount == 1);
    auto q = info->pQueueCreateInfos[0];
    q.queueCount = 1;
    auto copy = *info;
    copy.pQueueCreateInfos = &q;
    auto result = INSTANCE(CreateDevice)(gpu, &copy, allocator, out);
    if (!result) device = *out;
    return result;
}

inline PFN_vkVoidFunction VKAPI_CALL gipa(VkInstance inst, const char *name)
{
    REPLACE(CreateDevice, create);
    REPLACE(GetPhysicalDeviceProperties2, properties);
    REPLACE(GetPhysicalDeviceQueueFamilyProperties, families);
    REPLACE(GetPhysicalDeviceMemoryProperties, memory);
    REPLACE(GetDeviceProcAddr, gdpa);
    return driver(inst, name);
}
#undef REPLACE

inline PFN_vkVoidFunction get(const char *name, bool instanceEntry = false)
{
    if (frontDevice) return instanceEntry ? frontInstance(instance, name) : frontDevice(device, name);
    if (linuxGuest) return ready_upload_linux_resolver(device, gdpa)(device, name);
    if (instanceEntry) return ready_upload_instance_proc(slot, name, gdpa(device, name));
    return ready_upload_device_proc(device, name, gdpa(device, name));
}

inline void load(const char *path)
{
    void *lib = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    REQUIRE(lib);
    auto negotiate = reinterpret_cast<VkResult (*)(uint32_t *)>(dlsym(lib, "vk_icdNegotiateLoaderICDInterfaceVersion"));
    driver = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(lib, "vk_icdGetInstanceProcAddr"));
    REQUIRE(negotiate && driver);
    uint32_t version = 5;
    CHECK(negotiate(&version));
}

inline void policy()
{
    using namespace ready_upload;
    // Two GIPA results on the same thread must retain their own fallback
    // entry points even when neither handle belongs to a staged device.
    auto first = ready_upload_open_instance("A", VK_API_VERSION_1_1);
    auto second = ready_upload_open_instance("B", VK_API_VERSION_1_3);
    REQUIRE(first && second && first != second);
    const auto reset = [](uint32_t slot, PFN_vkResetCommandBuffer next) {
        return reinterpret_cast<PFN_vkResetCommandBuffer>(ready_upload_instance_proc(
            slot, "vkResetCommandBuffer", reinterpret_cast<PFN_vkVoidFunction>(next)));
    };
    auto a = reset(first, [](VkCommandBuffer, VkCommandBufferResetFlags) { return VK_SUCCESS; });
    auto b = reset(second, [](VkCommandBuffer, VkCommandBufferResetFlags) { return VK_ERROR_OUT_OF_HOST_MEMORY; });
    REQUIRE(a(nullptr, 0) == VK_SUCCESS && b(nullptr, 0) == VK_ERROR_OUT_OF_HOST_MEMORY);
    ready_upload_close_instance(first);
    ready_upload_close_instance(second);
    REQUIRE(!ready_upload_open_instance("DXVK", VK_API_VERSION_1_3));
    REQUIRE(!ready_upload_open_instance("vkd3d", VK_API_VERSION_1_3));
    VkPhysicalDeviceMemoryProperties heaps{};
    constexpr auto system = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    heaps.memoryTypeCount = 1;
    heaps.memoryTypes[0].propertyFlags = system | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    REQUIRE(ready_vulkan_hide_bar(&heaps) == 0); // UMA
    heaps.memoryTypeCount = 2;
    heaps.memoryTypes[1].propertyFlags = system;
    setenv("READY_HIDE_BAR_MEMORY", "0", 1);
    REQUIRE(ready_vulkan_hide_bar(&heaps) == 0);
    unsetenv("READY_HIDE_BAR_MEMORY");
    REQUIRE(ready_vulkan_hide_bar(&heaps) == 1);
    REQUIRE(heaps.memoryTypes[0].propertyFlags == VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    REQUIRE(heaps.memoryTypes[1].propertyFlags == system);
    REQUIRE(native(nullptr) && native("Engine") && !native("vkd3d") && !native("DXVK") && !native("VKD3D-PROTON"));
    REQUIRE(!supported(VK_PHYSICAL_DEVICE_TYPE_CPU, VK_DRIVER_ID_MESA_RADV));
    REQUIRE(!supported(VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU, VK_DRIVER_ID_MOLTENVK));
    VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    info.size = 32 * MiB;
    info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    REQUIRE(source(info));
    for (auto extra : {VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                       VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT}) {
        info.usage |= extra;
        REQUIRE(!source(info));
        info.usage &= ~extra;
    }
    info.flags = VK_BUFFER_CREATE_SPARSE_BINDING_BIT;
    REQUIRE(!source(info));
    info.flags = 0;
    info.size = MinBytes - 1;
    REQUIRE(!source(info));
    info.size = MaxBytes + 1;
    REQUIRE(!source(info));
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 2};
    region.bufferOffset = 123;
    region.bufferRowLength = 32;
    region.bufferImageHeight = 16;
    region.imageExtent = {19, 9, 1};
    auto r = footprint(region, MiB, {4, 4, 1}, 16);
    REQUIRE(r.begin == 123 && r.end == 123 + (8 * 4 + 8 * 2 + 5) * 16);
    region.imageSubresource.layerCount = 1;
    region.imageExtent.depth = 3;
    r = footprint(region, MiB, {1, 1, 1}, 4);
    REQUIRE(r.end == 123 + (2 * 32 * 16 + 8 * 32 + 19) * 4);
    region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
    REQUIRE(footprint(region, MiB, {1, 1, 1}, 4).end == MiB);
    region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    region.imageExtent = {UINT32_MAX, UINT32_MAX, UINT32_MAX};
    REQUIRE(footprint(region, MiB, {1, 1, 1}, 16).end == MiB);
    std::vector<Interval> intervals;
    include(intervals, {128, 191});
    include(intervals, {193, 250});
    include(intervals, {2, 5});
    REQUIRE(!contains(intervals, {190, 195}));
    include(intervals, {4, 201});
    REQUIRE(intervals.size() == 1 && contains(intervals, {2, 250}) && !contains(intervals, {1, 251}));
}
#undef RAW
#undef INSTANCE
} // namespace cpu

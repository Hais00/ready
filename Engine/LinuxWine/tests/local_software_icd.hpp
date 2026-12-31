// SPDX-License-Identifier: GPL-3.0-only
// CPU-only control. Directly open the one requested ICD. No platform
// Vulkan loader, no fallback to Metal or a hardware driver.
#pragma once
#include <vulkan/vulkan_core.h>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <vector>
#ifdef READY_LOCAL_ELF_ICD
#ifndef LEGACY_X18
#error Use the same x18 layout as the Ready resident owner for Linux ELF
#endif
extern "C" int rk_load_linux_cpu(const char *, PFN_vkGetInstanceProcAddr *);
#endif

struct LocalSoftwareICD {
    void *library = nullptr;
    PFN_vkGetInstanceProcAddr get = nullptr;
    VkInstance instance{};
    VkPhysicalDevice physical{};
    struct {
        VkDevice device;
        PFN_vkGetDeviceProcAddr resolve;
        VkQueue queue;
        uint32_t family;
        VkPhysicalDeviceMemoryProperties memory;
    } gpu{};
    VkPhysicalDeviceProperties props{};
    uint32_t externalFeatures{}, externalFD{};
    bool semaphoreFD = false;
    LocalSoftwareICD() = default;
    LocalSoftwareICD(const LocalSoftwareICD &) = delete;
    LocalSoftwareICD &operator=(const LocalSoftwareICD &) = delete;

    int open(const char *file)
    {
        if (!file || !*file || gpu.device || library) return 1;
#ifdef READY_LOCAL_ELF_ICD
        if (get || rk_load_linux_cpu(file, &get)) return 2;
#else
        library = dlopen(file, RTLD_LOCAL | RTLD_NOW | RTLD_FIRST);
        if (!library) { fprintf(stderr, "software ICD load failed\n"); return 2; }
        get = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(library, "vkGetInstanceProcAddr"));
#endif
        if (!get) return 3;
#define LOAD(f) auto f = reinterpret_cast<PFN_##f>(get(instance, #f)); if (!f) return __LINE__
#define CHECK_VK(expr) do { VkResult result = (expr); if (result != VK_SUCCESS) { \
    fprintf(stderr, "software Vulkan status=%d line=%d\n", result, __LINE__); return __LINE__; } } while (0)
        LOAD(vkCreateInstance);
        VkApplicationInfo application{VK_STRUCTURE_TYPE_APPLICATION_INFO};
        application.pApplicationName = "Ready local ICD control";
        application.apiVersion = VK_API_VERSION_1_1;
        VkInstanceCreateInfo ci{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        ci.pApplicationInfo = &application;
        CHECK_VK(vkCreateInstance(&ci, nullptr, &instance));
        LOAD(vkEnumeratePhysicalDevices);
        LOAD(vkGetPhysicalDeviceProperties2);
        LOAD(vkGetPhysicalDeviceExternalBufferProperties);
        LOAD(vkGetPhysicalDeviceMemoryProperties);
        LOAD(vkGetPhysicalDeviceQueueFamilyProperties);
        LOAD(vkEnumerateDeviceExtensionProperties);
        LOAD(vkCreateDevice);
        LOAD(vkGetDeviceProcAddr);
        uint32_t count = 0;
        CHECK_VK(vkEnumeratePhysicalDevices(instance, &count, nullptr));
        if (count != 1) return __LINE__;
        CHECK_VK(vkEnumeratePhysicalDevices(instance, &count, &physical));
        VkPhysicalDeviceProperties2 info{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
        vkGetPhysicalDeviceProperties2(physical, &info);
        props = info.properties;
#ifdef READY_LKL_CONTROL_LAB
        /* The isolated NVIDIA client. The card is the only adapter it has. */
        if (props.deviceType != VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU || props.vendorID != 0x10de) return __LINE__;
#else
        if (props.deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU) return __LINE__;
#endif
        count = 0;
        CHECK_VK(vkEnumerateDeviceExtensionProperties(physical, nullptr, &count, nullptr));
        std::vector<VkExtensionProperties> extensions(count);
        CHECK_VK(vkEnumerateDeviceExtensionProperties(physical, nullptr, &count, extensions.data()));
        for (auto &e : extensions) {
            if (!strcmp(e.extensionName, VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME)) semaphoreFD = true;
        }
        VkPhysicalDeviceExternalBufferInfo requested{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO};
        requested.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        requested.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
        VkExternalBufferProperties available{VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES};
        vkGetPhysicalDeviceExternalBufferProperties(physical, &requested, &available);
        externalFeatures = available.externalMemoryProperties.externalMemoryFeatures;
        requested.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
        available = {VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES};
        vkGetPhysicalDeviceExternalBufferProperties(physical, &requested, &available);
        externalFD = available.externalMemoryProperties.externalMemoryFeatures;
        vkGetPhysicalDeviceMemoryProperties(physical, &gpu.memory);
        vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, nullptr);
        std::vector<VkQueueFamilyProperties> families(count);
        vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, families.data());
        while (gpu.family < count && !(families[gpu.family].queueFlags & VK_QUEUE_GRAPHICS_BIT)) ++gpu.family;
        if (gpu.family == count) return __LINE__;
        float priority = 1;
        VkDeviceQueueCreateInfo q{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
        q.queueCount = 1;
        q.queueFamilyIndex = gpu.family;
        q.pQueuePriorities = &priority;
        VkDeviceCreateInfo device{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
        device.pQueueCreateInfos = &q;
        device.queueCreateInfoCount = 1;
        CHECK_VK(vkCreateDevice(physical, &device, nullptr, &gpu.device));
        gpu.resolve = vkGetDeviceProcAddr;
        auto getQueue = reinterpret_cast<PFN_vkGetDeviceQueue>(gpu.resolve(gpu.device, "vkGetDeviceQueue"));
        if (!getQueue) return __LINE__;
        getQueue(gpu.device, gpu.family, 0, &gpu.queue);
        return gpu.queue ? 0 : __LINE__;
#undef LOAD
    }

    // Local Vulkan transfer and coherent readback, unrelated to the
    // separate DRM sharing test. Never import an LKL fd into Darwin.
    int testCopy(uint32_t word)
    {
#define LOAD(f) auto f = reinterpret_cast<PFN_##f>(gpu.resolve(gpu.device, #f)); if (!f) return __LINE__
        LOAD(vkCreateBuffer); LOAD(vkGetBufferMemoryRequirements);
        LOAD(vkMapMemory); LOAD(vkUnmapMemory);
        LOAD(vkAllocateMemory); LOAD(vkBindBufferMemory);
        LOAD(vkCreateCommandPool); LOAD(vkAllocateCommandBuffers); LOAD(vkBeginCommandBuffer);
        LOAD(vkCmdFillBuffer); LOAD(vkCmdPipelineBarrier); LOAD(vkCmdCopyBuffer); LOAD(vkEndCommandBuffer);
        LOAD(vkCreateFence); LOAD(vkQueueSubmit); LOAD(vkWaitForFences);
        LOAD(vkDestroyFence); LOAD(vkDestroyCommandPool); LOAD(vkDestroyBuffer); LOAD(vkFreeMemory);
        constexpr VkDeviceSize length = 16384;
        VkBuffer buffer[2]{};
        VkDeviceMemory memory[2]{};
        for (unsigned i = 0; i < 2; ++i) {
            VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
            info.size = length;
            info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT | (i ? 0 : VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
            CHECK_VK(vkCreateBuffer(gpu.device, &info, nullptr, &buffer[i]));
            VkMemoryRequirements req;
            vkGetBufferMemoryRequirements(gpu.device, buffer[i], &req);
            if (req.size < length) return __LINE__;
            uint32_t allowed = req.memoryTypeBits;
            uint32_t index = 0;
            const auto need = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
            while (index < gpu.memory.memoryTypeCount && (!(allowed & (1u << index)) ||
                   (i && (gpu.memory.memoryTypes[index].propertyFlags & need) != need))) ++index;
            if (index >= gpu.memory.memoryTypeCount) return __LINE__;
            VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
            allocation.allocationSize = req.size;
            allocation.memoryTypeIndex = index;
            CHECK_VK(vkAllocateMemory(gpu.device, &allocation, nullptr, &memory[i]));
            CHECK_VK(vkBindBufferMemory(gpu.device, buffer[i], memory[i], 0));
        }
        VkCommandPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        poolInfo.queueFamilyIndex = gpu.family;
        VkCommandPool pool{};
        CHECK_VK(vkCreateCommandPool(gpu.device, &poolInfo, nullptr, &pool));
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.commandPool = pool;
        ai.commandBufferCount = 1;
        VkCommandBuffer cmd{};
        CHECK_VK(vkAllocateCommandBuffers(gpu.device, &ai, &cmd));
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        CHECK_VK(vkBeginCommandBuffer(cmd, &begin));
        vkCmdFillBuffer(cmd, buffer[0], 0, length, word);
        VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
            0, 1, &barrier, 0, nullptr, 0, nullptr);
        VkBufferCopy region{0, 0, length};
        vkCmdCopyBuffer(cmd, buffer[0], buffer[1], 1, &region);
        barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
            0, 1, &barrier, 0, nullptr, 0, nullptr);
        CHECK_VK(vkEndCommandBuffer(cmd));
        VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        VkFence fence{};
        CHECK_VK(vkCreateFence(gpu.device, &fi, nullptr, &fence));
        VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        submit.pCommandBuffers = &cmd;
        submit.commandBufferCount = 1;
        CHECK_VK(vkQueueSubmit(gpu.queue, 1, &submit, fence));
        CHECK_VK(vkWaitForFences(gpu.device, 1, &fence, VK_TRUE, 5000000000ULL));
        void *mapping = nullptr;
        CHECK_VK(vkMapMemory(gpu.device, memory[1], 0, length, 0, &mapping));
        int status = 0;
        for (unsigned i = 0; i < length / 4; ++i)
            if (static_cast<const uint32_t *>(mapping)[i] != word) status = __LINE__;
        vkUnmapMemory(gpu.device, memory[1]);
        vkDestroyFence(gpu.device, fence, nullptr);
        vkDestroyCommandPool(gpu.device, pool, nullptr);
        for (unsigned i = 0; i < 2; ++i) {
            vkDestroyBuffer(gpu.device, buffer[i], nullptr);
            vkFreeMemory(gpu.device, memory[i], nullptr);
        }
        return status;
#undef LOAD
#undef CHECK_VK
    }
    void close()
    {
        if (gpu.device && gpu.resolve) {
            auto idle = reinterpret_cast<PFN_vkDeviceWaitIdle>(gpu.resolve(gpu.device, "vkDeviceWaitIdle"));
            auto destroy = reinterpret_cast<PFN_vkDestroyDevice>(gpu.resolve(gpu.device, "vkDestroyDevice"));
            if (!idle || !destroy || idle(gpu.device) != VK_SUCCESS) return;
            destroy(gpu.device, nullptr);
            gpu.device = VK_NULL_HANDLE;
        }
        if (instance) {
            auto destroy = reinterpret_cast<PFN_vkDestroyInstance>(get(instance, "vkDestroyInstance"));
            if (destroy) destroy(instance, nullptr);
            instance = VK_NULL_HANDLE;
        }
        // Keep driver code resident until this one-shot executable exits.
    }
    ~LocalSoftwareICD() { close(); }
};

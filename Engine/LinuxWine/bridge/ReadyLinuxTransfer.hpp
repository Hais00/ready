// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <vulkan/vulkan.h>
#include <functional>
#include <mutex>

// Diagnostic only. Call with exclusive access to the owner's queue. This
// borrows the device and queue and owns only the temporary transfer objects.
struct ReadyLinuxTransfer {
    VkDevice device;
    PFN_vkGetDeviceProcAddr resolve;
    VkQueue queue;
    uint32_t family;
    VkPhysicalDeviceMemoryProperties memory;
    // Optional native stream state, never serialized to the guest.
    class ReadyLinuxImageRead *encoderRead = nullptr;
    uint32_t encoderFamily = VK_QUEUE_FAMILY_IGNORED;
    // Optional: returns once the owner's own commands on `queue` have read a presented image.
    // Only its end has to wait for them. The guest's next use is behind them on the queue.
    const std::function<void(VkImage)> *pictureRead = nullptr;
    // Serialize device-wide idle calls with the optional native HUD queue.
    std::mutex *hudSubmit = nullptr;
    // Optional second queue for a guest, which only copies, at the same time as the
    // first one draws. The owner's thread submits to both.
    VkQueue copy = VK_NULL_HANDLE;
    uint32_t copyFamily = VK_QUEUE_FAMILY_IGNORED;
    // Optional direct-Vulkan staging policy. Accessed only by the host.
    const struct ReadyVulkanGuestUploads *uploads = nullptr;
    // The GPU has no memory of its own: device-local memory is the Mac's, cached and coherent,
    // and a guest can map it as it is. Never for a card, whose memory is behind a BAR.
    bool unified = false;

    // A family with nothing but copies has engines of its own. Every other one can wait
    // for the work of the graphics queue, or is there for video.
    static uint32_t copyOnly(const VkQueueFamilyProperties *families, uint32_t count) {
        for (uint32_t i = 0; i < count; ++i) {
            constexpr VkQueueFlags also = VK_QUEUE_SPARSE_BINDING_BIT | VK_QUEUE_PROTECTED_BIT;
            if (families[i].queueCount && (families[i].queueFlags & ~also) == VK_QUEUE_TRANSFER_BIT) return i;
        }
        return VK_QUEUE_FAMILY_IGNORED;
    }

    VkResult roundTrip(uint32_t input, uint32_t &output) const {
#define LOAD(name) const auto name = reinterpret_cast<PFN_##name>(resolve(device, #name)); \
    if (!name) return VK_ERROR_INITIALIZATION_FAILED
        LOAD(vkCreateBuffer);
        LOAD(vkDestroyBuffer);
        LOAD(vkGetBufferMemoryRequirements);
        LOAD(vkAllocateMemory);
        LOAD(vkFreeMemory);
        LOAD(vkBindBufferMemory);
        LOAD(vkMapMemory);
        LOAD(vkUnmapMemory);
        LOAD(vkCreateCommandPool);
        LOAD(vkDestroyCommandPool);
        LOAD(vkAllocateCommandBuffers);
        LOAD(vkBeginCommandBuffer);
        LOAD(vkEndCommandBuffer);
        LOAD(vkCmdFillBuffer);
        LOAD(vkCmdPipelineBarrier);
        LOAD(vkCreateFence);
        LOAD(vkDestroyFence);
        LOAD(vkQueueSubmit);
        LOAD(vkWaitForFences);
#undef LOAD
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceMemory allocation = VK_NULL_HANDLE;
        VkCommandPool pool = VK_NULL_HANDLE;
        VkFence fence = VK_NULL_HANDLE;
        void *mapping = nullptr;
        auto execute = [&]() -> VkResult {
#define TRY_VK(call) do { VkResult result = (call); if (result != VK_SUCCESS) return result; } while (0)
            VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
            info.size = sizeof(input);
            info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
            TRY_VK(vkCreateBuffer(device, &info, nullptr, &buffer));
            VkMemoryRequirements needs;
            vkGetBufferMemoryRequirements(device, buffer, &needs);
            VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
            alloc.allocationSize = needs.size;
            constexpr auto flags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
            for (; alloc.memoryTypeIndex < memory.memoryTypeCount; ++alloc.memoryTypeIndex) {
                if ((needs.memoryTypeBits & (1u << alloc.memoryTypeIndex)) &&
                    (memory.memoryTypes[alloc.memoryTypeIndex].propertyFlags & flags) == flags) break;
            }
            if (alloc.memoryTypeIndex == memory.memoryTypeCount) return VK_ERROR_FEATURE_NOT_PRESENT;
            TRY_VK(vkAllocateMemory(device, &alloc, nullptr, &allocation));
            TRY_VK(vkBindBufferMemory(device, buffer, allocation, 0));
            TRY_VK(vkMapMemory(device, allocation, 0, VK_WHOLE_SIZE, 0, &mapping));
            auto *word = static_cast<volatile uint32_t *>(mapping);
            *word = ~input;
            VkCommandPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
            poolInfo.queueFamilyIndex = family;
            TRY_VK(vkCreateCommandPool(device, &poolInfo, nullptr, &pool));
            VkCommandBufferAllocateInfo request{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
            request.commandPool = pool;
            request.commandBufferCount = 1;
            VkCommandBuffer cmd;
            TRY_VK(vkAllocateCommandBuffers(device, &request, &cmd));
            VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            TRY_VK(vkBeginCommandBuffer(cmd, &begin));
            vkCmdFillBuffer(cmd, buffer, 0, sizeof(input), input);
            VkMemoryBarrier read{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
            read.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            read.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                                 0, 1, &read, 0, nullptr, 0, nullptr);
            TRY_VK(vkEndCommandBuffer(cmd));
            VkFenceCreateInfo sync{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
            TRY_VK(vkCreateFence(device, &sync, nullptr, &fence));
            VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
            submit.commandBufferCount = 1;
            submit.pCommandBuffers = &cmd;
            TRY_VK(vkQueueSubmit(queue, 1, &submit, fence));
            TRY_VK(vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX));
            output = *word;
            return output == input ? VK_SUCCESS : VK_ERROR_UNKNOWN;
#undef TRY_VK
        };
        VkResult result = execute();
        if (fence) vkDestroyFence(device, fence, nullptr);
        if (pool) vkDestroyCommandPool(device, pool, nullptr);
        if (mapping) vkUnmapMemory(device, allocation);
        if (buffer) vkDestroyBuffer(device, buffer, nullptr);
        if (allocation) vkFreeMemory(device, allocation, nullptr);
        return result;
    }
};

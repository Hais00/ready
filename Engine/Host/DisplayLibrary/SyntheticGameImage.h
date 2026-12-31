// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "ReadyGameImageItem.h"

#include <stdexcept>

/// A Vulkan producer used to verify one-target composition without running Wine.
/// The Qt texture borrows the VkImage. Destroy the scene graph before this item.
class SyntheticGameImage final : public ReadyGameImageItem {
public:
    SyntheticGameImage(VkPhysicalDevice physical, PFN_vkGetPhysicalDeviceMemoryProperties getMemoryProperties,
                       VkDevice device, PFN_vkGetDeviceProcAddr resolve, VkQueue queue, uint32_t family)
        : device(device), resolve(resolve)
    {
        VkImageCreateInfo imageInfo = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        imageInfo.imageType = VK_IMAGE_TYPE_2D;
        imageInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
        imageInfo.extent = {width, height, 1};
        imageInfo.mipLevels = imageInfo.arrayLayers = 1;
        imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
        imageInfo.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        try {
            check(proc<PFN_vkCreateImage>("vkCreateImage")(device, &imageInfo, nullptr, &image));
            VkMemoryRequirements requirements = {};
            proc<PFN_vkGetImageMemoryRequirements>("vkGetImageMemoryRequirements")(device, image, &requirements);
            VkPhysicalDeviceMemoryProperties memory = {};
            getMemoryProperties(physical, &memory);
            uint32_t type = 0;
            for (; type < memory.memoryTypeCount; ++type) {
                if ((requirements.memoryTypeBits & (1u << type))
                    && (memory.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) break;
            }
            if (type == memory.memoryTypeCount) throw std::runtime_error("game image needs device-local memory");
            VkMemoryAllocateInfo info = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
            info.allocationSize = requirements.size;
            info.memoryTypeIndex = type;
            check(proc<PFN_vkAllocateMemory>("vkAllocateMemory")(device, &info, nullptr, &allocation));
            check(proc<PFN_vkBindImageMemory>("vkBindImageMemory")(device, image, allocation, 0));
            draw(queue, family);
            setFrameImage(image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, imageInfo.format, QSize(width, height));
        } catch (...) {
            releaseImage();
            throw;
        }
    }

    ~SyntheticGameImage() override { releaseImage(); }

private:
    static constexpr int width = 64;
    static constexpr int height = 64;
    VkDevice device;
    PFN_vkGetDeviceProcAddr resolve;
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory allocation = VK_NULL_HANDLE;

    template<typename Fn> Fn proc(const char *name) const
    {
        return reinterpret_cast<Fn>(resolve(device, name));
    }

    static void check(VkResult result)
    {
        if (result != VK_SUCCESS) throw std::runtime_error("Vulkan game image result=" + std::to_string(result));
    }

    void releaseImage()
    {
        if (image) proc<PFN_vkDestroyImage>("vkDestroyImage")(device, image, nullptr);
        if (allocation) proc<PFN_vkFreeMemory>("vkFreeMemory")(device, allocation, nullptr);
    }

    void draw(VkQueue queue, uint32_t family)
    {
        VkCommandPoolCreateInfo poolInfo = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        poolInfo.queueFamilyIndex = family;
        struct CommandPool {
            VkDevice device;
            PFN_vkDestroyCommandPool destroy;
            VkCommandPool pool = VK_NULL_HANDLE;
            ~CommandPool() { if (pool) destroy(device, pool, nullptr); }
        } scratch{device, proc<PFN_vkDestroyCommandPool>("vkDestroyCommandPool")};
        check(proc<PFN_vkCreateCommandPool>("vkCreateCommandPool")(device, &poolInfo, nullptr, &scratch.pool));
        VkCommandBufferAllocateInfo commandInfo = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        commandInfo.commandPool = scratch.pool;
        commandInfo.commandBufferCount = 1;
        VkCommandBuffer command = VK_NULL_HANDLE;
        check(proc<PFN_vkAllocateCommandBuffers>("vkAllocateCommandBuffers")(device, &commandInfo, &command));
        VkCommandBufferBeginInfo begin = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        check(proc<PFN_vkBeginCommandBuffer>("vkBeginCommandBuffer")(command, &begin));
        const auto barrier = proc<PFN_vkCmdPipelineBarrier>("vkCmdPipelineBarrier");
        VkImageMemoryBarrier transition = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        transition.srcQueueFamilyIndex = transition.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        transition.image = image;
        transition.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        transition.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        transition.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        transition.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        barrier(command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                0, nullptr, 0, nullptr, 1, &transition);
        const VkClearColorValue blue = {{0.125f, 0.25f, 0.75f, 1.0f}};
        proc<PFN_vkCmdClearColorImage>("vkCmdClearColorImage")(command, image, transition.newLayout,
                                                              &blue, 1, &transition.subresourceRange);
        transition.oldLayout = transition.newLayout;
        transition.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        transition.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        transition.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        barrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0,
                0, nullptr, 0, nullptr, 1, &transition);
        check(proc<PFN_vkEndCommandBuffer>("vkEndCommandBuffer")(command));
        VkSubmitInfo submit = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &command;
        check(proc<PFN_vkQueueSubmit>("vkQueueSubmit")(queue, 1, &submit, VK_NULL_HANDLE));
        check(proc<PFN_vkQueueWaitIdle>("vkQueueWaitIdle")(queue));
    }
};

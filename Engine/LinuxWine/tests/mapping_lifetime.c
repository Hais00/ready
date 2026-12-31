// SPDX-License-Identifier: GPL-3.0-only
// An actual ELF Vulkan client so mincore observes the Linux staging VMAs.
#include <vulkan/vulkan_core.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>

#define REQUIRE(test) do { if (!(test)) { \
    fprintf(stderr, "READY_MAPPING failure_line=%d\n", __LINE__); return 1; } } while (0)
#define VK(expr) REQUIRE((expr) == VK_SUCCESS)

static int absent(void *mapping)
{
    unsigned char page;
    return mincore(mapping, 4096, &page) == -1 && errno == ENOMEM;
}

int main(void)
{
    VkInstance instance;
    VkInstanceCreateInfo ci = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    VK(vkCreateInstance(&ci, NULL, &instance));
    uint32_t count = 1;
    VkPhysicalDevice physical;
    VK(vkEnumeratePhysicalDevices(instance, &count, &physical));
    REQUIRE(count == 1);
    VkPhysicalDeviceMemoryProperties types;
    vkGetPhysicalDeviceMemoryProperties(physical, &types);
    const float priority = 1;
    VkDeviceQueueCreateInfo queueInfo = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueCount = 1, .pQueuePriorities = &priority};
    VkDeviceCreateInfo deviceInfo = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1, .pQueueCreateInfos = &queueInfo};
    VkDevice device;
    VK(vkCreateDevice(physical, &deviceInfo, NULL, &device));
    VkQueue queue;
    vkGetDeviceQueue(device, 0, 0, &queue);
    VkCommandPool pool;
    VkCommandPoolCreateInfo poolInfo = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    VK(vkCreateCommandPool(device, &poolInfo, NULL, &pool));
    const unsigned size = 2 * 1024 * 1024;
    const unsigned destination = size - 4;
    for (unsigned i = 0; i < 8; ++i) {
        VkBuffer buffer;
        VkBufferCreateInfo info = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size,
            .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VK(vkCreateBuffer(device, &info, NULL, &buffer));
        VkMemoryRequirements needs;
        vkGetBufferMemoryRequirements(device, buffer, &needs);
        const VkMemoryPropertyFlags coherent = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        VkMemoryAllocateInfo alloc = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = needs.size};
        for (; alloc.memoryTypeIndex < types.memoryTypeCount; ++alloc.memoryTypeIndex)
            if ((needs.memoryTypeBits & (1u << alloc.memoryTypeIndex)) &&
                (types.memoryTypes[alloc.memoryTypeIndex].propertyFlags & coherent) == coherent) break;
        REQUIRE(alloc.memoryTypeIndex < types.memoryTypeCount);
        VkDeviceMemory memory;
        VK(vkAllocateMemory(device, &alloc, NULL, &memory));
        VK(vkBindBufferMemory(device, buffer, memory, 0));
        void *mapping = NULL;
        VK(vkMapMemory(device, memory, 0, VK_WHOLE_SIZE, 0, &mapping));
        unsigned char page;
        REQUIRE(mapping && !mincore(mapping, 4096, &page));
        volatile uint32_t *words = mapping;
        const uint32_t marker = 0x52445930u + i;
        words[0] = marker;
        words[destination / 4] = ~marker;
        VkMappedMemoryRange range = {.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
            .memory = memory, .size = VK_WHOLE_SIZE};
        if (i & 2) VK(vkFlushMappedMemoryRanges(device, 1, &range));
        VkCommandBuffer cmd;
        VkCommandBufferAllocateInfo command = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
            .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
        VK(vkAllocateCommandBuffers(device, &command, &cmd));
        VkCommandBufferBeginInfo begin = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        VK(vkBeginCommandBuffer(cmd, &begin));
        VkBufferCopy copy = {.dstOffset = destination, .size = 4};
        vkCmdCopyBuffer(cmd, buffer, buffer, 1, &copy);
        VkMemoryBarrier ready = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                             0, 1, &ready, 0, NULL, 0, NULL);
        VK(vkEndCommandBuffer(cmd));
        VkFence fence;
        VkFenceCreateInfo fenceInfo = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        VK(vkCreateFence(device, &fenceInfo, NULL, &fence));
        VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
            .commandBufferCount = 1, .pCommandBuffers = &cmd};
        VK(vkQueueSubmit(queue, 1, &submit, fence));
        VK(vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX));
        REQUIRE(words[destination / 4] == marker);
        if (i & 2) VK(vkInvalidateMappedMemoryRanges(device, 1, &range));
        REQUIRE(words[destination / 4] == marker && words[0] == marker);
        vkDestroyFence(device, fence, NULL);
        vkFreeCommandBuffers(device, pool, 1, &cmd);
        vkDestroyBuffer(device, buffer, NULL);
        if (i & 1) {
            vkUnmapMemory(device, memory);
            REQUIRE(absent(mapping));
        }
        vkFreeMemory(device, memory, NULL);
        REQUIRE(absent(mapping) && absent((char *)mapping + size - 4096));
    }
    vkFreeMemory(device, VK_NULL_HANDLE, NULL);
    vkDestroyCommandPool(device, pool, NULL);
    vkDestroyDevice(device, NULL);
    vkDestroyInstance(instance, NULL);
    puts("READY_MAPPING transfers=8 explicit=4 implicit=4 absent=8");
    return 0;
}

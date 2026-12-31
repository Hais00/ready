// SPDX-License-Identifier: GPL-3.0-only
// CPU-only negative cases. A malformed record must never enter a driver.
#include "../vulkan/ReadyLinuxVulkan.hpp"
#include "../vulkan/ReadyLinuxFeatures.hpp"
#include "../vulkan/ReadyLinuxMappedMemory.hpp"
#include "../vulkan/ReadyLinuxWait.hpp"
#include "../vulkan/ReadyLinuxWrites.hpp"
#include "../vulkan/ReadyVkCommands.h"
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {
uint8_t data[4096];
uint8_t hostBuffer[1024];
unsigned aliasAttempts = 0, unmaps = 0;
bool attached = false, reject = false;
int testAlias(uint64_t guest, uint64_t bytes, void *source, int attach)
{
    assert(source == hostBuffer && bytes == sizeof(hostBuffer) && guest == 2048);
    if (attach) {
        ++aliasAttempts;
        if (reject) return 0;
    }
    assert(attached != bool(attach));
    attached = attach;
    return 1;
}
VkResult allocate(VkDevice, const VkMemoryAllocateInfo *, const VkAllocationCallbacks *, VkDeviceMemory *out)
{
    *out = reinterpret_cast<VkDeviceMemory>(hostBuffer);
    return VK_SUCCESS;
}
VkResult mapBuffer(VkDevice, VkDeviceMemory, VkDeviceSize offset, VkDeviceSize, VkMemoryMapFlags, void **out)
{
    *out = hostBuffer + offset;
    return VK_SUCCESS;
}
void unmapBuffer(VkDevice, VkDeviceMemory) { assert(!attached); ++unmaps; }
void freeBuffer(VkDevice, VkDeviceMemory, const VkAllocationCallbacks *) { assert(!attached); }
uintptr_t nextHandle = 4096;
VkResult poolResult = VK_SUCCESS;
VkResult createPool(VkDevice, const VkDescriptorPoolCreateInfo *, const VkAllocationCallbacks *, VkDescriptorPool *out)
{
    *out = reinterpret_cast<VkDescriptorPool>(++nextHandle);
    return VK_SUCCESS;
}
VkResult createLayout(VkDevice, const VkDescriptorSetLayoutCreateInfo *, const VkAllocationCallbacks *, VkDescriptorSetLayout *out)
{
    *out = reinterpret_cast<VkDescriptorSetLayout>(++nextHandle);
    return VK_SUCCESS;
}
VkResult allocateSet(VkDevice, const VkDescriptorSetAllocateInfo *info, VkDescriptorSet *out)
{
    assert(info->descriptorSetCount == 1 && info->pSetLayouts[0]);
    *out = reinterpret_cast<VkDescriptorSet>(++nextHandle);
    return poolResult;
}
void destroyPool(VkDevice, VkDescriptorPool, const VkAllocationCallbacks *) {}
void destroyLayout(VkDevice, VkDescriptorSetLayout, const VkAllocationCallbacks *) {}
VkResult waitIdle(VkDevice) { return VK_SUCCESS; }
unsigned signals = 0;
VkResult signalResult = VK_SUCCESS;
VkResult submit(VkQueue, uint32_t count, const VkSubmitInfo *, VkFence fence)
{
    assert(count == 1 && fence);
    ++signals;
    return signalResult;
}
VkResult createFence(VkDevice, const VkFenceCreateInfo *, const VkAllocationCallbacks *, VkFence *out)
{
    *out = reinterpret_cast<VkFence>(++nextHandle);
    return VK_SUCCESS;
}
void destroyFence(VkDevice, VkFence, const VkAllocationCallbacks *) {}
unsigned resolutions, recorded;
VkResult commandPool(VkDevice, const VkCommandPoolCreateInfo *, const VkAllocationCallbacks *, VkCommandPool *out)
{
    *out = reinterpret_cast<VkCommandPool>(++nextHandle);
    return VK_SUCCESS;
}
VkResult commandBuffers(VkDevice, const VkCommandBufferAllocateInfo *info, VkCommandBuffer *out)
{
    for (unsigned i = 0; i < info->commandBufferCount; ++i)
        out[i] = reinterpret_cast<VkCommandBuffer>(++nextHandle);
    return VK_SUCCESS;
}
void dropPool(VkDevice, VkCommandPool, const VkAllocationCallbacks *) {}
void draw(VkCommandBuffer, uint32_t count, uint32_t, uint32_t, uint32_t)
{
    assert(count == 3);
    ++recorded;
}
void indexed(VkCommandBuffer, uint32_t count, uint32_t, uint32_t, int32_t offset, uint32_t)
{
    assert(count == 3 && offset == -7);
    ++recorded;
}
void viewport(VkCommandBuffer, uint32_t, uint32_t count, const VkViewport *views)
{
    assert(count && views && !(uintptr_t(views) % alignof(VkViewport)));
    assert(views[count - 1].width == 640.f);
    ++recorded;
}
VkBuffer texel;
VkResult makeTexel(VkDevice, const VkBufferCreateInfo *, const VkAllocationCallbacks *, VkBuffer *out)
{
    *out = texel = reinterpret_cast<VkBuffer>(++nextHandle);
    return VK_SUCCESS;
}
VkResult makeView(VkDevice, const VkBufferViewCreateInfo *info, const VkAllocationCallbacks *, VkBufferView *out)
{
    assert(info->buffer == texel && info->format == VK_FORMAT_R32_SINT && info->range == 84);
    const auto *flags = static_cast<const VkBufferUsageFlags2CreateInfoKHR *>(info->pNext);
    assert(flags && flags->sType == VK_STRUCTURE_TYPE_BUFFER_USAGE_FLAGS_2_CREATE_INFO_KHR && !flags->pNext);
    assert(flags->usage == VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT);
    *out = reinterpret_cast<VkBufferView>(++nextHandle);
    return VK_SUCCESS;
}
void dropTexel(VkDevice, VkBuffer, const VkAllocationCallbacks *) {}
void dropView(VkDevice, VkBufferView, const VkAllocationCallbacks *) {}
VkRenderPass testPass;
VkFramebuffer testFrame;
unsigned passCreates;
VkResult renderPass2(VkDevice, const VkRenderPassCreateInfo2 *info, const VkAllocationCallbacks *, VkRenderPass *out)
{
    assert(info->subpassCount == 1 && info->attachmentCount == 1 && !info->pNext);
    auto &subpass = info->pSubpasses[0];
    assert(!subpass.pNext && subpass.colorAttachmentCount == 1);
    assert(subpass.pColorAttachments[0].attachment == 0 && !subpass.pColorAttachments[0].pNext);
    assert(info->pAttachments[0].format == VK_FORMAT_B8G8R8A8_UNORM);
    ++passCreates;
    *out = testPass = reinterpret_cast<VkRenderPass>(++nextHandle);
    return VK_SUCCESS;
}
void dropPass(VkDevice, VkRenderPass pass, const VkAllocationCallbacks *) { assert(pass == testPass); }
VkResult makeFrame(VkDevice, const VkFramebufferCreateInfo *info, const VkAllocationCallbacks *, VkFramebuffer *out)
{
    assert(info->renderPass == testPass);
    *out = testFrame = reinterpret_cast<VkFramebuffer>(++nextHandle);
    return VK_SUCCESS;
}
void dropFrame(VkDevice, VkFramebuffer frame, const VkAllocationCallbacks *) { assert(frame == testFrame); }
unsigned began, executed;
VkResult beginCommands(VkCommandBuffer, const VkCommandBufferBeginInfo *info)
{
    ++began;
    if (auto *group = static_cast<const VkDeviceGroupCommandBufferBeginInfo *>(info->pNext))
        assert(group->sType == VK_STRUCTURE_TYPE_DEVICE_GROUP_COMMAND_BUFFER_BEGIN_INFO && group->deviceMask == 1 && !group->pNext);
    if (!(info->flags & VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT)) {
        assert(!info->pInheritanceInfo);
        return VK_SUCCESS;
    }
    const auto &inherit = *info->pInheritanceInfo;
    assert(inherit.sType == VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO && !inherit.subpass);
    if (auto *render = static_cast<const VkCommandBufferInheritanceRenderingInfo *>(inherit.pNext)) {
        assert(!inherit.renderPass && !inherit.framebuffer && !render->pNext);
        assert(render->sType == VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_RENDERING_INFO);
        assert(render->rasterizationSamples == VK_SAMPLE_COUNT_1_BIT);
        if (render->colorAttachmentCount) {
            assert(render->colorAttachmentCount == 2 && render->pColorAttachmentFormats[0] == VK_FORMAT_B8G8R8A8_UNORM);
            assert(render->pColorAttachmentFormats[1] == VK_FORMAT_R8G8B8A8_UNORM);
        } else assert(!render->pColorAttachmentFormats);
    } else assert(inherit.renderPass == testPass && inherit.framebuffer == testFrame);
    return VK_SUCCESS;
}
VkResult endCommands(VkCommandBuffer) { return VK_SUCCESS; }
void beginPass(VkCommandBuffer, const VkRenderPassBeginInfo *info, VkSubpassContents contents)
{
    assert(info->renderPass == testPass && info->framebuffer == testFrame && contents == VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS);
}
void endPass(VkCommandBuffer) {}
void beginRendering(VkCommandBuffer, const VkRenderingInfo *info)
{
    assert(info->flags == VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT && !info->colorAttachmentCount);
}
void executeCommands(VkCommandBuffer cmd, uint32_t count, const VkCommandBuffer *commands)
{
    assert(count == 1 && cmd != *commands && uintptr_t(*commands) == nextHandle);
    ++executed;
}
void granularity(VkDevice, VkRenderPass pass, VkExtent2D *extent)
{
    assert(pass == testPass);
    *extent = {8, 4};
}
VkEvent testEvent;
unsigned eventOps;
VkResult setEvent(VkDevice, VkEvent event)
{
    assert(event == testEvent && hostBuffer[17] == 0x7a);
    ++eventOps;
    return VK_SUCCESS;
}
VkResult makeEvent(VkDevice, const VkEventCreateInfo *, const VkAllocationCallbacks *, VkEvent *out)
{
    *out = testEvent = reinterpret_cast<VkEvent>(++nextHandle);
    return VK_SUCCESS;
}
void dropEvent(VkDevice, VkEvent event, const VkAllocationCallbacks *) { assert(event == testEvent); }
void eventCommand(VkCommandBuffer cmd, VkEvent event, VkPipelineStageFlags stage)
{
    assert(cmd && event == testEvent && stage == VK_PIPELINE_STAGE_TRANSFER_BIT);
    ++eventOps;
}
void waitEvents(VkCommandBuffer cmd, uint32_t count, const VkEvent *events, VkPipelineStageFlags src,
                VkPipelineStageFlags dst, uint32_t memoryCount, const VkMemoryBarrier *memory,
                uint32_t buffers, const VkBufferMemoryBarrier *, uint32_t images, const VkImageMemoryBarrier *)
{
    assert(cmd && count == 1 && events[0] == testEvent);
    assert(src == VK_PIPELINE_STAGE_TRANSFER_BIT && dst == VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
    assert(memoryCount == 1 && memory->srcAccessMask == VK_ACCESS_TRANSFER_WRITE_BIT && !buffers && !images);
    ++eventOps;
}
void trimPool(VkDevice, VkCommandPool pool, VkCommandPoolTrimFlags flags) { assert(pool && !flags); }
PFN_vkVoidFunction resolve(VkDevice, const char *name)
{
    ++resolutions;
    if (!strcmp(name, "vkCreateRenderPass2")) return reinterpret_cast<PFN_vkVoidFunction>(renderPass2);
    if (!strcmp(name, "vkDestroyRenderPass")) return reinterpret_cast<PFN_vkVoidFunction>(dropPass);
    if (!strcmp(name, "vkCreateFramebuffer")) return reinterpret_cast<PFN_vkVoidFunction>(makeFrame);
    if (!strcmp(name, "vkDestroyFramebuffer")) return reinterpret_cast<PFN_vkVoidFunction>(dropFrame);
    if (!strcmp(name, "vkBeginCommandBuffer")) return reinterpret_cast<PFN_vkVoidFunction>(beginCommands);
    if (!strcmp(name, "vkEndCommandBuffer")) return reinterpret_cast<PFN_vkVoidFunction>(endCommands);
    if (!strcmp(name, "vkCmdBeginRenderPass")) return reinterpret_cast<PFN_vkVoidFunction>(beginPass);
    if (!strcmp(name, "vkCmdEndRenderPass")) return reinterpret_cast<PFN_vkVoidFunction>(endPass);
    if (!strcmp(name, "vkCmdBeginRendering")) return reinterpret_cast<PFN_vkVoidFunction>(beginRendering);
    if (!strcmp(name, "vkCmdEndRendering")) return reinterpret_cast<PFN_vkVoidFunction>(endPass);
    if (!strcmp(name, "vkCmdExecuteCommands")) return reinterpret_cast<PFN_vkVoidFunction>(executeCommands);
    if (!strcmp(name, "vkSetEvent")) return reinterpret_cast<PFN_vkVoidFunction>(setEvent);
    if (!strcmp(name, "vkGetRenderAreaGranularity")) return reinterpret_cast<PFN_vkVoidFunction>(granularity);
    if (!strcmp(name, "vkCreateEvent")) return reinterpret_cast<PFN_vkVoidFunction>(makeEvent);
    if (!strcmp(name, "vkDestroyEvent")) return reinterpret_cast<PFN_vkVoidFunction>(dropEvent);
    if (!strcmp(name, "vkCmdSetEvent") || !strcmp(name, "vkCmdResetEvent")) return reinterpret_cast<PFN_vkVoidFunction>(eventCommand);
    if (!strcmp(name, "vkCmdWaitEvents")) return reinterpret_cast<PFN_vkVoidFunction>(waitEvents);
    if (!strcmp(name, "vkTrimCommandPool")) return reinterpret_cast<PFN_vkVoidFunction>(trimPool);
    if (!strcmp(name, "vkCreateBuffer")) return reinterpret_cast<PFN_vkVoidFunction>(makeTexel);
    if (!strcmp(name, "vkCreateBufferView")) return reinterpret_cast<PFN_vkVoidFunction>(makeView);
    if (!strcmp(name, "vkDestroyBuffer")) return reinterpret_cast<PFN_vkVoidFunction>(dropTexel);
    if (!strcmp(name, "vkDestroyBufferView")) return reinterpret_cast<PFN_vkVoidFunction>(dropView);
    if (!strcmp(name, "vkCreateCommandPool")) return reinterpret_cast<PFN_vkVoidFunction>(commandPool);
    if (!strcmp(name, "vkDestroyCommandPool")) return reinterpret_cast<PFN_vkVoidFunction>(dropPool);
    if (!strcmp(name, "vkAllocateCommandBuffers")) return reinterpret_cast<PFN_vkVoidFunction>(commandBuffers);
    if (!strcmp(name, "vkCmdDrawIndexed")) return reinterpret_cast<PFN_vkVoidFunction>(indexed);
    if (!strcmp(name, "vkCmdDraw")) return reinterpret_cast<PFN_vkVoidFunction>(draw);
    if (!strcmp(name, "vkCmdSetViewport")) return reinterpret_cast<PFN_vkVoidFunction>(viewport);
    if (!strcmp(name, "vkDeviceWaitIdle")) return reinterpret_cast<PFN_vkVoidFunction>(waitIdle);
    if (!strcmp(name, "vkQueueSubmit")) return reinterpret_cast<PFN_vkVoidFunction>(submit);
    if (!strcmp(name, "vkCreateFence")) return reinterpret_cast<PFN_vkVoidFunction>(createFence);
    if (!strcmp(name, "vkDestroyFence")) return reinterpret_cast<PFN_vkVoidFunction>(destroyFence);
    if (!strcmp(name, "vkCreateDescriptorPool")) return reinterpret_cast<PFN_vkVoidFunction>(createPool);
    if (!strcmp(name, "vkCreateDescriptorSetLayout")) return reinterpret_cast<PFN_vkVoidFunction>(createLayout);
    if (!strcmp(name, "vkAllocateDescriptorSets")) return reinterpret_cast<PFN_vkVoidFunction>(allocateSet);
    if (!strcmp(name, "vkDestroyDescriptorPool")) return reinterpret_cast<PFN_vkVoidFunction>(destroyPool);
    if (!strcmp(name, "vkDestroyDescriptorSetLayout")) return reinterpret_cast<PFN_vkVoidFunction>(destroyLayout);
    if (!strcmp(name, "vkAllocateMemory")) return reinterpret_cast<PFN_vkVoidFunction>(allocate);
    if (!strcmp(name, "vkMapMemory")) return reinterpret_cast<PFN_vkVoidFunction>(mapBuffer);
    if (!strcmp(name, "vkUnmapMemory")) return reinterpret_cast<PFN_vkVoidFunction>(unmapBuffer);
    if (!strcmp(name, "vkFreeMemory")) return reinterpret_cast<PFN_vkVoidFunction>(freeBuffer);
    return nullptr;
}
uint8_t large[2 * READY_LINUX_SNAPSHOT_BYTES + 19];
unsigned snapshots;
unsigned releases;
uint64_t watched;
const uint64_t start = 0x10000;
uint64_t protect(uint64_t guest, uint32_t count, uint32_t op, uint64_t value)
{
    assert(guest == start && count == 2 * READY_LINUX_SNAPSHOT_BYTES);
    if (op == READY_LINUX_GUARD_ARM) {
        watched = value & 3;
        // A write just before protection must be observed by a full scan.
        large[0] = 0x6a;
        return 42;
    }
    assert(value == 42);
    if (op == READY_LINUX_GUARD_CHECK) return watched;
    assert(op == READY_LINUX_GUARD_RELEASE);
    ++releases;
    return 0;
}
const void *snapshot(uint64_t guest, size_t count)
{
    ++snapshots;
    if (!count || count > READY_LINUX_SNAPSHOT_BYTES || guest > sizeof(large) || count > sizeof(large) - guest)
        return nullptr;
    return large + guest;
}

int copyIn(uint64_t guest, void *target, size_t length)
{
    if (guest > sizeof(data) || length > sizeof(data) - guest) return -1;
    std::memcpy(target, data + guest, length);
    return 0;
}

int copyOut(uint64_t guest, const void *source, size_t length)
{
    if (guest > sizeof(data) || length > sizeof(data) - guest) return -1;
    std::memcpy(data + guest, source, length);
    return 0;
}

template<typename T> T read(uint64_t guest)
{
    T value;
    assert(!copyIn(guest, &value, sizeof(value)));
    return value;
}

template<typename T> void put(uint64_t guest, const T &value)
{
    assert(!copyOut(guest, &value, sizeof(value)));
}
}

int main(int argc, char **argv)
{
    const bool immediate = argc == 2 && !strcmp(argv[1], "--immediate");
    const bool mailbox = argc == 2 && !strcmp(argv[1], "--mailbox");
    const bool triple = argc == 2 && !strcmp(argv[1], "--triple");
    const bool lowLatency = argc == 2 && !strcmp(argv[1], "--low-latency");
    if (triple) setenv("READY_SWAPCHAIN_IMAGES", "3", 1);
    if (lowLatency) setenv("READY_LOW_LATENCY", "on", 1);
    if (mailbox) {
        setenv("READY_PRESENT_MODE", "mailbox", 1);
        setenv("READY_SWAPCHAIN_IMAGES", "4", 1);
        setenv("READY_PRESENT_ASYNC", "on", 1);
        setenv("READY_FRAMES_IN_FLIGHT", "3", 1);
    }
    // What the game asks (VSync off: IMMEDIATE) and what Ready then does (ReadyAutoPresent.h):
    // automatic presentation turns VSync off into MAILBOX, or IMMEDIATE in low-latency mode.
    const auto selectedMode = mailbox ? VK_PRESENT_MODE_MAILBOX_KHR :
        immediate || lowLatency ? VK_PRESENT_MODE_IMMEDIATE_KHR : VK_PRESENT_MODE_FIFO_KHR;
    const auto readyMode = mailbox || immediate ? VK_PRESENT_MODE_MAILBOX_KHR :
        lowLatency ? VK_PRESENT_MODE_IMMEDIATE_KHR : VK_PRESENT_MODE_FIFO_KHR;
    {
        ReadyLinuxWrites writes;
        uint64_t offset = 0, bytes = 0;
        assert(!writes.intersect(0, 4096, offset, bytes));
        writes.include(1024, 2048, 1024, 12);
        assert(writes.intersect(2046, 8, offset, bytes) && offset == 2 && bytes == 6);
        assert(writes.intersect(2051, 2000, offset, bytes) && offset == 0 && bytes == 9);
        assert(!writes.intersect(2060, 4, offset, bytes));
        writes.include(16, 512, 16, VK_WHOLE_SIZE);
        assert(writes.intersect(0, 4096, offset, bytes) && offset == 32 && bytes == 2028);
        writes.include(UINT64_MAX - 1, 8, 0, 8);
        assert(writes.intersect(8, 2048, offset, bytes) && offset == 0 && bytes == 2048);
        VkBufferImageCopy copy{};
        copy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        copy.imageSubresource.layerCount = 1;
        copy.imageExtent = {17, 3, 1};
        copy.bufferRowLength = 256;
        assert(ReadyLinuxWrites::imageBytes(VK_FORMAT_R8G8B8A8_UNORM, copy) == 4 * (2 * 256 + 17));
        assert(!ReadyLinuxWrites::imageBytes(VK_FORMAT_BC3_UNORM_BLOCK, copy));
        copy.imageSubresource.layerCount = 2;
        assert(!ReadyLinuxWrites::imageBytes(VK_FORMAT_R8G8B8A8_UNORM, copy));
        copy.imageSubresource.layerCount = 1;
        copy.imageExtent.height = copy.bufferRowLength = UINT32_MAX;
        assert(!ReadyLinuxWrites::imageBytes(VK_FORMAT_R8G8B8A8_UNORM, copy));
        uint32_t words[]{0x07230203, 0x10600, 0, 1, 0, 0x20011, 1, 0x3000e, 0, 1, 0x40020, 2, 5349, 1};
        assert(readyLinuxLogicalPointersOnly(words, 10));
        assert(!readyLinuxLogicalPointersOnly(words, 9));
        words[8] = 5348;
        assert(!readyLinuxLogicalPointersOnly(words, 10));
        words[6] = 5347;
        assert(readyLinuxLogicalPointersOnly(words, 10));
        assert(!readyLinuxLogicalPointersOnly(words, 14));
        words[8] = 0;
        assert(!readyLinuxLogicalPointersOnly(words, 10));
        words[5] = 0;
        assert(!readyLinuxLogicalPointersOnly(words, 10));
    }
    {
        std::mutex table;
        std::unique_lock<std::mutex> gate(table);
        unsigned calls = 0;
        const auto interrupted = readyLinuxWait(gate, UINT64_MAX, [&] { return calls == 2; },
            [&](uint64_t ns) {
                ++calls;
                assert(!gate.owns_lock() && ns > 0 && ns <= 100000000 && calls <= 2);
                return VK_TIMEOUT;
            });
        assert(interrupted == VK_ERROR_DEVICE_LOST && gate.owns_lock() && calls == 2);
        const auto zero = readyLinuxWait(gate, 0, [] { return false; }, [&](uint64_t ns) {
            assert(!gate.owns_lock() && ns == 0);
            return VK_TIMEOUT;
        });
        assert(zero == VK_TIMEOUT && gate.owns_lock());
        const auto shortWait = readyLinuxWait(gate, 123, [] { return false; }, [&](uint64_t ns) {
            assert(!gate.owns_lock() && ns == 123);
            return VK_SUCCESS;
        });
        assert(shortWait == VK_SUCCESS && gate.owns_lock());
        const auto done = readyLinuxWait(gate, UINT64_MAX - 1, [] { return false; }, [&](uint64_t ns) {
            assert(!gate.owns_lock() && ns == 100000000);
            return ++calls == 3 ? VK_TIMEOUT : VK_SUCCESS;
        });
        assert(done == VK_SUCCESS && gate.owns_lock() && calls == 4);
        const auto gone = readyLinuxWait(gate, UINT64_MAX, [] { return true; }, [&](uint64_t) {
            ++calls;
            return VK_SUCCESS;
        });
        assert(gone == VK_ERROR_DEVICE_LOST && calls == 4 && gate.owns_lock());
        const auto direct = readyLinuxWait(gate, UINT64_MAX, {}, [&](uint64_t ns) {
            assert(!gate.owns_lock() && ns == UINT64_MAX);
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        });
        assert(direct == VK_ERROR_OUT_OF_HOST_MEMORY && gate.owns_lock());
    }
    ReadyLinuxTransfer gpu{};
    gpu.resolve = resolve;
    gpu.memory.memoryTypeCount = 3;
    gpu.memory.memoryTypes[0].propertyFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    gpu.memory.memoryTypes[1].propertyFlags = gpu.memory.memoryTypes[0].propertyFlags | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    gpu.memory.memoryTypes[2].propertyFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
    uint32_t nextSlot = 0, shown = UINT32_MAX, returned = 0;
    VkResult showResult = VK_SUCCESS;
    ReadyLinuxFeatures profile;
    profile.v13.dynamicRendering = VK_TRUE;
    ReadyLinuxVulkan state({}, nullptr, {}, gpu, [](auto work) { return work(); },
        [&](VkImage image, VkFormat, VkExtent2D) {
            assert(!image || ReadyLinuxVulkan::presentMode() == readyMode);
            if (image && showResult == VK_SUCCESS) shown = uint32_t(uintptr_t(image) - 100);
            return image ? showResult : VK_SUCCESS;
        }, &profile, nullptr, {}, nullptr, testAlias,
        [&](const auto &info, auto &frames, ReadyLinuxVulkan::ScanoutAccess &access) {
            assert(info.presentMode == readyMode);
            assert(info.minImageCount == (triple ? 3u : 4u));
            for (unsigned i = 0; i < info.minImageCount; ++i)
                frames.push_back(reinterpret_cast<VkImage>(uintptr_t(100 + i)));
            access.acquire = [&](uint64_t timeout, uint32_t previous, uint32_t &index) {
                assert(previous == shown);
                if (nextSlot == UINT32_MAX) return timeout ? VK_TIMEOUT : VK_NOT_READY;
                index = nextSlot;
                return VK_SUCCESS;
            };
            access.release = [&](uint32_t index) { assert(index == nextSlot); ++returned; };
            return std::make_shared<int>(0);
        }, immediate || lowLatency);
    ReadyLinuxMemory memory{copyIn, copyOut, nullptr};
    {
        ReadyLinuxMappedMemory mirror;
        uint8_t mapped[32] = {};
        mirror.begin(mapped, sizeof(mapped));
        mapped[1] = 0xff; // GPU readback completes just before another submit
        data[2048 + 2] = 0x55; // adjacent write by the guest
        assert(mirror.transfer(memory, 2048, mapped, true));
        assert(mapped[1] == 0xff && mapped[2] == 0x55);
        data[2048 + 3] = 0xaa; // pending guest write at an unrelated fence
        assert(mirror.transfer(memory, 2048, mapped, false));
        assert(data[2048 + 1] == 0xff && data[2048 + 3] == 0xaa);
        mapped[1] = 0;
        assert(mirror.transfer(memory, 2048, mapped, true));
        assert(mapped[1] == 0 && mapped[3] == 0xaa);
        assert(mirror.transfer(memory, 2048, mapped, false));
        assert(data[2048 + 1] == 0);
        assert(!mirror.transfer(memory, sizeof(data), mapped, true));
        data[2048 + 4] = 23;
        data[2048 + 5] = 24;
        assert(mirror.transfer(memory, 2048, mapped, true, nullptr, 4, 1));
        assert(mapped[4] == 23 && mapped[5] == 0);
        mapped[4] = 11;
        assert(mirror.transfer(memory, 2048, mapped, false, nullptr, 4, 1));
        assert(data[2048 + 4] == 11 && data[2048 + 5] == 24);
        assert(!mirror.transfer(memory, 2048, mapped, false, nullptr, 33, 1));
    }
    {
        // A picture read back: opaque pixels whose fourth byte stays. One
        // write, not one for each pixel, and none over what the guest changed.
        static unsigned writes;
        const ReadyLinuxMemory counted{copyIn, [](uint64_t guest, const void *source, size_t length) {
            ++writes;
            return copyOut(guest, source, length);
        }, nullptr};
        ReadyLinuxMappedMemory mirror;
        uint8_t mapped[256] = {};
        std::memset(data + 2048, 0, sizeof mapped);
        mirror.begin(mapped, sizeof mapped);
        for (unsigned i = 0; i < 128; ++i) if (i % 4 != 3) mapped[i] = uint8_t(i + 1);
        mapped[200] = 9;
        assert(mirror.transfer(counted, 2048, mapped, false) && writes == 2);
        assert(!std::memcmp(data + 2048, mapped, sizeof mapped));
        for (unsigned i = 0; i < 32; ++i) if (i % 4 != 3) mapped[i] = 77;
        data[2048 + 15] = 0xaa; // the guest's, not yet uploaded
        assert(mirror.transfer(counted, 2048, mapped, false) && writes == 4);
        assert(data[2048 + 14] == 77 && data[2048 + 15] == 0xaa && data[2048 + 16] == 77);
        mirror.reset();
    }
    {
        ReadyLinuxMappedMemory mirror;
        std::vector<uint8_t> mapped(sizeof(large));
        mirror.begin(mapped.data(), mapped.size());
        large[0] = 0xff;
        large[255] = 0x31;
        large[READY_LINUX_SNAPSHOT_BYTES - 1] = 0x17;
        large[READY_LINUX_SNAPSHOT_BYTES] = 0x38;
        large[sizeof(large) - 1] = 0x82;
        assert(mirror.transfer(memory, 0, mapped.data(), true, snapshot));
        assert(snapshots == 3 && !std::memcmp(mapped.data(), large, mapped.size()));
        mapped[2] = 1;
        large[3] = 4;
        assert(mirror.transfer(memory, 0, mapped.data(), true, snapshot));
        assert(snapshots == 6 && mapped[2] == 1 && mapped[3] == 4);
        assert(!mirror.transfer(memory, UINT64_MAX, mapped.data(), true, snapshot));
    }
    {
        ReadyLinuxMappedMemory mirror;
        std::vector<uint8_t> mapped(sizeof(large));
        std::memset(large, 0, sizeof(large));
        snapshots = 0;
        mirror.begin(mapped.data(), mapped.size(), start, protect);
        const auto upload = [&] {
            return mirror.transfer(memory, start, mapped.data(), true, [](uint64_t a, size_t n) {
                return snapshot(a - start, n);
            });
        };
        assert(upload() && upload() && snapshots == 6 && mapped[0] == 0x6a);
        large[2 * READY_LINUX_SNAPSHOT_BYTES] = 0x42;
        assert(upload() && snapshots == 8 && mirror.skippedBytes() == READY_LINUX_SNAPSHOT_BYTES);
        assert(mapped[2 * READY_LINUX_SNAPSHOT_BYTES] == 0x42);
        watched = 0; // LKD can no longer certify the second block.
        large[READY_LINUX_SNAPSHOT_BYTES] = 0xc3;
        assert(upload() && releases == 1 && snapshots == 11 && mapped[READY_LINUX_SNAPSHOT_BYTES] == 0xc3);
        assert(!mirror.transfer(memory, 0, mapped.data(), true, snapshot));
        mirror.reset();
        assert(releases == 1 && mirror.skippedBytes() == 0);
    }
    auto call = [&](uint32_t op, std::initializer_list<uint64_t> args) {
        ReadyLinuxMessage request{sizeof(request), READY_LINUX_VULKAN, -1, op};
        std::copy(args.begin(), args.end(), request.args);
        return state.dispatch(request, memory);
    };
    assert(call(UINT32_MAX, {}) < 0);
    assert(call(RVK_CreateInstance, {UINT64_MAX, 0, 64}) < 0);
    VkInstanceCreateInfo info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    info.pNext = &info;
    put(256, info);
    assert(call(RVK_CreateInstance, {256, 0, 64}) == VK_ERROR_FEATURE_NOT_PRESENT);
    info.pNext = nullptr;
    put(256, info);
    assert(call(RVK_CreateInstance, {256, 0, 64}) == VK_SUCCESS);
    const auto instance = read<uint64_t>(64);
    assert(instance && call(RVK_EnumeratePhysicalDevices, {instance + 1, 80}) < 0);
    assert(call(RVK_EnumeratePhysicalDevices, {instance, 80}) == VK_SUCCESS);
    assert(read<uint32_t>(80) == 1);
    assert(call(RVK_EnumeratePhysicalDevices, {instance, 80, 88}) == VK_SUCCESS);
    const auto physical = read<uint64_t>(88);
    VkPhysicalDeviceFeatures2 features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    features.pNext = reinterpret_cast<void *>(1536);
    VkPhysicalDeviceVulkan12Features v12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    v12.timelineSemaphore = VK_TRUE;
    put(1024, features);
    put(1536, v12);
    constexpr size_t end = offsetof(VkPhysicalDeviceVulkan12Features, subgroupBroadcastDynamicId) + sizeof(VkBool32);
    static_assert(sizeof(v12) == end + 4);
    put(1536 + end, uint32_t(0x55aa55aa));
    assert(!call(RVK_GetPhysicalDeviceFeatures2, {physical, 1024}));
    assert(read<uint32_t>(1536 + end) == 0x55aa55aa);
    assert(read<VkPhysicalDeviceFeatures2>(1024).pNext == features.pNext);
    assert(!read<VkPhysicalDeviceVulkan12Features>(1536).timelineSemaphore);
    v12.pNext = features.pNext;
    put(1536, v12);
    assert(call(RVK_GetPhysicalDeviceFeatures2, {physical, 1024}) < 0);
    v12.pNext = nullptr;
    put(1536, v12);
    VkDeviceCreateInfo deviceInfo{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    deviceInfo.queueCreateInfoCount = 1;
    deviceInfo.pQueueCreateInfos = reinterpret_cast<VkDeviceQueueCreateInfo *>(512);
    deviceInfo.pNext = features.pNext;
    put(320, deviceInfo);
    assert(call(RVK_CreateDevice, {physical, 320, 0, 96}) == VK_ERROR_FEATURE_NOT_PRESENT);
    // The guest owns structure padding. A value of one in the trailing ABI
    // padding is not a request for an extra Vulkan feature.
    v12.timelineSemaphore = VK_FALSE;
    put(1536, v12);
    put(1536 + end, uint32_t(1));
    put(320, deviceInfo);
    VkDeviceQueueCreateInfo family{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    family.queueCount = 1;
    put(512, family);
    assert(call(RVK_CreateDevice, {physical, 320, 0, 96}) == VK_SUCCESS);
    auto device = read<uint64_t>(96);
    {
        VkRenderPassCreateInfo2 pass{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO_2};
        pass.attachmentCount = pass.subpassCount = 1;
        pass.pAttachments = reinterpret_cast<VkAttachmentDescription2 *>(1536);
        pass.pSubpasses = reinterpret_cast<VkSubpassDescription2 *>(1792);
        VkSubpassDescription2 subpass{VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_2};
        subpass.colorAttachmentCount = 1;
        subpass.pColorAttachments = reinterpret_cast<VkAttachmentReference2 *>(2048);
        VkAttachmentDescription2 attachment{VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2};
        attachment.format = VK_FORMAT_B8G8R8A8_UNORM;
        VkAttachmentReference2 ref{VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2};
        put(1024, pass);
        put(1536, attachment);
        put(1792, subpass);
        ref.pNext = &ref;
        put(2048, ref);
        assert(call(RVK_CreateRenderPass2, {device, 1024, 0, 144}) == VK_ERROR_FEATURE_NOT_PRESENT);
        assert(!passCreates);
        ref.pNext = nullptr;
        put(2048, ref);
        assert(call(RVK_CreateRenderPass2, {device, 1024, 0, 144}) == VK_SUCCESS && passCreates == 1);
        const auto id = read<uint64_t>(144);
        assert(call(RVK_GetRenderAreaGranularity, {device, id, 160}) == VK_SUCCESS);
        assert(read<VkExtent2D>(160).width == 8 && read<VkExtent2D>(160).height == 4);

        VkFramebufferCreateInfo frame{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
        frame.renderPass = reinterpret_cast<VkRenderPass>(id);
        put(256, frame);
        assert(!call(RVK_CreateFramebuffer, {device, 256, 0, 144}));
        const auto framebuffer = read<uint64_t>(144);
        put(256, VkCommandPoolCreateInfo{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr,
                                         VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT});
        assert(!call(RVK_CreateCommandPool, {device, 256, 0, 144}));
        const auto pool = read<uint64_t>(144);
        VkCommandBufferAllocateInfo alloc{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        alloc.commandPool = reinterpret_cast<VkCommandPool>(pool);
        alloc.commandBufferCount = 1;
        put(256, alloc);
        assert(!call(RVK_AllocateCommandBuffers, {device, 256, 512}));
        const auto primary = read<uint64_t>(512);
        alloc.level = VK_COMMAND_BUFFER_LEVEL_MAX_ENUM;
        put(256, alloc);
        assert(call(RVK_AllocateCommandBuffers, {device, 256, 520}) < 0);
        alloc.level = VK_COMMAND_BUFFER_LEVEL_SECONDARY;
        put(256, alloc);
        assert(!call(RVK_AllocateCommandBuffers, {device, 256, 520}));
        const auto secondary = read<uint64_t>(520);
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        begin.flags = VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT;
        VkCommandBufferInheritanceInfo inherit{VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO};
        const auto start = [&] {
            put(256, begin);
            put(640, inherit);
            return call(RVK_BeginCommandBuffer, {secondary, 256});
        };
        assert(start() < 0);
        begin.pInheritanceInfo = reinterpret_cast<VkCommandBufferInheritanceInfo *>(640);
        assert(start() < 0); // continuation without a pass or dynamic rendering
        inherit.renderPass = reinterpret_cast<VkRenderPass>(pool);
        assert(start() < 0);
        inherit.renderPass = frame.renderPass;
        inherit.framebuffer = reinterpret_cast<VkFramebuffer>(id);
        assert(start() < 0);
        inherit.framebuffer = reinterpret_cast<VkFramebuffer>(framebuffer);
        inherit.subpass = 1;
        assert(start() < 0);
        inherit.subpass = 0;
        assert(!began && !start() && !call(RVK_EndCommandBuffer, {secondary}));
        put(256, VkCommandBufferBeginInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO});
        assert(!call(RVK_BeginCommandBuffer, {primary, 256}));
        VkRenderPassBeginInfo renderPass{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
        renderPass.renderPass = inherit.renderPass;
        renderPass.framebuffer = inherit.framebuffer;
        put(256, renderPass);
        assert(!call(RVK_CmdBeginRenderPass, {primary, 256, VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS}));
        assert(!call(RVK_CmdExecuteCommands, {primary, 1, 520}) && executed == 1);
        assert(!call(RVK_CmdEndRenderPass, {primary}) && !call(RVK_EndCommandBuffer, {primary}));

        VkDeviceGroupCommandBufferBeginInfo group{VK_STRUCTURE_TYPE_DEVICE_GROUP_COMMAND_BUFFER_BEGIN_INFO};
        begin.pNext = reinterpret_cast<void *>(720);
        inherit.renderPass = VK_NULL_HANDLE;
        inherit.framebuffer = VK_NULL_HANDLE;
        inherit.pNext = reinterpret_cast<void *>(768);
        VkCommandBufferInheritanceRenderingInfo dynamic{VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_RENDERING_INFO};
        dynamic.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        dynamic.colorAttachmentCount = 2;
        dynamic.pColorAttachmentFormats = reinterpret_cast<VkFormat *>(1024);
        put(1024, VK_FORMAT_B8G8R8A8_UNORM);
        put(1028, VK_FORMAT_R8G8B8A8_UNORM);
        put(768, dynamic);
        group.deviceMask = 2;
        put(720, group);
        assert(start() < 0);
        group.deviceMask = 1;
        put(720, group);
        dynamic.pNext = inherit.pNext;
        put(768, dynamic);
        assert(start() < 0); // duplicate and cyclic
        dynamic.pNext = nullptr;
        dynamic.pColorAttachmentFormats = reinterpret_cast<VkFormat *>(4092);
        put(768, dynamic);
        assert(start() < 0); // truncated guest array
        dynamic.pColorAttachmentFormats = reinterpret_cast<VkFormat *>(1024);
        put(768, group);
        assert(start() == VK_ERROR_FEATURE_NOT_PRESENT && began == 2);
        put(768, dynamic);
        assert(!start() && began == 3 && !call(RVK_EndCommandBuffer, {secondary}));
        const auto executeDynamic = [&] {
            put(256, VkCommandBufferBeginInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO});
            assert(!call(RVK_BeginCommandBuffer, {primary, 256}));
            VkRenderingInfo render{VK_STRUCTURE_TYPE_RENDERING_INFO};
            render.renderArea.extent = {8, 8};
            render.layerCount = 1;
            render.flags = VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT;
            put(256, render);
            assert(!call(RVK_CmdBeginRendering, {primary, 256}));
            return call(RVK_CmdExecuteCommands, {primary, 1, 520});
        };
        assert(executeDynamic() < 0 && executed == 1); // mismatched attachment count
        dynamic.colorAttachmentCount = 0;
        dynamic.pColorAttachmentFormats = reinterpret_cast<VkFormat *>(UINTPTR_MAX);
        put(768, dynamic);
        assert(!start() && !call(RVK_EndCommandBuffer, {secondary}));
        assert(!executeDynamic() && executed == 2);
        assert(!call(RVK_CmdEndRendering, {primary}) && !call(RVK_EndCommandBuffer, {primary}));
        assert(!call(RVK_DestroyCommandPool, {device, pool}));
        assert(!call(RVK_DestroyFramebuffer, {device, framebuffer}));
        assert(call(RVK_DestroyRenderPass, {device, id, 0}) == VK_SUCCESS);
        assert(call(RVK_CreateSamplerYcbcrConversion, {device, 1024, 0, 144}) == VK_ERROR_FEATURE_NOT_PRESENT);
    }
    {
        put(256, VkCommandPoolCreateInfo{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO});
        assert(call(RVK_CreateCommandPool, {device, 256, 0, 144}) == VK_SUCCESS);
        const auto pool = read<uint64_t>(144);
        VkCommandBufferAllocateInfo alloc{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        alloc.commandPool = reinterpret_cast<VkCommandPool>(pool);
        alloc.commandBufferCount = 1;
        put(256, alloc);
        assert(call(RVK_AllocateCommandBuffers, {device, 256, 512}) == VK_SUCCESS);
        const auto cmd = read<uint64_t>(512);
        put(256, VkEventCreateInfo{VK_STRUCTURE_TYPE_EVENT_CREATE_INFO});
        assert(call(RVK_CreateEvent, {device, 256, 0, 576}) == VK_SUCCESS);
        const auto event = read<uint64_t>(576);
        const auto src = VK_PIPELINE_STAGE_TRANSFER_BIT, dst = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
        VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        put(640, barrier);
        put(600, uint64_t(0));
        put(256, VkCommandBufferBeginInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO});
        assert(!call(RVK_BeginCommandBuffer, {cmd, 256}));
        assert(call(RVK_CmdSetEvent, {cmd, event, src}) == VK_SUCCESS);
        assert(call(RVK_CmdWaitEvents, {cmd, 1, 576, src, dst, 1, 640}) == VK_SUCCESS);
        assert(call(RVK_CmdResetEvent, {cmd, event, src}) == VK_SUCCESS && eventOps == 3);
        assert(call(RVK_CmdWaitEvents, {cmd, 1, 600, src, dst, 1, 640}) == VK_ERROR_VALIDATION_FAILED_EXT);
        assert(call(RVK_EndCommandBuffer, {cmd}) == VK_ERROR_VALIDATION_FAILED_EXT);
        // A host event can release a transfer submitted before this write.
        // Coherent staged data must reach the native mapping before vkSetEvent.
        VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        allocation.memoryTypeIndex = 1;
        allocation.allocationSize = sizeof(hostBuffer);
        put(256, allocation);
        assert(!call(RVK_AllocateMemory, {device, 256, 0, 144}));
        const auto mapped = read<uint64_t>(144);
        hostBuffer[17] = 0;
        assert(!call(RVK_MapMemory, {device, mapped, 0, VK_WHOLE_SIZE, 0, 2048}));
        data[2048 + 17] = 0x7a;
        assert(call(RVK_SetEvent, {device, cmd}) < 0 && !hostBuffer[17] && eventOps == 3);
        assert(!call(RVK_SetEvent, {device, event}) && eventOps == 4);
        assert(!call(RVK_FreeMemory, {device, mapped}) && unmaps == 1);
        assert(call(RVK_TrimCommandPool, {device, pool, 0}) == VK_SUCCESS);
        assert(call(RVK_DestroyEvent, {device, event}) == VK_SUCCESS);
        assert(call(RVK_DestroyCommandPool, {device, pool}) == VK_SUCCESS);
        assert(!state.statistics().outstanding);
    }
    if (std::getenv("READY_WIRE_BENCH")) {
        // Host dispatch only. The driver stand-ins check decoded arguments.
        VkCommandPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        put(256, poolInfo);
        assert(call(RVK_CreateCommandPool, {device, 256, 0, 144}) == VK_SUCCESS);
        const auto pool = read<uint64_t>(144);
        VkCommandBufferAllocateInfo allocateInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        allocateInfo.commandPool = reinterpret_cast<VkCommandPool>(pool);
        allocateInfo.commandBufferCount = 128;
        put(256, allocateInfo);
        assert(call(RVK_AllocateCommandBuffers, {device, 256, 512}) == VK_SUCCESS);
        put(256, VkCommandBufferBeginInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO});
        for (unsigned i = 0; i < allocateInfo.commandBufferCount; ++i)
            assert(!call(RVK_BeginCommandBuffer, {read<uint64_t>(512 + i * 8), 256}));
        for (unsigned i = 0; i < 96; ++i) put(1600 + i * sizeof(VkViewport), VkViewport{0, 0, 640, 480, 0, 1});
        for (auto op : {RVK_CmdDraw, RVK_CmdDrawIndexed, RVK_CmdSetViewport}) {
            const unsigned total = 1000000;
            const auto before = resolutions;
            const auto startTime = std::chrono::steady_clock::now();
            for (unsigned i = 0; i < total; ++i) {
                auto cmd = read<uint64_t>(512 + (i % 128) * 8);
                const auto status = op == RVK_CmdDraw ? call(op, {cmd, 3, 1, 0, 0}) :
                    op == RVK_CmdDrawIndexed ? call(op, {cmd, 3, 1, 0, uint32_t(-7), 0}) : call(op, {cmd, 0, 1, 1600});
                assert(status == VK_SUCCESS);
            }
            const auto elapsed = std::chrono::steady_clock::now() - startTime;
            std::printf("dispatch=%s ns=%.3f lookups=%u\n", op == RVK_CmdDraw ? "draw" : op == RVK_CmdDrawIndexed ? "indexed" : "viewport",
                        std::chrono::duration<double, std::nano>(elapsed).count() / total, resolutions - before);
        }
        assert(recorded == 3000000);
        const auto cmd = read<uint64_t>(512);
        assert(call(RVK_CmdSetViewport, {cmd, 0, 96, 1600}) == VK_SUCCESS);
        assert(call(RVK_CmdSetViewport, {cmd, 0, 96, 3000}) < 0);
        assert(recorded == 3000001);
        assert(call(RVK_DestroyCommandPool, {device, pool}) == VK_SUCCESS);
        assert(call(RVK_CmdDraw, {cmd, 3, 1, 0, 0}) < 0);
        assert(recorded == 3000001);
        return 0;
    }
    assert(call(RVK_DestroyImage, {device, physical}) < 0);
    assert(call(RVK_MapMemory, {device, UINT64_MAX}) < 0);
    assert(call(RVK_WaitForFences, {device, UINT64_MAX, 80}) < 0);
    assert(call(RVK_CmdDraw, {instance}) < 0);
    // Only whole coherent system allocations qualify. A rejected alias
    // must keep the original staging behaviour and must not leak on free.
    auto exercise = [&](uint32_t type, uint64_t offset, bool accepted, bool implicit) {
        VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        alloc.allocationSize = sizeof(hostBuffer);
        alloc.memoryTypeIndex = type;
        put(512, alloc);
        assert(call(RVK_AllocateMemory, {device, 512, 0, 112}) == VK_SUCCESS);
        const auto id = read<uint64_t>(112);
        hostBuffer[offset] = 77;
        data[2048] = 22;
        assert(call(RVK_MapMemory, {device, id, offset, VK_WHOLE_SIZE, 0, 2048}) == VK_SUCCESS);
        assert(attached == accepted && data[2048] == (accepted ? 22 : 77));
        if (!implicit) assert(call(RVK_UnmapMemory, {device, id}) == VK_SUCCESS);
        assert(call(RVK_FreeMemory, {device, id}) == VK_SUCCESS);
        assert(!attached);
    };
    exercise(0, 0, true, false);
    exercise(0, 0, true, true);
    exercise(1, 0, false, false);
    exercise(2, 0, false, false);
    exercise(0, 128, false, false);
    reject = true;
    exercise(0, 0, false, false);
    assert(aliasAttempts == 3 && unmaps == 7);

    // DXVK 3.1.1 uses maintenance5 flags on storage texel buffer views.
    {
        VkBufferCreateInfo buffer{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        buffer.size = 84;
        buffer.usage = VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT;
        put(512, buffer);
        assert(call(RVK_CreateBuffer, {device, 512, 0, 144}) == VK_SUCCESS);
        const auto id = read<uint64_t>(144);
        VkBufferViewCreateInfo view{VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO};
        view.buffer = reinterpret_cast<VkBuffer>(id);
        view.format = VK_FORMAT_R32_SINT;
        view.range = buffer.size;
        view.pNext = reinterpret_cast<const void *>(768);
        put(512, view);
        VkBufferUsageFlags2CreateInfoKHR flags{VK_STRUCTURE_TYPE_BUFFER_USAGE_FLAGS_2_CREATE_INFO_KHR};
        flags.usage = buffer.usage;
        put(768, flags);
        assert(call(RVK_CreateBufferView, {device, 512, 0, 152}) == VK_SUCCESS);
        assert(call(RVK_DestroyBufferView, {device, read<uint64_t>(152), 0}) == VK_SUCCESS);
        flags.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO;
        put(768, flags);
        assert(call(RVK_CreateBufferView, {device, 512, 0, 152}) == VK_ERROR_FEATURE_NOT_PRESENT);
        assert(call(RVK_DestroyBuffer, {device, id, 0}) == VK_SUCCESS);
    }
    const uint32_t errors = state.statistics().failures;
    auto create = [&](bool pool) {
        VkDescriptorPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        poolInfo.maxSets = 1;
        if (pool) put(1024, poolInfo);
        else put(1024, VkDescriptorSetLayoutCreateInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO});
        assert(call(pool ? RVK_CreateDescriptorPool : RVK_CreateDescriptorSetLayout, {device, 1024, 0, 112}) == VK_SUCCESS);
        return read<uint64_t>(112);
    };
    const auto poolA = create(true), poolB = create(true), layout = create(false), other = create(false);
    auto allocSet = [&](uint64_t pool, uint64_t setLayout, VkResult result) {
        VkDescriptorSetAllocateInfo request{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        request.descriptorPool = reinterpret_cast<VkDescriptorPool>(pool);
        request.descriptorSetCount = 1;
        request.pSetLayouts = reinterpret_cast<VkDescriptorSetLayout *>(800);
        put(800, setLayout);
        put(1024, request);
        put(112, UINT64_MAX);
        poolResult = result;
        assert(call(RVK_AllocateDescriptorSets, {device, 1024, 112}) == result);
        assert((read<uint64_t>(112) != 0) == (result == VK_SUCCESS));
    };
    allocSet(poolA, layout, VK_ERROR_OUT_OF_POOL_MEMORY);
    assert(state.statistics().failures == errors + 1);
    allocSet(poolB, layout, VK_SUCCESS);
    assert(state.statistics().failures == errors && state.statistics().poolRecovered == 1);
    allocSet(poolA, layout, VK_ERROR_FRAGMENTED_POOL);
    allocSet(poolB, other, VK_SUCCESS);
    allocSet(poolB, layout, VK_ERROR_OUT_OF_POOL_MEMORY);
    allocSet(poolB, layout, VK_SUCCESS);
    allocSet(poolA, layout, VK_ERROR_DEVICE_LOST);
    assert(state.statistics().poolMisses == 3 && state.statistics().poolRecovered == 1);
    assert(state.statistics().failures == errors + 3);
    for (auto pool : {poolA, poolB}) assert(call(RVK_DestroyDescriptorPool, {device, pool}) == VK_SUCCESS);
    for (auto id : {layout, other}) assert(call(RVK_DestroyDescriptorSetLayout, {device, id}) == VK_SUCCESS);
    assert(!state.statistics().outstanding);
    // KMS can return the third buffer while the first is still visible
    // and the second is waiting for scanout. Never guess a free index.
    assert(call(RVK_GetDeviceQueue, {device, 0, 0, 128}) == VK_SUCCESS);
    auto queue = read<uint64_t>(128);
    put(512, VkHeadlessSurfaceCreateInfoEXT{VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT});
    assert(call(RVK_CreateHeadlessSurfaceEXT, {instance, 512, 0, 144}) == VK_SUCCESS);
    auto surface = read<uint64_t>(144);
    VkSwapchainCreateInfoKHR ci{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    ci.surface = reinterpret_cast<VkSurfaceKHR>(surface);
    ci.imageFormat = VK_FORMAT_R8G8B8A8_UNORM;
    ci.minImageCount = 3;
    ci.imageExtent = {640, 360};
    ci.imageArrayLayers = 1;
    ci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    ci.preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    ci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    // Automatic: every mode, so that the game can say whether it wants VSync.
    // A mode chosen in the settings: FIFO and that mode.
    put(200, uint32_t(3));
    assert(call(RVK_GetPhysicalDeviceSurfacePresentModesKHR, {physical, surface, 200, 208}) == VK_SUCCESS);
    assert(read<uint32_t>(200) == (mailbox ? 2u : 3u));
    assert(read<VkPresentModeKHR>(208) == VK_PRESENT_MODE_FIFO_KHR);
    if (mailbox) assert(read<VkPresentModeKHR>(212) == VK_PRESENT_MODE_MAILBOX_KHR);
    else assert(read<VkPresentModeKHR>(212) == VK_PRESENT_MODE_IMMEDIATE_KHR &&
                read<VkPresentModeKHR>(216) == VK_PRESENT_MODE_MAILBOX_KHR);
    ci.presentMode = VK_PRESENT_MODE_IMMEDIATE_KHR;
    if (mailbox) {
        put(512, ci);
        assert(call(RVK_CreateSwapchainKHR, {device, 512, 0, 152}) == VK_ERROR_FEATURE_NOT_PRESENT);
    }
    ci.presentMode = selectedMode;
    put(512, ci);
    assert(call(RVK_CreateSwapchainKHR, {device, 512, 0, 152}) == VK_SUCCESS);
    auto chain = read<uint64_t>(152);
    put(512, VkFenceCreateInfo{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO});
    assert(call(RVK_CreateFence, {device, 512, 0, 160}) == VK_SUCCESS);
    auto fence = read<uint64_t>(160);
    VkPresentInfoKHR presentInfo{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    presentInfo.swapchainCount = 1;
    presentInfo.pSwapchains = reinterpret_cast<VkSwapchainKHR *>(152);
    presentInfo.pImageIndices = reinterpret_cast<uint32_t *>(168);
    put(512, presentInfo);
    auto acquire = [&](uint64_t timeout) {
        return call(RVK_AcquireNextImageKHR, {device, chain, timeout, 0, fence, 168});
    };
    for (uint32_t i = 0; i < 3; ++i) {
        nextSlot = i;
        assert(acquire(UINT64_MAX) == VK_SUCCESS && read<uint32_t>(168) == i);
        assert(call(RVK_QueuePresentKHR, {queue, 512}) == VK_SUCCESS);
        assert(shown == i);
    }
    assert(signals == 3 && !returned);
    nextSlot = UINT32_MAX;
    assert(acquire(0) == VK_NOT_READY && acquire(1000) == VK_TIMEOUT);
    assert(signals == 3 && read<uint32_t>(168) == 2);
    nextSlot = 0;
    signalResult = VK_ERROR_DEVICE_LOST;
    assert(acquire(1000) == VK_ERROR_DEVICE_LOST && returned == 1);
    signalResult = VK_SUCCESS;
    assert(acquire(1000) == VK_SUCCESS);
    showResult = VK_ERROR_SURFACE_LOST_KHR;
    assert(call(RVK_QueuePresentKHR, {queue, 512}) == VK_ERROR_SURFACE_LOST_KHR && returned == 2);
    assert(state.statistics().presented == 3);
    assert(call(RVK_DestroyFence, {device, fence}) == VK_SUCCESS);
    assert(call(RVK_DestroySwapchainKHR, {device, chain}) == VK_SUCCESS);
    assert(call(RVK_DestroySurfaceKHR, {instance, surface}) == VK_SUCCESS);
    assert(call(RVK_DestroyDevice, {device}) == VK_SUCCESS);
    assert(!state.statistics().outstanding);
}

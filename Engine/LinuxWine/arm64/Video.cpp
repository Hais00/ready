// SPDX-License-Identifier: GPL-3.0-only
#include "Video.hpp"
#include "VideoMatrix.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace ready_video {
[[noreturn]] void Device::stalled(const char *where)
{
    // Only the isolated compositor takes this branch. Its owner is a
    // separate process and can reclaim its client after process exit.
    fprintf(stderr, "READY_WEB_VIDEO stalled during %s, retiring compositor\n", where);
    std::_Exit(1);
}

bool Completion::check()
{
    if (checked) return success;
    success = !previous || previous->check();
    previous.reset();
    if (queries) {
        int32_t status = VK_QUERY_RESULT_STATUS_NOT_READY_KHR;
        const auto rc = device.GetQueryPoolResults(device.gpu->device, queries, index, 1, sizeof status,
                                                   &status, sizeof status, VK_QUERY_RESULT_WITH_STATUS_BIT_KHR);
        if (rc || status != VK_QUERY_RESULT_STATUS_COMPLETE_KHR) {
            fprintf(stderr, "READY_WEB_VIDEO result=%d status=%d\n", rc, status);
            success = false;
        }
    }
    if (device.timed) {
        const auto elapsed = [&](VkQueryPool pool, unsigned bits) -> double {
            if (!pool || !bits || bits > 64) return -1;
            uint64_t ticks[2]{};
            if (device.GetQueryPoolResults(device.gpu->device, pool, index * 2, 2, sizeof ticks, ticks,
                                           sizeof(uint64_t), VK_QUERY_RESULT_64_BIT)) return -1;
            const uint64_t mask = UINT64_MAX >> (64 - bits);
            return ((ticks[1] - ticks[0]) & mask) * double(device.timestampPeriod) / 1e6;
        };
        const double observed = std::chrono::duration<double, std::milli>(Clock::now() - submitted).count();
        fprintf(stderr, "READY_DECODE_TIMING op=%u serial=%llu direct=%d ok=%d decode_ms=%.3f transfer_ms=%.3f submit_ms=%.3f submit_check_ms=%.3f\n",
                device.operation, static_cast<unsigned long long>(value), direct, success, elapsed(decodeTimes, device.decodeBits),
                direct ? 0.0 : elapsed(transferTimes, device.transferBits), cpuSubmit, observed);
    }
    checked = true;
    if (!success) device.failed = true;
    return success;
}

bool Completion::complete(bool teardown)
{
    std::lock_guard guard(device.results);
    if (checked) return success;
    const VkSemaphoreWaitInfo wait{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, nullptr, 0, 1, &device.timeline, &value};
    if (device.waitTimeline(device.gpu->device, &wait, Device::timeout)) {
        device.failed = true;
        if (teardown) Device::stalled("timeline drain");
        return false;
    }
    return check();
}

bool Device::load()
{
#define LOAD(name) if (!(name = reinterpret_cast<PFN_vk##name>(gpu->resolve(gpu->device, "vk" #name)))) return false;
    READY_VIDEO_FUNCTIONS(LOAD)
    if (video) { READY_VIDEO_CARD_FUNCTIONS(LOAD) }
    if (tiled) { LOAD(GetImageDrmFormatModifierPropertiesEXT) }
#undef LOAD
    return true;
}

uint32_t Device::memory(uint32_t bits, VkMemoryPropertyFlags need, VkMemoryPropertyFlags without) const
{
    uint32_t found = UINT32_MAX;
    for (uint32_t i = 0; i < gpu->memory.memoryTypeCount; ++i) {
        const auto flags = gpu->memory.memoryTypes[i].propertyFlags;
        if (!(bits >> i & 1) || (flags & need) != need) continue;
        if (!(flags & without)) return i;
        if (found == UINT32_MAX) found = i;
    }
    return found;
}

Buffer::~Buffer()
{
    if (buffer) device.DestroyBuffer(device.gpu->device, buffer, nullptr);
    if (memory) device.FreeMemory(device.gpu->device, memory, nullptr);
}

bool Buffer::create(VkDeviceSize size, VkBufferUsageFlags usage, bool host, const void *next)
{
    return create(size, usage, host ? VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                  host ? VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT : 0, next);
}

bool Buffer::create(VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags need, VkMemoryPropertyFlags without, const void *next)
{
    const bool host = need & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
    VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, next};
    info.size = bytes = size;
    info.usage = usage;
    if (device.CreateBuffer(device.gpu->device, &info, nullptr, &buffer)) return false;
    VkMemoryRequirements needs;
    device.GetBufferMemoryRequirements(device.gpu->device, buffer, &needs);
    VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocation.allocationSize = needs.size;
    allocation.memoryTypeIndex = device.memory(needs.memoryTypeBits, need, without);
    if (allocation.memoryTypeIndex == UINT32_MAX ||
        device.AllocateMemory(device.gpu->device, &allocation, nullptr, &memory) ||
        device.BindBufferMemory(device.gpu->device, buffer, memory, 0)) return false;
    coherent = device.gpu->memory.memoryTypes[allocation.memoryTypeIndex].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    return !host || !device.MapMemory(device.gpu->device, memory, 0, VK_WHOLE_SIZE, 0, reinterpret_cast<void **>(&map));
}

bool Buffer::flush() const
{
    if (coherent) return true;
    VkMappedMemoryRange range{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
    range.memory = memory;
    range.size = VK_WHOLE_SIZE;
    return !device.FlushMappedMemoryRanges(device.gpu->device, 1, &range);
}

// The client samples the picture as it is and may copy it, so the driver must
// do both with a linear image. Otherwise nothing is offered.
static VkImageCreateInfo pictureInfo(uint32_t width, uint32_t height, bool page)
{
    VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    info.imageType = VK_IMAGE_TYPE_2D;
    info.format = page ? VK_FORMAT_B8G8R8A8_UNORM : Picture::format;
    info.extent = {width, height, 1};
    info.mipLevels = info.arrayLayers = 1;
    info.samples = VK_SAMPLE_COUNT_1_BIT;
    info.tiling = VK_IMAGE_TILING_LINEAR;
    info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
        (page ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : 0);
    return info;
}

bool Picture::supported(Device &device, bool page)
{
    const auto info = pictureInfo(1, 1, page);
    const auto query = reinterpret_cast<PFN_vkGetPhysicalDeviceImageFormatProperties>(
        device.get(device.instance, "vkGetPhysicalDeviceImageFormatProperties"));
    VkImageFormatProperties limits{};
    return !query(device.physical, info.format, info.imageType, info.tiling, info.usage, info.flags, &limits);
}

// NVIDIA's driver makes a linear image with this usage and cannot draw into it:
// only the features of the format say so.
bool Picture::drawable(Device &device)
{
    const auto formats = reinterpret_cast<PFN_vkGetPhysicalDeviceFormatProperties2>(
        device.get(device.instance, "vkGetPhysicalDeviceFormatProperties2"));
    const auto images = reinterpret_cast<PFN_vkGetPhysicalDeviceImageFormatProperties2>(
        device.get(device.instance, "vkGetPhysicalDeviceImageFormatProperties2"));
    const auto info = pictureInfo(1, 1, true);
    constexpr VkFormatFeatureFlags drawing = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT;
    constexpr VkFormatFeatureFlags needed = drawing | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
        VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    VkFormatProperties2 properties{VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2};
    formats(device.physical, info.format, &properties);
    device.modifiers.clear();
    if ((properties.formatProperties.linearTilingFeatures & drawing) == drawing && supported(device, true)) return true;
    if (!device.tiled || !device.GetImageDrmFormatModifierPropertiesEXT) return false;
    VkDrmFormatModifierPropertiesListEXT list{VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT};
    properties.pNext = &list;
    formats(device.physical, info.format, &properties);
    std::vector<VkDrmFormatModifierPropertiesEXT> offered(list.drmFormatModifierCount);
    list.pDrmFormatModifierProperties = offered.data();
    formats(device.physical, info.format, &properties);
    offered.resize(list.drmFormatModifierCount);
    for (const auto &one : offered) {
        if (!one.drmFormatModifier || one.drmFormatModifierPlaneCount != 1 || (one.drmFormatModifierTilingFeatures & needed) != needed) continue;
        VkPhysicalDeviceImageDrmFormatModifierInfoEXT modifier{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT};
        modifier.drmFormatModifier = one.drmFormatModifier;
        VkPhysicalDeviceImageFormatInfo2 ask{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2, &modifier};
        ask.format = info.format;
        ask.type = info.imageType;
        ask.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
        ask.usage = info.usage;
        VkImageFormatProperties2 limits{VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2};
        if (!images(device.physical, &ask, &limits)) device.modifiers.push_back(one.drmFormatModifier);
    }
    return !device.modifiers.empty();
}

Picture::~Picture()
{
    if (image) device.DestroyImage(device.gpu->device, image, nullptr);
}

// Memory of one of `types`, which then names just that one.
bool Picture::allocate(VkDeviceSize size)
{
    VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocation.allocationSize = size;
    allocation.memoryTypeIndex = device.memory(types, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    if (allocation.memoryTypeIndex == UINT32_MAX) allocation.memoryTypeIndex = device.memory(types, 0);
    if (allocation.memoryTypeIndex == UINT32_MAX || device.AllocateMemory(device.gpu->device, &allocation, nullptr, &memory)) return false;
    types = 1u << allocation.memoryTypeIndex;
    return true;
}

bool Picture::create(uint32_t w, uint32_t h, bool drawn)
{
    width = w, height = h, page = drawn;
    auto info = pictureInfo(w, h, page);
    const auto handle = device.gpu->device;
    if (page && !device.modifiers.empty()) {
        // The driver chooses for this size. The browser imports the memory with
        // the same modifier and layout, so both images are the same texels.
        VkImageDrmFormatModifierListCreateInfoEXT any{VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT};
        any.drmFormatModifierCount = uint32_t(device.modifiers.size());
        any.pDrmFormatModifiers = device.modifiers.data();
        info.pNext = &any;
        info.flags = VK_IMAGE_CREATE_ALIAS_BIT;
        info.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
        VkImageDrmFormatModifierPropertiesEXT chosen{VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_PROPERTIES_EXT};
        if (device.CreateImage(handle, &info, nullptr, &image) ||
            device.GetImageDrmFormatModifierPropertiesEXT(handle, image, &chosen)) return false;
        modifier = chosen.drmFormatModifier;
        const VkImageSubresource plane{VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT, 0, 0};
        device.GetImageSubresourceLayout(handle, image, &plane, &planes[0]);
        VkMemoryRequirements needs;
        device.GetImageMemoryRequirements(handle, image, &needs);
        bytes = needs.size;
        types = needs.memoryTypeBits;
        return allocate(bytes) && !device.BindImageMemory(handle, image, memory, 0);
    }
    VkImage image;
    if (device.CreateImage(handle, &info, nullptr, &image)) return false;
    for (unsigned i = 0; i < (page ? 1 : 2); ++i) {
        const VkImageSubresource plane{VkImageAspectFlags(page ? VK_IMAGE_ASPECT_COLOR_BIT :
            i ? VK_IMAGE_ASPECT_PLANE_1_BIT : VK_IMAGE_ASPECT_PLANE_0_BIT), 0, 0};
        device.GetImageSubresourceLayout(handle, image, &plane, &planes[i]);
    }
    VkMemoryRequirements needs, own;
    device.GetImageMemoryRequirements(handle, image, &needs);
    device.DestroyImage(handle, image, nullptr);
    VkBufferCreateInfo linear{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    linear.size = bytes = (needs.size + 3) & ~VkDeviceSize(3);
    linear.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    if (device.CreateBuffer(handle, &linear, nullptr, &buffer)) return false;
    device.GetBufferMemoryRequirements(handle, buffer, &own);
    types = needs.memoryTypeBits & own.memoryTypeBits;
    return allocate(std::max(bytes, own.size)) && !device.BindBufferMemory(handle, buffer, memory, 0);
}

Copies::~Copies()
{
    const auto handle = device.gpu->device;
    for (auto &slot : slots) {
        if (slot.busy && device.WaitForFences(handle, 1, &slot.fence, VK_TRUE, device.timeline ? Device::timeout : UINT64_MAX)
            && device.timeline) Device::stalled("copy drain");
        if (slot.fence) device.DestroyFence(handle, slot.fence, nullptr);
    }
    if (pool) device.DestroyCommandPool(handle, pool, nullptr);
    if (descriptors) device.DestroyDescriptorPool(handle, descriptors, nullptr);
    if (pipeline) device.DestroyPipeline(handle, pipeline, nullptr);
    if (layout) device.DestroyPipelineLayout(handle, layout, nullptr);
    if (bindings) device.DestroyDescriptorSetLayout(handle, bindings, nullptr);
}

bool Copies::createConversion()
{
    const auto handle = device.gpu->device;
    VkDescriptorSetLayoutBinding binding[2]{};
    for (uint32_t i = 0; i < 2; ++i) binding[i] = {i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT};
    VkDescriptorSetLayoutCreateInfo setInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    setInfo.bindingCount = 2;
    setInfo.pBindings = binding;
    if (device.CreateDescriptorSetLayout(handle, &setInfo, nullptr, &bindings)) return false;
    const VkPushConstantRange sizes{VK_SHADER_STAGE_COMPUTE_BIT, 0, 5 * sizeof(uint32_t)};
    VkPipelineLayoutCreateInfo layoutInfo{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layoutInfo.setLayoutCount = 1;
    layoutInfo.pSetLayouts = &bindings;
    layoutInfo.pushConstantRangeCount = 1;
    layoutInfo.pPushConstantRanges = &sizes;
    if (device.CreatePipelineLayout(handle, &layoutInfo, nullptr, &layout)) return false;
    VkShaderModuleCreateInfo code{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    code.codeSize = sizeof videoMatrixShader;
    code.pCode = videoMatrixShader;
    VkShaderModule shader;
    if (device.CreateShaderModule(handle, &code, nullptr, &shader)) return false;
    VkComputePipelineCreateInfo compute{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    compute.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, shader, "main"};
    compute.layout = layout;
    const auto failed = device.CreateComputePipelines(handle, VK_NULL_HANDLE, 1, &compute, nullptr, &pipeline);
    device.DestroyShaderModule(handle, shader, nullptr);
    if (failed) return false;

    const VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2 * depth};
    VkDescriptorPoolCreateInfo descriptorInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    descriptorInfo.maxSets = depth;
    descriptorInfo.poolSizeCount = 1;
    descriptorInfo.pPoolSizes = &size;
    if (device.CreateDescriptorPool(handle, &descriptorInfo, nullptr, &descriptors)) return false;
    return true;
}

bool Copies::create(bool enableConversion)
{
    const auto handle = device.gpu->device;
    VkCommandPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    poolInfo.queueFamilyIndex = device.gpu->family;
    if (device.CreateCommandPool(handle, &poolInfo, nullptr, &pool)) return false;

    if (enableConversion && !createConversion()) return false;
    for (auto &slot : slots) {
        VkCommandBufferAllocateInfo commands{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        commands.commandPool = pool;
        commands.commandBufferCount = 1;
        VkDescriptorSetAllocateInfo sets{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        sets.descriptorPool = descriptors;
        sets.descriptorSetCount = 1;
        sets.pSetLayouts = &bindings;
        const VkFenceCreateInfo fence{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        if (device.AllocateCommandBuffers(handle, &commands, &slot.command) ||
            (enableConversion && device.AllocateDescriptorSets(handle, &sets, &slot.set)) ||
            device.CreateFence(handle, &fence, nullptr, &slot.fence)) return false;
    }
    return true;
}

bool Copies::finish(unsigned index)
{
    auto &slot = slots[index];
    if (!slot.busy) return true;
    const auto handle = device.gpu->device;
    if (const auto status = device.WaitForFences(handle, 1, &slot.fence, VK_TRUE, device.timeline ? Device::timeout : patience); status || device.ResetFences(handle, 1, &slot.fence)) {
        fprintf(stderr, "Ready A64 video copy did not end, status=%d\n", status);
        return false;
    }
    slot.busy = false;
    slot.picture.reset();
    slot.other.reset();
    return true;
}

bool Copies::grow(std::unique_ptr<Buffer> &buffer, VkDeviceSize bytes, bool host)
{
    if (buffer && buffer->bytes >= bytes) return true;
    buffer = std::make_unique<Buffer>(device);
    if (buffer->create(bytes, host ? VK_BUFFER_USAGE_TRANSFER_SRC_BIT : VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, host))
        return true;
    buffer.reset();
    return false;
}

uint8_t *Copies::staging(const Picture &picture)
{
    return ready() && grow(slots[next].staging, picture.bytes, true) ? slots[next].staging->map : nullptr;
}

void Copies::matrix(Slot &slot, const Picture &to)
{
    const VkDescriptorBufferInfo buffers[2]{{slot.middle->buffer, 0, to.bytes}, {to.buffer, 0, to.bytes}};
    VkWriteDescriptorSet writes{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    writes.dstSet = slot.set;
    writes.descriptorCount = 2;
    writes.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    writes.pBufferInfo = buffers;
    device.UpdateDescriptorSets(device.gpu->device, 1, &writes, 0, nullptr);
    VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    device.CmdPipelineBarrier(slot.command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0,
                              1, &barrier, 0, nullptr, 0, nullptr);
    const uint32_t sizes[]{uint32_t(to.planes[0].rowPitch / 4), uint32_t(to.planes[1].rowPitch / 4), uint32_t(to.planes[1].offset / 4),
                           to.width, to.height};
    device.CmdBindPipeline(slot.command, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    device.CmdBindDescriptorSets(slot.command, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &slot.set, 0, nullptr);
    device.CmdPushConstants(slot.command, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof sizes, sizes);
    // Each invocation covers four by two pixels.
    device.CmdDispatch(slot.command, (to.width + 63) / 64, (to.height + 15) / 16, 1);
}

bool Copies::run(std::shared_ptr<Picture> to, bool convert, const std::function<void(VkCommandBuffer, VkBuffer)> &record,
                 VkSemaphore wait, VkSemaphore signal, std::shared_ptr<void> keep, uint64_t serial, uint64_t waitValue)
{
    auto &slot = slots[next];
    // The shader works on words. Cards align their rows to more than that,
    // SwiftShader does not: its narrow pictures keep their matrix.
    convert = convert && !((to->planes[0].rowPitch | to->planes[1].rowPitch | to->planes[1].offset) % 4);
    if (!ready() || (convert && (!pipeline || !grow(slot.middle, to->bytes, false)))) return false;
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (device.BeginCommandBuffer(slot.command, &begin)) return false;
    // A client may hand back a picture that the card still samples.
    constexpr VkPipelineStageFlags stages = VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    constexpr VkAccessFlags written = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    barrier.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | written;
    device.CmdPipelineBarrier(slot.command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, stages, 0, 1, &barrier, 0, nullptr, 0, nullptr);
    record(slot.command, convert ? slot.middle->buffer : to->buffer);
    if (convert) matrix(slot, *to);
    barrier.srcAccessMask = written;
    barrier.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    VkPipelineStageFlags destinations = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    if (to->map) {
        barrier.dstAccessMask |= VK_ACCESS_HOST_READ_BIT;
        destinations |= VK_PIPELINE_STAGE_HOST_BIT;
    }
    device.CmdPipelineBarrier(slot.command, stages, destinations, 0, 1, &barrier, 0, nullptr, 0, nullptr);
    if (device.EndCommandBuffer(slot.command)) return false;
    const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.waitSemaphoreCount = wait ? 1 : 0;
    submit.pWaitSemaphores = &wait;
    submit.pWaitDstStageMask = &stage;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &slot.command;
    VkSemaphore signals[]{signal, device.timeline};
    const uint64_t values[]{0, serial};
    submit.signalSemaphoreCount = signal ? 1 : 0;
    submit.pSignalSemaphores = signals;
    VkTimelineSemaphoreSubmitInfo progress{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
    if (serial || waitValue) {
        if (waitValue && !wait) return false;
        if (serial) {
            if (!device.timeline || !signal) return false;
            submit.signalSemaphoreCount = 2;
        }
        progress.waitSemaphoreValueCount = submit.waitSemaphoreCount;
        progress.pWaitSemaphoreValues = &waitValue;
        progress.signalSemaphoreValueCount = submit.signalSemaphoreCount;
        progress.pSignalSemaphoreValues = values;
        submit.pNext = &progress;
    }
    {
        std::lock_guard serial(*device.queue);
        if (device.QueueSubmit(device.gpu->queue, 1, &submit, slot.fence)) return false;
    }
    slot.busy = true;
    slot.picture = std::move(to);
    slot.other = std::move(keep);
    next = (next + 1) % depth;
    return true;
}

bool Copies::upload(std::shared_ptr<Picture> to, bool convert)
{
    const auto &staging = *slots[next].staging;
    if (!staging.flush()) return false;
    const VkBufferCopy region{0, 0, to->bytes};
    return run(std::move(to), convert, [&](VkCommandBuffer command, VkBuffer target) {
        device.CmdCopyBuffer(command, staging.buffer, target, 1, &region);
    });
}

bool Copies::copy(std::shared_ptr<Picture> from, std::shared_ptr<Picture> to)
{
    if (from == to) return true;
    if (from->width != to->width || from->height != to->height) return false;
    const VkBufferCopy region{0, 0, to->bytes};
    return run(std::move(to), false, [&](VkCommandBuffer command, VkBuffer target) {
        device.CmdCopyBuffer(command, from->buffer, target, 1, &region);
    }, VK_NULL_HANDLE, VK_NULL_HANDLE, from);
}

// --- one stream -----------------------------------------------------------

// Convert BT.709 to the BT.601 matrix of the receiver (VideoMatrix.comp).
// An unspecified matrix defaults to BT.709.
static bool rec709(const VP9Frame &frame)
{
    const auto space = frame.color.color_space;
    return space == STD_VIDEO_VP9_COLOR_SPACE_BT_709 || space == STD_VIDEO_VP9_COLOR_SPACE_UNKNOWN;
}
static bool rec709(const StdVideoAV1ColorConfig &color)
{
    const auto matrix = color.matrix_coefficients;
    return matrix == STD_VIDEO_AV1_MATRIX_COEFFICIENTS_BT_709 || matrix == STD_VIDEO_AV1_MATRIX_COEFFICIENTS_UNSPECIFIED;
}

// The card first, then the Mac's own decoder. The change happens at a key
// frame: until then the last picture stays, as a player would show it while it
// changes decoder. Failed decoders stay unavailable for the next stream.
struct Service::Stream {
    const bool av1;
    Device &device;
    Copies &copies;
    std::atomic<int> &hardware; // of this codec, for the life of the browser
    std::atomic<unsigned> *const frames;
    const int end;
    std::mutex lock;
    VP9Stream nine;
    AV1Stream one;
    std::unique_ptr<Decoder> decoder;
    std::shared_ptr<Picture> shown;
    unsigned waiting = 0, fail = 0, count = 0;
    uint32_t width = 0, height = 0;
    int current;
    bool grain = false;

    Stream(bool isAV1, Device &d, Copies &c, std::atomic<int> &h, std::atomic<unsigned> *f, int last)
        : av1(isAV1), device(d), copies(c), hardware(h), frames(f), end(last), current(last)
    {
        if (const char *after = getenv("READY_ARM_VIDEO_FAIL")) fail = unsigned(atoi(after)); // a test of the change
    }

    bool open(const Frame &frame, bool filmGrain)
    {
        const unsigned profile = av1 ? READY_VIDEO_AV1 : READY_VIDEO_VP9;
        width = frame.width, height = frame.height, grain = filmGrain;
        decoder.reset();
        for (current = hardware; current < end; ++current)
            if ((decoder = current == Card ? openCard(device, copies, profile, width, height, grain) : openMac(copies, profile))) break;
        if (decoder) fprintf(stderr, "Ready A64 video %s %ux%u decoder=%s\n", av1 ? "AV1" : "VP9", width, height, decoder->name());
        return decoder != nullptr;
    }

    int32_t decode(Bytes data, size_t tile, std::shared_ptr<Picture> target)
    {
        std::lock_guard guard(lock);
        VP9Frame vp9;
        AV1Frame av1Frame;
        if (av1 ? !one.parse(data, tile, av1Frame) : !nine.parse(data, vp9)) return VK_ERROR_VALIDATION_FAILED_EXT;
        const Frame &frame = av1 ? static_cast<const Frame &>(av1Frame) : vp9;
        // One plane is another profile for a card, and VideoToolbox returns its luma 16 too high.
        // Reject streams that can change the decoded resolution mid-frame.
        if (av1 && one.sequence().flags.enable_superres) return VK_ERROR_FORMAT_NOT_SUPPORTED;
        const bool subsampled = av1 ? one.color().subsampling_x && one.color().subsampling_y && !one.color().flags.mono_chrome
                                    : vp9.color.subsampling_x && vp9.color.subsampling_y;
        if (frame.depth != 8 || !subsampled || frame.width > target->width || frame.height > target->height)
            return VK_ERROR_FORMAT_NOT_SUPPORTED;
        // The client imports the visible part of a picture as an image of its
        // own. Linear images of another size have other pitches, so only a
        // picture that is all visible can be shown.
        const auto fits = [](uint32_t part, uint32_t all) { return (part + 1) / 2 == (all + 1) / 2; };
        if (vp9.renderWidth && vp9.renderWidth <= frame.width && vp9.renderHeight <= frame.height &&
            !(fits(vp9.renderWidth, frame.width) && fits(vp9.renderHeight, frame.height))) return VK_ERROR_FORMAT_NOT_SUPPORTED;
        if (av1 && !(fits(frame.width, target->width) && fits(frame.height, target->height))) {
            // AV1 may shrink its frames at any time, and no header announces
            // it. Signal the caller to choose a software decoder.
            fprintf(stderr, "Ready A64 video AV1 %ux%u in a picture of %ux%u\n", frame.width, frame.height, target->width, target->height);
            hardware = end;
            return VK_ERROR_FORMAT_NOT_SUPPORTED;
        }
        // The VP9 output path requires limited range throughout the stream.
        if (!av1 && frame.fullRange) return VK_ERROR_FORMAT_NOT_SUPPORTED;
        const bool convert = !frame.fullRange && (av1 ? rec709(one.color()) : rec709(vp9));
        for (;;) {
            const bool filmGrain = av1 && one.sequence().flags.film_grain_params_present;
            if (frame.key && (!decoder || frame.width != width || frame.height != height ||
                              filmGrain != grain || av1Frame.sequenceChanged))
                if (!open(frame, filmGrain)) return VK_ERROR_INCOMPATIBLE_DRIVER;
            const bool injected = fail && ++count >= fail && (fail = 0, true);
            if (decoder && !injected && (av1 ? decoder->decode(av1Frame, one, target, convert) : decoder->decode(vp9, target, convert))) {
                if (frame.shown || !shown) shown = target;
                waiting = 0;
                ++frames[current];
                return VK_SUCCESS;
            }
            if (decoder) {
                fprintf(stderr, "Ready A64 video decoder=%s failed%s\n", decoder->name(), injected ? " (injected)" : "");
                decoder.reset();
                hardware = std::max(hardware.load(), current + 1);
            }
            if (frame.key && hardware < end) continue;
            if (hardware >= end || !shown || ++waiting > 600) return VK_ERROR_INCOMPATIBLE_DRIVER;
            return copies.copy(shown, target) ? VK_SUCCESS : VK_ERROR_DEVICE_LOST;
        }
    }
};

// --- the requests ---------------------------------------------------------

Service::Service(std::unique_ptr<Device> d) : device(std::move(d))
{
    loaded = device->load();
    if (!loaded || !Picture::supported(*device)) return;
    copies = std::make_unique<Copies>(*device);
    if (!copies->create()) return;
    const char *only = getenv("READY_ARM_VIDEO_ONLY");
    for (auto &first : hardware) first = only && !strcmp(only, "mac") ? Mac : Card;
    if (only && !strcmp(only, "card")) end = Mac;
    const auto add = [&](const std::vector<Offer> &found, const char *name) {
        for (const auto &offer : found) {
            fprintf(stderr, "Ready A64 video offer profile=%u size=%ux%u by=%s\n", offer.profile, offer.width, offer.height, name);
            names += std::string(names.empty() ? "" : " ") + (offer.profile == READY_VIDEO_AV1 ? "av1:" : "vp9:") + name;
            const auto same = std::find_if(offers.begin(), offers.end(), [&](const Offer &o) { return o.profile == offer.profile; });
            if (same == offers.end()) offers.push_back(offer);
            else same->width = std::max(same->width, offer.width), same->height = std::max(same->height, offer.height);
        }
    };
    if (only && !strcmp(only, "off")) return;
    if (device->video && (!only || strcmp(only, "mac"))) add(cardOffers(*device), "card");
    if (!only || strcmp(only, "card")) add(macOffers(), "mac");
}

Service::~Service()
{
    streams.clear();
    freed.clear();
    pictures.clear();
}

std::string Service::report() const
{
    return "{\"offers\":\"" + names + "\",\"card\":" + std::to_string(frames[Card]) + ",\"mac\":" + std::to_string(frames[Mac]) + "}";
}

std::shared_ptr<Picture> Service::named(uint64_t id) const
{
    if (const auto found = pictures.find(id); found != pictures.end()) return found->second.picture;
    for (const auto &one : freed) if (one.id == id) return one.picture;
    return nullptr;
}

ReadyLinuxVulkan::Import Service::find(uint64_t id)
{
    std::lock_guard guard(lock);
    const auto picture = named(id);
    if (!picture) return {};
    return {picture->memory, picture->bytes, picture->types, picture};
}

std::shared_ptr<Picture> Service::picture(uint64_t id)
{
    std::lock_guard guard(lock);
    return named(id);
}

bool Service::enablePages()
{
    return pages = loaded && Picture::drawable(*device);
}

void Service::collect()
{
    if (!old) return;
    std::lock_guard guard(lock);
    for (const auto now = Clock::now(); !freed.empty() && (freed.size() > 32 || freed.front().end < now); ) freed.pop_front();
    old = !freed.empty();
}

int32_t Service::dispatch(uint64_t process, ReadyLinuxMessage &message, const ReadyLinuxMemory &memory)
{
    auto *a = message.args;
    std::unique_lock guard(lock);
    // The browser has one GPU process. A new one inherits nothing.
    if (process != owner) {
        streams.clear();
        freed.clear();
        pictures.clear();
        owner = process;
    }
    switch (message.value) {
    case READY_VIDEO_PROFILES:
        a[0] = offers.size();
        a[31] = pages;
        for (size_t i = 0; i < offers.size(); ++i)
            a[1 + i] = offers[i].profile | uint64_t(std::min(offers[i].width, 65535u)) << 16 | uint64_t(std::min(offers[i].height, 65535u)) << 32;
        return VK_SUCCESS;
    case READY_VIDEO_ALLOCATE: {
        const auto width = uint32_t(a[0]), height = uint32_t(a[1]);
        const bool page = a[2] == READY_VIDEO_BGRA;
        if (!width || !height || width > 16384 || height > 16384 || pictures.size() >= 256 ||
            (page ? !pages : a[2] != READY_VIDEO_NV12 || offers.empty() || (width | height) & 1)) return VK_ERROR_FORMAT_NOT_SUPPORTED;
        auto picture = std::make_shared<Picture>(*device);
        if (!picture->create(width, height, page)) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
        a[0] = ++last;
        a[1] = picture->bytes;
        a[2] = picture->planes[0].rowPitch;
        a[3] = picture->planes[1].rowPitch;
        a[4] = picture->planes[1].offset;
        a[5] = picture->modifier;
        pictures.emplace(last, Held{std::move(picture)});
        return VK_SUCCESS;
    }
    case READY_VIDEO_FREE: {
        const auto found = pictures.find(a[0]);
        if (found == pictures.end()) return VK_ERROR_VALIDATION_FAILED_EXT;
        if (--found->second.holders) return VK_SUCCESS;
        freed.push_back({a[0], std::move(found->second.picture), Clock::now() + std::chrono::seconds(10)});
        pictures.erase(found);
        old = true;
        return VK_SUCCESS;
    }
    case READY_VIDEO_KEEP: {
        if (const auto found = pictures.find(a[0]); found != pictures.end()) {
            ++found->second.holders;
            return VK_SUCCESS;
        }
        const auto found = std::find_if(freed.begin(), freed.end(), [&](const Freed &one) { return one.id == a[0]; });
        if (found == freed.end()) return VK_ERROR_INVALID_EXTERNAL_HANDLE;
        pictures.emplace(a[0], Held{std::move(found->picture)});
        freed.erase(found);
        return VK_SUCCESS;
    }
    case READY_VIDEO_DESCRIBE: {
        const auto picture = named(a[0]);
        if (!picture) return VK_ERROR_INVALID_EXTERNAL_HANDLE;
        a[0] = picture->types;
        a[1] = picture->bytes;
        return VK_SUCCESS;
    }
    case READY_VIDEO_OPEN: {
        const auto offered = std::find_if(offers.begin(), offers.end(), [&](const Offer &o) { return o.profile == a[0]; });
        if (offered == offers.end() || streams.size() >= 32) return VK_ERROR_FEATURE_NOT_PRESENT;
        streams.emplace(++last, std::make_shared<Stream>(a[0] == READY_VIDEO_AV1, *device, *copies, hardware[a[0]], frames.data(), end));
        a[0] = last;
        return VK_SUCCESS;
    }
    case READY_VIDEO_CLOSE:
        return streams.erase(a[0]) ? VK_SUCCESS : VK_ERROR_VALIDATION_FAILED_EXT;
    case READY_VIDEO_DECODE: {
        const auto stream = streams.find(a[0]);
        const auto target = pictures.find(a[1]);
        if (stream == streams.end() || target == pictures.end() || !a[3] || a[3] > READY_VIDEO_MAX_BYTES || a[4] > a[3])
            return VK_ERROR_VALIDATION_FAILED_EXT;
        if (target->second.picture->page) return VK_ERROR_FORMAT_NOT_SUPPORTED;
        const auto held = stream->second;
        const auto picture = target->second.picture;
        // The buffer belongs to another process, which may change it meanwhile.
        std::vector<uint8_t> data(a[3]);
        if (memory.read(a[2], data.data(), data.size())) return VK_ERROR_MEMORY_MAP_FAILED;
        return held->decode(data, a[4], picture);
    }
    default:
        return VK_ERROR_EXTENSION_NOT_PRESENT;
    }
}
}

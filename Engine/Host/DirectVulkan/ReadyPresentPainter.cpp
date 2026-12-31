// SPDX-License-Identifier: GPL-3.0-only
#include "ReadyPresentPainter.h"
#include "ReadyPresentLayerShader.h"
#include "ReadyHUDShaders.h"

#include <cstring>

#define DEVICE_PROC(name) proc<PFN_##name>(#name)

ReadyPresentPainter::ReadyPresentPainter(VkDevice device, PFN_vkGetDeviceProcAddr resolve,
                                         const VkPhysicalDeviceMemoryProperties &memory, VkExtent2D extent)
    : device(device), resolve(resolve), memory(memory), extent(extent)
{
}

ReadyPresentPainter::~ReadyPresentPainter()
{
    if (pipeline) DEVICE_PROC(vkDestroyPipeline)(device, pipeline, nullptr);
    if (layout) DEVICE_PROC(vkDestroyPipelineLayout)(device, layout, nullptr);
    if (pool) DEVICE_PROC(vkDestroyDescriptorPool)(device, pool, nullptr);
    if (bindings) DEVICE_PROC(vkDestroyDescriptorSetLayout)(device, bindings, nullptr);
    for (auto &frame : frames) {
        if (frame.target) DEVICE_PROC(vkDestroyFramebuffer)(device, frame.target, nullptr);
        if (frame.view) DEVICE_PROC(vkDestroyImageView)(device, frame.view, nullptr);
        destroyBuffer(frame.staging);
    }
    if (pass) DEVICE_PROC(vkDestroyRenderPass)(device, pass, nullptr);
    destroyBuffer(pixels);
}

bool ReadyPresentPainter::createBuffer(Buffer &buffer, VkBufferUsageFlags usage, VkMemoryPropertyFlags flags)
{
    VkBufferCreateInfo info = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    info.size = atlasMode ? (READY_HUD_ATLAS_OFFSET + READY_HUD_ATLAS_LIMIT)
                          : READY_PRESENT_LAYER_PIXEL_BYTES_LIMIT;
    info.usage = usage;
    if (DEVICE_PROC(vkCreateBuffer)(device, &info, nullptr, &buffer.handle) != VK_SUCCESS) return false;
    VkMemoryRequirements requirements = {};
    DEVICE_PROC(vkGetBufferMemoryRequirements)(device, buffer.handle, &requirements);
    uint32_t type = 0;
    while (type < memory.memoryTypeCount &&
           (!(requirements.memoryTypeBits & (1u << type)) ||
            (memory.memoryTypes[type].propertyFlags & flags) != flags))
        ++type;
    if (type == memory.memoryTypeCount) return false;
    VkMemoryAllocateInfo allocation = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocation.allocationSize = requirements.size;
    allocation.memoryTypeIndex = type;
    if (DEVICE_PROC(vkAllocateMemory)(device, &allocation, nullptr, &buffer.memory) != VK_SUCCESS ||
        DEVICE_PROC(vkBindBufferMemory)(device, buffer.handle, buffer.memory, 0) != VK_SUCCESS)
        return false;
    return !(flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) ||
        DEVICE_PROC(vkMapMemory)(device, buffer.memory, 0, info.size, 0, &buffer.mapping) == VK_SUCCESS;
}

void ReadyPresentPainter::destroyBuffer(Buffer &buffer)
{
    if (buffer.mapping) DEVICE_PROC(vkUnmapMemory)(device, buffer.memory);
    if (buffer.handle) DEVICE_PROC(vkDestroyBuffer)(device, buffer.handle, nullptr);
    if (buffer.memory) DEVICE_PROC(vkFreeMemory)(device, buffer.memory, nullptr);
    buffer = {};
}

bool ReadyPresentPainter::initialize(VkFormat format, const VkImage *images, uint32_t count, bool useAtlas)
{
    atlasMode = useAtlas;
    if (!images || !count || !extent.width || !extent.height) return false;
    const bool srgb = format == VK_FORMAT_B8G8R8A8_SRGB || format == VK_FORMAT_R8G8B8A8_SRGB;
    if (format != VK_FORMAT_B8G8R8A8_UNORM && format != VK_FORMAT_R8G8B8A8_UNORM && !(srgb && atlasMode))
        return false;
    return createPass(format, images, count) && createBindings() && createPipeline(srgb);
}

bool ReadyPresentPainter::createPass(VkFormat format, const VkImage *images, uint32_t count)
{
    VkAttachmentDescription color = {};
    color.format = format;
    color.samples = VK_SAMPLE_COUNT_1_BIT;
    color.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    color.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    color.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    color.initialLayout = color.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    const VkAttachmentReference target = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription subpass = {};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &target;
    VkSubpassDependency dependency = {};
    dependency.srcSubpass = VK_SUBPASS_EXTERNAL;
    dependency.dstSubpass = 0;
    dependency.srcStageMask = dependency.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dependency.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    dependency.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    dependency.dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT;
    VkRenderPassCreateInfo info = {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    info.attachmentCount = 1;
    info.pAttachments = &color;
    info.subpassCount = 1;
    info.pSubpasses = &subpass;
    info.dependencyCount = 1;
    info.pDependencies = &dependency;
    if (DEVICE_PROC(vkCreateRenderPass)(device, &info, nullptr, &pass) != VK_SUCCESS) return false;
    frames.resize(count);
    for (uint32_t i = 0; i < count; ++i) {
        auto &frame = frames[i];
        VkImageViewCreateInfo view = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        view.image = images[i];
        view.viewType = VK_IMAGE_VIEW_TYPE_2D;
        view.format = format;
        view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (DEVICE_PROC(vkCreateImageView)(device, &view, nullptr, &frame.view) != VK_SUCCESS) return false;
        VkFramebufferCreateInfo framebuffer = {VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
        framebuffer.renderPass = pass;
        framebuffer.attachmentCount = 1;
        framebuffer.pAttachments = &frame.view;
        framebuffer.width = extent.width;
        framebuffer.height = extent.height;
        framebuffer.layers = 1;
        if (DEVICE_PROC(vkCreateFramebuffer)(device, &framebuffer, nullptr, &frame.target) != VK_SUCCESS) return false;
    }
    return true;
}

bool ReadyPresentPainter::createBindings()
{
    if (!createBuffer(pixels, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                      VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
        return false;
    const VkShaderStageFlags readers = atlasMode ? VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_VERTEX_BIT
                                                 : VK_SHADER_STAGE_FRAGMENT_BIT;
    const VkDescriptorSetLayoutBinding pixelBinding = {
        0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, readers, nullptr,
    };
    VkDescriptorSetLayoutCreateInfo bindingInfo = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    bindingInfo.bindingCount = 1;
    bindingInfo.pBindings = &pixelBinding;
    if (DEVICE_PROC(vkCreateDescriptorSetLayout)(device, &bindingInfo, nullptr, &bindings) != VK_SUCCESS) return false;
    const VkDescriptorPoolSize size = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1};
    VkDescriptorPoolCreateInfo poolInfo = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    poolInfo.maxSets = poolInfo.poolSizeCount = 1;
    poolInfo.pPoolSizes = &size;
    if (DEVICE_PROC(vkCreateDescriptorPool)(device, &poolInfo, nullptr, &pool) != VK_SUCCESS) return false;
    VkDescriptorSetAllocateInfo alloc = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    alloc.descriptorPool = pool;
    alloc.descriptorSetCount = 1;
    alloc.pSetLayouts = &bindings;
    if (DEVICE_PROC(vkAllocateDescriptorSets)(device, &alloc, &descriptor) != VK_SUCCESS) return false;
    const VkDescriptorBufferInfo pixelData = {pixels.handle, 0, VK_WHOLE_SIZE};
    VkWriteDescriptorSet write = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet = descriptor;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    write.pBufferInfo = &pixelData;
    DEVICE_PROC(vkUpdateDescriptorSets)(device, 1, &write, 0, nullptr);
    const VkPushConstantRange constants = {atlasMode ? VK_SHADER_STAGE_VERTEX_BIT : VK_SHADER_STAGE_FRAGMENT_BIT, 0, 4 * sizeof(uint32_t)};
    VkPipelineLayoutCreateInfo layoutInfo = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layoutInfo.setLayoutCount = layoutInfo.pushConstantRangeCount = 1;
    layoutInfo.pSetLayouts = &bindings;
    layoutInfo.pPushConstantRanges = &constants;
    return DEVICE_PROC(vkCreatePipelineLayout)(device, &layoutInfo, nullptr, &layout) == VK_SUCCESS;
}

bool ReadyPresentPainter::createPipeline(bool srgb)
{
    VkShaderModuleCreateInfo shader = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    shader.codeSize = atlasMode ? sizeof(ready_hud_vert) : sizeof(ready_present_layer_vert_spv);
    shader.pCode = atlasMode ? ready_hud_vert : ready_present_layer_vert_spv;
    VkShaderModule vert = VK_NULL_HANDLE, frag = VK_NULL_HANDLE;
    if (DEVICE_PROC(vkCreateShaderModule)(device, &shader, nullptr, &vert) != VK_SUCCESS) return false;
    shader.codeSize = atlasMode ? sizeof(ready_hud_frag) : sizeof(ready_present_layer_frag_spv);
    shader.pCode = atlasMode ? ready_hud_frag : ready_present_layer_frag_spv;
    const auto fragment = DEVICE_PROC(vkCreateShaderModule)(device, &shader, nullptr, &frag);
    VkPipelineShaderStageCreateInfo stages[2] = {
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vert, "main", nullptr},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, frag, "main", nullptr},
    };
    // Convert Qt's tint to linear only for sRGB attachments. The normal
    // UNORM pipeline folds the conversion away at pipeline creation.
    const VkBool32 linearize = srgb;
    const VkSpecializationMapEntry entry{0, 0, sizeof(linearize)};
    const VkSpecializationInfo colorSpace{1, &entry, sizeof(linearize), &linearize};
    if (atlasMode) stages[0].pSpecializationInfo = &colorSpace;
    const VkPipelineVertexInputStateCreateInfo vertices = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo triangles = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    triangles.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo viewport = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewport.viewportCount = viewport.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo raster = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.cullMode = VK_CULL_MODE_NONE;
    raster.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo sample = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    sample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState blend = {};
    blend.blendEnable = VK_TRUE;
    blend.srcColorBlendFactor = blend.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    blend.dstColorBlendFactor = blend.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    blend.colorBlendOp = blend.alphaBlendOp = VK_BLEND_OP_ADD;
    blend.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
        VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo blendInfo = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    blendInfo.attachmentCount = 1;
    blendInfo.pAttachments = &blend;
    const VkDynamicState states[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamic = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynamic.dynamicStateCount = 2;
    dynamic.pDynamicStates = states;
    VkGraphicsPipelineCreateInfo info = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    info.stageCount = 2;
    info.pStages = stages;
    info.pVertexInputState = &vertices;
    info.pInputAssemblyState = &triangles;
    info.pViewportState = &viewport;
    info.pRasterizationState = &raster;
    info.pMultisampleState = &sample;
    info.pColorBlendState = &blendInfo;
    info.pDynamicState = &dynamic;
    info.layout = layout;
    info.renderPass = pass;
    const auto result = fragment == VK_SUCCESS
        ? DEVICE_PROC(vkCreateGraphicsPipelines)(device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline) : fragment;
    if (frag) DEVICE_PROC(vkDestroyShaderModule)(device, frag, nullptr);
    DEVICE_PROC(vkDestroyShaderModule)(device, vert, nullptr);
    return result == VK_SUCCESS;
}

bool ReadyPresentPainter::record(VkCommandBuffer commands, uint32_t image, const ReadyPresentLayers &layers,
                                 uint64_t revision, VkImage source, VkImageLayout sourceLayout)
{
    pendingUpload = 0;
    if (atlasMode || image >= frames.size() || layers.width != extent.width || layers.height != extent.height) return false;
    if (!layers.count) return true;
    if (!revision || (!source && !layers.pixels && uploaded != revision) || !layers.pixel_bytes ||
        layers.count > READY_PRESENT_LAYER_LIMIT || layers.pixel_bytes > READY_PRESENT_LAYER_PIXEL_BYTES_LIMIT)
        return false;
    ReadyPresentLayerRect rects[READY_PRESENT_LAYER_LIMIT] = {};
    bool visible = false;
    for (uint32_t i = 0; i < layers.count; ++i)
        visible |= ready_present_layer_clip(&layers.layers[i], extent.width, extent.height, &rects[i]);
    if (!visible) return true;
    auto &frame = frames[image];
    if (revision != uploaded) {
        if (!source) {
            constexpr auto host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
            if (!frame.staging.mapping && !createBuffer(frame.staging, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, host))
                return false;
            std::memcpy(frame.staging.mapping, layers.pixels, layers.pixel_bytes);
        }
        VkBufferMemoryBarrier barrier = {VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
        barrier.srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
        barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.buffer = pixels.handle;
        barrier.size = VK_WHOLE_SIZE;
        if (uploaded)
            DEVICE_PROC(vkCmdPipelineBarrier)(commands, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 1, &barrier, 0, nullptr);
        if (source) {
            // The producer and consumer use different queues in one family.
            // A timeline semaphore protects both this read and subsequent reuse.
            VkImageMemoryBarrier move{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            move.image = source;
            move.srcQueueFamilyIndex = move.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            move.oldLayout = sourceLayout;
            move.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            move.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            move.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            const auto transition = DEVICE_PROC(vkCmdPipelineBarrier);
            transition(commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                       0, 0, nullptr, 0, nullptr, 1, &move);
            VkBufferImageCopy copy{};
            copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            copy.imageExtent = {layers.layers[0].width, layers.layers[0].height, 1};
            DEVICE_PROC(vkCmdCopyImageToBuffer)(commands, source, move.newLayout, pixels.handle, 1, &copy);
            std::swap(move.oldLayout, move.newLayout);
            move.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            move.dstAccessMask = 0;
            transition(commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                       0, 0, nullptr, 0, nullptr, 1, &move);
        } else {
            const VkBufferCopy copy = {0, 0, layers.pixel_bytes};
            DEVICE_PROC(vkCmdCopyBuffer)(commands, frame.staging.handle, pixels.handle, 1, &copy);
        }
        barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        DEVICE_PROC(vkCmdPipelineBarrier)(commands, VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 1, &barrier, 0, nullptr);
        pendingUpload = revision;
    }

    // Separate render areas keep distant layers from expanding one another's
    // work or loading the whole scanout image.
    for (uint32_t i = 0; i < layers.count; ++i) {
        const auto &layer = layers.layers[i];
        const auto &rect = rects[i];
        if (!rect.width || !rect.height) continue;
        VkRenderPassBeginInfo begin = {VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
        begin.renderPass = pass;
        begin.framebuffer = frame.target;
        begin.renderArea = {{rect.x, rect.y}, {rect.width, rect.height}};
        const VkViewport viewport = {float(rect.x), float(rect.y), float(rect.width), float(rect.height), 0.0f, 1.0f};
        const uint32_t constants[] = {uint32_t(layer.x), uint32_t(layer.y), layer.width, layer.first_pixel};
        DEVICE_PROC(vkCmdBeginRenderPass)(commands, &begin, VK_SUBPASS_CONTENTS_INLINE);
        DEVICE_PROC(vkCmdBindPipeline)(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
        DEVICE_PROC(vkCmdBindDescriptorSets)(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &descriptor, 0, nullptr);
        DEVICE_PROC(vkCmdSetViewport)(commands, 0, 1, &viewport);
        DEVICE_PROC(vkCmdSetScissor)(commands, 0, 1, &begin.renderArea);
        DEVICE_PROC(vkCmdPushConstants)(commands, layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(constants), constants);
        DEVICE_PROC(vkCmdDraw)(commands, 3, 1, 0, 0);
        DEVICE_PROC(vkCmdEndRenderPass)(commands);
    }
    return true;
}

bool ReadyPresentPainter::recordHUD(VkCommandBuffer commands, uint32_t image, const ReadyHUDScene &scene,
                                    uint64_t revision, uint64_t atlasRevision)
{
    static_assert(READY_HUD_ATLAS_OFFSET + READY_HUD_ATLAS_LIMIT <= READY_PRESENT_LAYER_PIXEL_BYTES_LIMIT);
    pendingUpload = pendingAtlas = 0;
    if (!atlasMode || image >= frames.size() || !revision || !scene.items || !scene.count ||
        scene.count > READY_HUD_ITEM_LIMIT || scene.atlasBytes > READY_HUD_ATLAS_LIMIT ||
        scene.atlasBytes % 4 || (scene.atlasBytes && (!scene.atlas || !atlasRevision))) return false;
    const ReadyPresentLayer panel{scene.x, scene.y, scene.width, scene.height, 0};
    ReadyPresentLayerRect rect{};
    if (!ready_present_layer_clip(&panel, extent.width, extent.height, &rect)) return false;
    if (uploaded != revision) {
        const auto update = DEVICE_PROC(vkCmdUpdateBuffer);
        const auto barrier = DEVICE_PROC(vkCmdPipelineBarrier);
        const auto stages = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
        VkBufferMemoryBarrier access{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
        access.srcQueueFamilyIndex = access.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        access.buffer = pixels.handle;
        access.size = VK_WHOLE_SIZE;
        access.srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
        access.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        if (uploaded)
            barrier(commands, stages | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                    0, 0, nullptr, 1, &access, 0, nullptr);
        auto copy = [&](const void *bytes, uint32_t offset, uint32_t size) {
            for (uint32_t i = 0; i < size; i += 65536)
                update(commands, pixels.handle, offset + i, std::min(size - i, 65536u),
                       static_cast<const uint8_t *>(bytes) + i);
        };
        copy(scene.items, 0, scene.count * sizeof(ReadyHUDItem));
        if (atlasUploaded != atlasRevision && scene.atlasBytes) {
            copy(scene.atlas, READY_HUD_ATLAS_OFFSET, scene.atlasBytes);
            pendingAtlas = atlasRevision;
        }
        access.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        access.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        barrier(commands, VK_PIPELINE_STAGE_TRANSFER_BIT, stages, 0, 0, nullptr, 1, &access, 0, nullptr);
        pendingUpload = revision;
    }
    VkRenderPassBeginInfo begin{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    begin.renderPass = pass;
    begin.framebuffer = frames[image].target;
    begin.renderArea = {{rect.x, rect.y}, {rect.width, rect.height}};
    const VkViewport viewport{0, 0, float(extent.width), float(extent.height), 0, 1};
    const float constants[] = {float(extent.width), float(extent.height), float(scene.x), float(scene.y)};
    DEVICE_PROC(vkCmdBeginRenderPass)(commands, &begin, VK_SUBPASS_CONTENTS_INLINE);
    DEVICE_PROC(vkCmdBindPipeline)(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
    DEVICE_PROC(vkCmdBindDescriptorSets)(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &descriptor, 0, nullptr);
    DEVICE_PROC(vkCmdSetViewport)(commands, 0, 1, &viewport);
    DEVICE_PROC(vkCmdSetScissor)(commands, 0, 1, &begin.renderArea);
    DEVICE_PROC(vkCmdPushConstants)(commands, layout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(constants), constants);
    DEVICE_PROC(vkCmdDraw)(commands, 6, scene.count, 0, 0);
    DEVICE_PROC(vkCmdEndRenderPass)(commands);
    return true;
}

void ReadyPresentPainter::submitted()
{
    if (pendingUpload) uploaded = pendingUpload;
    if (pendingAtlas) atlasUploaded = pendingAtlas;
    pendingUpload = pendingAtlas = 0;
}

#undef DEVICE_PROC

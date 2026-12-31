// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <rhi/qrhi.h>
#include <rhi/qrhi_platform.h>
#include <memory>
#include <array>

// Offscreen QRhi frames are completed before present(). The scanout
// images keep their own lifetimes and never alias the Qt render target.
class ReadyDisplayHDR {
    std::unique_ptr<QRhiSampler> sampler;
    std::unique_ptr<QRhiBuffer> settings;
    QRhi *graphics = nullptr;
    std::array<uint32_t, 4> transform{};
    std::unique_ptr<QRhiBuffer> packed;
    std::unique_ptr<QRhiShaderResourceBindings> bindings;
    std::unique_ptr<QRhiComputePipeline> pipeline;
    VkBuffer buffer = VK_NULL_HANDLE;
public:
    bool configure(uint32_t depth, bool hdr, uint32_t space, bool dither, bool redLow = false)
    {
        if ((depth != 8 && depth != 10) || space < 1 || space > 3 || (hdr && (depth != 10 || space != 3)) || (redLow && depth != 10))
            return false;
        transform = {depth, uint32_t(hdr), space, uint32_t(dither) | (uint32_t(redLow) << 1)};
        return true;
    }

    bool prepare(QRhi *rhi, QRhiTexture *scene, uint32_t depth = 10, bool hdr = true,
                 uint32_t space = 3, bool dither = true, bool redLow = false)
    {
        if (!configure(depth, hdr, space, dither, redLow)) return false;
        graphics = rhi;
        const auto size = scene->pixelSize();
        const qint64 bytes = qint64(size.width()) * size.height() * 4;
        if (bytes <= 0 || bytes > 128 * 1024 * 1024 || !rhi->isFeatureSupported(QRhi::Compute)) return false;
        const QString path = QFileInfo(qEnvironmentVariable("READY_DISPLAY_LIBRARY_SCENE")).absolutePath();
        QFile file(path + QStringLiteral("/ready-display-hdr.comp.qsb"));
        if (!file.open(QIODevice::ReadOnly)) return false;
        const auto shader = QShader::fromSerialized(file.readAll());
        if (!shader.isValid()) return false;
        sampler.reset(rhi->newSampler(QRhiSampler::Nearest, QRhiSampler::Nearest, QRhiSampler::None,
                                      QRhiSampler::ClampToEdge, QRhiSampler::ClampToEdge));
        packed.reset(rhi->newBuffer(QRhiBuffer::Static, QRhiBuffer::StorageBuffer, int(bytes)));
        settings.reset(rhi->newBuffer(QRhiBuffer::Dynamic, QRhiBuffer::UniformBuffer, sizeof(transform)));
        if (!sampler->create() || !packed->create() || !settings->create()) return false;
        auto native = packed->nativeBuffer();
        if (native.slotCount != 1 || !native.objects[0]) return false;
        buffer = *static_cast<const VkBuffer *>(native.objects[0]);
        bindings.reset(rhi->newShaderResourceBindings());
        bindings->setBindings({
            QRhiShaderResourceBinding::sampledTexture(0, QRhiShaderResourceBinding::ComputeStage, scene, sampler.get()),
            QRhiShaderResourceBinding::bufferStore(1, QRhiShaderResourceBinding::ComputeStage, packed.get()),
            QRhiShaderResourceBinding::uniformBuffer(2, QRhiShaderResourceBinding::ComputeStage, settings.get())
        });
        if (!bindings->create()) return false;
        pipeline.reset(rhi->newComputePipeline());
        pipeline->setShaderStage({QRhiShaderStage::Compute, shader});
        pipeline->setShaderResourceBindings(bindings.get());
        return buffer && pipeline->create();
    }

    void record(QRhiCommandBuffer &commands, VkImage output, uint32_t width, uint32_t height,
                PFN_vkCmdPipelineBarrier barrier, PFN_vkCmdCopyBufferToImage copy)
    {
        auto *updates = graphics->nextResourceUpdateBatch();
        updates->updateDynamicBuffer(settings.get(), 0, sizeof(transform), transform.data());
        commands.beginComputePass(updates);
        commands.setComputePipeline(pipeline.get());
        commands.setShaderResources(bindings.get());
        commands.dispatch((width + 7) / 8, (height + 7) / 8, 1);
        commands.endComputePass();
        commands.beginExternal();
        auto cmd = static_cast<const QRhiVulkanCommandBufferNativeHandles *>(commands.nativeHandles())->commandBuffer;
        VkBufferMemoryBarrier ready{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
        ready.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        ready.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        ready.srcQueueFamilyIndex = ready.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        ready.buffer = buffer;
        ready.size = VK_WHOLE_SIZE;
        VkImageMemoryBarrier destination{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        destination.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        destination.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        destination.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        destination.srcQueueFamilyIndex = destination.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        destination.image = output;
        destination.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        barrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                0, nullptr, 1, &ready, 1, &destination);
        const VkBufferImageCopy region{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {}, {width, height, 1}};
        copy(cmd, buffer, output, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
        commands.endExternal();
    }
};

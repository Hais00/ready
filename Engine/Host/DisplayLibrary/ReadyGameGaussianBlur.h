// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtQuick/QQuickWindow>
#include <QtQuick/QSGTexture>
#include <rhi/qrhi.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <memory>

class ReadyGameGaussianBlur {
public:
    bool prepare(QQuickWindow *window, const QSize &sourceSize, const QDir &shaders)
    {
        // Sigma 8 on a 384-wide image softens roughly 27 display pixels
        // at 1280 and 80 at 4K. Keep the two filter passes independent
        // of scanout resolution and off the direct game path.
        const double scale = std::min(1.0, 384.0 / std::max(sourceSize.width(), sourceSize.height()));
        const QSize size(std::max(1, int(std::ceil(sourceSize.width() * scale))),
                         std::max(1, int(std::ceil(sourceSize.height() * scale))));
        if (resources && resources->size == size) return true;

        auto *rhi = window->rhi();
        QFile file(shaders.filePath(QStringLiteral("game-blur.comp.qsb")));
        if (!rhi || !rhi->isFeatureSupported(QRhi::Compute) || !file.open(QIODevice::ReadOnly)) return false;
        const auto shader = QShader::fromSerialized(file.readAll());
        if (!shader.isValid()) return false;

        auto fresh = std::make_unique<Resources>();
        fresh->size = size;
        fresh->rhi = rhi;
        constexpr auto flags = QRhiTexture::UsedWithLoadStore;
        auto filtered = std::unique_ptr<QRhiTexture>(rhi->newTexture(QRhiTexture::RGBA8, size, 1, flags));
        fresh->horizontal.reset(rhi->newTexture(QRhiTexture::RGBA8, size, 1, flags));
        if (!filtered->create() || !fresh->horizontal->create()) return false;
        fresh->filtered.reset(window->createTextureFromRhiTexture(filtered.get()));
        if (!fresh->filtered) return false;
        filtered.release();
        fresh->filtered->setFiltering(QSGTexture::Linear);
        fresh->filtered->setHorizontalWrapMode(QSGTexture::ClampToEdge);
        fresh->filtered->setVerticalWrapMode(QSGTexture::ClampToEdge);
        fresh->sampler.reset(rhi->newSampler(QRhiSampler::Linear, QRhiSampler::Linear, QRhiSampler::None,
                                             QRhiSampler::ClampToEdge, QRhiSampler::ClampToEdge));
        if (!fresh->sampler->create()) return false;

        for (auto &pass : fresh->passes) {
            pass.parameters.reset(rhi->newBuffer(QRhiBuffer::Dynamic, QRhiBuffer::UniformBuffer, 16));
            pass.bindings.reset(rhi->newShaderResourceBindings());
            if (!pass.parameters->create()) return false;
        }
        auto *blurred = fresh->filtered->rhiTexture();
        auto *horizontal = fresh->horizontal.get();
        if (!fresh->bind(1, blurred, horizontal) || !fresh->bind(2, horizontal, blurred)) return false;
        fresh->pipeline.reset(rhi->newComputePipeline());
        fresh->pipeline->setShaderStage({QRhiShaderStage::Compute, shader});
        fresh->pipeline->setShaderResourceBindings(fresh->passes[1].bindings.get());
        if (!fresh->pipeline->create()) return false;
        resources = std::move(fresh);
        return true;
    }

    QSGTexture *output() const { return resources->filtered.get(); }

    bool record(QRhiCommandBuffer *commands, QRhiTexture *source)
    {
        if (!resources || !commands || !source) return false;
        auto &filter = *resources;
        if (!filter.bind(0, source, filter.filtered->rhiTexture())) return false;
        const std::array<std::array<float, 4>, 3> parameters = {{
            {0, 0, 0, 0}, {1.0f / filter.size.width(), 0, 0, 0},
            {0, 1.0f / filter.size.height(), 0, 0},
        }};
        auto *upload = filter.rhi->nextResourceUpdateBatch();
        for (size_t i = 0; i < filter.passes.size(); ++i)
            upload->updateDynamicBuffer(filter.passes[i].parameters.get(), 0, 16, parameters[i].data());

        // The separate compute passes give RHI a write/read boundary before
        // each reuse of the two small textures. Qt samples the result in its
        // existing output pass with the original game image for the dissolve.
        for (size_t i = 0; i < filter.passes.size(); ++i) {
            commands->beginComputePass(i == 0 ? upload : nullptr);
            commands->setComputePipeline(filter.pipeline.get());
            commands->setShaderResources(filter.passes[i].bindings.get());
            commands->dispatch((filter.size.width() + 7) / 8, (filter.size.height() + 7) / 8, 1);
            commands->endComputePass();
        }
        return true;
    }

private:
    struct Pass {
        std::unique_ptr<QRhiBuffer> parameters;
        std::unique_ptr<QRhiShaderResourceBindings> bindings;
    };

    struct Resources {
        QSize size;
        QRhi *rhi = nullptr;
        std::unique_ptr<QSGTexture> filtered;
        std::unique_ptr<QRhiTexture> horizontal;
        std::unique_ptr<QRhiSampler> sampler;
        std::array<Pass, 3> passes;
        std::unique_ptr<QRhiComputePipeline> pipeline;

        bool bind(size_t index, QRhiTexture *source, QRhiTexture *destination)
        {
            auto &pass = passes[index];
            constexpr auto compute = QRhiShaderResourceBinding::ComputeStage;
            pass.bindings->setBindings({
                QRhiShaderResourceBinding::uniformBuffer(0, compute, pass.parameters.get()),
                QRhiShaderResourceBinding::sampledTexture(1, compute, source, sampler.get()),
                QRhiShaderResourceBinding::imageStore(2, compute, destination, 0),
            });
            return pass.bindings->create();
        }
    };
    std::unique_ptr<Resources> resources;
};

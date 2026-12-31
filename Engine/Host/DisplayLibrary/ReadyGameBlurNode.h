// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <QtCore/QDir>
#include <QtQuick/QSGGeometryNode>
#include <QtQuick/QSGMaterial>
#include <QtQuick/QSGTexture>

#include <cstring>
#include <memory>

class ReadyGameBlurNode final : public QSGGeometryNode {
    class BlurMaterial final : public QSGMaterial {
    public:
        BlurMaterial(QSGTexture *texture, QSGTexture *filtered, const QString &shaders)
            : texture(texture), filtered(filtered), shaders(shaders) {}

        QSGMaterialType *type() const override
        {
            static QSGMaterialType type;
            return &type;
        }

        QSGMaterialShader *createShader(QSGRendererInterface::RenderMode) const override
        {
            return new Shader(shaders);
        }

        std::unique_ptr<QSGTexture> texture;
        QSGTexture *const filtered;
        float progress = 0;

    private:
        class Shader final : public QSGMaterialShader {
        public:
            explicit Shader(const QDir &shaders)
            {
                setShaderFileName(VertexStage, shaders.filePath(QStringLiteral("game-blur.vert.qsb")));
                setShaderFileName(FragmentStage, shaders.filePath(QStringLiteral("game-blur.frag.qsb")));
            }

            bool updateUniformData(RenderState &state, QSGMaterial *material, QSGMaterial *) override
            {
                auto *blur = static_cast<BlurMaterial *>(material);
                auto *uniforms = state.uniformData()->data();
                const auto matrix = state.combinedMatrix();
                const float opacity = state.opacity();
                std::memcpy(uniforms, matrix.constData(), 16 * sizeof(float));
                std::memcpy(uniforms + 16 * sizeof(float), &opacity, sizeof(opacity));
                std::memcpy(uniforms + 17 * sizeof(float), &blur->progress, sizeof(blur->progress));
                return true;
            }

            void updateSampledImage(RenderState &state, int binding, QSGTexture **texture,
                                    QSGMaterial *material, QSGMaterial *) override
            {
                if (binding != 1 && binding != 2) return;
                auto *blur = static_cast<BlurMaterial *>(material);
                auto *image = binding == 1 ? blur->texture.get() : blur->filtered;
                image->commitTextureOperations(state.rhi(), state.resourceUpdateBatch());
                *texture = image;
            }
        };

        QDir shaders;
    };

public:
    ReadyGameBlurNode(QSGTexture *texture, QSGTexture *filtered, const QString &shaders)
    {
        texture->setFiltering(QSGTexture::Linear);
        texture->setHorizontalWrapMode(QSGTexture::ClampToEdge);
        texture->setVerticalWrapMode(QSGTexture::ClampToEdge);
        auto *quad = new QSGGeometry(QSGGeometry::defaultAttributes_TexturedPoint2D(), 4);
        quad->setDrawingMode(QSGGeometry::DrawTriangleStrip);
        setGeometry(quad);
        setMaterial(new BlurMaterial(texture, filtered, shaders));
        setFlag(OwnsGeometry);
        setFlag(OwnsMaterial);
    }

    void setRect(const QRectF &rect, float progress)
    {
        QSGGeometry::updateTexturedRectGeometry(geometry(), rect, QRectF(0, 0, 1, 1));
        markDirty(DirtyGeometry);
        setProgress(progress);
    }

    void setProgress(float progress)
    {
        static_cast<BlurMaterial *>(material())->progress = progress;
        markDirty(DirtyMaterial);
    }

    QRhiTexture *source() const { return static_cast<BlurMaterial *>(material())->texture->rhiTexture(); }
};

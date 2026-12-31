// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <QtCore/QDir>
#include <QtQuick/QSGGeometryNode>
#include <QtQuick/QSGMaterial>
#include <QtQuick/QSGTexture>
#include <cstring>

// The parent owns the QSGTexture and its imported images across changes of
// material. Only high-precision page pictures pass through this color conversion.
class ReadyWebHDRNode final : public QSGGeometryNode {
    class Material final : public QSGMaterial {
    public:
        Material(QSGTexture &source, const QString &path) : texture(source), shaders(path)
        {
            setFlag(Blending); // the view may be fading over its backdrop
        }

        QSGMaterialType *type() const override
        {
            static QSGMaterialType type;
            return &type;
        }

        QSGMaterialShader *createShader(QSGRendererInterface::RenderMode) const override
        {
            return new Shader(shaders);
        }

        QSGTexture &texture;
        float extended = 0;
        float wideSDR = 0;

    private:
        const QDir shaders;

        class Shader final : public QSGMaterialShader {
        public:
            explicit Shader(const QDir &directory)
            {
                setShaderFileName(VertexStage, directory.filePath(QStringLiteral("ready-web-hdr.vert.qsb")));
                setShaderFileName(FragmentStage, directory.filePath(QStringLiteral("ready-web-hdr.frag.qsb")));
            }

            bool updateUniformData(RenderState &state, QSGMaterial *material, QSGMaterial *) override
            {
                auto *data = state.uniformData()->data();
                const auto matrix = state.combinedMatrix();
                const float opacity = state.opacity();
                const float extended = static_cast<Material *>(material)->extended;
                std::memcpy(data, matrix.constData(), 16 * sizeof(float));
                std::memcpy(data + 16 * sizeof(float), &opacity, sizeof(float));
                std::memcpy(data + 17 * sizeof(float), &extended, sizeof(float));
                const float sdr = static_cast<Material *>(material)->wideSDR;
                std::memcpy(data + 18 * sizeof(float), &sdr, sizeof(float));
                return true;
            }

            void updateSampledImage(RenderState &state, int binding, QSGTexture **image,
                                    QSGMaterial *material, QSGMaterial *) override
            {
                if (binding != 1) return;
                auto &texture = static_cast<Material *>(material)->texture;
                texture.commitTextureOperations(state.rhi(), state.resourceUpdateBatch());
                *image = &texture;
            }
        };
    };

public:
    ReadyWebHDRNode(QSGTexture &texture, const QString &shaders)
    {
        texture.setFiltering(QSGTexture::Linear);
        texture.setHorizontalWrapMode(QSGTexture::ClampToEdge);
        texture.setVerticalWrapMode(QSGTexture::ClampToEdge);
        auto *quad = new QSGGeometry(QSGGeometry::defaultAttributes_TexturedPoint2D(), 4);
        quad->setDrawingMode(QSGGeometry::DrawTriangleStrip);
        setGeometry(quad);
        setMaterial(new Material(texture, shaders));
        setFlag(OwnsGeometry);
        setFlag(OwnsMaterial);
    }

    void update(const QRectF &rect, bool extended, bool wideSDR)
    {
        QSGGeometry::updateTexturedRectGeometry(geometry(), rect, QRectF(0, 0, 1, 1));
        static_cast<Material *>(material())->extended = extended ? 1.f : 0.f;
        static_cast<Material *>(material())->wideSDR = wideSDR ? 1.f : 0.f;
        markDirty(DirtyGeometry | DirtyMaterial);
    }
};

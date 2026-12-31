// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "ReadyGameBlurNode.h"
#include "ReadyGameGaussianBlur.h"

#include <vulkan/vulkan.h>
#include <QtQuick/QQuickItem>
#include <QtQuick/QQuickWindow>
#include <QtQuick/QSGSimpleTextureNode>
#include <rhi/qrhi.h>

#include <memory>

class ReadyGameImageItem : public QQuickItem {
public:
    explicit ReadyGameImageItem(const QString &blurShaders = {}) : blurShaders(blurShaders) { setFlag(ItemHasContents); }

    void setOverlayProgress(float progress, bool opening)
    {
        const bool active = opening || progress > 0;
        if (overlayProgress == progress && blurActive == active) return;
        if (!blurActive && active) blurDirty = true;
        blurActive = active;
        overlayProgress = progress;
        update();
    }

    // Call on the scene owner. The caller retains the image until the scene
    // graph has switched to the next image and the last sampling is complete.
    void setFrameImage(VkImage handle, VkImageLayout layout, VkFormat format, const QSize &extent)
    {
        image = {handle, layout, format, extent};
        blurDirty = true;
        update();
    }

    bool hasFrameTexture() const { return texture != nullptr; }

    VkImageLayout sampledImageLayout() const
    {
        return texture ? VkImageLayout(texture->nativeTexture().layout) : image.layout;
    }

    bool recordOverlayBlur(QRhiCommandBuffer *commands)
    {
        if (!blurNode) return false;
        if (!blurDirty) return true;
        if (!gaussian.record(commands, blurNode->source())) {
            blurNode->setProgress(0);
            return false;
        }
        blurDirty = false;
        return true;
    }

protected:
    QSGNode *updatePaintNode(QSGNode *oldNode, UpdatePaintNodeData *) override
    {
        auto *node = static_cast<TextureNode *>(oldNode);
        texture = nullptr;
        const bool blur = blurActive && !blurShaders.isEmpty() && !image.extent.isEmpty() && !blurUnavailable;
        if (node && (!node->image.matches(image) || blur != bool(node->blur))) {
            delete node;
            node = nullptr;
        }
        blurNode = nullptr;
        if (!image.handle || image.extent.isEmpty() || !window()->rhi()) return nullptr;
        if (!node) {
            const auto format = rhiFormat(image.format);
            if (format == QRhiTexture::UnknownFormat) return nullptr;
            QRhiTexture::Flags flags;
            if (image.format == VK_FORMAT_B8G8R8A8_SRGB || image.format == VK_FORMAT_R8G8B8A8_SRGB)
                flags |= QRhiTexture::sRGB;
            std::unique_ptr<QRhiTexture> imported(window()->rhi()->newTexture(format, image.extent, 1, flags));
            if (!imported || !imported->createFrom({quint64(image.handle), int(image.layout)})) return nullptr;
            auto *texture = window()->createTextureFromRhiTexture(imported.get());
            if (!texture) return nullptr;
            imported.release();
            node = new TextureNode;
            node->image = image;
            node->texture = texture;
            if (blur && gaussian.prepare(window(), image.extent, QDir(blurShaders))) {
                node->blur = new ReadyGameBlurNode(texture, gaussian.output(), blurShaders);
                node->appendChildNode(node->blur);
            } else {
                if (blur) {
                    qWarning("Ready: could not initialize the GPU overlay blur");
                    blurUnavailable = true;
                }
                node->plain = new QSGSimpleTextureNode;
                node->plain->setTexture(texture);
                node->plain->setOwnsTexture(true);
                node->plain->setFiltering(QSGTexture::Linear);
                node->appendChildNode(node->plain);
            }
        }
        texture = node->texture->rhiTexture();
        if (node->blur) {
            blurNode = node->blur;
            blurNode->setRect(boundingRect(), overlayProgress);
        }
        else node->plain->setRect(boundingRect());
        return node;
    }

private:
    struct Image {
        VkImage handle = VK_NULL_HANDLE;
        VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkFormat format = VK_FORMAT_UNDEFINED;
        QSize extent;

        bool matches(const Image &other) const
        {
            return handle == other.handle && layout == other.layout && format == other.format && extent == other.extent;
        }
    };

    struct TextureNode final : QSGNode {
        Image image;
        QSGTexture *texture = nullptr;
        ReadyGameBlurNode *blur = nullptr;
        QSGSimpleTextureNode *plain = nullptr;
    };
    Image image;
    const QString blurShaders;
    ReadyGameGaussianBlur gaussian;
    ReadyGameBlurNode *blurNode = nullptr;
    QRhiTexture *texture = nullptr;
    bool blurDirty = false;
    bool blurActive = false;
    bool blurUnavailable = false;
    float overlayProgress = 0;

    static QRhiTexture::Format rhiFormat(VkFormat format)
    {
        switch (format) {
        case VK_FORMAT_R8G8B8A8_UNORM:
        case VK_FORMAT_R8G8B8A8_SRGB:
            return QRhiTexture::RGBA8;
        case VK_FORMAT_B8G8R8A8_UNORM:
        case VK_FORMAT_B8G8R8A8_SRGB:
            return QRhiTexture::BGRA8;
        default:
            return QRhiTexture::UnknownFormat;
        }
    }
};

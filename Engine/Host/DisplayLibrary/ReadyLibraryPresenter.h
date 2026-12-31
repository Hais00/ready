// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <QtCore/QByteArray>
#include <QtGui/QRegion>
#include <QtQuick/QQuickItem>
#include <QtQuick/QQuickWindow>
#include <QtQuick/QSGSimpleTextureNode>
#include <rhi/qrhi.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>

struct ReadyLibraryPixels {
    const void *bytes = nullptr;
    size_t size = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    size_t stride = 0;
    uint64_t sequence = 0;
};

// One surface above Ready's game image. Qt Quick's existing render control
// records the upload and composition into the owner device's frame.
class ReadyLibraryPresenter final : public QQuickItem {
public:
    struct UploadStats {
        uint64_t bytes;
        uint64_t full;
        uint64_t partial;
    };

    // Counts pixel payloads queued to QRhi. Driver allocation and transfer
    // alignment costs are outside these counters.
    UploadStats uploadStats() const
    {
        return {stats->bytes.load(std::memory_order_relaxed), stats->full.load(std::memory_order_relaxed),
                stats->partial.load(std::memory_order_relaxed)};
    }

    explicit ReadyLibraryPresenter(QQuickItem *parent = nullptr) : QQuickItem(parent)
    {
        setFlag(ItemHasContents);
    }

    // Top-left origin, four bytes per pixel, BGRA8 premultiplied. Call on the
    // scene owner while the shared-memory lease is held. Only the copied rows
    // are retained, so the publisher can reuse the slot after this call. The
    // return value reports a visual change to the caller.
    bool updateFrame(const ReadyLibraryPixels &frame)
    {
        if ((hasFrame() && frame.sequence <= sequence) || !frame.bytes ||
            !frame.width || !frame.height ||
            frame.width > uint32_t(std::numeric_limits<int>::max()) ||
            frame.height > uint32_t(std::numeric_limits<int>::max()) ||
            frame.size > size_t(std::numeric_limits<qsizetype>::max())) return false;

        const uint64_t wideRowBytes = uint64_t(frame.width) * 4;
        if (wideRowBytes > frame.size || wideRowBytes > frame.stride) return false;
        const size_t rowBytes = size_t(wideRowBytes);
        if (frame.height - 1 > (frame.size - rowBytes) / frame.stride) return false;
        if (window() && window()->rhi()) {
            const auto maxTexture = uint32_t(window()->rhi()->resourceLimit(QRhi::TextureSizeMax));
            if (frame.width > maxTexture || frame.height > maxTexture) return false;
        }

        sequence = frame.sequence;
        const QSize size(int(frame.width), int(frame.height));
        const bool switched = frames[current].size != size;
        if (switched) {
            // Keep the adjacent-height surface around. A fractional device
            // pixel ratio can alternate between two height roundings.
            const auto previous = frames[current].size;
            if (previous.width() != size.width() || std::abs(previous.height() - size.height()) != 1)
                frames[current] = {};
            current = 1 - current;
        }
        auto &surface = frames[current];
        const auto *source = static_cast<const char *>(frame.bytes);
        if (surface.size != size) {
            surface = {};
            surface.pixels.resize(qsizetype(rowBytes * frame.height));
            copyRows(surface.pixels.data(), rowBytes, source, frame.stride, rowBytes, frame.height);
            surface.size = size;
            surface.damage = QRect(QPoint(), size);
        } else {
            const QRegion changed = copyChangedTiles(surface, source, frame.stride, rowBytes);
            if (changed.isEmpty() && !switched) return false;
            surface.damage += changed;
        }
        surface.revision = ++revision;
        update();
        return true;
    }

    bool hasFrame() const { return !frames[current].pixels.isEmpty(); }

    // Start accepting sequence numbers from a new client or surface.
    void clearFrame()
    {
        frames = {};
        sequence = 0;
        update();
    }

protected:
    QSGNode *updatePaintNode(QSGNode *oldNode, UpdatePaintNodeData *) override
    {
        auto *node = static_cast<Node *>(oldNode);
        if (!hasFrame()) {
            delete node;
            return nullptr;
        }
        auto *rhi = window()->rhi();
        if (!rhi) return node;

        auto &surface = frames[current];
        auto *texture = node ? node->textures[current].get() : nullptr;
        if (!texture || texture->rhi != rhi || texture->textureSize() != surface.size) {
            auto next = std::make_unique<Texture>(rhi, surface.size, stats);
            if (!next->create()) return node;
            if (!node) node = new Node;
            texture = next.get();
            node->setTexture(texture);
            node->textures[current] = std::move(next);
            surface.damage = QRect(QPoint(), surface.size);
        } else if (node->texture() != texture) {
            node->setTexture(texture);
        }
        if (frames[1 - current].pixels.isEmpty())
            node->textures[1 - current].reset();
        if (texture->revision != surface.revision) {
            if (!surface.damage.isEmpty()) {
                texture->pending = surface.pixels;
                texture->damage += surface.damage;
                surface.damage = {};
                node->markDirty(QSGNode::DirtyMaterial);
            }
            texture->revision = surface.revision;
        }
        node->setRect(boundingRect());
        return node;
    }

private:
    struct Stats {
        std::atomic<uint64_t> bytes{0}, full{0}, partial{0};
    };

    struct Frame {
        QSize size;
        QByteArray pixels;
        QRegion damage;
        uint64_t revision = 0;
    };

    class Texture final : public QSGTexture {
    public:
        Texture(QRhi *rhi, QSize size, std::shared_ptr<Stats> stats)
            : rhi(rhi), stats(std::move(stats)), native(rhi->newTexture(QRhiTexture::BGRA8, size)) {}
        bool create() { return native && native->create(); }
        QSize textureSize() const override { return native->pixelSize(); }
        QRhiTexture *rhiTexture() const override { return native.get(); }
        qint64 comparisonKey() const override { return qint64(quintptr(native.get())); }
        bool hasAlphaChannel() const override { return true; }
        bool hasMipmaps() const override { return false; }

        void commitTextureOperations(QRhi *, QRhiResourceUpdateBatch *batch) override
        {
            if (pending.isEmpty()) return;
            const QRect fullRect(QPoint(), textureSize());
            const size_t sourceStride = size_t(fullRect.width()) * 4;
            QRhiTextureUploadDescription uploads;
            QVarLengthArray<QRhiTextureUploadEntry, 16> entries;
            uint64_t area = 0;
            for (const QRect &rect : damage)
                area += uint64_t(rect.width()) * rect.height();

            // Small input/OSD changes stay local. Large or highly fragmented
            // changes use one contiguous upload and avoid extra repacking.
            const uint64_t fullArea = uint64_t(fullRect.width()) * fullRect.height();
            const bool full = damage.rectCount() > 32 || area > fullArea / 2;
            if (full) {
                entries.append(QRhiTextureUploadEntry(0, 0, QRhiTextureSubresourceUploadDescription(pending)));
            } else {
                for (const QRect &rect : damage) {
                    const size_t rowBytes = size_t(rect.width()) * 4;
                    const char *source = pending.constData() + size_t(rect.y()) * sourceStride + size_t(rect.x()) * 4;
                    QByteArray packed(qsizetype(rowBytes * rect.height()), Qt::Uninitialized);
                    copyRows(packed.data(), rowBytes, source, sourceStride, rowBytes, size_t(rect.height()));
                    QRhiTextureSubresourceUploadDescription upload(packed);
                    upload.setSourceSize(rect.size());
                    upload.setDestinationTopLeft(rect.topLeft());
                    entries.append(QRhiTextureUploadEntry(0, 0, upload));
                }
            }
            uploads.setEntries(entries.begin(), entries.end());
            batch->uploadTexture(native.get(), uploads);
            stats->bytes.fetch_add((full ? fullArea : area) * 4, std::memory_order_relaxed);
            (full ? stats->full : stats->partial).fetch_add(1, std::memory_order_relaxed);
            damage = {};
            pending.clear();
        }

        QRhi *const rhi;
        uint64_t revision = 0;
        QByteArray pending;
        QRegion damage;

    private:
        const std::shared_ptr<Stats> stats;
        std::unique_ptr<QRhiTexture> native;
    };

    class Node final : public QSGSimpleTextureNode {
    public:
        Node() { setFiltering(QSGTexture::Linear); }
        std::array<std::unique_ptr<Texture>, 2> textures;
    };

    static void copyRows(char *dst, size_t dstStride, const char *src, size_t srcStride,
                         size_t rowBytes, size_t rows)
    {
        if (dstStride == rowBytes && srcStride == rowBytes) {
            std::memcpy(dst, src, rowBytes * rows);
            return;
        }
        for (size_t y = 0; y < rows; ++y)
            std::memcpy(dst + y * dstStride, src + y * srcStride, rowBytes);
    }

    static QRegion copyChangedTiles(Frame &surface, const char *source, size_t sourceStride, size_t stride)
    {
        constexpr int tileWidth = 64;
        constexpr int tileHeight = 32;
        QRegion damage;
        for (int y = 0; y < surface.size.height();) {
            const int height = std::min(tileHeight, surface.size.height() - y);
            for (int x = 0; x < surface.size.width();) {
                const int width = std::min(tileWidth, surface.size.width() - x);
                const size_t left = size_t(x) * 4;
                const size_t rowBytes = size_t(width) * 4;
                const char *src = source + size_t(y) * sourceStride + left;
                const size_t offset = size_t(y) * stride + left;
                const char *dst = surface.pixels.constData() + offset;
                for (int row = 0; row < height; ++row) {
                    if (std::memcmp(src + size_t(row) * sourceStride, dst + size_t(row) * stride, rowBytes) == 0)
                        continue;
                    copyRows(surface.pixels.data() + offset, stride, src, sourceStride, rowBytes, size_t(height));
                    damage += QRect(x, y, width, height);
                    break;
                }
                x += width;
            }
            y += height;
        }
        return damage;
    }

    std::array<Frame, 2> frames;
    const std::shared_ptr<Stats> stats = std::make_shared<Stats>();
    int current = 0;
    uint64_t sequence = 0;
    uint64_t revision = 0;
};

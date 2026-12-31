// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "ReadyLibraryRenderer.h"
#include "ReadyWebFrame.h"
#include "ReadyWebHDRNode.h"
#include <QtCore/QFileInfo>
#include <QtCore/QByteArray>
#include <QtCore/QVariantMap>
#include <QtQuick/QQuickItem>
#include <QtQuick/QQuickWindow>
#include <QtQuick/QSGSimpleTextureNode>
#include <rhi/qrhi.h>
#include <algorithm>
#include <cstring>
#include <fcntl.h>
#include <functional>
#include <memory>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

// The name is a random, short-lived POSIX shared memory object owned by
// this launcher. No web pixels, page URLs or form inputs go in library.json.
class ReadyWebBitmap {
    const ReadyWebFrameHeader *frame = nullptr;
    size_t bytes = 0;
    QSize extent;

public:
    ReadyWebBitmap() = default;
    ReadyWebBitmap(const ReadyWebBitmap &) = delete;
    ReadyWebBitmap &operator=(const ReadyWebBitmap &) = delete;
    ~ReadyWebBitmap() { closeMapping(); }

    QSize size() const { return extent; }

    void closeMapping()
    {
        if (frame) munmap(const_cast<ReadyWebFrameHeader *>(frame), bytes);
        frame = nullptr;
        extent = {};
    }

    bool openMapping(const QByteArray &name, int width, int height)
    {
        closeMapping();
        bytes = ReadyWebFrameBytes(width, height);
        if (name.size() != 28) return false;
        frame = ReadyWebFrameMap(name.constData(), width, height);
        if (!frame) return false;
        extent = QSize(width, height);
        return true;
    }

    // As ReadyWebFrameImage(): 1 when the picture is on the card.
    int image(uint64_t &stream, uint64_t &serial) const { return frame ? ReadyWebFrameImage(frame, &stream, &serial) : 0; }

    // Each upload owns its bytes until the render command has consumed them.
    // A missed frame expands the bounds only for cells with multiple edits.
    bool collect(uint32_t &last, std::vector<QRhiTextureUploadEntry> &uploads) const
    {
        if (!frame) return false;
        const uint32_t sequence = ReadyWebFrameSequence(frame);
        if (!sequence || sequence == last || (sequence & 1)) return false;
        const auto *pixels = reinterpret_cast<const char *>(frame + 1);
        const int stride = extent.width() * 4;
        std::vector<QRhiTextureUploadEntry> next;
        auto append = [&](const QRect &area) {
            const int row = area.width() * 4;
            QByteArray data(row * area.height(), Qt::Uninitialized);
            const char *src = pixels + area.y() * stride + area.x() * 4;
            for (int i = 0; i < area.height(); ++i)
                std::memcpy(data.data() + row * i, src + stride * i, row);
            QRhiTextureSubresourceUploadDescription entry(data);
            entry.setSourceSize(area.size());
            entry.setDestinationTopLeft(area.topLeft());
            next.emplace_back(0, 0, entry);
        };
        if (!last || sequence < last) {
            append(QRect(QPoint(), extent));
        } else {
            int index = 0;
            for (int y = 0; y < extent.height(); y += ReadyWebCellSize) {
                QRect merged;
                for (int x = 0; x < extent.width(); x += ReadyWebCellSize, ++index) {
                    const auto change = frame->damage[index];
                    if (change.changed <= last) continue;
                    QRect cell(x, y, std::min<int>(ReadyWebCellSize, extent.width() - x),
                               std::min<int>(ReadyWebCellSize, extent.height() - y));
                    QRect rect(change.x, change.y, change.width, change.height);
                    if (rect.isEmpty() || !cell.contains(rect)) return false;
                    if (change.previous > last) rect = cell;
                    if (!merged.isEmpty() && merged.right() + 1 == rect.x() && merged.y() == rect.y()
                        && merged.height() == rect.height()) merged.setRight(rect.right());
                    else {
                        if (!merged.isEmpty()) append(merged);
                        merged = rect;
                    }
                }
                if (!merged.isEmpty()) append(merged);
            }
        }
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (ReadyWebFrameSequence(frame) != sequence || next.empty()) return false;
        last = sequence;
        uploads = std::move(next);
        return true;
    }
};

class ReadyWebSurface final : public QQuickItem {
public:
    using Unreadable = std::function<void(const QByteArray &surface)>;

private:
    // The page's pixels, uploaded where they changed, or its pictures on the card, each
    // sampled in place. A page can go from one to the other.
    class Texture final : public QSGTexture {
        struct Picture {
            quint64 native;
            std::unique_ptr<QRhiTexture> texture;
        };
        ReadyLibraryRenderer &renderer;
        QRhi *const rhi;
        std::unique_ptr<QRhiTexture> image;
        uint32_t last = 0;
        std::vector<Picture> pictures; // of `stream`
        uint64_t stream = 0, serial = 0;
        QRhiTexture *shown = nullptr;
        bool sdr10 = false;
        const bool transparent;

        void leave()
        {
            if (!stream) return;
            pictures.clear();
            renderer.leavePage(std::exchange(stream, 0));
        }

    public:
        // Keep the mapping alive through scene graph synchronization.
        const std::shared_ptr<ReadyWebBitmap> source;

        Texture(ReadyLibraryRenderer &r, QRhi *graphics, std::shared_ptr<ReadyWebBitmap> bitmap, bool alpha)
            : renderer(r), rhi(graphics), transparent(alpha), source(std::move(bitmap)) {}
        ~Texture() override { leave(); }

        // Before the scene is drawn, when every former frame is complete. False without any picture.
        // `refused` stays set once this renderer could not read one.
        bool update(bool &refused)
        {
            uint64_t name = 0, number = 0;
            const int found = source->image(name, number);
            if (found < 0) return shown;
            if (!found) {
                if (shown && shown == image.get()) return true;
                image.reset(rhi->newTexture(QRhiTexture::BGRA8, source->size()));
                shown = image->create() ? image.get() : nullptr;
                last = 0;
                serial = 0;
                leave();
                return shown;
            }
            if (refused || (name == stream && number <= serial)) return shown;
            ReadyLibraryPicture picture{};
            const int status = renderer.page(name, picture);
            // The browser's next picture has another stream. This one still has the last.
            if (status == -11 || status == -116) return shown;
            if (status) {
                std::fprintf(stderr, "READY_LIBRARY page picture status=%d\n", status);
                refused = true;
                if (shown != image.get()) shown = nullptr;
                leave();
                return shown;
            }
            if (name != stream) {
                shown = nullptr;
                leave();
                stream = name;
            }
            auto format = picture.hdr || picture.wideSDR ? QRhiTexture::RGB10A2 : QRhiTexture::BGRA8;
            auto known = std::find_if(pictures.begin(), pictures.end(), [&](const Picture &p) {
                return p.native == picture.native && p.texture->format() == format && p.texture->pixelSize() == picture.size;
            });
            if (known == pictures.end()) {
                std::unique_ptr<QRhiTexture> texture(rhi->newTexture(format, picture.size));
                if (!texture->createFrom({picture.native, picture.layout})) {
                    refused = true;
                    return false;
                }
                known = pictures.insert(known, {picture.native, std::move(texture)});
            }
            serial = picture.pageSerial ? picture.pageSerial : number;
            sdr10 = picture.wideSDR;
            shown = known->texture.get();
            image.reset();
            return true;
        }

        ReadyWebPicture picture() const { return {stream, serial}; }
        bool uses(QRhi *graphics) const { return graphics == rhi; }
        bool deep() const { return shown && shown->format() == QRhiTexture::RGB10A2; }
        bool wideSDR() const { return sdr10 && deep(); }
        QRhiTexture *rhiTexture() const override { return shown; }
        qint64 comparisonKey() const override { return qintptr(shown); }
        QSize textureSize() const override { return shown ? shown->pixelSize() : source->size(); }
        bool hasAlphaChannel() const override { return transparent; }
        bool hasMipmaps() const override { return false; }
        void commitTextureOperations(QRhi *, QRhiResourceUpdateBatch *batch) override
        {
            std::vector<QRhiTextureUploadEntry> entries;
            if (shown != image.get() || !source->collect(last, entries)) return;
            QRhiTextureUploadDescription upload;
            upload.setEntries(entries.begin(), entries.end());
            batch->uploadTexture(image.get(), upload);
        }
    };
    // Keep ownership outside either child. Replacing a shader must not
    // release the page stream that supplies the next frame.
    class PageNode final : public QSGNode {
    public:
        explicit PageNode(std::unique_ptr<Texture> texture) : texture(std::move(texture)) {}
        ~PageNode() override { delete firstChild(); } // before the texture and its stream

        bool present(const QRectF &rect, const QString &shaders, bool extended)
        {
            const bool hdr = texture->deep();
            if (firstChild() && hdr != showingHDR)
                delete firstChild();
            if (!firstChild()) {
                if (hdr) {
                    const QDir directory(shaders);
                    if (shaders.isEmpty() || !QFileInfo(directory.filePath(QStringLiteral("ready-web-hdr.vert.qsb"))).isReadable()
                        || !QFileInfo(directory.filePath(QStringLiteral("ready-web-hdr.frag.qsb"))).isReadable())
                        return false;
                    appendChildNode(new ReadyWebHDRNode(*texture, shaders));
                } else {
                    auto *node = new QSGSimpleTextureNode;
                    node->setOwnsTexture(false);
                    node->setTexture(texture.get());
                    node->setFiltering(QSGTexture::Linear);
                    appendChildNode(node);
                }
                showingHDR = hdr;
            }
            if (hdr)
                static_cast<ReadyWebHDRNode *>(firstChild())->update(rect, extended, texture->wideSDR());
            else {
                auto *node = static_cast<QSGSimpleTextureNode *>(firstChild());
                node->setRect(rect);
                node->markDirty(DirtyMaterial);
            }
            return true;
        }

        const std::unique_ptr<Texture> texture;

    private:
        bool showingHDR = false;
    };

    ReadyLibraryRenderer &renderer;
    const QString shaders;
    const Unreadable unreadable;
    const bool transparent;
    QByteArray name;
    std::shared_ptr<ReadyWebBitmap> source;
    bool refused = false;
    ReadyWebPicture sampled;

public:
    // `unread` is told once per surface whose pictures this renderer cannot read.
    ReadyWebSurface(QQuickItem *parent, ReadyLibraryRenderer &graphics, Unreadable unread, QString shaderPath = {}, bool alpha = false)
        : QQuickItem(parent), renderer(graphics), shaders(std::move(shaderPath)), unreadable(std::move(unread)), transparent(alpha)
    {
        setFlag(ItemHasContents);
        setZ(-1);
        auto resize = [this, parent] { setSize(parent->size()); };
        connect(parent, &QQuickItem::widthChanged, this, resize);
        connect(parent, &QQuickItem::heightChanged, this, resize);
        resize();
    }

    void setSource(const QVariantMap &page)
    {
        const auto next = page.value("surface").toByteArray();
        if (name == next) return;
        name.clear();
        sampled = {};
        source.reset();
        refused = false;
        if (!next.isEmpty()) {
            auto mapping = std::make_shared<ReadyWebBitmap>();
            if (mapping->openMapping(next, page.value("width").toInt(), page.value("height").toInt())) {
                source = std::move(mapping);
                name = next;
            }
        }
        update();
    }

    ReadyWebPicture picture() const { return isVisible() && !refused ? sampled : ReadyWebPicture{}; }
    ReadyWebPicture pendingPicture() const
    {
        ReadyWebPicture next;
        if (!sampled || !source || refused || !isVisible() || source->image(next.stream, next.serial) != 1) return {};
        return next.follows(sampled) ? next : ReadyWebPicture{};
    }

    bool refresh(const QByteArray &surface)
    {
        if (!source || surface != name || !isVisible()) return false;
        update();
        return true;
    }

protected:
    QSGNode *updatePaintNode(QSGNode *previous, UpdatePaintNodeData *) override
    {
        sampled = {};
        auto *node = static_cast<PageNode *>(previous);
        auto *graphics = window() ? window()->rhi() : nullptr;
        if (node && (node->texture->source != source || !node->texture->uses(graphics))) {
            delete node;
            node = nullptr;
        }
        if (!source || !graphics) return nullptr;
        if (!node)
            node = new PageNode(std::make_unique<Texture>(renderer, graphics, source, transparent));
        const bool before = refused;
        bool visible = node->texture->update(refused);
        if (visible && !node->present(boundingRect(), shaders, renderer.hdrOutput())) {
            refused = true;
            visible = false;
        }
        if (refused && !before && unreadable) unreadable(name);
        if (!visible) {
            delete node;
            return nullptr;
        }
        sampled = node->texture->picture();
        return node;
    }
};

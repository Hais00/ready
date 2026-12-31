// SPDX-License-Identifier: GPL-3.0-only
#include "ReadyLibraryRenderer.h"

#import <Metal/Metal.h>
#include <QtCore/QFile>
#include <QtQuick/QQuickGraphicsDevice>
#include <cstring>
#include <utility>

namespace {

class AppleRenderer final : public ReadyLibraryRenderer {
    id<MTLDevice> device = nil;
    id<MTLCommandQueue> queue = nil;
    std::unique_ptr<ReadyLibraryTarget> target;
    QRhiReadbackResult result;
    QSize size;
    bool bottomUp = false;
    id<MTLTexture> game = nil; // test only
    bool composing = false, taken = false;
    const ReadyLibraryPixelsReady publish;

public:
    explicit AppleRenderer(ReadyLibraryPixelsReady ready) : publish(std::move(ready)) {}
    ~AppleRenderer() override
    {
#if !__has_feature(objc_arc)
        [game release];
        [queue release];
        [device release];
#endif
    }

    QSGRendererInterface::GraphicsApi api() const override { return QSGRendererInterface::Metal; }

    void attach(QQuickWindow &window) override
    {
        device = MTLCreateSystemDefaultDevice();
        if (!device || ![device supportsFamily:MTLGPUFamilyApple1])
            throw std::runtime_error("Ready library requires the built-in Apple GPU");
        queue = [device newCommandQueue];
        if (!queue) throw std::runtime_error("create Apple Metal command queue");
        window.setGraphicsDevice(QQuickGraphicsDevice::fromDeviceAndCommandQueue((MTLDevice *)device, (MTLCommandQueue *)queue));
    }

    void resize(QRhi *rhi, QSize pixels) override
    {
        target = std::make_unique<ReadyLibraryTarget>(rhi, pixels, true);
        size = pixels;
        bottomUp = rhi->isYUpInFramebuffer();
    }

    QRhiTextureRenderTarget *begin() override { return target->target.get(); }

    void record(QRhi *rhi, QRhiCommandBuffer &commands) override
    {
        result = {};
        auto *batch = rhi->nextResourceUpdateBatch();
        batch->readBackTexture(QRhiReadbackDescription(target->color.get()), &result);
        commands.resourceUpdate(batch); // delivered when the offscreen frame ends
    }

    void present(uint64_t revision) override
    {
        const qsizetype stride = qsizetype(size.width()) * 4;
        if (result.pixelSize != size || result.format != QRhiTexture::BGRA8 || result.data.size() != stride * size.height())
            throw std::runtime_error("incomplete Ready library Metal readback");
        if (bottomUp) {
            QByteArray corrected(result.data.size(), Qt::Uninitialized);
            for (int y = 0; y < size.height(); ++y)
                std::memcpy(corrected.data() + y * stride, result.data.constData() + (size.height() - y - 1) * stride, size_t(stride));
            result.data = std::move(corrected);
        }
        publish(result.data, size, revision);
        result.data.clear();
    }

    void release() override { target.reset(); }

    // The menu over a picture from a file, to compare with the other renderer.
    bool canCompose() const override { return qEnvironmentVariableIsSet("READY_LIBRARY_TEST_GAME"); }
    void compose(bool on) override { composing = on; taken = false; }
    bool fresh() const override { return composing && !taken; }
    bool available() const override { return composing; }
    bool composed() const override { return composing && taken; }
    std::optional<ReadyLibraryPicture> take() override
    {
        if (!composing) return std::nullopt;
        taken = true;
        if (!game) {
            QFile file(qEnvironmentVariable("READY_LIBRARY_TEST_GAME"));
            if (!file.open(QIODevice::ReadOnly) || file.size() != qint64(size.width()) * size.height() * 4) return std::nullopt;
            const auto pixels = file.readAll();
            auto *form = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                width:NSUInteger(size.width()) height:NSUInteger(size.height()) mipmapped:NO];
            form.usage = MTLTextureUsageShaderRead;
            game = [device newTextureWithDescriptor:form];
            [game replaceRegion:MTLRegionMake2D(0, 0, form.width, form.height) mipmapLevel:0 withBytes:pixels.constData() bytesPerRow:form.width * 4];
        }
        return ReadyLibraryPicture{quint64((__bridge void *)game), 0, size};
    }
};

} // namespace

std::unique_ptr<ReadyLibraryRenderer> readyAppleRenderer(ReadyLibraryPixelsReady ready)
{
    return std::make_unique<AppleRenderer>(std::move(ready));
}

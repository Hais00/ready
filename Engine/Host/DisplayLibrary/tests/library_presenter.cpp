// SPDX-License-Identifier: GPL-3.0-only
// Test the owner's Qt Quick surface on an offscreen CPU Vulkan device.
#include "../ReadyLibraryPresenter.h"

#include <QtGui/QGuiApplication>
#include <QtGui/QVulkanInstance>
#include <QtQuick/QQuickRenderControl>
#include <QtQuick/QQuickRenderTarget>

#include <array>
#include <cmath>

int main(int argc, char **argv)
{
    QGuiApplication app(argc, argv);
    QQuickWindow::setGraphicsApi(QSGRendererInterface::Vulkan);
    QVulkanInstance instance;
    instance.setApiVersion(QVersionNumber(1, 2));
    if (instance.supportedExtensions().contains("VK_KHR_get_physical_device_properties2"))
        instance.setExtensions({"VK_KHR_get_physical_device_properties2"});
    if (!instance.create()) qFatal("Cannot initialize the offscreen Vulkan instance");
    QQuickRenderControl control;
    QQuickWindow window(&control);
    window.setVulkanInstance(&instance);
    window.setColor(Qt::blue);
    QSize size(192, 96);
    window.resize(size);
    if (!control.initialize()) qFatal("Cannot initialize the offscreen QRhi");

    auto *rhi = control.rhi();
    if (rhi->driverInfo().deviceType != QRhiDriverInfo::CpuDevice)
        qFatal("The test requires a CPU Vulkan implementation");

    auto library = std::make_unique<ReadyLibraryPresenter>(window.contentItem());
    library->setSize(size);
    std::unique_ptr<QRhiTexture> texture;
    std::unique_ptr<QRhiRenderBuffer> depth;
    std::unique_ptr<QRhiRenderPassDescriptor> pass;
    std::unique_ptr<QRhiTextureRenderTarget> target;
    auto releaseTarget = [&] {
        window.setRenderTarget({});
        target.reset();
        pass.reset();
        depth.reset();
        texture.reset();
    };

    auto resizeTarget = [&](QSize next, qreal scale = 1) {
        releaseTarget();
        size = next;
        const QSize logicalSize(qCeil(size.width() / scale), qCeil(size.height() / scale));
        window.resize(logicalSize);
        library->setSize(logicalSize);
        texture.reset(rhi->newTexture(QRhiTexture::RGBA8, size, 1,
            QRhiTexture::RenderTarget | QRhiTexture::UsedAsTransferSource));
        depth.reset(rhi->newRenderBuffer(QRhiRenderBuffer::DepthStencil, size));
        if (!texture->create() || !depth->create()) qFatal("Cannot allocate the offscreen target");
        const QRhiTextureRenderTargetDescription desc(QRhiColorAttachment(texture.get()), depth.get());
        target.reset(rhi->newTextureRenderTarget(desc));
        pass.reset(target->newCompatibleRenderPassDescriptor());
        target->setRenderPassDescriptor(pass.get());
        if (!target->create()) qFatal("Cannot create the offscreen target");
        auto renderTarget = QQuickRenderTarget::fromRhiRenderTarget(target.get());
        renderTarget.setDevicePixelRatio(scale);
        window.setRenderTarget(renderTarget);
    };
    resizeTarget(size);

    auto render = [&] {
        control.polishItems();
        control.beginFrame();
        control.sync();
        control.render();
        QRhiReadbackResult result;
        auto *batch = rhi->nextResourceUpdateBatch();
        batch->readBackTexture(QRhiReadbackDescription(texture.get()), &result);
        control.commandBuffer()->resourceUpdate(batch);
        control.endFrame();
        if (result.pixelSize != size || result.data.size() != size.width() * size.height() * 4)
            qFatal("Incomplete readback");
        return result.data;
    };

    auto expect = [&](const QByteArray &frame, int x, int y, const std::array<int, 4> &rgba) {
        const auto *actual = reinterpret_cast<const uint8_t *>(frame.constData()) + (y * size.width() + x) * 4;
        for (size_t i = 0; i < rgba.size(); ++i) {
            if (std::abs(int(actual[i]) - rgba[i]) > 1)
                qFatal("Pixel (%d, %d) channel %zu: expected %d, received %u", x, y, i, rgba[i], actual[i]);
        }
    };

    // Four padding bytes separate two rows. The second row is premultiplied green.
    std::array<uint8_t, 20> bytes = {0, 0, 255, 255, 0, 0, 255, 255, 13, 14, 15, 16,
                                     0, 128, 0, 128, 0, 128, 0, 128};
    ReadyLibraryPixels frame{bytes.data(), bytes.size(), 2, 2, 12, 4};
    if (!library->updateFrame(frame)) qFatal("Initial frame was rejected");
    bytes.fill(0);
    if (library->updateFrame(frame)) qFatal("Duplicate frame was accepted");
    frame.sequence = 3;
    if (library->updateFrame(frame)) qFatal("Stale frame was accepted");
    frame.sequence = 5;
    --frame.size;
    if (library->updateFrame(frame)) qFatal("Truncated frame was accepted");

    auto rendered = render();
    expect(rendered, 0, 0, {255, 0, 0, 255});
    expect(rendered, 0, size.height() - 1, {0, 128, 127, 255});

    bytes.fill(255);
    ++frame.size;
    if (!library->updateFrame(frame)) qFatal("Same-size frame was rejected");
    expect(render(), 0, 0, {255, 255, 255, 255});
    expect(render(), 0, 0, {255, 255, 255, 255});

    library->setOpacity(0.5);
    expect(render(), 0, 0, {128, 128, 255, 255});
    library->setVisible(false);
    expect(render(), 0, 0, {0, 0, 255, 255});
    library->setVisible(true);
    library->setOpacity(1);

    library->clearFrame();
    if (library->hasFrame()) qFatal("Cleared surface still reports an image");
    expect(render(), 0, 0, {0, 0, 255, 255});
    const std::array<uint8_t, 4> yellow = {0, 255, 255, 255};
    frame = {yellow.data(), yellow.size(), 1, 1, 4, 1};
    if (!library->updateFrame(frame)) qFatal("First frame of the replacement client was rejected");
    expect(render(), size.width() - 1, size.height() - 1, {255, 255, 0, 255});

    const size_t stride = size_t(size.width()) * 4;
    QByteArray canvas(qsizetype(stride * size.height()), char(255));
    frame = {canvas.data(), size_t(canvas.size()), uint32_t(size.width()), uint32_t(size.height()), stride, 2};
    if (!library->updateFrame(frame)) qFatal("Resized surface was rejected");
    expect(render(), 150, 70, {255, 255, 255, 255});

    // Change two separated tiles before the next scene sync. Both must reach
    // the reused texture, and the pixels outside the damage must remain intact.
    auto colorPixel = [&](int x, int y, const std::array<uint8_t, 4> &bgra) {
        std::memcpy(canvas.data() + size_t(y) * stride + size_t(x) * 4, bgra.data(), bgra.size());
        ++frame.sequence;
        if (!library->updateFrame(frame)) qFatal("Updated region was rejected");
    };
    colorPixel(5, 6, {0, 0, 255, 255});
    colorPixel(150, 70, {0, 255, 0, 255});
    rendered = render();
    expect(rendered, 5, 6, {255, 0, 0, 255});
    expect(rendered, 150, 70, {0, 255, 0, 255});
    expect(rendered, 110, 75, {255, 255, 255, 255});
    ++frame.sequence;
    if (library->updateFrame(frame)) qFatal("Identical surface reported damage");

    uint64_t sequence = frame.sequence;
    auto publish = [&](QByteArray &source, QSize resolution) {
        const ReadyLibraryPixels update{source.constData(), size_t(source.size()), uint32_t(resolution.width()),
            uint32_t(resolution.height()), size_t(resolution.width()) * 4, ++sequence};
        if (!library->updateFrame(update)) qFatal("Mode frame was rejected at %dx%d", resolution.width(), resolution.height());
    };
    auto verifyUploads = [&](ReadyLibraryPresenter::UploadStats before, uint64_t bytes, uint64_t full,
                             uint64_t partial, const char *name) {
        const auto after = library->uploadStats();
        if (after.bytes - before.bytes != bytes || after.full - before.full != full ||
            after.partial - before.partial != partial)
            qFatal("%s: sent %llu bytes (%llu full, %llu partial)", name,
                   after.bytes - before.bytes, after.full - before.full, after.partial - before.partial);
        qInfo("%s: %llu payload bytes (%llu full, %llu partial)", name, bytes, full, partial);
    };
    constexpr uint64_t tileBytes = 64 * 32 * 4;
    for (QSize mode : {QSize(1280, 720), QSize(1920, 1080)}) {
        resizeTarget(mode);
        QByteArray source(qsizetype(mode.width()) * mode.height() * 4, char(255));
        const QByteArray label = QByteArray::number(mode.width()) + "x" + QByteArray::number(mode.height());
        auto before = library->uploadStats();
        publish(source, mode);
        expect(render(), 63, 31, {255, 255, 255, 255});
        verifyUploads(before, uint64_t(source.size()), 1, 0, label.constData());
        before = library->uploadStats();
        source[0] = 0;
        publish(source, mode);
        expect(render(), 0, 0, {255, 255, 0, 255});
        verifyUploads(before, tileBytes, 0, 1, label.constData());
        before = library->uploadStats();
        expect(render(), 0, 0, {255, 255, 0, 255});
        verifyUploads(before, 0, 0, 0, label.constData());
    }

    const QSize shortMode(1680, 1052);
    const QSize tallMode(1680, 1053);
    QByteArray shortFrame(qsizetype(shortMode.width()) * shortMode.height() * 4, char(255));
    QByteArray tallFrame(qsizetype(tallMode.width()) * tallMode.height() * 4, char(255));
    auto colorCorner = [](QByteArray &image, int width, int channel) {
        for (int y = 0; y < 4; ++y)
            for (int x = 0; x < 4; ++x)
                image[image.size() - (y * width + x + 1) * 4 + channel] = 0;
    };
    colorCorner(shortFrame, shortMode.width(), 1);
    colorCorner(tallFrame, tallMode.width(), 2);
    auto before = library->uploadStats();
    resizeTarget(shortMode, 1.25);
    publish(shortFrame, shortMode);
    expect(render(), size.width() - 1, size.height() - 1, {255, 0, 255, 255});
    resizeTarget(tallMode, 1.25);
    publish(tallFrame, tallMode);
    expect(render(), size.width() - 1, size.height() - 1, {0, 255, 255, 255});
    verifyUploads(before, uint64_t(shortFrame.size() + tallFrame.size()), 2, 0, "adjacent heights, first use");

    before = library->uploadStats();
    for (int i = 0; i < 4; ++i) {
        const bool tall = i % 2;
        resizeTarget(tall ? tallMode : shortMode, 1.25);
        publish(tall ? tallFrame : shortFrame, size);
        expect(render(), size.width() - 1, size.height() - 1,
               tall ? std::array<int, 4>{0, 255, 255, 255} : std::array<int, 4>{255, 0, 255, 255});
    }
    verifyUploads(before, 0, 0, 0, "adjacent heights, four cached switches");

    before = library->uploadStats();
    shortFrame[0] = 0;
    resizeTarget(shortMode, 1.25);
    publish(shortFrame, shortMode);
    expect(render(), 0, 0, {255, 255, 0, 255});
    expect(render(), size.width() - 1, size.height() - 1, {255, 0, 255, 255});
    verifyUploads(before, tileBytes, 0, 1, "adjacent heights, changed tile");

    before = library->uploadStats();
    library->setVisible(false);
    shortFrame[0] = char(255);
    shortFrame[1] = 0;
    publish(shortFrame, shortMode);
    expect(render(), 0, 0, {0, 0, 255, 255});
    verifyUploads(before, 0, 0, 0, "hidden plane");
    library->setVisible(true);
    expect(render(), 0, 0, {255, 0, 255, 255});
    verifyUploads(before, tileBytes, 0, 1, "revealed plane");

    releaseTarget();
    library.reset();
    control.invalidate();
    qInfo("Library surface passed offscreen CPU Vulkan composition");
}

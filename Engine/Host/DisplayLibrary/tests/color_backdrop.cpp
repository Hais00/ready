// SPDX-License-Identifier: GPL-3.0-only
#include <QtCore/QFileInfo>
#include <QtCore/QFile>
#include <QtCore/QUrl>
#include <QtCore/QVariantList>
#include <QtGui/QGuiApplication>
#include <QtGui/QVulkanInstance>
#include <QtQml/QQmlComponent>
#include <QtQml/QQmlEngine>
#include <QtQuick/QQuickItem>
#include <QtQuick/QQuickRenderControl>
#include <QtQuick/QQuickRenderTarget>
#include <QtQuick/QQuickWindow>
#include <rhi/qrhi.h>
#include <memory>

int main(int argc, char **argv)
{
    QGuiApplication app(argc, argv);
    if (argc != 5 && argc != 6) qFatal("QML, QSB, phase, RGBA path and an optional mood required");
    QQuickWindow::setGraphicsApi(QSGRendererInterface::Vulkan);
    QVulkanInstance instance;
    instance.setApiVersion(QVersionNumber(1, 2));
    if (instance.supportedExtensions().contains("VK_KHR_get_physical_device_properties2"))
        instance.setExtensions({"VK_KHR_get_physical_device_properties2"});
    if (!instance.create()) qFatal("Cannot create the Vulkan instance");
    QQuickRenderControl control;
    QQuickWindow window(&control);
    window.setVulkanInstance(&instance);
    QQmlEngine engine;
    QQmlComponent component(&engine, QUrl::fromLocalFile(QFileInfo(argv[1]).absoluteFilePath()));
    std::unique_ptr<QQuickItem> root(qobject_cast<QQuickItem *>(component.create()));
    if (!root) qFatal("%s", qPrintable(component.errorString()));
    root->setParentItem(window.contentItem());
    const QSize size(960, 540);
    window.resize(size);
    root->setSize(size);
    root->setProperty("shader", QUrl::fromLocalFile(QFileInfo(argv[2]).absoluteFilePath()));
    root->setProperty("phase", QString::fromUtf8(argv[3]).toDouble());
    if (argc == 6) {
        QVariantList mood;
        for (const auto &part : QString::fromUtf8(argv[5]).split(u',')) mood << part.toDouble();
        root->setProperty("reduceMotion", true); // no easing: exactly these values
        root->setProperty("mood", mood);
    }
    if (!control.initialize()) qFatal("Cannot initialize the offscreen scene");
    QRhi *rhi = control.rhi();
    std::unique_ptr<QRhiTexture> texture(rhi->newTexture(QRhiTexture::RGBA8, size, 1,
        QRhiTexture::RenderTarget | QRhiTexture::UsedAsTransferSource));
    std::unique_ptr<QRhiRenderBuffer> depth(rhi->newRenderBuffer(QRhiRenderBuffer::DepthStencil, size));
    if (!texture->create() || !depth->create()) qFatal("Cannot create the render buffers");
    const QRhiTextureRenderTargetDescription desc(QRhiColorAttachment(texture.get()), depth.get());
    std::unique_ptr<QRhiTextureRenderTarget> target(rhi->newTextureRenderTarget(desc));
    std::unique_ptr<QRhiRenderPassDescriptor> pass(target->newCompatibleRenderPassDescriptor());
    target->setRenderPassDescriptor(pass.get());
    if (!target->create()) qFatal("Cannot create the offscreen target");
    window.setRenderTarget(QQuickRenderTarget::fromRhiRenderTarget(target.get()));
    QRhiReadbackResult result;
    for (int i = 0; i < 3; ++i) {
        QCoreApplication::processEvents();
        control.polishItems();
        control.beginFrame();
        control.sync();
        control.render();
        auto *batch = rhi->nextResourceUpdateBatch();
        if (i == 2) batch->readBackTexture(QRhiReadbackDescription(texture.get()), &result);
        control.commandBuffer()->resourceUpdate(batch);
        control.endFrame();
    }
    if (result.pixelSize != size || result.data.size() != size.width() * size.height() * 4)
        qFatal("Incomplete readback");
    QFile pixels(QString::fromUtf8(argv[4]));
    if (!pixels.open(QIODevice::WriteOnly) || pixels.write(result.data) != result.data.size())
        qFatal("Cannot write the Vulkan readback");
    qInfo("Backdrop rendered on %s", rhi->backendName());
    window.setRenderTarget({});
    target.reset();
    texture.reset();
    depth.reset();
    pass.reset();
    control.invalidate();
}

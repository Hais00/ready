// SPDX-License-Identifier: GPL-3.0-only
// Exercise the real card shaders without a swapchain, game or external display.
#include <QtCore/QFileInfo>
#include <QtCore/QTemporaryDir>
#include <QtCore/QThread>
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

static QQuickItem *findItem(QQuickItem *parent, const QString &name)
{
    if (parent->objectName() == name) return parent;
    for (QQuickItem *child : parent->childItems())
        if (auto *match = findItem(child, name)) return match;
    return nullptr;
}

int main(int argc, char **argv)
{
    QGuiApplication app(argc, argv);
    if (argc != 2) qFatal("Pass the path to ReadyLibrary.qml");
    QTemporaryDir directory;
    QImage cover(400, 600, QImage::Format_RGBA8888);
    cover.fill(QColor("#ff4f30"));
    const QString file = directory.filePath("cover.png");
    if (!directory.isValid() || !cover.save(file)) qFatal("Cannot write test artwork");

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
    const QSize size(900, 860);
    window.resize(size);
    root->setSize(size);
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

    auto frame = [&] {
        QCoreApplication::processEvents();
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
        return QImage(reinterpret_cast<const uchar *>(result.data.constData()),
                      size.width(), size.height(), QImage::Format_RGBA8888).copy();
    };

    // Browse keeps its artwork as install state changes. Home then receives
    // the installed half of the same catalogue without changing image URLs.
    const QVariantMap art{{"source", QUrl::fromLocalFile(file).toString()}, {"width", 400}, {"height", 600}};
    for (int phase = 0; phase < 3; ++phase) {
        const bool browse = phase < 2;
        QVariantList cards;
        QVariantList entries;
        for (int i = 0; i < 4; ++i) {
            const auto id = QString::number(i);
            const bool installed = i % 2 == (phase != 0);
            cards.append(QVariantMap{{"id", id}, {"title", "Test"}, {"installed", installed}, {"artwork", art}});
            if (browse || installed)
                entries.append(QVariantMap{{"id", "game." + id}, {"title", "Test"}, {"gameIndex", i},
                                           {"installed", installed}, {"primary", installed ? "Play" : "Install"}});
        }
        root->setProperty("libraryModel", QVariantMap{{"page", "library"}, {"cards", cards}, {"libraryItems", entries},
                          {"libraryTab", browse ? "browse" : "home"}, {"hubIndex", 0}, {"reduceMotion", true}});
        auto tile = [&](int index) {
            return findItem(root.get(), QStringLiteral("readyHomeTile-%1").arg(index));
        };
        auto rectangle = [](QQuickItem *item) {
            return item->mapRectToScene(QRectF(0, 0, item->width(), item->height())).toRect();
        };
        QImage image;
        for (int retry = 0; retry < 100; ++retry) {
            image = frame();
            bool loaded = true;
            for (int i = 0; i < entries.size(); ++i)
                if (!tile(i) || image.pixelColor(rectangle(tile(i)).center()).red() < 225) loaded = false;
            if (loaded) break;
            QThread::msleep(10);
        }
        if (tile(int(entries.size()))) qFatal("Unexpected cover after switching sections");
        for (int i = 0; i < entries.size(); ++i) {
            if (!tile(i)) qFatal("Missing cover: %d", i);
            const auto bounds = rectangle(tile(i));
            const auto center = image.pixelColor(bounds.center());
            if (center.red() < 225 || center.blue() > 80) qFatal("Cover lost color: %d", i);
            for (const int x : {bounds.left() + 1, bounds.right() - 1}) {
                const auto corner = image.pixelColor(x, bounds.top() + 1);
                if (corner.red() > 110 && corner.red() - corner.green() > 75)
                    qFatal("Square cover corner %d: %s", i, qPrintable(corner.name()));
            }
        }
    }
    qInfo("Home and Browse covers passed on %s", rhi->backendName());
    window.setRenderTarget({});
    target.reset();
    control.invalidate();
}

// SPDX-License-Identifier: GPL-3.0-only
// Exercise the real HUD component in a small GPU texture. No display capture.
#include <QtCore/QFileInfo>
#include <QtGui/QGuiApplication>
#include <QtQml/QQmlComponent>
#include <QtQml/QQmlEngine>
#include <QtQuick/QQuickItem>
#include <QtQuick/QQuickRenderControl>
#include <QtQuick/QQuickRenderTarget>
#include <QtQuick/QQuickWindow>
#include <rhi/qrhi.h>
#include <cstdio>
#include <memory>

int main(int argc, char **argv)
{
    QGuiApplication app(argc, argv);
    if (argc != 2) qFatal("Pass the path to ReadyPerformanceOSD.qml");
#ifdef __APPLE__
    QQuickWindow::setGraphicsApi(QSGRendererInterface::Metal);
#endif
    QQuickRenderControl control;
    QQuickWindow window(&control);
    window.setColor(Qt::transparent);
    QQmlEngine engine;
    QQmlComponent component(&engine, QUrl::fromLocalFile(QFileInfo(argv[1]).absoluteFilePath()));
    std::unique_ptr<QQuickItem> root(qobject_cast<QQuickItem *>(component.create()));
    if (!root) qFatal("%s", qPrintable(component.errorString()));
    root->setParentItem(window.contentItem());
    const QSize size(190, 80);
    window.resize(size);
    root->setSize(size);
    if (!control.initialize()) qFatal("Cannot initialize the offscreen scene");
    QRhi *rhi = control.rhi();
    if (!rhi) qFatal("Missing Qt hardware interface");
    std::printf("Qt HUD backend=%s device=%s\n", rhi->backendName(), rhi->driverInfo().deviceName.constData());
    std::unique_ptr<QRhiTexture> texture(rhi->newTexture(QRhiTexture::BGRA8, size, 1,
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
                      size.width(), size.height(), QImage::Format_ARGB32_Premultiplied).copy();
    };


    root->setProperty("playing", true);
    const QVariantMap rect{{"x", 8}, {"y", 4}, {"width", 170}, {"height", 25}};
    const QVariantMap graphRect{{"x", 6}, {"y", 30}, {"width", 178}, {"height", 44}};
    const QVariantMap line{{"color", "#ffff3300"}, {"heights", QVariantList{0.25, 0.8, 0.25}},
                           {"positions", QVariantList{0., 0.5, 1.}}};
    const QVariantMap graph{{"rect",graphRect}, {"lineWidth", 2.0}, {"lines", QVariantList{line}}};
    QImage previous;
    for (QString value : {QStringLiteral("GAME 360"), QStringLiteral("GAME 123")}) {
        const QVariantMap label{{"title", value}, {"rect", rect}, {"fontSize", 16}, {"color", "#ff00ff00"}};
        const QVariantMap osd{{"top",true},{"left",true},{"width",size.width()},{"height",size.height()},
                              {"opacity",0.45},{"labels",QVariantList{label}},{"graph",graph}};
        root->setProperty("performance", QVariantMap{{"osd",osd}});
        const QImage image = frame();
        int letters = 0, lines = 0;
        for (int y = 0; y < image.height(); ++y)
            for (int x = 0; x < image.width(); ++x) {
                const QColor c = image.pixelColor(x,y);
                if (y < 30 && c.green() > 160 && c.red() < 60) ++letters;
                if (y >= 30 && c.red() > 160 && c.green() < 100) ++lines;
            }
        if (letters < 40 || lines < 80 || image.pixelColor(0,0).alpha() > 10 ||
            image.pixelColor(175, 18).alpha() < 100 || image.pixelColor(175, 18).alpha() > 130 ||
            (!previous.isNull() && image == previous))
            qFatal("HUD readback failed, label=%d graph=%d", letters, lines);
        previous = image;
    }
    // A dense preview fits both frame-time values into a narrow plot.
    // Verify the visible ink on the real Qt backend, including the area
    // left of the plot where an oversized right-aligned label would land.
    const QVariantMap smallRect{{"x",60},{"y",20},{"width",86},{"height",24}};
    const QVariantMap output{{"color","#ff38c6ff"},{"heights",QVariantList{.6,.2,.6}},
                             {"positions",QVariantList{0.,.5,1.}}};
    const QVariantMap small{{"rect",smallRect},{"lines",QVariantList{line,output}},
                            {"label",QStringLiteral("1 s · GAME 123,45 · OUT 123,45 ms")}};
    const QVariantMap compact{{"top",true},{"left",true},{"width",size.width()},{"height",size.height()},
                              {"opacity",.45},{"graph",small}};
    root->setProperty("performance", QVariantMap{{"osd",compact}});
    const auto caption = frame();
    int left = size.width(), right = -1;
    for (int y = 20; y < 31; ++y) {
        for (int x = 0; x < size.width(); ++x) {
            const auto ink = caption.pixelColor(x, y);
            if (ink.red() < 60 || ink.green() < 60 || ink.blue() < 60) continue;
            left = qMin(left, x);
            right = qMax(right, x);
        }
    }
    if (left < 60 || left >= 103 || right <= 103 || right >= 146)
        qFatal("Compact HUD legend outside the plot, left=%d right=%d", left, right);
    std::printf("Compact dual caption in [60,146) visible=[%d,%d]\n", left, right);
    root->setProperty("playing", false);
    if (frame().pixelColor(175, 18).alpha() != 0) qFatal("HUD did not clear");
    window.setRenderTarget({});
    control.invalidate();
    std::puts("Qt HUD: BGRA transparency, labels, graph, update and clear passed");
}

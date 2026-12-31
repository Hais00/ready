// SPDX-License-Identifier: GPL-3.0-only
// Test the real scene with an advancing clock and no physical display.
#include "ReadyLibraryClientScene.h"
#include "ReadyLibraryRenderer.h"
#include <QtCore/QEventLoop>
#include <QtCore/QFile>
#include <QtCore/QTemporaryDir>
#include <QtCore/QThread>
#include <QtCore/QTimer>
#include <QtGui/QGuiApplication>
#include <QtQuick/QQuickItem>
#include <cstdio>

int main(int argc, char **argv)
{
    if (argc != 2) return 2;
    qputenv("QT_QPA_PLATFORM", "offscreen");
    qunsetenv("READY_COLOR_BACKDROP_MOTION");
    qunsetenv("READY_COLOR_BACKDROP_PHASE");
    QGuiApplication app(argc, argv);
    QQuickWindow::setGraphicsApi(QSGRendererInterface::Metal);
    QTemporaryDir directory;
    QFile model(directory.filePath("model.json"));
    if (!directory.isValid() || !model.open(QIODevice::WriteOnly)) return 3;
    model.write(R"({"schema":1,"page":"library","libraryTab":"home","shownTime":"22:10","cards":[],"libraryItems":[]})");
    model.close();
    unsigned frames = 0, changes = 0;
    QByteArray previous;
    auto renderer = readyAppleRenderer([&](const QByteArray &image, QSize, uint64_t) {
        ++frames;
        if (previous != image) ++changes;
        previous = image;
    });
    ReadyLibraryClientScene scene(std::move(renderer), QString::fromUtf8(argv[1]), model.fileName(), {}, {}, {});
    scene.setViewport({640,480}, 1, 60000);
    // Keep asking the scene whether it has work, even while its client would
    // normally be suspended. A hidden background must not request frames.
    const auto sample = [&](int duration) {
        QEventLoop loop;
        QTimer display;
        QObject::connect(&display, &QTimer::timeout, &loop, [&] {
            if (scene.needsTick() && scene.canDraw()) scene.tick(1);
        });
        display.start(15);
        QTimer::singleShot(duration, &loop, &QEventLoop::quit);
        const auto start = frames;
        loop.exec();
        return frames - start;
    };
    sample(300);
    const auto visible = sample(390);
    // A page that takes long to change must not make the background jump.
    const auto phase = [] {
        for (auto *window : QGuiApplication::allWindows())
            if (auto *view = qobject_cast<QQuickWindow *>(window))
                for (auto *root : view->contentItem()->childItems())
                    if (auto *item = root->findChild<QQuickItem *>("readyColorBackdrop")) return item->property("phase").toDouble();
        return -1.0;
    };
    const auto before = phase();
    QThread::msleep(600);
    sample(60);
    const auto step = phase() - before;
    scene.setDrawing(false);
    sample(90);
    const auto suspended = sample(290);
    scene.setDrawing(true);
    const auto resumed = sample(350);
    scene.setGame(true);
    sample(125);
    const auto covered = sample(290);
    scene.setGame(false);
    const auto returned = sample(380);
    std::printf("clock visible=%u changes=%u suspended=%u resumed=%u covered=%u returned=%u stall=%.3f\n",
                visible, changes, suspended, resumed, covered, returned, step);
    return visible > 2 && changes > 6 && resumed > 2 && returned > 2 && !suspended && !covered && before > 0 && step > 0 && step < 0.25 ? 0 : 1;
}

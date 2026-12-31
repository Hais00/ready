// SPDX-License-Identifier: GPL-3.0-only
// Exercise the real library scene with a private synthetic model and no GPU.
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QSaveFile>
#include <QtCore/QTemporaryDir>
#include <QtCore/QThread>
#include <QtGui/QGuiApplication>
#include <QtGui/QKeyEvent>
#include <QtQml/QQmlComponent>
#include <QtQml/QQmlEngine>
#include <QtQuick/QQuickItem>
#include <QtQuick/QQuickRenderControl>
#include <QtQuick/QQuickRenderTarget>
#include <QtQuick/QQuickWindow>
#include <cstdio>
#include <memory>

namespace {

void require(bool condition, const char *description)
{
    if (!condition) qFatal("%s", description);
}

void setModel(QQuickItem &item, const QString &path, const QJsonObject &model)
{
    QSaveFile file(path);
    const auto json = QJsonDocument(model).toJson();
    require(file.open(QIODevice::WriteOnly) && file.write(json) == json.size() && file.commit(),
            "cannot write synthetic library model");
    QFile input(path);
    require(input.open(QIODevice::ReadOnly), "cannot open synthetic library model");
    item.setProperty("libraryModel", QJsonDocument::fromJson(input.readAll()).object().toVariantMap());
}

void key(QQuickWindow &window, int value)
{
    QKeyEvent press(QEvent::KeyPress, value, Qt::NoModifier);
    QKeyEvent release(QEvent::KeyRelease, value, Qt::NoModifier);
    QCoreApplication::sendEvent(&window, &press);
    QCoreApplication::sendEvent(&window, &release);
}

bool takeAction(QQuickItem &item, const QString &name, const QString &value)
{
    QVariant data;
    require(QMetaObject::invokeMethod(&item, "takeActions", Qt::DirectConnection,
                                     Q_RETURN_ARG(QVariant, data)), "missing library action method");
    for (const auto &entry : QJsonDocument::fromJson(data.toString().toUtf8()).array()) {
        const auto action = entry.toObject();
        if (action.value("name").toString() == name && action.value("value").toString() == value)
            return true;
    }
    return false;
}

QQuickItem *visualChild(QQuickItem &item, const QString &name)
{
    for (auto *child : item.childItems()) {
        if (child->objectName() == name) return child;
        if (auto *match = visualChild(*child, name)) return match;
    }
    return nullptr;
}

} // namespace

int main(int argc, char **argv)
{
    require(argc == 2, "pass the path to ReadyLibrary.qml");
    qputenv("QT_QPA_PLATFORM", "offscreen");
    qputenv("QML_DISABLE_DISK_CACHE", "1");
    QGuiApplication app(argc, argv);
    QQuickWindow::setSceneGraphBackend("software");
    QTemporaryDir directory;
    require(directory.isValid(), "cannot create private library fixture directory");

    const QSize size(1000, 680);
    QImage target(size, QImage::Format_ARGB32_Premultiplied);
    QQuickRenderControl control;
    QQuickWindow window(&control);
    window.resize(size);
    window.setColor(Qt::black);
    window.setRenderTarget(QQuickRenderTarget::fromPaintDevice(&target));
    QQmlEngine engine;
    QQmlComponent component(&engine, QUrl::fromLocalFile(QFileInfo(argv[1]).absoluteFilePath()));
    std::unique_ptr<QObject> object(component.create());
    auto *root = qobject_cast<QQuickItem *>(object.get());
    require(root, qPrintable(component.errorString()));
    root->setParentItem(window.contentItem());
    root->setSize(size);
    root->setProperty("inputActive", true);
    root->setProperty("inputKind", "Controller");
    root->forceActiveFocus();

    const auto cover = QStringLiteral("data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR4nGPgCDjwHwADlAIYh/r2lwAAAABJRU5ErkJggg==");
    QJsonObject model{{"schema", 1}, {"page", "library"}, {"libraryTab", "browse"}, {"hubIndex", 0}, {"reduceMotion", true},
        {"libraryItems", QJsonArray{
            QJsonObject{{"id", "game.first"}, {"gameIndex", 0}, {"title", "First"}, {"primary", "Play"}, {"installed", true}},
            QJsonObject{{"id", "game.second"}, {"gameIndex", 1}, {"title", "Second"}, {"primary", "Install"}, {"installed", false}}
        }}, {"libraryHero", QJsonObject{{"source", cover}, {"width", 1}, {"height", 1}}}, {"libraryHeroID", "game.first"},
        {"cards", QJsonArray{
        QJsonObject{{"id", "first"}, {"title", "First"}, {"installed", true}, {"macOS", false}, {"windows", true}},
        QJsonObject{{"id", "second"}, {"title", "Second"}, {"installed", false}, {"macOS", false}, {"windows", true}}
    }}};
    const auto path = directory.filePath("model.json");
    setModel(*root, path, model);
    QQuickItem *tile = nullptr;
    QQuickItem *home = nullptr;
    for (int attempt = 0; attempt < 150; ++attempt) {
        QCoreApplication::processEvents();
        control.polishItems();
        control.sync();
        control.render();
        tile = visualChild(*root, QStringLiteral("readyHomeTile-0"));
        home = visualChild(*root, QStringLiteral("readyHome"));
        if (tile && home && home->property("coversBackdrop").toBool()) break;
        QThread::msleep(5);
    }
    require(tile && tile->isVisible(), "real QML did not mount the first library tile");
    require(home && home->property("coversBackdrop").toBool(), "real QML did not load the hero artwork");
    key(window, Qt::Key_Right);
    require(takeAction(*root, "hub-select", "game.second"), "controller key did not select the next library card");
    key(window, Qt::Key_Return);
    require(takeAction(*root, "hub-primary", "game.second"), "controller key did not open the selected library card");

    model["modalPage"] = QJsonObject{{"width", 1000}, {"height", 680}, {"elements", QJsonArray{}}};
    setModel(*root, path, model);
    key(window, Qt::Key_Escape);
    require(takeAction(*root, "close-modal", ""), "cancel key did not close the projected modal");
    window.setRenderTarget({});
    std::puts("Passed offscreen library artwork, controller navigation, card activation and modal actions");
}

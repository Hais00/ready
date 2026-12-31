// SPDX-License-Identifier: GPL-3.0-only
#include "../ReadyWheel.h"
#include <QtCore/QFileInfo>
#include <QtGui/QGuiApplication>
#include <QtQuick/QQuickItem>
#include <QtQuick/QQuickView>
#include <QtTest/QTest>
#include <cassert>
#include <cstdio>

int main(int argc, char **argv)
{
    QGuiApplication app(argc, argv);
    assert(argc == 2);
    QQuickView view;
    view.setResizeMode(QQuickView::SizeRootObjectToView);
    view.resize(1920, 1080);
    view.setSource(QUrl::fromLocalFile(QFileInfo(argv[1]).absoluteFilePath()));
    auto *root = view.rootObject();
    assert(root);
    QVariantList cards;
    for (int i = 0; i < 80; ++i)
        cards.append(QVariantMap{{"id", QString::number(i)}, {"title", "Test"}, {"installed", true},
                                 {"macOS", false}, {"windows", true}, {"placeholder", "#333333"}});
    QVariantMap model{{"cards", cards}, {"icons", QVariantMap{}}, {"page", "library"}};
    root->setProperty("libraryModel", model);
    view.show();
    QTest::qWait(100);
    QQuickItem *grid = nullptr;
    for (auto *item : root->childItems())
        if (item->isVisible() && item->property("contentHeight").toDouble() > view.height()) grid = item;
    assert(grid);
    auto top = [&]{ return grid->property("contentY").toDouble(); };
    ReadyWheel wheel;
    auto send = [&](const QByteArray &line) {
        return wheel.deliver(view, {800, 510}, Qt::NoButton, line.split(' '));
    };
    assert(top() == 0);
    assert(!send("wheel 0 bad step 1"));
    assert(!send("wheel 0 nan"));
    assert(send("wheel 0 -24 step 10.1"));
    QTest::qWait(400);
    assert(top() > 0);
    assert(send("wheel 0 24"));
    QTest::qWait(400);
    assert(top() == 0);
    send("wheel 0 0 begin 11");
    send("wheel 0 -20 update 11.02");
    send("wheel 0 -20 update 11.03");
    send("wheel 0 -10 momentum 11.04");
    send("wheel 0 0 end 11.05");
    QTest::qWait(150);
    assert(top() > 0 && !grid->property("dragging").toBool());
    const auto offset = top();
    model["controls"] = QVariantMap{{"token", "test"}, {"width", 404}, {"height", 350}};
    root->setProperty("libraryModel", model);
    QTest::qWait(60);
    send("wheel 0 -24 step 12");
    QTest::qWait(400);
    assert(top() == offset);
    model.remove("controls");
    model["modalPage"] = QVariantMap{{"version", "test"}, {"width", 1920}, {"height", 1080},
                                     {"elements", QVariantList{}}};
    root->setProperty("libraryModel", model);
    QTest::qWait(60);
    send("wheel 0 -24 step 13");
    QTest::qWait(400);
    assert(top() == offset);
    std::puts("Passed wheel direction, legacy input, gesture, momentum and popup isolation");
}

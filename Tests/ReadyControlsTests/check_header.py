# SPDX-License-Identifier: GPL-3.0-only
"""Run with PySide6 Essentials 6.7.3. No display or network needed."""
import json
import os
from pathlib import Path

os.environ["QT_QPA_PLATFORM"] = "offscreen"
os.environ["QT_QUICK_BACKEND"] = "software"

from PySide6.QtCore import QUrl, Qt, QPoint
from PySide6.QtQuick import QQuickItem, QQuickView
from PySide6.QtGui import QGuiApplication
from PySide6.QtTest import QTest


def check():
    app = QGuiApplication([])
    view = QQuickView()
    view.setResizeMode(QQuickView.SizeRootObjectToView)
    view.resize(900, 620)
    source = Path(__file__).resolve().parents[2] / "Engine/Host/DisplayLibrary/ReadyLibrary.qml"
    view.setSource(QUrl.fromLocalFile(str(source)))
    root = view.rootObject()
    assert root, view.errors()
    view.show()
    QTest.qWait(120)
    root.takeActions()
    # The current page stays lit independently of transient hover.
    def dock_pixel(y):
        QTest.qWait(35)
        return view.grabWindow().pixelColor(20, y).red()

    QTest.mouseMove(view, QPoint(400, 50))
    idle = dock_pixel(469)
    assert dock_pixel(43) > idle
    QTest.mouseMove(view, QPoint(36, 469))
    assert dock_pixel(469) > idle and dock_pixel(43) > idle
    QTest.mouseMove(view, QPoint(400, 50))
    assert dock_pixel(469) == idle and dock_pixel(43) > idle
    for target, y in (("nav.friends", 411), ("nav.downloads", 469),
                      ("nav.settings", 585), ("nav.import", 527)):
        root.setProperty("libraryModel", {"cards": [], "icons": {}, "activeDockID": target})
        assert dock_pixel(y) > idle and dock_pixel(43) == idle
    root.setProperty("libraryModel", {"cards": [], "icons": {}})
    root.takeActions()
    for x, y, action in [(699, 40, "audio-controls"), (735, 40, "bluetooth-controls"),
                         (771, 40, "wifi-controls"), (36, 411, "social")]:
        QTest.mouseClick(view, Qt.LeftButton, Qt.NoModifier, QPoint(x, y))
        assert json.loads(root.takeActions())[0]["name"] == action

    badge = root.findChild(QQuickItem, "readySocialBadge")
    assert badge and not badge.isVisible()
    for count, label in [(1, "1"), (42, "42"), (100, "99+")]:
        root.setProperty("libraryModel", {"cards": [], "icons": {}, "unread": count})
        QTest.qWait(20)
        assert badge.isVisible() and badge.childItems()[0].property("text") == label
        assert badge.x() + badge.width() / 2 == 41
    root.takeActions()
    cards = [dict(id=str(n), title="Test", installed=True, macOS=False, windows=True)
             for n in range(3)]
    root.setProperty("libraryModel", {"cards": cards, "icons": {}, "selected": 0})
    QTest.qWait(50)
    def card_shade(index):
        QTest.qWait(30)
        point = QPoint(int(root.cardX(index)) + 30, int(root.cardY(index)) + 40)
        return view.grabWindow().pixelColor(point).red()

    assert root.property("highlightedIndex") == -1
    idle_card = card_shade(0)
    QTest.keyClick(view, Qt.Key_Right)
    assert root.property("highlightedIndex") == 1
    QTest.mouseMove(view, QPoint(160, 190))
    assert root.property("highlightedIndex") == -1 and root.property("selected") == 1
    assert card_shade(0) > idle_card and card_shade(1) == idle_card
    QTest.mouseMove(view, QPoint(360, 190))
    assert card_shade(0) == idle_card and card_shade(1) > idle_card
    QTest.mouseMove(view, QPoint(400, 50))
    assert card_shade(1) == idle_card
    QTest.mouseMove(view, QPoint(160, 190))
    root.setProperty("inputKind", "Controller")
    QTest.keyClick(view, Qt.Key_Left)
    assert root.property("highlightedIndex") == 0
    assert card_shade(0) == idle_card
    root.setProperty("pointerX", 155.0)
    assert root.property("highlightedIndex") == -1
    QTest.keyClick(view, Qt.Key_Tab)
    assert root.property("keyboardFocus") == "nav.library"
    assert root.property("highlightedIndex") == -1
    QTest.mouseClick(view, Qt.LeftButton, Qt.NoModifier, QPoint(400, 50))
    assert not root.property("keyboardFocus")
    root.takeActions()
    root.setProperty("inputKind", "Controller")
    QTest.keyClick(view, Qt.Key_Up)
    QTest.keyClick(view, Qt.Key_Right)
    QTest.keyClick(view, Qt.Key_Right)  # No third header target.
    QTest.keyClick(view, Qt.Key_Return)
    assert json.loads(root.takeActions())[0]["name"] == "wifi-controls"
    root.setProperty("inputKind", "Tastiera")
    model = {"cards": [], "icons": {}, "controls": {"token": "test", "width": 404,
             "height": 356, "right": 410, "top": 60, "source": ""}}
    root.setProperty("libraryModel", model)
    QTest.qWait(20)
    root.takeActions()
    for width in (900, 1920):
        view.resize(width, 620)
        QTest.qWait(30)
        root.takeActions()
        QTest.mouseClick(view, Qt.LeftButton, Qt.NoModifier, QPoint(width - 175, 175))
        events = json.loads(root.takeActions())
        assert all(e["name"] == "control-pointer" for e in events)
        assert events[-1]["value"] == "test,up,235,115", events
    view.resize(900, 620)
    field = dict(role="password", id=0, x=100, y=100, width=380, height=36, enabled=True,
                 context="x", text="", title="", color="white", fontSize=14, stroke="black",
                 fill="black", alignment="left", radius=0, compact=False, placeholder="pw",
                 options=[], value=0)
    model = {"cards": [], "icons": {}, "modalPage": {"version": "a", "width": 900, "height": 620,
                                                     "elements": [field]}}
    root.setProperty("libraryModel", model)
    QTest.qWait(50)
    root.takeActions()
    QTest.mouseClick(view, Qt.LeftButton, Qt.NoModifier, QPoint(154, 118))

    def edit(key, expected):
        QTest.keyClick(view, key)
        event = json.loads(root.takeActions())[0]
        assert event["name"] == "modal-input"
        assert json.loads(event["value"])["text"] == expected
        assert field["text"] == ""

    edit(Qt.Key_A, "a")
    model["header"] = "Updated"
    root.setProperty("libraryModel", model)
    edit(Qt.Key_B, "ab")
    field["context"] = "y"
    root.setProperty("libraryModel", model)
    edit(Qt.Key_C, "c")
    view.close()
    print("Qt header, controller and password isolation passed")


if __name__ == "__main__":
    check()

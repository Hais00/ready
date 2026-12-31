// SPDX-License-Identifier: GPL-3.0-only
// QT_QPA_PLATFORM=offscreen QT_QUICK_BACKEND=software qmltestrunner -input tests/tst_controller.qml
import QtQuick
import QtTest
import ".."

Item {
    width: 1000
    height: 400
    ReadyLibrary { id: library; anchors.fill: parent }
    TestCase {
        name: "ControllerWidget"
        when: windowShown

        function element(id, role, y, height, more) {
            return Object.assign({id: id, role: role, x: 0, y: y, width: 1000, height: height, title: "", fill: "#00000000",
                stroke: "#00000000", color: "#ffffff", radius: 0, borderWidth: 0, fontSize: 12, enabled: true, value: 0,
                options: [], rows: [], context: ""}, more)
        }
        function model(version, reveal) {
            const rect = (x, y, width, height) => ({x: x, y: y, width: width, height: height})
            return {page: "session", activeGame: "one", cards: [], icons: {}, running: [], nativePage: {
                version: version, width: 1000, height: 1200, background: "#000000", reveal: reveal, elements: [
                    element(0, "controller", 100, 200, {controller: {
                        sticks: [{title: "L", rect: rect(0, 0, 120, 160), centerX: 60, centerY: 76, radius: 52,
                                  deadzone: 0, outer: 0, zone: "", bit: 6}],
                        triggers: [{title: "LT", name: rect(300, 0, 200, 16), bar: rect(300, 18, 200, 12)}],
                        buttons: [{title: "A", bit: 0, rect: rect(300, 50, 100, 24)}]}}),
                    element(1, "controllerMaps", 600, 260, {controller: {
                        maps: [{title: "L", name: rect(100, 0, 220, 18), rect: rect(100, 20, 220, 220)}]}}),
                    element(2, "label", 870, 20, {title: "old", context: "controllerProgress"}),
                    element(3, "button", 900, 32, {title: "Go"})]}}
        }
        // What the game receives is white on the dark page, without a colour.
        function lit(x, y) {
            const image = grabImage(library)
            const red = image.red(x, y), green = image.green(x, y), blue = image.blue(x, y)
            verify(Math.max(red, green, blue) - Math.min(red, green, blue) < 12, "neutral at " + x + "," + y)
            return green > 170
        }

        function test_live() {
            library.libraryModel = model("a")
            library.liveController = {sticks: [[0, 0, 0, 0]], triggers: [0], buttons: 0}
            verify(!lit(110, 176), "stick at rest")
            verify(!lit(305, 155), "button released")
            verify(!lit(310, 124), "trigger released")
            library.liveController = {sticks: [[0.9, 0, 0.5, 0]], triggers: [0.5], buttons: 1}
            verify(lit(107, 176), "stick to the right")
            verify(lit(305, 155), "button pressed")
            verify(lit(310, 124), "trigger half way")
            verify(!lit(480, 124))
        }

        function test_sessionColumns() {
            const options = [{title: "Uno", enabled: true}, {title: "Due", enabled: true}]
            const rows = [{title: "Giro perfetto", kind: "achievement", tint: "#808080", detail: "Sbloccato", badge: ""}]
            const controls = [
                element(0, "button", 104, 46, {x: 40, width: 190, context: "game.session.close"}),
                element(1, "button", 186, 30, {x: 840, width: 100, context: "game.session.controller.edit"}),
                element(2, "menu", 228, 38, {x: 650, width: 290, context: "game.session.controller.profile", options: options}),
                element(3, "button", 312, 30, {x: 840, width: 100, context: "game.session.sensors.details"}),
                element(4, "list", 246, 122, {x: 40, width: 540, rows: rows})]
            library.libraryModel = {page: "session", activeGame: "game", cards: [], icons: {}, running: [],
                nativePage: {version: "card", width: 1000, height: 525, elements: controls}}
            library.outbound = []
            library.forceActiveFocus()
            const page = findChild(library, "readySettingsProjection")
            page.selected = 0
            keyClick(Qt.Key_Down)
            compare(page.selected, 4)
            keyClick(Qt.Key_Right)
            compare(page.selected, 2)
            keyClick(Qt.Key_Return)
            compare(page.menuID, 2)
            keyClick(Qt.Key_Down)
            keyClick(Qt.Key_Return)
            compare(page.menuID, -1)
            tryVerify(() => library.outbound.some(op => op.name === "page-input" && JSON.parse(op.value).value === 1))
            keyClick(Qt.Key_Down)
            compare(page.selected, 1)
            keyClick(Qt.Key_Down)
            compare(page.selected, 3)
            keyClick(Qt.Key_Left)
            compare(page.selected, 4)
            keyClick(Qt.Key_Up)
            compare(page.selected, 0)
        }

        function test_calibration() {
            library.libraryModel = model("b")
            library.liveControllerMaps = {sticks: [{radii: Array(360).fill(100), point: [0, 0]}], progress: "now"}
            library.libraryModel = model("b", {y: 590, height: 350, version: 1, select: 3})
            const scroll = findChild(library, "readyPageScroll")
            tryCompare(scroll, "contentY", 540) // the whole card, its button included
            const edge = 100 + 110 + Math.round(100 * 100 / 140)
            tryVerify(() => lit(edge, 600 + 20 + 110 - 540 + 6))
            // The same reveal leaves the page where the player put it.
            scroll.contentY = 0
            library.libraryModel = model("b", {y: 590, height: 350, version: 1, select: 3})
            wait(50)
            compare(scroll.contentY, 0)
            const colors = [0, 1, 2, 3]
            library.liveControllerMaps = {sticks: [{spokes: colors, bars: colors, point: [5, 5]}], progress: "flick"}
            wait(50)
        }
    }
}

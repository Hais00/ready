// SPDX-License-Identifier: GPL-3.0-only
pragma ComponentBehavior: Bound
import QtQuick
import QtTest
import ".."

Item {
    id: view
    width: 1440
    height: 810

    ReadyLibrary { id: library; anchors.fill: parent }
    TestCase {
        name: "LibraryHub"
        when: windowShown

        function item(i) {
            return {id: "game.demo" + i, gameID: "demo" + i, gameIndex: i, primary: "Play", title: "Game " + i,
                    installed: true, active: false, loading: false, initials: "G" + i}
        }

        function model() {
            return {page: "library", icons: {}, cards: [], libraryTab: "home",
                    libraryItems: [item(0), item(1), item(2)], hubIndex: 0, reduceMotion: true}
        }

        function init() {
            view.width = 1440
            view.height = 810
            library.libraryModel = model()
            library.inputActive = true
            library.inputKind = "Controller"
            library.keyboardFocus = ""
            library.widgetFocus = false
            library.forceActiveFocus()
            library.outbound = []
        }

        function verifyCommand(name, value) {
            const commands = library.outbound.filter(entry => entry.name === name)
            compare(commands.length, 1)
            compare(commands[0].value, value)
            library.outbound = []
        }

        function test_bumperMovesTheMarkerAwayFromAParkedPointer() {
            const home = findChild(library, "nav.library")
            const browse = findChild(library, "nav.browse")
            const line = findChild(library, "hubTabUnderline")
            mouseMove(home)
            fuzzyCompare(line.center, home.centerX, 0.1)
            keyClick(Qt.Key_PageDown)
            verifyCommand("hub-tab", "browse")
            const data = Object.assign(model(), {libraryTab:"browse"})
            library.libraryModel = data
            verify(!line.visible)
            mouseMove(home, home.width / 2 + 3, 21)
            fuzzyCompare(line.center, home.centerX, 0.1)
            verify(browse.selected && !home.selected)
            keyClick(Qt.Key_Up)
            fuzzyCompare(line.center, browse.centerX, 0.1)
            keyClick(Qt.Key_Left)
            library.libraryModel = Object.assign({}, data, {unread:7})
            fuzzyCompare(line.center, home.centerX, 0.1)
            verify(browse.selected && !home.selected)
            keyClick(Qt.Key_Down)
            verify(!line.visible)
            compare(library.outbound.filter(entry => entry.name === "hub-tab").length, 0)
        }

        function test_tabsAndSelection() {
            keyClick(Qt.Key_Up)
            compare(library.keyboardFocus, "nav.library")
            keyClick(Qt.Key_Right)
            compare(library.keyboardFocus, "nav.browse")
            keyClick(Qt.Key_Return)
            verifyCommand("hub-tab", "browse")
            keyClick(Qt.Key_PageUp)
            verifyCommand("social", "")
            const data = model()
            data.libraryTab = "browse"
            library.libraryModel = data
            keyClick(Qt.Key_PageDown)
            verifyCommand("social", "")
            keyClick(Qt.Key_PageUp)
            verifyCommand("hub-tab", "home")
            keyClick(Qt.Key_Right)
            compare(library.hubIndex, 1)
            verifyCommand("hub-select", "game.demo1")
            keyClick(Qt.Key_Down)
            compare(library.keyboardFocus, "hub.primary")
            keyClick(Qt.Key_Right)
            compare(library.keyboardFocus, "hub.more")
            keyClick(Qt.Key_Return)
            verifyCommand("hub-more", "game.demo1")
        }

        function test_preserveCursorAndTilesAcrossStoreWindows() {
            const batch = model()
            batch.libraryTab = "browse"
            batch.hubCount = 4000
            batch.hubFirst = 0
            batch.hubIndex = 63
            batch.libraryItems = Array.from({length: 96}, (_, i) => item(i))
            library.libraryModel = batch
            tryVerify(() => !!findChild(library, "readyHomeTile-64"))
            const retained = findChild(library, "readyHomeTile-64")
            keyClick(Qt.Key_Right)
            verifyCommand("hub-select", "game.demo64")
            library.libraryModel = Object.assign({}, batch, {unread: 2})
            compare(library.hubIndex, 64)
            library.libraryModel = Object.assign({}, batch, {
                hubFirst: 32, hubIndex: 32, libraryItems: Array.from({length: 96}, (_, i) => item(i + 32))})
            compare(library.hubIndex, 32)
            compare(findChild(library, "readyHomeTile-64"), retained)
            compare(retained.record.id, "game.demo64")
            compare(retained.x, Math.round(view.width * 0.089))
            keyClick(Qt.Key_End)
            verifyCommand("hub-edge", "last")
            keyClick(Qt.Key_Home)
            verifyCommand("hub-edge", "first")
        }

        function test_tileLoadingDoesNotBlockOtherApplications() {
            const data = model()
            data.libraryItems[0].loading = true
            data.libraryItems[0].primary = "Cancel"
            data.libraryItems[1] = {id: "nav.web-music", web: "web-music", title: "Music", active: true, primary: "Open"}
            library.libraryModel = data
            verify(!library.launchingGame)
            keyClick(Qt.Key_Right)
            verifyCommand("hub-select", "nav.web-music")
            keyClick(Qt.Key_Return)
            verifyCommand("hub-primary", "nav.web-music")
            keyClick(Qt.Key_Left)
            verifyCommand("hub-select", "game.demo0")
            keyClick(Qt.Key_Return)
            verifyCommand("hub-primary", "game.demo0")
        }

        function session() {
            const data = model()
            data.page = "session"
            data.activeGame = "demo0"
            data.libraryItems[0].active = true
            data.libraryItems[0].primary = "Resume"
            const button = (id, x, y, context) =>
                ({id: id, role: "button", title: "Action", x: x, y: y, width: 190, height: 46, enabled: true,
                  fontSize: 14, value: 0, color: "#222222", fill: "#eeeeee", stroke: "transparent", alignment: "center",
                  borderWidth: 0, context: context})
            data.nativePage = {width: 1440, height: 1160, version: "session", background: "transparent",
                elements: [button(1, 128, 10, "game.session.close"),
                           button(2, 900, 108, "game.session.sensors.details"),
                           button(3, 900, 1030, "window")]}
            return data
        }

        function test_sessionRailStaysAboveWidgets() {
            library.libraryModel = session()
            const widget = findChild(library, "readyOverlayWidgets")
            const page = findChild(library, "readySettingsProjection")
            const scroll = findChild(library, "readyPageScroll")
            tryVerify(() => !!findChild(library, "readyHomeTile-0"))
            for (const size of [[900, 620], [1280, 720], [1440, 810], [1920, 1080], [2560, 1080]]) {
                view.width = size[0]
                view.height = size[1]
                const tile = findChild(library, "readyHomeTile-0")
                const lowerEdge = tile.mapToItem(library, 0, tile.height)
                const first = page.mapToItem(library, Qt.point(128 * page.ratio, 10 * page.ratio))
                verify(first.y > lowerEdge.y + 16)
                verify(Math.abs(first.x - lowerEdge.x) < 1, [size[0], lowerEdge.x, first.x, page.ratio, widget.width, widget.x].join(" "))
                verify(widget.y > lowerEdge.y + 6)
                scroll.contentY = 350
                compare(tile.mapToItem(library, 0, tile.height).y, lowerEdge.y)
                verify(scroll.clip)
                scroll.contentY = 0
            }
            keyClick(Qt.Key_Down)
            verify(library.widgetFocus)
            compare(page.selected, 1)
            keyClick(Qt.Key_Right)
            compare(page.selected, 2)
            keyClick(Qt.Key_Up)
            compare(page.selected, 1)
            keyClick(Qt.Key_Up)
            verify(!library.widgetFocus)
            compare(page.selected, -1)
            keyClick(Qt.Key_Return)
            verifyCommand("hub-primary", "game.demo0")
            verify(!library.outbound.some(command => command.name === "page-input"))
        }

        function test_sessionClicksAndReturn() {
            library.libraryModel = session()
            const page = findChild(library, "readySettingsProjection")
            tryVerify(() => !!findChild(library, "readyHomeTile-1"))
            const close = page.mapToItem(library, (128 + 80) * page.ratio, (10 + 22) * page.ratio)
            mouseClick(library, close.x, close.y)
            tryVerify(() => library.outbound.some(command => command.name === "page-input" && JSON.parse(command.value).id === 1))
            library.outbound = []
            mouseClick(findChild(library, "readyHomeTile-1"))
            verifyCommand("hub-select", "game.demo1")
            keyClick(Qt.Key_Escape)
            verifyCommand("session-resume", "demo0")
        }
    }
}

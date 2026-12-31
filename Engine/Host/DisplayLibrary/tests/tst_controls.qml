// SPDX-License-Identifier: GPL-3.0-only
import QtQuick
import QtTest
import ".."

// The panels of Wi-Fi, Bluetooth and audio: ControlStage on the monitor.
Item {
    id: view
    width: 1440
    height: 810

    ReadyLibrary {
        id: library
        anchors.fill: parent
        focus: true
    }

    TestCase {
        name: "Controls"
        when: windowShown

        readonly property var base: ({page: "library", libraryTab: "home", cards: [], icons: {}})
        function below(id, top, height) { return {id: id, side: 0, left: 0, top: top, width: 404, height: height} }
        // As the bar of the launcher: "Wi-Fi", the icon at 190 and the switch.
        readonly property var bar: [{id: "name.Wi-Fi", side: -1, left: 106, top: 23, width: 72, height: 48},
                                    {id: "power", side: 1, left: 203, top: 23, width: 96, height: 48}]
        readonly property var first: ({token: "one", place: "wifi", tool: 0, symbol: "wifi", source: "", right: 410, top: -7, icon: 190,
            width: 404, height: 260, bottom: 230, elements: bar.concat([below("network", 80, 70), below("others", 150, 60)])})
        // An inner page: the arrow comes before the name.
        readonly property var second: ({token: "two", place: "wifi.networks", tool: 0, symbol: "wifi", source: "", right: 410, top: -7, icon: 190,
            width: 404, height: 300, bottom: 270, elements: [bar[0], {id: "back", side: -1, left: 79, top: 23, width: 27, height: 48}, bar[1],
                                                below("Casa", 80, 50), below("Ospiti", 130, 50)]})
        function panel() { return findChild(view, "readyControls") }
        function strip(id) { return findChild(panel(), "controls." + id) }
        function show(controls, more) { library.libraryModel = Object.assign({}, base, {controls: controls}, more || {}) }
        function shown() { tryVerify(() => panel().whole && strip(panel().shown.elements.slice(-1)[0].id).arrived === 1) }

        function init() {
            library.inputActive = true
            library.libraryModel = Object.assign({}, base)
            tryVerify(() => !panel().visible)
            library.keyboardFocus = ""
            library.navigating = false
            library.outbound = []
            library.forceActiveFocus()
        }

        function test_opensFromItsIconAndClosesTheSameWay() {
            const tool = findChild(library, "toolbar.wifi")
            show(first)
            verify(panel().open && !panel().whole)
            const icon = findChild(panel(), "controlsIcon"), at = tool.mapToItem(view, tool.width / 2, tool.height / 2)
            compare(panel().center, at)
            compare(icon.mapToItem(view, icon.width / 2, icon.height / 2), at)
            // The blur first, then one element after the other. The name and
            // the switch go with the icon, and never meet it.
            tryVerify(() => panel().amount > 0.05)
            verify(panel().amount < 1 && findChild(panel(), "controlsGlass").blur === panel().amount, "little by little")
            verify(!findChild(library, "toolbar.wifi.glyph").visible, "there is one icon")
            const row = findChild(panel(), "controlsHeader")
            compare(row.sourceItem, findChild(library, "toolbar.audio").parent, "the others are over the blur")
            const others = ["toolbar.audio", "toolbar.bluetooth", "nav.settings", "toolbar.record"].map(name => findChild(library, name))
            const gone = level => others.every(tool => Math.abs(tool.opacity - level) < 0.001)
            verify(strip("name.Wi-Fi").arrived < 1)
            const middle = () => icon.x + icon.width / 2 - (1440 - 410)
            tryVerify(() => strip("name.Wi-Fi").arrived > 0.2)
            verify(strip("name.Wi-Fi").arrived > strip("others").arrived)
            verify(strip("network").y < 80)
            verify(middle() > 190)
            verify(strip("name.Wi-Fi").x > 106 && strip("power").x > 203 - 8)
            // Less than there is between them: they never meet the icon.
            verify(strip("name.Wi-Fi").x - middle() < 106 - 190 + 8 && strip("power").x - middle() > 203 - 190 - 8)
            shown()
            tryVerify(() => middle() === 190)
            compare(icon.y + icon.height / 2, at.y)
            compare(strip("name.Wi-Fi").x, 106)
            compare(strip("power").x, 203)
            compare(strip("network").y, 80)
            compare(strip("others").y, 150)
            // Behind all of the elements alike, up to the edges of the page. The
            // soft edge is outside of them.
            tryVerify(() => gone(0))
            const zone = panel().zone
            compare(zone, Qt.rect(1440 - 410 + 36 - 104, 0, 410 - 36 + 104, at.y - 40 - 7 + 230 + 104))
            const shade = findChild(panel(), "controlsShade")
            verify(["controlsMist", "controlsHaze", "controlsGlass"].every(name => zone.x + findChild(panel(), name).soft < 1440 - 410 + 36))
            verify(shade.visible && shade.opacity === 1 && Math.abs(shade.ink.a - 0.2) < 0.01, "a little darker")
            verify(panel().area.x <= zone.x - 64 && panel().area.width < 1440 / 2)
            compare(findChild(library, "nav.library").opacity, 1)

            library.libraryModel = Object.assign({}, base)
            verify(!panel().open && panel().visible, "it is still leaving")
            tryVerify(() => panel().amount < 0.9 && panel().amount > 0)
            compare(findChild(panel(), "controlsGlass").blur, panel().amount)
            compare(panel().shown.token, "one")
            // They come back when the name and the switch have left.
            verify(strip("power").arrived < 0.1 || gone(0))
            tryVerify(() => !panel().visible)
            verify(!strip("name.Wi-Fi"), "nothing of it stays")
            verify(findChild(library, "toolbar.wifi.glyph").visible)
            verify(gone(1), "all of the header is back")
            compare(row.sourceItem, null)
        }

        // The input can be on the Mac, or with a controller. That is no reason
        // for darker icons.
        function test_theIconsAreAlwaysAsBright() {
            const tools = ["toolbar.wifi", "toolbar.audio", "toolbar.bluetooth", "nav.settings", "toolbar.record"].map(name => findChild(library, name))
            const glyph = findChild(library, "toolbar.record.glyph")
            for (const input of [false, true]) {
                library.inputActive = input
                verify(tools.every(tool => tool.opacity === 1), "input " + input)
                compare(glyph.opacity, 1)
            }
            // One that has nothing to do is.
            library.libraryModel = Object.assign({}, base, {recording: {enabled: false}})
            fuzzyCompare(glyph.opacity, 0.34, 0.001)
        }

        // Over a game the page gives way to its blur at once and only then goes
        // out of focus. Two of them that cross would let more of the game through.
        function test_overAGameThePageKeepsItsBrightness() {
            library.liveGameBackdrop = true
            show(first)
            tryVerify(() => panel().amount > 0.05)
            verify(panel().amount < 1)
            const glass = findChild(panel(), "controlsGlass")
            compare(glass.blur, panel().amount)
            compare(glass.ink.a, 1)
            compare(findChild(panel(), "controlsHole").ink.a, 1)
            verify(!findChild(panel(), "controlsHaze").visible && !findChild(panel(), "controlsMist").visible)
            library.liveGameBackdrop = false
        }

        function test_theLibraryHasItsInputWhileThePanelLeaves() {
            show(first)
            shown()
            mouseClick(view, 40, 700)
            compare(library.outbound.slice(-1)[0].name, "control-pointer")
            library.outbound = []
            library.libraryModel = Object.assign({}, base)
            mouseClick(findChild(library, "nav.browse"))
            verify(panel().visible)
            verify(library.outbound.some(command => command.name === "hub-tab" && command.value === "browse"))
            verify(!library.outbound.some(command => command.name === "control-pointer"))
        }

        function test_onlyWhatIsNewArrives() {
            show(first)
            shown()
            // The same page with one more element.
            const more = Object.assign({}, first, {token: "more", elements: first.elements.concat([below("error", 210, 40)])})
            show(more)
            compare(strip("network").arrived, 1)
            compare(strip("others").arrived, 1)
            verify(strip("error").arrived < 1)
            tryCompare(strip("error"), "arrived", 1)
            // Another page: what is below, and the arrow. The circle, the name
            // and the switch stay where they are.
            show(second)
            compare(panel().amount, 1)
            compare(strip("name.Wi-Fi").arrived, 1)
            compare(strip("power").arrived, 1)
            compare(strip("power").x, 203)
            verify(strip("back").arrived < 1 && strip("Casa").arrived < 1)
            verify(strip("back").x > 79)
            shown()
            tryCompare(panel(), "foot", 270)
            tryCompare(strip("back"), "x", 79)
            // A picture that changes, such as a volume, moves nothing.
            show(Object.assign({}, second, {token: "three"}))
            compare(strip("Casa").arrived, 1)
        }

        // Without its switch the group is narrower: it moves to the middle as one.
        function test_theGroupStaysTogether() {
            show(first)
            shown()
            tryCompare(panel(), "glided", 1)
            const icon = findChild(panel(), "controlsIcon"), from = icon.x
            const alone = Object.assign({}, second, {place: "wifi.password", icon: 235,
                elements: [Object.assign({}, bar[0], {left: 151}), below("field", 80, 50)]})
            show(alone)
            fuzzyCompare(icon.x, from, 0.01)
            verify(!strip("power"))
            for (let i = 0; i < 6; ++i) {
                wait(60)
                fuzzyCompare(icon.x + icon.width / 2 - (1440 - 410) - strip("name.Wi-Fi").x, 190 - 106, 0.01)
            }
            tryCompare(icon, "x", from + 45)
            compare(strip("name.Wi-Fi").x, 151)
        }

        function test_opensAgainWhileItLeaves() {
            show(first)
            shown()
            library.libraryModel = Object.assign({}, base)
            tryVerify(() => panel().amount < 0.95)
            const from = panel().amount
            show(first)
            verify(panel().open)
            verify(panel().amount > 0 && panel().amount <= from)
            shown()
            wait(520) // an end of the first closing must not take it away
            verify(panel().whole)
        }

        function test_closedBeforeItsFirstFrame() {
            show(first)
            library.libraryModel = Object.assign({}, base)
            wait(700)
            verify(!panel().visible)
            compare(panel().amount, 0)
        }

        function test_pointsInThePanel() {
            show(first)
            shown()
            mouseMove(view, 1440 - 410 + 90, 80 - 7)
            mouseMove(view, 1440 - 410 + 100, 80 - 7)
            compare(library.outbound.slice(-1)[0].value, "one,move,100,80")
            mouseClick(view, 1440 - 410 + 100, 80 - 7)
            compare(library.outbound.slice(-1)[0].value, "one,up,100,80")
        }

        function test_aDialogTakesItsPlaceAtOnce() {
            show(first)
            shown()
            show(first, {modalPage: {width: 800, height: 600, elements: []}})
            verify(!panel().visible && !panel().open)
            show(first)
            verify(panel().open)
        }

        function test_theFocusStaysOnTheIcon() {
            library.navigating = true
            library.keyboardFocus = "toolbar.wifi"
            keyClick(Qt.Key_Return)
            compare(library.outbound.slice(-1)[0].name, "wifi-controls")
            compare(library.outbound.slice(-1)[0].value, "focus")
            show(first)
            shown()
            compare(library.keyboardFocus, "toolbar.wifi")
            library.libraryModel = Object.assign({}, base)
            compare(library.keyboardFocus, "toolbar.wifi")
        }

        // Below the blur of a panel that leaves, the line would look like a
        // second, blurred icon.
        function test_theLineWaitsForTheIcon_data() { return [{tag: "pointer"}, {tag: "controller"}] }
        function test_theLineWaitsForTheIcon(data) {
            const line = findChild(library, "hubTabUnderline"), tool = findChild(library, "toolbar.wifi")
            const at = tool.mapToItem(view, tool.width / 2, tool.height / 2)
            if (data.tag === "pointer") mouseMove(view, at.x, at.y)
            else { library.navigating = true; library.keyboardFocus = "toolbar.wifi" }
            tryVerify(() => line.visible && !line.moving)
            const place = line.center
            show(first)
            shown()
            verify(!line.visible)
            library.libraryModel = Object.assign({}, base)
            verify(panel().visible && !line.visible)
            let seen = false
            const look = () => { seen = seen || line.visible && panel().visible }
            line.visibleChanged.connect(look)
            tryVerify(() => !panel().visible)
            line.visibleChanged.disconnect(look)
            verify(!seen, "the icon is still on its way")
            tryVerify(() => line.visible)
            fuzzyCompare(line.center, place, 0.1)
            mouseMove(view, 40, 700)
        }

        function test_withoutMotionItOnlyFades() {
            show(first, {reduceMotion: true})
            compare(strip("network").y, 80)
            compare(strip("name.Wi-Fi").x, 106)
            shown()
            library.libraryModel = Object.assign({}, base, {reduceMotion: true})
            tryVerify(() => !panel().visible, 400)
        }

        // It is over the page, which the panel leaves as it is there.
        function test_theKeyboardBlursThePage() {
            show(first)
            shown()
            compare(findChild(view, "readyKeyboard").page, library)
        }
    }
}

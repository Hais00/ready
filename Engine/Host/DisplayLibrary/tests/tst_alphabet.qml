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
        name: "LibraryAlphabet"
        when: windowShown
        property var catalogue: []
        property var rows: []

        function item(title, i) {
            return {id: "game." + i, gameID: String(i), gameIndex: i, primary: "Play", title: title, subtitle: "Epic Games",
                    installed: true, active: false, loading: false, initials: title.slice(0, 1).toUpperCase()}
        }

        // What Ready exports for the selection `place` (DisplayLibraryState).
        function model(place, extra) {
            const first = Math.max(0, (Math.floor(place / 32) - 1) * 32)
            const window = catalogue.slice(first, first + 96)
            const index = rows.findIndex(row => place >= row.first && place < row.first + row.count)
            const near = [rows[index + 1], rows[index - 1]].filter(row => row)
                .map(row => ({first: row.first, items: catalogue.slice(row.first, row.first + Math.min(16, row.count))}))
                .filter(part => part.first < first || part.first + part.items.length > first + window.length)
            return Object.assign({page: "library", icons: {}, cards: [], libraryTab: "browse", query: "", reduceMotion: true,
                libraryItems: window, hubFirst: first, hubCount: catalogue.length, hubIndex: place - first,
                hubRows: rows, hubNear: near}, extra || {})
        }

        function fill(counts) {
            catalogue = []
            rows = []
            for (const letter in counts) {
                rows.push({letter: letter, first: catalogue.length, count: counts[letter]})
                for (let i = 0; i < counts[letter]; ++i) catalogue.push(item(letter + " " + i, catalogue.length))
            }
        }

        function show(place, extra) { library.libraryModel = model(place, extra) }

        function init() {
            view.width = 1440
            view.height = 810
            fill({"#": 1, "A": 3, "C": 2, "Z": 1})
            library.libraryModel = {page: "settings"}
            show(1)
            library.inputActive = true
            library.inputKind = "Controller"
            library.keyboardFocus = ""
            library.widgetFocus = false
            library.forceActiveFocus()
            library.outbound = []
        }

        function home() { return findChild(library, "readyHome") }
        function bar() { return findChild(library, "readyAlphabet") }
        function key(letter) { return findChild(library, "alphabet." + letter) }
        // The tiles that belong to the current row.
        function shown() {
            const found = []
            for (let i = 0; i < catalogue.length; ++i) {
                const tile = findChild(library, "readyHomeTile-" + i)
                if (tile && tile.parent.rests) found.push(i)
            }
            return found
        }
        function commands(name) {
            const values = library.outbound.filter(entry => entry.name === name).map(entry => entry.value)
            library.outbound = []
            return values
        }

        function test_onlyTheCurrentLetterIsInTheRow() {
            tryVerify(() => shown().join() === "1,2,3")
            compare(home().letter, "A")
            compare(findChild(library, "readyHomeTile-1").x, 128)
            for (const [step, place, tiles] of [[1, 2, "1,2,3"], [1, 3, "1,2,3"], [1, 4, "4,5"], [1, 5, "4,5"], [1, 6, "6"], [1, 6, "6"],
                                                [-1, 5, "4,5"], [-1, 4, "4,5"], [-1, 3, "1,2,3"]]) {
                keyClick(step > 0 ? Qt.Key_Right : Qt.Key_Left)
                compare(library.hubIndex, place)
                tryVerify(() => shown().join() === tiles, 1000, "place " + place)
                compare(findChild(library, "readyHomeTile-" + place).x, 128)
            }
        }

        function test_theBarIsAQuickFilter() {
            keyClick(Qt.Key_Down)
            compare(library.keyboardFocus, "hub.primary")
            keyClick(Qt.Key_Down)
            compare(library.keyboardFocus, "hub.letters")
            keyClick(Qt.Key_Down)
            compare(library.keyboardFocus, "hub.letters")
            commands("")
            keyClick(Qt.Key_Right)
            compare(commands("hub-select"), ["game.4"])
            compare([home().letter, library.keyboardFocus, bar().current], ["C", "hub.letters", "C"])
            verify(key("C").font.pixelSize > key("A").font.pixelSize)
            keyClick(Qt.Key_Right)
            keyClick(Qt.Key_Right)
            compare(commands("hub-select"), ["game.6"])
            keyClick(Qt.Key_Left)
            compare(home().entry.id, "game.4", "the first game of the letter")
            keyClick(Qt.Key_Up)
            compare(library.keyboardFocus, "hub.primary")
            keyClick(Qt.Key_Down)
            commands("")
            keyClick(Qt.Key_Return)
            compare(library.keyboardFocus, "")
            compare(commands("hub-primary"), [], "the first press only returns to the row")
            keyClick(Qt.Key_F35)
            compare(library.keyboardFocus, "hub.letters")
            commands("")
            keyClick(Qt.Key_Escape)
            compare(library.keyboardFocus, "")
            compare(library.outbound.filter(entry => entry.name !== "hub-sound"), [], "B leaves only the bar")
            keyClick(Qt.Key_F35)
            keyClick(Qt.Key_F35)
            compare(library.keyboardFocus, "")
        }

        function test_lettersForThePointer() {
            library.inputKind = "Mouse"
            verify(key("A").present && !key("B").present && key("#").present)
            tryCompare(key("B"), "opacity", 0.2)
            const point = letter => key(letter).mapToItem(library, key(letter).width / 2, key(letter).height / 2)
            verify(home().pointsAtControl(point("Z").x, point("Z").y))
            verify(!home().pointsAtControl(point("B").x, point("B").y))
            mouseClick(library, point("B").x, point("B").y)
            compare(library.hubIndex, 1)
            commands("")
            mouseClick(library, point("Z").x, point("Z").y)
            compare(commands("hub-select"), ["game.6"])
            compare(home().letter, "Z")
            verify(library.keyboardFocus !== "hub.letters", "a click leaves the focus with the row")
        }

        // LibraryAlphabetTests.swift has the same rows: a page in points, the
        // interface size, then the bar's edges, the step and the size of a
        // letter in tenths, and the line below the sixth one.
        function test_theBarHasTheSameMeasuresOnBothSides() {
            fill({"#": 1, "A": 3, "E": 2, "Z": 1})
            for (const [width, height, factor, expected] of [
                [1440, 810, 1, [112, 730, 36, 439, 180, 2332, 32, 16]], [900, 620, 1, [70, 556, 28, 274, 120, 1452, 25, 11]],
                [760, 480, 1, [60, 416, 28, 231, 120, 1216, 25, 11]], [960, 540, 1.5, [75, 475, 29, 293, 150, 1539, 27, 14]],
                [1280, 720, 1.5, [101, 644, 40, 390, 200, 2053, 36, 18]], [783, 539, 1.15, [62, 475, 28, 238, 120, 1255, 25, 11]],
                [1920, 1080, 1, [149, 974, 48, 584, 240, 3104, 42, 22]], [2560, 1440, 1, [201, 1297, 59, 726, 300, 3858, 52, 27]],
                [1800, 1012, 0.8, [144, 910, 36, 440, 180, 2339, 32, 16]]]) {
                view.width = width
                view.height = height
                show(4, {interfaceFactor: factor})
                const strip = bar(), line = findChild(library, "alphabetLine"), place = width + "x" + height + " at " + factor
                compare([strip.x, strip.y, strip.height, Math.round(strip.step * 10), Math.round(strip.fontSize * 10),
                         Math.round(line.resting.x * 10), line.resting.y, line.resting.width], expected, place)
                const primary = findChild(library, "readyHomePrimary")
                verify(strip.y + 2 >= primary.mapToItem(home(), 0, primary.height).y, place)
                verify(strip.y + strip.height <= height - 35.5, place)
            }
        }

        function test_theRowSnapsAndCanTurnBack() {
            show(3, {reduceMotion: false})
            tryVerify(() => shown().join() === "1,2,3")
            wait(250)
            const old = findChild(library, "readyHomeTile-3")
            keyClick(Qt.Key_Right)
            tryVerify(() => shown().join() === "4,5")
            const next = findChild(library, "readyHomeTile-4")
            verify(old.parent !== next.parent)
            let middle = false, blank = false
            const until = Date.now() + 1200
            while (old.parent && old.parent.opacity > 0 && Date.now() < until) {
                if (old.parent.y < 0 && next.parent.y > 0 && next.parent.opacity > 0) middle = true
                if (old.parent.opacity + next.parent.opacity < 0.7) blank = true
                wait(8)
            }
            verify(middle, "the old row leaves upwards while the next one comes from below")
            verify(!blank, "there is always a row")
            tryCompare(next.parent, "y", 0)
            compare(next.parent.opacity, 1)
            tryVerify(() => findChild(library, "readyHomeTile-3") === null)
            // Back and forth within one movement: the covers stay alive.
            keyClick(Qt.Key_Left)
            tryVerify(() => shown().join() === "1,2,3")
            const strip = next.parent
            wait(16)
            keyClick(Qt.Key_Right)
            tryVerify(() => shown().join() === "4,5")
            compare(findChild(library, "readyHomeTile-4"), next)
            compare(next.parent, strip)
            tryCompare(strip, "y", 0)
            tryCompare(strip, "opacity", 1)
            compare(next.x, 128)
        }

        function test_otherResultsReplaceTheRowInPlace() {
            show(1, {reduceMotion: false})
            tryVerify(() => shown().join() === "1,2,3")
            wait(250)
            const strip = findChild(library, "readyHomeTile-1").parent
            fill({"C": 2})
            show(0, {reduceMotion: false, query: "c"})
            tryVerify(() => shown().join() === "0,1")
            const tile = findChild(library, "readyHomeTile-0")
            compare([tile.parent, tile.parent.y, tile.parent.opacity], [strip, 0, 1])
            compare(bar().current, "C")
            library.keyboardFocus = "hub.letters"
            fill({})
            show(0, {reduceMotion: false, query: "cx"})
            verify(!bar().shown)
            compare(library.keyboardFocus, "", "the focus never stays on something hidden")
            compare(shown(), [])
            tryCompare(bar(), "visible", false)
        }

        function test_homeHasNoBar() {
            show(1, {libraryTab: "home", hubRows: [], hubNear: []})
            verify(!bar().shown)
            tryVerify(() => shown().length === catalogue.length)
            keyClick(Qt.Key_Down)
            keyClick(Qt.Key_Down)
            compare(library.keyboardFocus, "hub.primary")
            keyClick(Qt.Key_F35)
            compare(library.keyboardFocus, "hub.primary")
        }

        function test_aLargeLibraryNeedsOnlyItsRowsAndTheStartOfTheNext() {
            fill({"#": 300, "B": 700, "M": 1, "S": 900, "Z": 99})
            show(10)
            library.keyboardFocus = "hub.letters"
            commands("")
            keyClick(Qt.Key_Right)
            // The start of B is beside the exported part. No waiting.
            compare(commands("hub-select"), ["game.300"])
            compare([home().letter, home().entry.id], ["B", "game.300"])
            tryVerify(() => shown()[0] === 300 && shown().length > 8)
            const tile = findChild(library, "readyHomeTile-300")
            // Ready answers late, first with something older.
            show(10, {unread: 1})
            compare(home().entry.id, "game.300")
            keyClick(Qt.Key_Right)
            // M starts too far away for this model. Ask, and mark the letter.
            compare(commands("hub-letter"), ["M"])
            compare([bar().current, home().letter], ["M", "B"])
            keyClick(Qt.Key_Right)
            compare(commands("hub-letter"), ["S"], "the bar runs ahead of the row")
            compare(findChild(library, "readyHomeTile-300"), tile)
            show(300)
            compare([bar().current, home().letter], ["S", "B"])
            show(1000)
            compare(bar().current, "S")
            show(1001)
            compare([bar().current, home().letter, home().entry.id, home().awaitedLetter], ["S", "S", "game.1001", ""])
            tryVerify(() => shown()[0] === 1001)
            verify(findChild(library, "readyShelfAhead-1901") !== null, "the next covers are ready")
            verify(findChild(library, "readyShelfAhead-1000") !== null)
            compare(library.keyboardFocus, "hub.letters")
        }

        function test_anUnansweredLetterReturnsToTheRow() {
            fill({"A": 300, "B": 700, "M": 1})
            show(10)
            library.keyboardFocus = "hub.letters"
            keyClick(Qt.Key_Right)
            keyClick(Qt.Key_Right)
            compare(bar().current, "M")
            tryCompare(home(), "awaitedLetter", "", 1500)
            compare([bar().current, home().letter], ["A", "A"])
        }

        function test_otherAlphabetsFollowLatin() {
            fill({"A": 1, "Ж": 2, "漢": 1})
            show(0)
            compare(bar().letters.length, 29)
            verify(key("Ж").x > key("Z").x && key("漢").present)
            compare(key("#").Accessible.name.length > 1, true)
        }
    }
}

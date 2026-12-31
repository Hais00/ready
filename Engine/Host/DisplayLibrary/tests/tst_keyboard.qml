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
        name: "OnScreenKeyboard"
        when: windowShown

        function picture(more) {
            return Object.assign({width: 920, height: 326, still: true, solid: false, keys: [
                {id: "r0c0", x: 22, y: 22, w: 60, h: 50, text: "1", tone: 0, name: "1"},
                {id: "r0c1", x: 90, y: 22, w: 60, h: 50, text: "2", tone: 0, name: "2"},
                {id: "delete", x: 770, y: 22, w: 128, h: 50, icon: "M9 5 H20 V19 H9 Z", tone: 1, hint: "X", name: "Cancella"}
            ]}, more)
        }
        function node(id, role, more) {
            return Object.assign({id: id, role: role, title: "", x: 40, y: 40 + 60 * id, width: 300, height: 40, enabled: true, value: 0, fontSize: 14,
                color: "#ffffff", fill: "#333333", stroke: "transparent", options: [], rows: [], text: ""}, more)
        }
        function sent(name) { return library.outbound.filter(entry => entry.name === name) }
        function board() { return findChild(view, "readyKeyboard") }

        function init() {
            library.libraryModel = {page: "library", icons: {}, cards: [], libraryItems: [], reduceMotion: true}
            library.keyboardPicture = {}
            library.keyboardSelection = {}
            library.searchOpen = false
            library.inputActive = true
            library.inputKind = "Controller"
            library.forceActiveFocus()
            tryCompare(board(), "visible", false)
            wait(0)
            library.outbound = []
        }

        function test_placeAvoidsTheField() {
            library.keyboardPicture = picture()
            const keyboard = board(), scale = 810 * 0.46 / 326
            tryCompare(keyboard, "amount", 1)
            fuzzyCompare(keyboard.ratio, scale, 0.001)
            fuzzyCompare(keyboard.place.y, 810 - 24 - 326 * scale, 0.01)
            fuzzyCompare(keyboard.place.x, (1440 - 920 * scale) / 2, 0.01)
            library.keyboardPicture = picture({field: [0.8, 0.86]})
            fuzzyCompare(keyboard.place.y, 24, 0.01)
            library.keyboardPicture = picture({field: [0.2, 0.26]})
            verify(keyboard.place.y > 400)
        }

        function test_keysShowTheSelectionAndStayForAnotherLetter() {
            library.keyboardPicture = picture()
            library.keyboardSelection = {selected: "r0c1", pressed: "", presses: 0}
            const one = findChild(view, "key.r0c0"), two = findChild(view, "key.r0c1")
            compare(one.chosen, false)
            compare(two.chosen, true)
            compare(two.children[1].text, "2")
            const upper = picture()
            upper.keys[1].text = "@"
            library.keyboardPicture = upper
            compare(findChild(view, "key.r0c1"), two)
            compare(two.children[1].text, "@")
            // Closing it, the keys stay for the way out.
            library.keyboardPicture = {}
            compare(two.children[1].text, "@")
            tryCompare(board(), "visible", false)
        }

        function test_pointerPressesKeysAndClosesOutside() {
            library.keyboardPicture = picture()
            tryCompare(board(), "amount", 1)
            const key = findChild(view, "key.r0c1")
            compare(library.cursorAt(board().place.x + 5, board().place.y + 5), "hand")
            mouseClick(key)
            compare(sent("keyboard-press").map(entry => entry.value), ["r0c1"])
            compare(sent("keyboard-close").length, 0)
            // Between two keys it is still one of them.
            mouseClick(key, -3, 20)
            compare(sent("keyboard-press").length, 2)
            // Outside it closes and the click reaches the page.
            library.outbound = []
            mouseClick(findChild(library, "nav.browse"))
            compare(sent("keyboard-press").length, 0)
            compare(sent("keyboard-close").length, 1)
            compare(sent("hub-tab").length, 1)
        }

        function test_searchOpensItOnlyForTheController() {
            for (const kind of ["Tastiera", "Mouse"]) {
                library.inputKind = kind
                library.searchOpen = true
                wait(0)
                compare(sent("text-focus").length, 0)
                library.searchOpen = false
                wait(0)
            }
            library.inputKind = "Controller"
            library.searchOpen = true
            tryVerify(() => sent("text-focus").length === 1)
            const field = JSON.parse(sent("text-focus")[0].value)
            compare(field.kind, "text")
            compare(field.stays, false)
            verify(field.top > 0.4 && field.bottom > field.top && field.bottom < 0.6)

            // Its keys go to the field.
            library.keyboardPicture = picture()
            keyClick("a")
            keyClick("b")
            keyClick(Qt.Key_Backspace)
            const editor = library.keyHolder
            compare(editor.text, "a")

            // B: the box stays, the controller moves on. A opens it again.
            library.outbound = []
            library.keyboardPicture = {left: true}
            verify(!editor.activeFocus)
            compare(library.searchOpen, true)
            keyClick(Qt.Key_Return)
            verify(editor.activeFocus)
            tryVerify(() => sent("text-focus").length === 1)
            compare(sent("search").length, 0)

            // Return of the keyboard itself searches.
            library.keyboardPicture = picture()
            keyClick(Qt.Key_Return)
            compare(sent("search").map(entry => entry.value), ["a"])
            compare(library.searchOpen, false)
            tryVerify(() => sent("text-blur").length > 0)
        }

        // A click or a key closes the keyboard. The controller then presses the
        // field that still has the focus.
        function test_pressOnTheFocusedFieldOpensItAgain() {
            library.searchOpen = true
            tryVerify(() => sent("text-focus").length === 1)
            library.keyboardPicture = picture()
            library.keyboardPicture = {}
            verify(library.keyHolder instanceof TextInput)
            library.outbound = []
            library.inputKind = "Tastiera"
            keyClick("a")
            library.inputKind = "Controller"
            keyClick(Qt.Key_Return)
            compare(sent("text-focus").length, 1)
            compare(sent("search").length, 0)
            library.inputKind = "Tastiera"
            library.outbound = []
            keyClick(Qt.Key_Return)
            compare(sent("search").length, 1)
        }

        function test_fieldsOfADialogSayWhatTheyExpect() {
            library.libraryModel = Object.assign({}, library.libraryModel, {modalPage: {version: "1", width: 1440, height: 810, elements: [
                node(1, "input"), node(2, "password"), node(3, "input", {numeric: true}), node(4, "input", {maxUTF8Bytes: 256})]}})
            const expected = [["text", false], ["password", false], ["number", false], ["text", true]]
            for (const [kind, stays] of expected) {
                library.outbound = []
                keyClick(Qt.Key_Down)
                keyClick(Qt.Key_Return)
                tryVerify(() => sent("text-focus").length === 1, 1000, kind)
                const field = JSON.parse(sent("text-focus")[0].value)
                compare(field.kind, kind)
                compare(field.stays, stays)
                library.keyboardPicture = picture()
                library.keyboardPicture = {left: true}
                wait(0)
            }
        }

        function test_cursorIsAboveTheGlass() {
            library.libraryModel = Object.assign({}, library.libraryModel, {arrow: {source: "", width: 20, height: 20}})
            library.keyboardPicture = picture()
            const keyboard = board()
            compare(keyboard.parent, library.parent)
            const over = library.parent.children
            let above = 0
            for (let i = 0; i < over.length; ++i) if (over[i].z > keyboard.z) ++above
            compare(above, 2)
            library.visible = false
            compare(keyboard.visible, false)
            for (let i = 0; i < over.length; ++i) if (over[i].z > keyboard.z) compare(over[i].visible, false)
            library.visible = true
        }
    }
}

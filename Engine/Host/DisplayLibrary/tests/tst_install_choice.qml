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
        name: "InstallChoice"
        when: windowShown

        function item(i) {
            return {id: "game.demo" + i, gameID: "demo" + i, gameIndex: i, primary: "Installa", title: "Game " + i,
                    subtitle: "Non installato", installed: false, active: false, loading: false, initials: "G" + i}
        }
        function place(id, enabled) {
            return {id: id, title: "Disco " + id, subtitle: "", symbol: "internaldrive",
                    note: enabled ? "182 GB liberi" : "Disco non collegato", used: enabled ? 0.6 : undefined, enabled: enabled}
        }
        function question(places, focused, stop, id) {
            return {id: id || 1, heading: "Dove vuoi installarlo?", size: "Richiede 48 GB", primary: "Installa qui",
                    places: places, focused: focused, stop: stop || "places"}
        }
        readonly property var four: [place("a", true), place("b", false), place("c", true), place("d", true)]

        function shelf(choice, extra) {
            const value = {page: "library", icons: {}, cards: [], libraryTab: "browse", hubIndex: 0, reduceMotion: true,
                           libraryItems: [item(0), item(1), item(2)]}
            if (choice) value.installChoice = choice
            return Object.assign(value, extra || {})
        }
        function page(choice, extra) {
            return Object.assign(shelf(choice), {page: "game", activeGame: "demo0", cards: [{id: "demo0", title: "Game 0"}],
                gameDetail: {title: "Game 0", summary: "GOG", primaryTitle: choice ? "Installa qui" : "Installa", primaryEnabled: true}}, extra || {})
        }
        function sent(name) { return library.outbound.filter(entry => entry.name === name) }
        function verifySent(name, value) {
            const commands = sent(name)
            compare(commands.length, 1, name)
            compare(commands[0].value, value)
            library.outbound = []
        }
        function init() {
            view.width = 1440
            view.height = 810
            library.awaitingItem = ""
            library.libraryModel = shelf(null)
            library.inputActive = true
            library.inputKind = "Controller"
            library.keyboardFocus = ""
            library.navigating = false
            library.widgetFocus = false
            library.searchOpen = false
            library.forceActiveFocus()
            library.outbound = []
        }
        function card(id) { return findChild(library.installChoice, "readyInstallPlace-" + id) }

        function test_theLibrariesTakeThePlaceOfTheTitle() {
            const title = findChild(library, "readyHomeTitle"), rail = findChild(library, "readyHomeRail")
            const primary = findChild(library, "readyHomePrimary"), more = findChild(library, "readyHomeMore")
            const at = more.x
            compare(title.parent.opacity, 1)
            verify(!library.installChoice.visible)
            library.libraryModel = shelf(question(four, 0))
            compare(title.parent.opacity, 0)
            compare(library.installChoice.turned, 1)
            compare(findChild(library.installChoice, "readyInstallHeading").text, "Dove vuoi installarlo?")
            compare(findChild(library.installChoice, "readyInstallSize").text, "Richiede 48 GB")
            const first = card("a"), box = first.mapToItem(library, 0, 0)
            verify(box.y > rail.height && box.y + first.height < primary.y, "Between the covers and the buttons")
            compare(primary.Accessible.name, "Installa qui")
            compare(more.x, at)
            verify(more.visible)
            compare(findChild(more, "readyHomeInstallBack").opacity, 1)
            verify(first.Accessible.name.indexOf("182 GB liberi") > 0)
            compare(findChild(card("b"), "readyInstallNote").text, "Disco non collegato")
            verify(!findChild(card("b"), "readyInstallBar").visible)
            library.libraryModel = shelf(null)
            compare(title.parent.opacity, 1)
            verify(!library.installChoice.visible)
            tryVerify(() => !card("a"))
        }

        function test_theAlphabetMakesRoom() {
            const letters = {hubRows: [{letter: "G", first: 0, count: 3}]}
            const bar = findChild(library, "readyAlphabet")
            library.libraryModel = shelf(null, letters)
            tryCompare(bar, "opacity", 1)
            library.libraryModel = shelf(question(four, 0), letters)
            tryCompare(bar, "opacity", 0)
            // Neither Y nor the letters leave the choice.
            keyClick(Qt.Key_F35)
            verify(library.keyboardFocus !== "hub.letters")
            verify(library.installChoice.open)
            library.libraryModel = shelf(null, letters)
            tryCompare(bar, "opacity", 1)
        }

        function test_keysMoveAmongTheLibrariesAndNotTheShelf() {
            library.libraryModel = shelf(question(four, 0))
            keyClick(Qt.Key_Left)
            compare(sent("install-focus").length, 0)
            keyClick(Qt.Key_Right)
            verifySent("install-focus", "c")
            compare(library.installChoice.focusedID, "c", "Not a library that cannot be chosen")
            compare(library.hubIndex, 0)
            compare(sent("hub-select").length, 0)
            // An older answer does not take the focus back.
            library.libraryModel = shelf(Object.assign(question(four, 0), {size: "Richiede 49 GB"}))
            compare(library.installChoice.focusedID, "c")
            library.libraryModel = shelf(question(four, 2))
            compare(library.installChoice.focusedID, "c")
            keyClick(Qt.Key_Down)
            verifySent("install-stop", "here")
            compare(library.keyboardFocus, "hub.primary")
            keyClick(Qt.Key_Right)
            verifySent("install-stop", "back")
            compare(library.keyboardFocus, "hub.more")
            keyClick(Qt.Key_Up)
            verifySent("install-stop", "places")
            compare(library.keyboardFocus, "")
            keyClick(Qt.Key_Return)
            verifySent("install-here", "")
        }

        function test_aLostAnswerGivesTheFocusBack() {
            library.libraryModel = shelf(question(four, 0))
            keyClick(Qt.Key_Right)
            compare(library.installChoice.focusedID, "c")
            tryCompare(library.installChoice, "focusedID", "a", 1500)
        }

        function test_escapeClosesAndTheFocusReturns() {
            library.libraryModel = shelf(question(four, 0))
            keyClick(Qt.Key_Escape)
            verifySent("install-close", "")
            compare(sent("hub-tab").length, 0)
            library.libraryModel = shelf(null)
            tryCompare(library, "keyboardFocus", "hub.primary")
            // Another game under it keeps the focus on the covers.
            library.keyboardFocus = ""
            library.libraryModel = shelf(question(four, 0, "places", 2))
            keyClick(Qt.Key_Right)
            library.libraryModel = shelf(null, {hubIndex: 1})
            wait(30)
            compare(library.keyboardFocus, "")
        }

        function test_tabWalksThePlacesAndTheButtons() {
            library.libraryModel = shelf(question(four, 0))
            const order = []
            for (let i = 0; i < 3; ++i) { keyClick(Qt.Key_Tab); order.push(library.installChoice.stop) }
            compare(order.join(), "here,back,places")
            keyClick(Qt.Key_Backtab)
            compare(library.installChoice.stop, "back")
            library.outbound = []
            keyClick(Qt.Key_Return)
            verifySent("install-close", "")
        }

        function test_theMouseInstallsWhereItClicks() {
            library.libraryModel = shelf(question(four, 0))
            const cards = library.installChoice
            mouseClick(card("c"))
            verifySent("install-place", "c")
            mouseClick(card("b"))
            compare(sent("install-place").length, 0)
            const usable = card("c").mapToItem(library, 40, 40), dead = card("b").mapToItem(library, 40, 40)
            compare(library.cursorAt(usable.x, usable.y), "hand")
            compare(library.cursorAt(dead.x, dead.y), "arrow")
            mouseClick(findChild(library, "readyHomePrimary"))
            verifySent("install-here", "")
            mouseClick(findChild(library, "readyHomeMore"))
            verifySent("install-close", "")
            mouseClick(findChild(library, "readyHomeTile-0"))
            verifySent("install-close", "")
            mouseClick(findChild(library, "readyHomeTile-1"))
            verifySent("hub-select", "game.demo1")
            compare(sent("hub-primary").length, 0)
        }

        function test_theWheelMovesTheLibraries() {
            library.libraryModel = shelf(question(four, 0))
            mouseWheel(findChild(library, "readyHomeTile-0"), 20, 20, 0, -120)
            verifySent("install-focus", "c")
            compare(library.hubIndex, 0)
        }

        function test_withoutAUsableLibraryOnlyTheWayBackIsLeft() {
            library.libraryModel = shelf(question([place("b", false)], -1, "back"))
            const primary = findChild(library, "readyHomePrimary")
            verify(primary.opacity < 0.5)
            mouseClick(primary)
            compare(sent("install-here").length, 0)
            for (const key of [Qt.Key_Left, Qt.Key_Up, Qt.Key_Down, Qt.Key_Tab]) keyClick(key)
            compare(library.installChoice.stop, "back")
            compare(library.keyboardFocus, "hub.more")
            keyClick(Qt.Key_Return)
            verifySent("install-close", "")
        }

        function test_manyLibrariesScrollWithTheFocus_data() {
            return [{tag: "1440", w: 1440, h: 810}, {tag: "900", w: 900, h: 620}, {tag: "760", w: 760, h: 480}, {tag: "1920", w: 1920, h: 1080}]
        }
        function test_manyLibrariesScrollWithTheFocus(data) {
            view.width = data.w
            view.height = data.h
            const many = ["1", "2", "3", "4", "5", "6", "7"].map(id => place(id, true))
            for (const onPage of [false, true]) {
                library.libraryModel = onPage ? page(question(many, 0)) : shelf(question(many, 0))
                const choice = library.installChoice
                for (let i = 0; i < many.length; ++i) {
                    if (i) keyClick(Qt.Key_Right)
                    compare(choice.focusedID, many[i].id)
                    const box = card(many[i].id).mapToItem(choice, 0, 0)
                    verify(box.x >= choice.start - 0.5 && box.x + choice.cardWidth <= choice.end + 0.5, data.tag + " " + i)
                }
                if (!onPage) verify(choice.topY - 35 * choice.unit > findChild(library, "readyHomeTile-0").height + library.height * 0.1)
            }
        }

        function test_newDisksJoinWithoutMovingTheFocus() {
            library.libraryModel = shelf(question([], -1))
            verify(library.installChoice.visible, "The question does not wait for the disks")
            library.libraryModel = shelf(question(four, 0))
            const first = card("a")
            library.libraryModel = shelf(question(four.concat([place("e", true)]), 0))
            compare(card("a"), first, "What is there stays")
            verify(card("e"))
        }

        function test_theAnimationIsShortAndTurnsAround() {
            library.libraryModel = shelf(question(four, 0), {reduceMotion: false})
            const choice = library.installChoice
            verify(choice.turned < 1)
            tryVerify(() => choice.turned > 0.2 && card("d").opacity < 1, 1000)
            const before = card("a").opacity
            library.libraryModel = shelf(null, {reduceMotion: false})
            verify(choice.visible, "It leaves the way it came")
            verify(card("a").opacity >= before - 0.3, "From where it was, without a jump")
            tryCompare(choice, "turned", 0, 1000)
            tryVerify(() => !choice.visible && !card("a"), 1000)
            compare(findChild(library, "readyHomeTitle").parent.opacity, 1)
        }

        function test_theOverlaysAboveKeepTheirKeys() {
            library.libraryModel = shelf(question(four, 0))
            library.searchOpen = true
            keyClick(Qt.Key_Right)
            compare(sent("install-focus").length, 0)
        }

        function test_theBumpersChangeTheTabOfTheShelf() {
            library.libraryModel = shelf(question(four, 0))
            keyClick(Qt.Key_PageUp)
            verifySent("hub-tab", "home")
        }

        function test_theGamePageAsksInItsOwnPlace() {
            library.libraryModel = page(null)
            const options = findChild(library, "readyGameOptions"), primary = findChild(library, "readyGamePrimary")
            const at = options.x
            library.libraryModel = page(question(four, 0))
            const choice = library.installChoice
            verify(choice.page && choice.visible)
            compare(options.x, at)
            compare(findChild(primary, "readyGameInstallHere").opacity, 1)
            compare(options.Accessible.name, "Indietro")
            const last = card("a").mapToItem(library, 0, 0)
            verify(last.x >= 32 && last.x + card("a").width < options.mapToItem(library, 0, 0).x)
            keyClick(Qt.Key_PageDown)
            verifySent("install-focus", "c")
            keyClick(Qt.Key_Down)
            verifySent("install-stop", "here")
            keyClick(Qt.Key_Left)
            verifySent("install-stop", "back")
            keyClick(Qt.Key_Escape)
            verifySent("install-close", "")
            compare(sent("back").length, 0, "The page stays")
            const place = card("d")
            if (place.mapToItem(choice, 0, 0).x + 20 < choice.end) {
                mouseClick(place, 20, 20)
                verifySent("install-place", "d")
            }
            mouseClick(primary)
            verifySent("game-primary", "demo0")
            mouseClick(options)
            verifySent("game-options", "demo0")
            library.libraryModel = page(null)
            verify(!choice.visible)
            keyClick(Qt.Key_Escape)
            verifySent("back", "")
        }
    }
}

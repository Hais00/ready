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
    ReadyMarquee { id: marquee; width: 150; height: 44; size: 17 }
    TestCase {
        name: "LaunchFailure"
        when: windowShown
        readonly property string reason: "Il runtime Wine Linux ha perso il collegamento con la scheda grafica durante la creazione della finestra."

        function item(i, failure) {
            const value = {id: "game.demo" + i, gameID: "demo" + i, gameIndex: i, primary: "Gioca", title: "Game " + i,
                           installed: true, active: false, loading: false, initials: "G" + i}
            return failure ? Object.assign(value, {failure: failure}) : value
        }
        function model(tab, failure, still) {
            return {page: "library", icons: {}, cards: [], libraryTab: tab, hubIndex: 0, reduceMotion: still,
                    libraryItems: [item(0, failure), item(1)]}
        }
        function init() {
            library.libraryModel = model("home", "", true)
            library.inputActive = true
            library.inputKind = "Mouse"
            library.keyboardFocus = ""
            library.forceActiveFocus()
            library.outbound = []
        }

        function test_theButtonTurnsRedAndTriesAgain_data() {
            return [{tag: "home", tab: "home"}, {tag: "browse", tab: "browse"}]
        }
        function test_theButtonTurnsRedAndTriesAgain(data) {
            const button = findChild(library, "readyHomePrimary")
            library.libraryModel = model(data.tab, "", true)
            tryVerify(() => button.color.r > 0.8 && button.color.g > 0.8)
            verify(!findChild(button, "readyFailureText"))
            library.libraryModel = model(data.tab, reason, true)
            const words = findChild(button, "readyFailureText")
            verify(words)
            compare(words.text, reason)
            verify(button.color.r > 0.6 && button.color.g < 0.35 && button.color.b < 0.35)
            verify(button.Accessible.name.indexOf(reason) > 0)
            mouseClick(button)
            const commands = library.outbound.filter(entry => entry.name === "hub-primary")
            compare(commands.length, 1)
            compare(commands[0].value, "game.demo0")
            library.libraryModel = model(data.tab, "", true)
            tryVerify(() => !findChild(button, "readyFailureText"))
        }

        function test_theDetailPageShowsItToo() {
            const data = Object.assign(model("browse", reason, true), {page: "game", activeGame: "demo0",
                cards: [{id: "demo0", title: "Game 0"}],
                gameDetail: {title: "Game 0", primaryTitle: "Gioca", primaryEnabled: true, primaryFailure: reason}})
            library.libraryModel = data
            const button = findChild(library, "readyGamePrimary")
            tryVerify(() => button.visible)
            compare(findChild(button, "readyFailureText").text, reason)
            verify(button.color.r > 0.6 && button.color.g < 0.35)
            library.outbound = []
            mouseClick(button)
            compare(library.outbound.filter(entry => entry.name === "game-primary").length, 1)
        }

        function test_onlyLongWordsMove() {
            marquee.still = false
            marquee.text = "Errore"
            wait(50)
            verify(!marquee.moving)
            compare(marquee.travel, 0)
            marquee.text = reason
            verify(marquee.moving)
            tryVerify(() => marquee.travel > 20, 4000)
            marquee.still = true
            compare(marquee.travel, 0)
            verify(!marquee.moving)
        }
    }
}

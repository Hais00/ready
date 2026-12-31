// SPDX-License-Identifier: GPL-3.0-only
// QT_QPA_PLATFORM=offscreen QT_QUICK_BACKEND=software qmltestrunner -input tests/tst_launch.qml
import QtQuick
import QtTest
import ".."

Item {
    width: 1280
    height: 720
    ReadyLibrary { id: library; anchors.fill: parent }
    TestCase {
        name: "LaunchArtwork"
        when: windowShown

        function test_modelReload() {
            const motion = {id: "launch-1", gameID: "one", duration: 0.1, returning: false}
            const card = {id: "one", title: "Game", placeholder: "#101010"}
            const detail = {title: "Game", summary: "Example", description: "", primaryTitle: "Play"}
            const hero = {source: "data:image/x-portable-pixmap;base64," +
                          Qt.btoa("P3\n2 1\n255\n242 77 32 242 77 32\n"), width: 2, height: 1}
            const base = {page: "game", activeGame: "one", cards: [card], gameHero: hero,
                          gameDetail: detail, icons: {}, gameHeroAspectFit: false, running: []}
            library.libraryModel = base
            library.libraryModel = Object.assign({}, base, {launchMotion: motion})
            tryCompare(library, "launchProgress", 1)
            const item = findChild(library, "readyGameHero")
            tryVerify(() => grabImage(library).red(600, 150) > 160)
            const first = grabImage(library).pixel(600, 150)
            // While the game starts, refresh the running list and temporarily remove its card.
            for (let i = 0; i < 5; i++) {
                library.libraryModel = Object.assign({}, base, {
                    cards: i % 2 ? [card] : [], running: [card], launchMotion: motion
                })
                waitForRendering(library, 100)
                compare(library.launchProgress, 1)
                verify(item.visible)
                compare(item.width, library.width)
                compare(item.height, library.height)
                compare(grabImage(library).pixel(600, 150), first)
            }
            library.libraryModel = {page: "library", cards: [], icons: {}}
            tryCompare(library, "launchingGame", false)
            verify(!item.visible)
        }
    }
}

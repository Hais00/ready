// SPDX-License-Identifier: GPL-3.0-only
pragma ComponentBehavior: Bound
import QtQuick
import QtTest
import ".."

Item {
    id: monitor
    width: 1440
    height: 810

    ReadyHome { id: home; anchors.fill: parent }
    SignalSpy { id: actions; target: home; signalName: "action" }

    TestCase {
        name: "LibraryHome"
        when: windowShown
        readonly property string sample: "data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR4nGPgCDjwHwADlAIYh/r2lwAAAABJRU5ErkJggg=="

        function game(i) {
            return {id: "game.demo" + i, title: "Game " + i, primary: "Play", gameIndex: i, installed: true, initials: "G"}
        }

        function init() {
            home.reduceMotion = true
            home.widgets = false
            home.selected = 0
            home.progress = 1
            home.model = {libraryItems: [game(0), game(1), {id: "nav.browser", web: "browser", title: "Browser", primary: "Open"}]}
            actions.clear()
        }

        function test_boundedRailAndGeometry() {
            home.model = {libraryItems: Array.from({length: 4000}, (_, i) => game(i))}
            verify(home.visibleCount < 22)
            const selected = findChild(home, "readyHomeTile-0")
            verify(selected)
            compare(selected.x, 128)
            compare(selected.y, 94)
            compare(selected.width, 168)
            compare(selected.height, 252)
            const neighbour = findChild(home, "readyHomeTile-1")
            verify(neighbour)
            compare(neighbour.x, 308)
            compare(neighbour.y, selected.y)
            compare(neighbour.width, 108)
            compare(neighbour.height, 162)
            verify(findChild(home, "readyHomeTile-60") === null)
            home.selected = 900
            tryVerify(() => !!findChild(home, "readyHomeTile-900"))
            verify(findChild(home, "readyHomeTile-0") === null)
            verify(findChild(home, "readyHomeTile-960") === null)
        }

        function test_appsAreSquareAndGamesAreCovers() {
            tryVerify(() => !!findChild(home, "readyHomeTile-2"))
            const tile = findChild(home, "readyHomeTile-2")
            compare(tile.width, 108)
            compare(tile.height, 108)
            compare(tile.y, findChild(home, "readyHomeTile-0").y)
            compare(tile.x, 128 + 168 + 12 + 108 + 12)
            // The space below an application is not part of it.
            verify(home.pointsAtControl(450, 190) && !home.pointsAtControl(450, 230))
            verify(home.pointsAtControl(330, 230), "a cover is taller")
            home.selected = 2
            compare(tile.x, 128)
            compare(tile.width, 168)
            compare(tile.height, 168)
            compare(findChild(home, "readyHomeTile-1").x, 128 - 12 - 108)
            verify(home.pointsAtControl(290, 250) && !home.pointsAtControl(302, 250))
        }

        // InterfaceScaleTests.swift has the same rows: a page in points, the
        // interface size, then the row's top, both tile widths and its height.
        function test_theRowGrowsWithTheInterfaceSize() {
            for (const [width, height, factor, top, big, small, tall] of [
                [1440, 810, 1, 94, 168, 108, 252], [1800, 1012, 0.8, 117, 168, 108, 252],
                [960, 540, 1.5, 77, 135, 87, 203], [1920, 1080, 1, 125, 224, 144, 336],
                [1280, 720, 1.5, 84, 188, 121, 282], [960, 540, 2, 77, 135, 87, 203],
                [783, 539, 1.15, 77, 109, 70, 164], [2560, 1440, 1, 167, 277, 178, 416]]) {
                monitor.width = width
                monitor.height = height
                home.model = {interfaceFactor: factor, libraryItems: [game(0), game(1), game(2)]}
                tryVerify(() => !!findChild(home, "readyHomeTile-1"))
                const selected = findChild(home, "readyHomeTile-0"), next = findChild(home, "readyHomeTile-1")
                const place = width + "x" + height + " at " + factor
                compare([selected.y, selected.width, next.width, selected.height], [top, big, small, tall], place)
                const title = findChild(home, "readyHomeTitle"), primary = findChild(home, "readyHomePrimary")
                const label = title.mapToItem(home, 0, 0), button = primary.mapToItem(home, 0, 0)
                verify(label.y > selected.y + selected.height, place)
                verify(label.y + title.height <= button.y, place)
                verify(button.y + primary.height <= height, place)
                verify(home.pointsAtControl(selected.x + 3, selected.y + selected.height - 3), place)
                verify(!home.pointsAtControl(selected.x + selected.width + 3, selected.y + 10), place)
            }
            monitor.width = 1440
            monitor.height = 810
        }

        function test_picturesFollowTheMonitorsDensity() {
            home.model = {icons: {"dock-globe": sample}, libraryItems: [{id: "nav.browser", web: "browser", title: "Browser"}]}
            const tile = findChild(home, "readyHomeTile-0")
            const picture = findChild(tile, "readyHomePicture")
            compare(picture.sourceSize.width, 336)
            home.density = 4
            compare(picture.sourceSize.width, 672)
            home.density = 1
        }

        function test_titleKeepsItsBaselineAndHasNoCopyBesideTheRow() {
            const title = findChild(home, "readyHomeTitle")
            const baseline = title.y + title.baselineOffset
            const size = title.font.pixelSize
            home.model = {libraryItems: [Object.assign(game(0),
                {title: "An unusually long name that cannot fit in the available width of this page"})]}
            verify(title.font.pixelSize < size)
            verify(Math.abs(title.y + title.baselineOffset - baseline) <= 1.5)
            const rail = findChild(home, "readyHomeRail")
            for (let i = 0; i < rail.children.length; ++i) verify(rail.children[i].text === undefined)
        }

        function test_webPageBackdropStaysUnderItsOwnPage() {
            home.model = {libraryItems: [{id: "nav.web", web: "web-a", title: "Site", active: true}],
                          libraryHeroID: "nav.web", libraryHero: {source: sample}}
            tryVerify(() => home.coversBackdrop, 4000)
            // Opening the page: its picture holds while the row dissolves.
            home.soft = true
            home.artProgress = 1
            home.reduceMotion = false
            home.progress = 0.5
            const rail = findChild(home, "readyHomeRail"), details = findChild(home, "readyHomeDetails")
            try {
                verify(rail.layer.enabled && details.layer.enabled)
                compare(rail.opacity, 0.5)
                verify(Math.abs(rail.y) <= 14 && details.y <= 14, "both dissolve almost in place")
                verify(home.coversBackdrop)
            } finally {
                home.soft = false
                home.artProgress = Qt.binding(() => home.progress)
            }
            home.progress = 1
            verify(!rail.layer.enabled && !details.layer.enabled)
        }

        function test_pointerCommands() {
            tryVerify(() => !!findChild(home, "readyHomeTile-1"))
            verify(home.pointsAtControl(150, 112))
            verify(home.pointsAtControl(340, 112))
            verify(!home.pointsAtControl(50, 385))
            mouseClick(home, 340, 112)
            compare(Array.from(actions.signalArguments.pop()), ["hub-select", "game.demo1"])
            mouseClick(home, 150, 112)
            compare(Array.from(actions.signalArguments.pop()), ["hub-primary", "game.demo0"])
            mouseClick(home, 150, 112, Qt.RightButton)
            compare(Array.from(actions.signalArguments.pop()), ["hub-options", "game.demo0"])
            mouseClick(findChild(home, "readyHomePrimary"))
            compare(Array.from(actions.signalArguments.pop()), ["hub-primary", "game.demo0"])
            mouseClick(findChild(home, "readyHomeMore"))
            compare(Array.from(actions.signalArguments.pop()), ["hub-more", "game.demo0"])
            home.progress = 0.4
            verify(!home.pointsAtControl(150, 112))
        }

        function test_gradientAndArtworkAreCompositedOnlyWhileFading() {
            const picture = findChild(home,"readyHomeArtwork")
            tryCompare(home,"artOpacity",0)
            try {
                home.opacity = 0.5
                verify(!picture.layer.enabled)
                home.model = {libraryItems:[game(0)],libraryHeroID:"game.demo0",
                              libraryHero:{source:sample,width:1,height:1}}
                tryCompare(home,"artOpacity",1)
                verify(picture.layer.enabled)
                home.opacity = 1
                verify(!picture.layer.enabled)
                home.opacity = 0.25
                verify(picture.layer.enabled)
                home.widgets = true
                verify(!picture.layer.enabled)
            } finally { home.opacity = 1 }
        }

        function test_artworkFollowsSelectionAndWidgets() {
            home.reduceMotion = false
            home.model = ({})
            tryCompare(home, "artOpacity", 0)
            const data = {libraryItems: [game(0), game(1)], libraryHeroID: "game.demo0", libraryHero: {source: sample}}
            home.model = data
            verify(!home.coversBackdrop)
            tryVerify(() => home.coversBackdrop, 4000)
            home.selected = 1
            home.model = Object.assign({}, data, {libraryHeroID: "game.demo1"})
            tryVerify(() => home.coversBackdrop, 4000)
            home.widgets = true
            verify(!home.coversBackdrop)
            verify(!findChild(home, "readyHomeDetails").visible)
        }

        // Two different pictures, one point each.
        function picture(color) {
            return "data:image/svg+xml;utf8,<svg xmlns='http://www.w3.org/2000/svg' width='8' height='4'><rect width='8' height='4' fill='" + color + "'/></svg>"
        }

        function test_nothingStandsInForTheRightArtwork() {
            home.reduceMotion = false
            const pictures = findChild(home, "readyHomePictures")
            const items = [game(0), game(1), game(2)]
            const show = (id, source) => home.model = {libraryItems: items, libraryHeroID: id, libraryHero: {source: source}}
            show("game.demo0", picture("red"))
            tryVerify(() => home.coversBackdrop, 4000)
            // The selection moves first, its picture follows a little later.
            home.selected = 1
            home.model = {libraryItems: items}
            wait(150)
            verify(home.awaitsArt)
            verify(home.coversBackdrop, "the shader does not flash between two pictures")
            show("game.demo1", picture("lime"))
            let least = 1
            for (let i = 0; i < 30; ++i) { wait(15); least = Math.min(least, home.artOpacity) }
            compare(least, 1)
            // One that takes longer leaves the shader, not somebody else's picture.
            home.selected = 2
            home.model = {libraryItems: items}
            tryVerify(() => !pictures.solid, 1500)
            compare(home.artOpacity, 0)
            // It may also arrive while the old one is still leaving.
            for (const pause of [40, 120, 200, 260, 280]) {
                home.selected = 1
                show("game.demo1", picture("lime"))
                tryVerify(() => home.coversBackdrop, 4000)
                home.selected = 2
                home.model = {libraryItems: items, libraryHeroAbsent: "game.demo2"}
                wait(pause)
                show("game.demo2", picture("blue"))
                tryVerify(() => home.coversBackdrop, 4000)
                tryVerify(() => String(pictures.newest().source).includes("blue") && pictures.newest().opacity === 1)
                home.model = {libraryItems: items}
                tryVerify(() => !pictures.solid, 1500)
            }
            show("game.demo2", picture("blue"))
            tryVerify(() => home.coversBackdrop, 4000)
            // No picture at all: no waiting.
            home.selected = 0
            home.model = {libraryItems: items, libraryHeroAbsent: "game.demo0"}
            wait(60)
            verify(!home.coversBackdrop)
            tryCompare(home, "artOpacity", 0, 1500)
        }

        function test_aQuickRunEndsWithItsOwnPicture() {
            home.reduceMotion = false
            const pictures = findChild(home, "readyHomePictures")
            const items = [0, 1, 2, 3, 4, 5, 6, 7].map(game)
            const colors = ["red", "lime", "blue", "yellow", "cyan", "white", "gray", "orange"]
            const show = i => {
                home.selected = i
                home.model = {libraryItems: items, libraryHeroID: "game.demo" + i, libraryHero: {source: picture(colors[i])}}
            }
            show(0)
            tryVerify(() => home.coversBackdrop, 4000)
            for (let i = 1; i < 8; ++i) { show(i); wait(40); compare(home.artOpacity, 1) }
            tryVerify(() => pictures.children.filter(child => child.source !== undefined).length === 1, 4000)
            const last = pictures.children.filter(child => child.source !== undefined)[0]
            verify(String(last.source).includes("orange"))
            compare(last.opacity, 1)
        }

        function test_emptyActions() {
            home.model = ({})
            mouseClick(findChild(home, "readyHomePrimary"))
            compare(Array.from(actions.signalArguments.pop()), ["import", ""])
            home.model = {query: "fixture"}
            mouseClick(findChild(home, "readyHomePrimary"))
            compare(Array.from(actions.signalArguments.pop()), ["search", ""])
        }
    }
}

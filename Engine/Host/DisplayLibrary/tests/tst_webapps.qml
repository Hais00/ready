// SPDX-License-Identifier: GPL-3.0-only
import QtQuick
import QtTest
import ".."

Item {
    width: 1200
    height: 720
    ReadyLibrary { id: library; anchors.fill: parent }
    TestCase {
        name: "WebApps"
        when: windowShown
        function init() {
            const apps = ["browser", "web-chat"].map(id =>
                ({id: "nav." + id, web: id, title: id, active: false, installed: true, primary: "Open"}))
            library.pointerY = 280
            library.libraryModel = {page: "library", icons: {}, cards: [],
                libraryItems: apps, reduceMotion: true}
            library.inputActive = true
            library.forceActiveFocus()
            library.pixelSize = Qt.binding(() => Qt.size(library.width, library.height))
            library.outbound = []
        }
        function test_stopSharingOnMonitor() {
            const stop = findChild(library, "readyStopDisplayShare")
            verify(!!stop)
            verify(!stop.visible)
            library.libraryModel = Object.assign({}, library.libraryModel, {sharingDisplay: true})
            tryVerify(() => stop.visible)
            library.outbound = []
            mouseClick(stop)
            verify(library.outbound.some(command => command.name === "web-stop-sharing"))
            library.libraryModel = Object.assign({}, library.libraryModel, {sharingDisplay: false})
            tryVerify(() => !stop.visible)
        }

        function test_homeAndMedia() {
            for (let i = 0; i < 2; ++i) {
                const service = ["browser", "web-chat"][i]
                tryVerify(() => !!findChild(library, "readyHomeTile-" + i))
                const item = findChild(library, "readyHomeTile-" + i)
                verify(item.visible)
                if (i > 0) {
                    mouseClick(item)
                    compare(library.outbound.pop().name, "hub-select")
                    compare(library.hubIndex, i)
                }
                mouseClick(item)
                const open = library.outbound.pop()
                compare(open.name, "hub-primary")
                compare(open.value, "nav." + service)
            }
            const player = findChild(library, "readyWebPlayback")
            verify(!player.visible)
            library.libraryModel = {page: "library", icons: {}, cards: [], playback: {
                service: "browser", title: "Test", playing: true, previous: true, next: false}}
            verify(player.visible)
            mouseClick(findChild(library, "webMedia.toggle"))
            const action = library.outbound.pop()
            compare(action.name, "web-media")
            compare(action.value, "toggle")
            const n = library.outbound.length
            mouseClick(findChild(library, "webMedia.next"))
            compare(library.outbound.length, n)

            // Controller: open the picker from the header row and choose.
            library.libraryModel = {page: "library", icons: {}, cards: [], libraryItems: [], playback: {
                service: "browser", title: "Test", playing: true, previous: true, next: true},
                mediaSources: [{id: "browser", title: "Test", source: "Browser", playing: true},
                               {id: "web-a", title: "Clip", source: "Example", playing: false}]}
            const ids = library.headerTargets().map(target => target.id)
            verify(ids.indexOf("media.sources") === ids.indexOf("media.next") + 1)
            library.keyboardFocus = "media.sources"
            library.navigateHome(Qt.Key_Return, 0, false, true)
            verify(findChild(library, "readyMediaSources").visible)
            compare(library.keyboardFocus, "media.source.browser")
            library.navigateHome(Qt.Key_Down, 1, false, false)
            compare(library.keyboardFocus, "media.source.web-a")
            library.navigateHome(Qt.Key_Return, 0, false, true)
            const chosen = library.outbound.pop()
            compare(chosen.name, "web-media-source")
            compare(chosen.value, "web-a")
            verify(!findChild(library, "readyMediaSources").visible)
            compare(library.keyboardFocus, "media.sources")
        }
        function test_homeBlursTheOutgoingPage() {
            const viewport = findChild(library, "readyWebSurface")
            const web = {service: "web-a", token: "t", surface: "/test"}
            const home = {page: "library", icons: {}, cards: [], reduceMotion: false,
                libraryItems: [{id: "nav.web-a", web: "web-a", title: "Site", active: true, mood: [0.5, 0, -0.5, 1]}]}
            library.libraryModel = Object.assign({}, home, {reduceMotion: true})
            library.libraryModel = {page: "web", icons: {}, cards: [], reduceMotion: true, web: web}
            compare(library.webProgress, 1)
            library.outbound = []
            library.libraryModel = Object.assign({}, home, {web: web})
            verify(library.leavingWeb && viewport.visible && viewport.layer.enabled)
            verify(viewport.z < 0 && !viewport.receivesInput)
            tryVerify(() => library.webProgress === 0 && !viewport.visible, 2000)
            verify(!viewport.layer.enabled)
            verify(!library.outbound.some(item => item.name === "web-input"))
            const backdrop = findChild(library, "readyColorBackdrop")
            tryVerify(() => Math.abs(backdrop.place.x - 0.5) < 0.001 && Math.abs(backdrop.place.w - 1) < 0.001, 3000)
            const flow = backdrop.flow
            library.libraryModel = Object.assign({}, home, {unread: 3})
            compare(backdrop.flow, flow, "an unrelated update does not move the shader")
            library.libraryModel = Object.assign({}, home, {reduceMotion: true})
        }
        function test_browserAndSavedSite() {
            const viewport = findChild(library, "readyWebSurface")
            const bar = findChild(library, "readyBrowserBar")
            library.libraryModel = {page:"web", icons:{}, reduceMotion:true, cards:[],
                web:{service:"browser", token:"page", start:true}}
            tryVerify(() => bar.visible && bar.opacity > 0.99)
            compare(viewport.y, 60)
            tryVerify(() => library.outbound.some(item => item.value === "page,size,1200,660,1200,660"))
            mouseClick(bar,600,30)
            compare(library.outbound.pop().value, "page,bar,0.5,0.5,0,0")
            mouseClick(viewport,600,330)
            compare(library.outbound.pop().value, "page,address,0,0,0,0")
            library.pointerY = 3
            verify(!findChild(library, "readyWebTray").visible)
            library.libraryModel = {page:"web", icons:{}, reduceMotion:true, cards:[],
                web:{service:"web-test", token:"installed", surface:"/test"}}
            verify(!bar.visible)
            compare(viewport.y,0)
            compare(viewport.height,720)
            mouseClick(viewport,600,360)
            verify(library.outbound.some(item => item.value === "installed,down,0.5,0.5,0,0"))
        }
        // The launcher moves the controller: the client only draws its place.
        function test_controllerFocusInTheTray() {
            const page = {service: "web-chat", token: "pad", surface: "/test", back: true}
            const show = focus => {
                library.libraryModel = {page: "web", cards: [], icons: {}, reduceMotion: true,
                    web: Object.assign(focus ? {tray: focus} : {}, page)}
            }
            show("")
            const tray = findChild(library, "readyWebTray")
            tryVerify(() => !tray.visible)
            show("back")
            tryVerify(() => tray.visible && tray.opacity > 0.99)
            verify(findChild(library, "webCommand.back").highlighted)
            verify(!findChild(library, "webCommand.home").highlighted)
            // The client leaves the page's keys to the launcher.
            library.inputKind = "Controller"
            library.outbound = []
            keyClick(Qt.Key_Right)
            keyClick(Qt.Key_Return)
            verify(!library.outbound.some(item => item.name === "web-control"))
            library.inputKind = ""
            show("home")
            verify(findChild(library, "webCommand.home").highlighted)
            show("")
            tryVerify(() => !tray.visible)
        }
        function test_viewportAndPointer() {
            const viewport = findChild(library, "readyWebSurface")
            verify(!viewport.visible)
            library.libraryModel = {page: "web", cards: [], icons: {}, web: {
                service: "web-chat", token: "check", surface: "/test"}}
            verify(viewport.visible)
            tryVerify(() => library.outbound.some(item => item.name === "web-input" && item.value === "check,size,1200,720,1200,720"))
            compare(viewport.x, 0)
            compare(viewport.y, 0)
            compare(viewport.width, library.width)
            compare(viewport.height, library.height)
            mouseClick(viewport, 600, 360)
            verify(library.outbound.some(item => item.value === "check,down,0.5,0.5,0,0"))
            verify(library.outbound.some(item => item.value === "check,up,0.5,0.5,0,0"))
            const tray = findChild(library, "readyWebTray")
            verify(!tray.visible)
            library.pointerY = 5
            tryVerify(() => tray.visible && tray.opacity > 0.99)
            mouseClick(findChild(library, "webCommand.reload"))
            compare(library.outbound.pop().value, "reload")
            keyClick(Qt.Key_Escape)
            const home = library.outbound.pop()
            compare(home.name, "web-control")
            compare(home.value, "home")
            library.inputActive = false
            library.outbound = []
            mouseClick(viewport)
            compare(library.outbound.length, 0)
        }
        // The page's picture has exactly the monitor's pixels, and its layout
        // the size in points. The bar above it ends on a whole pixel.
        function test_aPageHasTheMonitorsPixels() {
            const sent = value => library.outbound.some(item => item.name === "web-input" && item.value === value)
            library.pixelSize = Qt.size(2400, 1440)
            library.libraryModel = {page: "web", cards: [], icons: {}, interfaceFactor: 1.5, web: {
                service: "web-chat", token: "check", surface: "/test"}}
            tryVerify(() => sent("check,size,1200,720,2400,1440"))
            // The user changes the interface's size: only the pixels per point change.
            library.outbound = []
            library.pixelSize = Qt.size(1650, 990)
            tryVerify(() => sent("check,size,1200,720,1650,990"))
            library.outbound = []
            library.libraryModel = {page: "web", cards: [], icons: {}, web: {service: "browser", token: "page", surface: "/test"}}
            const viewport = findChild(library, "readyWebSurface")
            tryVerify(() => library.outbound.some(item => item.value.startsWith("page,size,1200,")))
            fuzzyCompare(viewport.y * 1.375, 83, 0.0001)
            fuzzyCompare(viewport.height * 1.375, 907, 0.0001)
            tryVerify(() => library.outbound.some(item => item.value.startsWith("page,size,") && item.value.endsWith(",1650,907")))
            library.outbound = []
            mouseClick(viewport, 600, viewport.height / 2)
            const place = library.outbound.find(item => item.value.startsWith("page,down,")).value.split(",").map(Number)
            fuzzyCompare(place[2], 0.5, 0.001)
            fuzzyCompare(place[3], 0.5, 0.001)
        }
    }
}

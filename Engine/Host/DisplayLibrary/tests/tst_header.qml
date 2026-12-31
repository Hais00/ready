// SPDX-License-Identifier: GPL-3.0-only
import QtQuick
import QtTest
import ".."
import "../ReadyStrings.js" as Tr

Item {
    id: screen
    width: 1200
    height: 100
    property var commands: []

    ReadyHeader {
        id: header
        width: screen.width
        height: 84
        pointerY: 100
        shownTime: "19:35"
        onAction: (name, value) => screen.commands.push({name, value})
    }

    Component {
        id: headerComponent
        ReadyHeader { height: 84 }
    }

    TestCase {
        name: "Header"
        when: windowShown

        function init() {
            screen.commands = []
            screen.width = 1200
            header.width = Qt.binding(() => screen.width)
            header.pointerY = 100
            header.pointerX = 0
            header.model = {page: "library", libraryTab: "home", reduceMotion: true}
            header.progress = 1
            header.controlsOpen = false
            header.keyboardFocus = ""
            tabs()[0].label = Tr.t("Home")
            tabs()[1].label = Tr.t("Sfoglia")
            tabs()[2].label = Tr.t("Social")
            header.socialPage = false
            header.settingsPage = false
            mouseMove(header, 1, 80)
            header.model = {page: "library", libraryTab: "home", icons: {}, unread: 2}
        }

        function tabs() {
            return [findChild(header, "nav.library"), findChild(header, "nav.browse"), findChild(header, "nav.friends")]
        }

        function checkUnderline(indicator, tab) {
            const label = findChild(tab, tab.objectName + ".label")
            fuzzyCompare(indicator.x, tab.x + label.x, 0.6)
            fuzzyCompare(indicator.width, label.width, 0.1)
            compare(indicator.height, 2.5)
            verify(indicator.visible)
        }

        function test_captionEffectIsReleasedAfterStartup() {
            const instance = createTemporaryObject(headerComponent, screen,
                {width:900,model:{page:"library",libraryTab:"home"}})
            const captions = findChild(instance,"readyLibraryCaptions")
            tryCompare(captions,"prepareBlur",false)
            verify(!captions.layer.enabled)
            compare(captions.opacity,1)
            instance.model = {page:"library",libraryTab:"browse",unread:1}
            verify(!captions.prepareBlur && !captions.layer.enabled)
        }

        function test_centeredTabHitAreas() {
            const [home, browse, social] = tabs()
            const indicator = findChild(header, "hubTabUnderline")
            header.model = {page: "library", libraryTab: "home", reduceMotion: true}
            for (const width of [400, 590, 790, 1200, 1600]) {
                header.width = width
                const centers = tabs().map(tab => tab.x + tab.width / 2)
                for (const tab of tabs()) {
                    const label = findChild(tab, tab.objectName + ".label")
                    verify(!findChild(tab, tab.objectName + ".hover"))
                    fuzzyCompare(label.x + label.width / 2, tab.width / 2, 0.6)
                    compare(tab.height, 40)
                    verify(!label.truncated)
                    verify(tab.width > label.width && tab.width <= label.width + 24)
                    compare(tab.y + tab.height / 2, width < 590 ? 23 : 40)
                    verify(header.pointsAtControl(tab.x + tab.width / 2, tab.y + tab.height / 2))
                }
                verify(home.x + home.width < browse.x && browse.x + browse.width < social.x)
                verify(!header.pointsAtControl((home.x + home.width + browse.x) / 2, home.y + 20))
                verify(!header.pointsAtControl((browse.x + browse.width + social.x) / 2, home.y + 20))
                mouseMove(browse)
                tryCompare(browse, "hovered", true)
                fuzzyCompare(indicator.center, browse.centerX, 0.1)
                fuzzyCompare(indicator.width, browse.activeTextWidth, 0.1)
                verify(home.selected && !browse.selected)
                header.keyboardFocus = "nav.library"
                checkUnderline(indicator, home)
                mouseMove(header, 1, 80)
                header.keyboardFocus = "nav.browse"
                fuzzyCompare(indicator.center, browse.centerX, 0.1)
                verify(home.selected && !browse.selected)
                header.model = {page: "library", libraryTab: "browse", reduceMotion: true}
                compare(tabs().map(tab => tab.x + tab.width / 2), centers)
                verify(!home.selected && browse.selected)
                header.keyboardFocus = ""
                header.model = {page: "library", libraryTab: "home", reduceMotion: true}
            }
        }

        function test_pointerAndControllerShareOneMarker() {
            const [home, browse] = tabs()
            const indicator = findChild(header, "hubTabUnderline")
            verify(!indicator.visible)
            mouseMove(home)
            checkUnderline(indicator, home)
            mouseMove(browse)
            tryVerify(() => indicator.moving && indicator.center > home.centerX && indicator.center < browse.centerX)
            const center = indicator.center
            const width = indicator.width
            header.keyboardFocus = "nav.library"
            fuzzyCompare(indicator.center, center, 0.1)
            fuzzyCompare(indicator.width, width, 0.1)
            tryCompare(indicator, "moving", false)
            checkUnderline(indicator, home)
            verify(home.selected && !browse.selected)
            const tool = findChild(header, "nav.settings")
            header.keyboardFocus = tool.actionID
            tryCompare(indicator, "moving", false)
            fuzzyCompare(indicator.center, tool.x + tool.width / 2, 0.1)
            compare(indicator.width, tool.width - 16)
            compare(tool.border.width, 0)
            header.keyboardFocus = ""
            tryCompare(indicator, "moving", false)
            fuzzyCompare(indicator.center, browse.centerX, 0.1)
            compare(screen.commands.length, 0)
            mouseMove(header, 1, 80)
            verify(!indicator.moving)
            tryVerify(() => !indicator.visible)
            fuzzyCompare(indicator.center, browse.centerX, 0.1)
        }

        function test_crossingGapsAndActivatingDoesNotRestartTheSlide() {
            const [home, browse] = tabs()
            const indicator = findChild(header, "hubTabUnderline")
            mouseMove(browse)
            tryCompare(indicator, "moving", false)
            verify(browse.hovered && !home.hovered)
            const gap = Math.round((home.x + home.width + browse.x) / 2)
            mouseMove(header, gap, 40)
            verify(!home.hovered && !browse.hovered)
            verify(!indicator.moving)
            mouseMove(findChild(header,"nav.settings"))
            tryVerify(() => indicator.moving)
            tryCompare(indicator, "moving", false)
            const settings = findChild(header,"nav.settings")
            fuzzyCompare(indicator.center, settings.x + settings.width / 2, 0.1)
            mouseMove(browse)
            tryCompare(indicator,"moving",false)
            mouseClick(browse)
            header.model = {page: "library", libraryTab: "browse"}
            verify(!indicator.moving)
            checkUnderline(indicator, browse)
            compare(screen.commands.length, 1)
            compare(screen.commands[0].value, "browse")
        }

        function test_markerFollowsPlaybackAndIgnoresDisabledCommands() {
            header.model = {page: "library", libraryTab: "home", reduceMotion:true,
                            playback: {service:"web-music", previous:false, next:true}}
            const indicator = findChild(header, "hubTabUnderline")
            const player = findChild(header, "readyWebPlayback")
            for (const id of ["toggle","next"]) {
                const button = findChild(header,"webMedia." + id)
                mouseMove(button)
                fuzzyCompare(indicator.center, player.x + button.x + button.width / 2, 0.1)
                compare(indicator.width, id === "toggle" ? 20 : 16)
            }
            header.keyboardFocus = "media.previous"
            verify(!indicator.visible)
            header.keyboardFocus = "media.open"
            const open = findChild(header, "webMedia.open")
            fuzzyCompare(indicator.center, player.x + open.x + open.width / 2, 0.1)
            header.controlsOpen = true
            verify(!indicator.visible)
        }

        function test_translatedAndLongLabels() {
            const [home, browse, social] = tabs()
            const localized = Object.values(Tr.tables).map(table =>
                [table.Home || "Home", table.Sfoglia || "Sfoglia", table.Social || "Social"])
            localized.push(["Willkommen in der Bibliothek", "Durchsuchen der vollständigen Spielesammlung", "Freunde und Unterhaltungen"])
            for (const width of [280, 400, 589, 590, 790, 900, 1600]) {
                header.width = width
                header.model = {page: "library", libraryTab: "browse", reduceMotion: true, unread: 100,
                                playback: {service: "web-music"}}
                header.keyboardFocus = "nav.browse"
                for (const [homeLabel, browseLabel, socialLabel] of localized) {
                    home.label = homeLabel
                    browse.label = browseLabel
                    social.label = socialLabel
                    verify(home.width > 0 && browse.width > 0 && social.width > 0)
                    verify(home.x + home.width < browse.x && browse.x + browse.width < social.x)
                    const badge = findChild(header, "nav.friends.badge")
                    verify(badge.visible && badge.x + badge.width <= header.width)
                    for (const name of ["toolbar.record", "nav.settings", "readyWebPlayback"]) {
                        const control = findChild(header, name)
                        if (control.visible) {
                            verify(badge.x + badge.width <= control.x || social.y + social.height <= control.y,
                                   name + " at " + width + ": " + socialLabel)
                        }
                    }
                    checkUnderline(findChild(header, "hubTabUnderline"), browse)
                }
            }
        }

        function test_underlineMotion() {
            const [home, browse] = tabs()
            const indicator = findChild(header, "hubTabUnderline")
            const startup = createTemporaryObject(headerComponent, screen,
                {width: 900, model: {page: "library", libraryTab: "browse"}})
            verify(startup)
            verify(!findChild(startup, "hubTabUnderline").visible)
            verify(!indicator.visible && home.selected && !browse.selected)
            header.model = {page:"library",libraryTab:"browse"}
            verify(!indicator.visible && browse.selected && !home.selected)
            header.model = {page:"library",libraryTab:"home"}
            header.keyboardFocus = "nav.library"
            checkUnderline(indicator, home)
            const homeX = indicator.x
            const homeWidth = indicator.width
            header.keyboardFocus = "nav.browse"
            compare(indicator.x, homeX)
            compare(indicator.width, homeWidth)
            tryVerify(() => indicator.x > homeX && indicator.x < browse.x && indicator.width !== homeWidth, 150)
            const midX = indicator.x
            const midWidth = indicator.width
            header.keyboardFocus = "nav.library"
            compare(indicator.x, midX)
            compare(indicator.width, midWidth)
            tryCompare(indicator, "x", homeX)
            checkUnderline(indicator, home)
            header.keyboardFocus = "nav.browse"
            header.model = {page:"library",libraryTab:"browse"}
            header.width = 700
            checkUnderline(indicator, browse)
            header.keyboardFocus = "nav.library"
            header.model = {page: "library", libraryTab: "home", reduceMotion: true}
            checkUnderline(indicator, home)
            header.keyboardFocus = ""
            verify(!indicator.visible)
            header.model = {page:"session",libraryTab:"browse"}
            verify(!indicator.visible && browse.selected)
        }

        function test_toolsShareOneRowAndOneGlyphSize() {
            const glyphs = {}
            for (const name of ["record.circle", "gearshape", "speaker.wave.2.fill", "bluetooth", "bluetooth.slash", "wifi"])
                glyphs["header-" + name] = "qrc:/" + name
            header.model = {page: "library", icons: glyphs, unread: 7, recording: {recording: false, busy: false, enabled: true}}
            const row = ["toolbar.record", "nav.settings", "toolbar.audio", "toolbar.bluetooth", "toolbar.wifi"].map(name => findChild(header, name))
            for (const name of ["toolbar.browser", "nav.import", "nav.search"]) compare(findChild(header, name), null)
            for (let i = 0; i < row.length; ++i) {
                verify(row[i].visible)
                compare(row[i].y + row[i].height / 2, 40)
                if (i) compare(row[i].x - row[i - 1].x, 46)
                const glyph = findChild(row[i], row[i].objectName + ".glyph")
                compare(glyph.width, 32)
                compare(glyph.y + glyph.height / 2, row[i].height / 2)
            }
            const record = findChild(header, "toolbar.record")
            compare(record.iconKey, "record.circle")
            header.model = {page: "library", icons: glyphs, unread: 0, recording: {recording: true, busy: false, enabled: true}}
            verify(record.enabled)
            header.model = {page: "library", icons: glyphs, unread: 0, recording: {recording: false, busy: true, enabled: false}}
            compare(record.iconKey, "record.circle")
            verify(!record.enabled)
        }

        // The numbers of HeaderTools.swift: closer together below 946 points.
        function test_toolsStandCloserInANarrowWindow() {
            const names = ["toolbar.wifi", "toolbar.bluetooth", "toolbar.audio", "nav.settings", "toolbar.record"]
            const wifi = findChild(header, "toolbar.wifi")
            for (const [width, pitch, size, middle] of [[330, 36, 34, 61], [589, 36, 34, 61], [640, 36, 34, 40], [945, 36, 34, 40], [946, 46, 38, 40], [1920, 46, 38, 40]]) {
                header.width = width
                compare(wifi.x + wifi.width / 2, width - 129)
                for (let i = 0; i < names.length; ++i) {
                    const tool = findChild(header, names[i])
                    verify(tool.visible)
                    compare(tool.width, size)
                    compare(tool.x + tool.width / 2, width - 129 - pitch * i)
                    compare(tool.y + tool.height / 2, middle)
                }
                verify(findChild(header, "toolbar.record").x >= 0)
            }
        }

        function test_bluetoothShowsWhenItIsOff() {
            const tool = findChild(header, "toolbar.bluetooth")
            compare(tool.iconKey, "bluetooth")
            compare(tool.Accessible.name, "Bluetooth")
            header.model = {page: "library", bluetoothOff: true}
            compare(tool.iconKey, "bluetooth.slash")
            verify(tool.Accessible.name !== "Bluetooth" && tool.enabled)
            // In its open panel it is not here as well.
            const glyph = name => findChild(header, name + ".glyph").visible
            header.openTool = 1
            verify(!glyph("toolbar.bluetooth") && glyph("toolbar.wifi") && glyph("nav.settings") && glyph("toolbar.record"))
            header.openTool = -1
            verify(glyph("toolbar.bluetooth"))
        }

        function record(state) { header.model = Object.assign({}, header.model, {page: "library", recording: Object.assign({enabled: true}, state)}) }
        function now() { return Date.now() / 1000 }

        // RecordingTimer.swift says the same.
        function test_theSecondsBeforeAndTheTimeAfter() {
            const begin = 1766000000
            for (const [after, text] of [[0, "5"], [0.5, "5"], [1, "4"], [2.2, "3"], [3.99, "1"], [5, "1"], [7, "1"]])
                compare(header.recordingTime({until: begin + 5}, begin + after), text)
            for (const [after, text] of [[-1, "0:00"], [0, "0:00"], [0.99, "0:01"], [59.5, "0:59"], [754, "12:34"], [3599, "59:59"], [3753, "1:02:33"], [36000, "10:00:00"]])
                compare(header.recordingTime({recording: true, since: begin}, begin + after), text)
            compare(header.recordingTime({starting: true, busy: true}, begin), "0:00")
            compare(header.recordingTime({busy: true}, begin), "")
            compare(header.recordingTime({}, begin), "")
        }

        function test_theRedHoldsTheTimeAndStops() {
            const tool = findChild(header, "toolbar.record"), red = findChild(header, "toolbar.record.red"), digits = findChild(header, "toolbar.record.digits")
            const glyph = findChild(header, "toolbar.record.glyph"), right = tool.x + tool.width, left = tool.x, home = header.toolCenter(4)
            // mapToItem cuts the fraction of the point it gets.
            const edgeOf = (item, x) => item.mapToItem(header, 0, 0).x + x
            const player = findChild(header, "readyWebPlayback")
            header.model = {page: "library", playback: {service: "web-music", title: "Test", playing: false}}
            verify(player.visible)
            const edge = player.x + player.width
            record({until: now() + 5})
            compare(header.timerText, "5")
            compare(digits.text, "5")
            tryVerify(() => header.timerWay > 0.3 && header.timerWay < 1)
            fuzzyCompare(edgeOf(glyph, glyph.width / 2), home, 0.01)
            tryCompare(header, "timerWay", 1)
            tryCompare(red, "opacity", 1)
            tryVerify(() => Math.abs(red.width - 47.6) < 0.1)
            fuzzyCompare(red.height, 28, 0.01)
            fuzzyCompare(edgeOf(red, red.width), home + 14, 0.01)
            fuzzyCompare(tool.x + tool.width, right, 0.01)
            tryCompare(header, "timerText", "4", 1500)
            // The press goes to the launcher, which knows what it means now.
            screen.commands = []
            mouseClick(tool, 8, tool.height / 2)
            compare(screen.commands.pop().name, "record-toggle")
            // More digits: the red grows to the left, and the player with it.
            record({starting: true, busy: true, enabled: false})
            compare(digits.text, "0:00")
            verify(!tool.enabled)
            compare(tool.opacity, 1)
            fuzzyCompare(red.opacity, 1, 0.01)
            tryVerify(() => Math.abs(red.width - 71.5) < 0.1)
            record({recording: true, since: now() - 754})
            compare(digits.text, "12:34")
            tryVerify(() => Math.abs(red.width - 81.1) < 0.1)
            fuzzyCompare(edgeOf(red, red.width), home + 14, 0.01)
            verify(edgeOf(digits, 0) > edgeOf(red, 0) + 6 && edgeOf(digits, digits.width) < home - 6)
            fuzzyCompare(player.x + player.width, edge - (81.1 - 14 - 19), 0.2)
            tryCompare(digits, "text", "12:35", 1500)
            fuzzyCompare(red.width, 81.1, 0.1)
            record({recording: true, since: now() - 3600})
            tryVerify(() => Math.abs(red.width - 95.5) < 0.1)
            record({})
            tryCompare(header, "timerWay", 0)
            tryCompare(red, "opacity", 0)
            compare(glyph.opacity, 1)
            compare(findChild(header, "toolbar.record.time").opacity, 0)
            tryCompare(tool, "x", left)
            compare(player.x + player.width, edge)
        }

        function test_withoutRoomTheRedHoldsOnlyTheTime() {
            const tool = findChild(header, "toolbar.record"), digits = findChild(header, "toolbar.record.digits"), red = findChild(header, "toolbar.record.red")
            for (const [width, playback, wide] of [[340, false, false], [560, false, true], [640, false, false], [900, false, true], [900, true, false], [1240, true, true]]) {
                header.width = width
                header.model = {page: "library", playback: playback ? {service: "web-music", title: "Test", playing: false} : {}}
                record({recording: true, since: now() - 754})
                tryCompare(header, "timerWay", 1)
                compare(header.timerWide, wide, width + " " + playback)
                compare(findChild(header, "readyWebPlayback").visible, playback)
                verify(red.width < findChild(header, "nav.settings").x + 10 - tool.x)
                if (!wide) {
                    compare(header.timerRoom, 0)
                    fuzzyCompare(digits.mapToItem(red, digits.width / 2, 0).x, red.width / 2, 0.6)
                }
                record({})
                tryCompare(header, "timerWay", 0)
            }
        }

        function test_socialIsATabWithItsCount() {
            const [home, browse, social] = tabs()
            const captions = findChild(header, "readyLibraryCaptions")
            const badge = findChild(header, "nav.friends.badge")
            const label = findChild(social, "nav.friends.label")
            const places = tabs().map(tab => tab.centerX)
            for (const [count, text, width] of [[1, "1", 14], [42, "42", 18], [100, "99+", 23]]) {
                header.model = {page: "library", libraryTab: "home", unread: count}
                verify(badge.visible)
                compare(badge.height, 14)
                compare(badge.width, width)
                compare(badge.children[0].text, text)
                // Upper right of the word, whatever its weight is.
                verify(badge.x >= social.x + label.x + label.width && badge.x < social.x + social.width)
                verify(badge.y + badge.height / 2 < social.y + social.height / 2)
                verify(badge.x + badge.width <= captions.width)
            }
            // Opening Social only moves the selection.
            header.socialPage = true
            header.model = {page: "social", libraryTab: "browse", unread: 0}
            verify(!badge.visible)
            verify(social.selected && !home.selected && !browse.selected)
            verify(captions.enabled && !captions.layer.enabled)
            compare(captions.opacity, 1)
            compare(tabs().map(tab => tab.centerX), places)
            mouseClick(browse)
            compare(screen.commands.pop().value, "browse")
            // Settings dissolves the row as it was.
            header.socialPage = false
            header.settingsPage = true
            header.model = {page: "settings", libraryTab: "browse"}
            verify(social.selected && !captions.enabled)
            header.settingsPage = false
            header.model = {page: "library", libraryTab: "browse"}
            verify(browse.selected && !social.selected)
        }

        function test_commandsAndCompactWidths() {
            const names = ["nav.library", "nav.browse", "nav.friends", "nav.settings", "toolbar.record",
                           "toolbar.audio", "toolbar.bluetooth", "toolbar.wifi"]
            const expected = ["hub-tab", "hub-tab", "social", "settings", "record-toggle", "audio-controls", "bluetooth-controls", "wifi-controls"]
            for (let i = 0; i < names.length; ++i) {
                const control = findChild(header, names[i])
                verify(control && control.visible)
                mouseClick(control)
                compare(screen.commands[screen.commands.length - 1].name, expected[i])
            }
            compare(screen.commands[0].value, "home")
            compare(screen.commands[1].value, "browse")
            compare(screen.commands[2].value, "")
            for (const width of [400, 560, 619, 740, 900, 1200]) {
                header.width = width
                const social = findChild(header, "nav.friends")
                for (const key of ["nav.settings", "toolbar.record", "toolbar.audio", "toolbar.bluetooth", "toolbar.wifi"]) {
                    const tool = findChild(header, key)
                    if (tool.visible) {
                        verify(social.x + social.width <= tool.x || social.y + social.height <= tool.y)
                    }
                }
            }
        }

        function test_fullscreenWebTray() {
            header.model = {page: "web", web: {service: "web-chat", back: true}}
            verify(!header.webTrayVisible)
            verify(!findChild(header, "readyOverlayHeader").visible)
            header.pointerY = 8
            tryVerify(() => header.webTrayVisible)
            const home = findChild(header, "webCommand.home")
            const close = findChild(header, "webCommand.close")
            tryVerify(() => home && close && home.visible && home.x < close.x)
            const point = home.mapToItem(header, home.width / 2, home.height / 2)
            verify(header.pointsAtControl(point.x, point.y))
            mouseClick(home)
            compare(screen.commands[screen.commands.length - 1].name, "web-control")
            compare(screen.commands[screen.commands.length - 1].value, "home")
            const forward = findChild(header, "webCommand.forward")
            verify(!forward.enabled)
            header.pointerY = 90
            tryVerify(() => !header.webTrayVisible, 2500)
            verify(!header.pointsAtControl(point.x, point.y))
        }

        function test_mediaWidgetHasNoBoxAndSeeks() {
            const now = Date.now() / 1000
            header.model = {page: "library", libraryTab: "home", reduceMotion: true, icons: {},
                playback: {service: "browser", title: "Synthetic tone", artist: "Ready", source: "youtube.com", symbol: "globe",
                           playing: false, previous: false, next: true, seekable: true, position: 50,
                           duration: 200, rate: 1, stamp: now}}
            const player = findChild(header, "readyWebPlayback")
            verify(player.visible)
            compare(player.color, undefined)
            compare(player.border, undefined)
            compare(findChild(header, "webMedia.title").text, "Synthetic tone")
            compare(findChild(header, "webMedia.subtitle"), null)
            compare(findChild(header, "webMedia.title").color, Qt.color("white"))
            const progress = findChild(header, "webMedia.progress")
            // Icon, title and buttons share the center line of the tools.
            const tool = findChild(header, "nav.settings")
            const middle = tool.y + tool.height / 2
            for (const name of ["webMedia.icon", "webMedia.toggle", "webMedia.next"]) {
                const item = findChild(header, name)
                compare(player.y + item.y + item.height / 2, middle, name)
            }
            // Title and time together are as tall as the icon beside them.
            const icon = findChild(header, "webMedia.icon")
            const title = findChild(header, "webMedia.title")
            const line = findChild(header, "webMedia.line")
            compare(icon.width, 22)
            verify(title.y < icon.y && title.y + title.height > icon.y)
            compare(progress.y + line.y + line.height, icon.y + icon.height)
            verify(!title.truncated && title.y + title.height <= progress.y + line.y + 1)
            const untimed = Object.assign({}, header.model)
            untimed.playback = Object.assign({}, header.model.playback, {duration: 0})
            const timed = header.model
            header.model = untimed
            compare(player.y + title.y + title.height / 2, middle)
            header.model = timed
            compare(findChild(header, "webMedia.toggle").height, tool.height)
            const elapsed = findChild(header, "webMedia.elapsed")
            fuzzyCompare(elapsed.width, Math.round(progress.width * 0.25), 1)
            verify(!findChild(header, "webMedia.clock").running, "no clock while paused")
            mouseClick(progress, progress.width / 2, progress.height / 2)
            const seek = screen.commands[screen.commands.length - 1]
            compare(seek.name, "web-media")
            fuzzyCompare(Number(seek.value.slice(5)), 0.5, 0.01)
            compare(findChild(header, "webMedia.previous").enabled, false)
            header.model = {page: "library", playback: {service: "web-music", title: "A", artist: "Music", source: "Music",
                            playing: true, duration: 0}}
            verify(!progress.visible)
            verify(!findChild(header, "webMedia.clock").running, "no clock without a duration")
            header.model = {page: "library", playback: {service: "web-music", title: "A", playing: true, duration: 100,
                            position: 1, rate: 1, stamp: Date.now() / 1000}}
            verify(findChild(header, "webMedia.clock").running)
            fuzzyCompare(findChild(header, "webMedia.clock").interval, 1000 * 100 / progress.width, 1)
            header.width = 900
            verify(player.visible && player.labelWidth >= 64)
            // Without a session the widget leaves no gap.
            header.width = 1200
            const browse = findChild(header, "nav.browse")
            const withPlayer = header.tabEnd
            header.model = {page: "library", libraryTab: "home"}
            verify(!player.visible)
            verify(header.tabEnd > withPlayer)
        }

        function test_mediaWidgetFollowsItsTitle() {
            const player = findChild(header, "readyWebPlayback")
            const title = findChild(header, "webMedia.title")
            const line = findChild(header, "webMedia.line")
            const icon = findChild(header, "webMedia.icon")
            const [home, browse, social] = tabs()
            header.width = 1240
            function play(name, more) {
                header.model = {page: "library", libraryTab: "home", reduceMotion: true, playback: Object.assign(
                    {service: "web-music", title: name, playing: false, duration: 235, position: 124}, more || {})}
                verify(player.visible)
                compare(title.horizontalAlignment, Text.AlignHCenter)
                // One block: the title is centered above the line.
                compare(title.x, 32)
                compare(title.width, player.labelWidth)
                compare(line.width, title.width)
                compare(player.width, 32 + title.width + 8 + 96)
                return player.width
            }
            const longest = "A title that is much longer than the room that the header can give to any song"
            const narrow = play("Nonstop")
            compare(title.width, 120)
            verify(title.contentWidth < title.width && !title.truncated)
            const next = findChild(header, "webMedia.next")
            const edge = player.x + player.width, control = player.x + next.x, tab = social.x
            const middle = play("Don't Stop the Party (Radio)")
            compare(title.width, Math.ceil(title.contentWidth) + 1)
            verify(!title.truncated)
            const wide = play(longest)
            verify(title.truncated)
            compare(wide, 420)
            verify(narrow < middle && middle < wide)
            for (const name of ["Nonstop", longest]) {
                play(name)
                compare(player.x + player.width, edge, "the controls stay in place")
                compare(player.x + next.x, control)
                compare(social.x, tab, "the tabs stay in place")
            }
            compare(player.x + icon.x, player.x)
            // Without a time line a short title needs no more than its own room.
            play("A", {duration: 0})
            compare(title.width, 64)
            // A narrow header shortens the title, not the controls.
            header.width = 900
            play(longest)
            verify(title.truncated && title.width >= 64 && title.width < 120)
            verify(social.x + social.width <= player.x)
        }

        function test_mediaSourcePicker() {
            header.model = {page: "library", libraryTab: "home", reduceMotion: true, icons: {},
                playback: {service: "browser", title: "Video", source: "youtube.com", playing: true, duration: 0},
                mediaSources: [{id: "browser", title: "Video", source: "youtube.com", playing: true},
                               {id: "web-music", title: "Song", source: "Music", playing: false}]}
            const button = findChild(header, "webMedia.sources")
            const panel = findChild(header, "readyMediaSources")
            verify(button.visible && !panel.visible)
            mouseClick(button)
            verify(panel.visible)
            verify(header.pointsAtControl(panel.x + 20, panel.y + 20))
            mouseClick(findChild(header, "webMedia.source.web-music"))
            const pick = screen.commands[screen.commands.length - 1]
            compare(pick.name, "web-media-source")
            compare(pick.value, "web-music")
            verify(!panel.visible && !header.sourcesOpen)
            header.sourcesOpen = true
            header.model = {page: "library", playback: {service: "browser", title: "Video", playing: true},
                            mediaSources: []}
            verify(!header.sourcesOpen && !button.visible)
        }

        function test_playerAndExit() {
            header.model = {page: "session", playback: {service: "web-music", title: "Test", playing: false}}
            const player = findChild(header, "readyWebPlayback")
            verify(player.visible)
            for (const width of [900, 1024, 1240]) {
                header.width = width
                verify(player.visible)
                const browse = findChild(header, "nav.browse")
                const record = findChild(header, "toolbar.record")
                verify(record.visible && player.x + player.width < header.toolsLeft && header.toolsLeft <= record.x)
                verify(browse.x + browse.width < player.x)
            }
            header.width = 1200
            mouseClick(findChild(header, "webMedia.toggle"))
            compare(screen.commands[screen.commands.length - 1].name, "web-media")
            compare(screen.commands[screen.commands.length - 1].value, "toggle")
            header.progress = 0
            const bar = findChild(header, "readyOverlayHeader")
            compare(bar.y, -84)
            verify(!bar.visible)
            verify(!header.pointsAtControl(66, 40))
        }
    }
}

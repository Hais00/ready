// SPDX-License-Identifier: GPL-3.0-only
pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Effects
import "ReadyStrings.js" as Tr

Item {
    id: header
    property var model: ({})
    property string keyboardFocus: ""
    property bool navigating: keyboardFocus !== ""
    property bool controlsOpen: false
    readonly property alias toolRow: row
    readonly property alias rowOpacity: standard.opacity
    readonly property alias rowY: standard.y
    // Its icon is in its open panel, not here.
    property int openTool: -1
    // The icons and the clock give their place to an open panel, and are back
    // when its name and its switch have left. ControlStage has these times.
    property real toolsShown: 1
    onControlsOpenChanged: {
        handover.stop()
        handoverPause.duration = controlsOpen || reduceMotion ? 0 : 230
        handoverLevel.to = controlsOpen ? 0 : 1
        handoverLevel.duration = reduceMotion ? 150 : controlsOpen ? 160 : 180
        handover.start()
    }
    SequentialAnimation {
        id: handover
        PauseAnimation { id: handoverPause }
        NumberAnimation {
            id: handoverLevel
            target: header; property: "toolsShown"
            easing.type: Easing.BezierSpline; easing.bezierCurve: [0.2, 0.7, 0.25, 1, 1, 1]
        }
    }
    property real progress: 1
    property bool settingsPage: false
    // The arrow of Settings while the pointer or the focus is on it.
    property rect backFrame: Qt.rect(0, 0, 0, 0)
    property bool socialPage: false
    // Home, Browse and Social share the tabs. Only Settings replaces them.
    property real captionOpacity: settingsPage ? 0 : 1
    property real pointerX: width / 2
    property real pointerY: height / 2
    property string shownTime: ""
    signal action(string name, string value)

    readonly property var icons: model.icons || ({})
    readonly property var web: model.web || ({})
    readonly property var playback: model.playback || ({})
    readonly property var sources: model.mediaSources || []
    readonly property var siteIcons: model.siteIcons || ({})
    property bool sourcesOpen: false
    onSourcesChanged: if (sources.length < 2) sourcesOpen = false
    onShowPlayerChanged: if (!showPlayer) sourcesOpen = false
    // Elapsed time is extrapolated from one sample. The clock below ticks
    // once per visible pixel of the bar, and only while playing.
    property real mediaNow: Date.now()
    readonly property real elapsedFraction: {
        const p = playback
        if (!(p.duration > 0)) return 0
        const elapsed = p.playing ? p.position + Math.max(0, mediaNow / 1000 - p.stamp) * (p.rate || 1) : p.position
        return Math.max(0, Math.min(1, elapsed / p.duration))
    }
    function symbolIcon(name) { return icons[name || "globe"] || icons["dock-" + (name || "globe")] || "" }
    // Between Home and a page the header dissolves almost in place.
    property bool soft: false
    property real travel: height
    readonly property bool webOpen: model.page === "web" && !!model.web
    // The launcher moves the controller between the page and its toolbar.
    readonly property string trayFocus: webOpen && web.service !== "browser" ? web.tray || "" : ""
    readonly property bool webTrayVisible: webOpen && web.service !== "browser" && (trayRevealed || trayFocus !== "")
    // The row of tools, counted from the clock towards the tabs. Same numbers
    // as HeaderTools.swift: 46 points between centers, or 36 in a narrow
    // window, all on one line.
    readonly property bool stacked: width < 590
    readonly property bool wide: !!playback.service && width >= 900
    readonly property bool showRecord: stacked ? width >= 330 : width >= 640
    readonly property real toolPitch: width < 946 ? 36 : 46
    readonly property list<string> toolNames: ["toolbar.wifi", "toolbar.bluetooth", "toolbar.audio", "nav.settings", "toolbar.record"]
    function toolCenter(index) { return width - 129 - toolPitch * index }
    readonly property real toolsLeft: toolCenter(showRecord ? 4 : 3) - 19 - timerRoom

    // The recording button while it counts down and while it records. Its red
    // reaches out to the left and holds the time beside the square that stops
    // it. Without that room it holds only the time, in small digits.
    // RecordingTimer.swift has the same numbers.
    readonly property var recording: model.recording || ({})
    property string timerText: ""
    readonly property bool timerOpen: timerText !== ""
    readonly property bool timerWide: showRecord && toolCenter(4) - 19
        - (stacked ? 8 : tabStart + 320 + (wide ? 242 : 0)) >= 72
    // The digits have one width, so that no second moves anything.
    readonly property real timerWidth: {
        const colons = timerText.split(":").length - 1, digits = timerText.length - colons
        return timerWide ? digits * 9.61 + colons * 4.7 : digits * 7.28 + colons * 3.68
    }
    // From the middle of the glyph to the left end of the red.
    readonly property real timerReach: !timerOpen ? 10 : timerWide ? 13 + timerWidth + 11 : Math.max(14, timerWidth)
    property real timerLeft: timerReach
    // 0: as large as the glyph. 1: the button.
    property real timerWay: timerOpen ? 1 : 0
    readonly property real timerRoom: timerWide ? Math.max(0, timerLeft - 19) : 0
    component Way: NumberAnimation { duration: 420; easing.type: Easing.BezierSpline; easing.bezierCurve: [0.4, 0, 0.25, 1, 1, 1] }
    Behavior on timerWay { enabled: !header.reduceMotion; Way {} }
    Behavior on timerLeft { enabled: !header.reduceMotion; Way {} }
    function recordingTime(state, now) {
        if (state.until) return String(Math.max(1, Math.ceil(state.until - now - 0.02)))
        if (state.starting) return "0:00"
        if (!state.recording || !state.since) return ""
        const seconds = Math.max(0, Math.floor(now - state.since + 0.02))
        const two = value => String(value).padStart(2, "0")
        return seconds < 3600 ? Math.floor(seconds / 60) + ":" + two(seconds % 60)
            : Math.floor(seconds / 3600) + ":" + two(Math.floor(seconds / 60) % 60) + ":" + two(seconds % 60)
    }
    function readRecording() {
        const now = Date.now() / 1000
        const text = recordingTime(recording, now)
        timerText = text
        second.stop()
        const left = recording.until ? recording.until - now : recording.recording && recording.since ? recording.since - now : NaN
        if (isNaN(left) || !showRecord) return
        const part = left - Math.floor(left)
        second.interval = Math.ceil(1000 * (part > 0.02 ? part : part + 1))
        second.start()
    }
    onRecordingChanged: readRecording()
    onShowRecordChanged: readRecording()
    Timer { id: second; onTriggered: header.readRecording() }
    readonly property real tabStart: Math.round(width * 0.048)
    readonly property real tabCenterY: stacked ? 23 : 40
    readonly property int tabFontSize: Math.round(Math.min(30, Math.max(19, width * 0.020)))
    readonly property string selectedTab: socialPage ? "social"
        : settingsPage ? departingTab
        : !model.page || model.page === "library" || model.page === "session" ? model.libraryTab || "home" : ""
    // The tabs dissolve into Settings with the selection that they had.
    property string departingTab: "home"
    onSelectedTabChanged: if (!settingsPage && selectedTab) departingTab = selectedTab
    readonly property bool reduceMotion: !!model.reduceMotion
    // The widest widget, so that no title moves a tab.
    readonly property real tabEnd: stacked ? width - tabStart
        : (showPlayer && player.visible ? player.edge - player.available : toolsLeft)
    // Room for the count beside Social, so that it never moves a tab.
    readonly property real tabSpace: Math.max(0, tabEnd - tabStart - 26)
    readonly property real tabWidth: homeTab.preferredWidth + browseTab.preferredWidth + socialTab.preferredWidth
    readonly property real tabGap: Math.min(Math.min(48, Math.max(28, width * 0.031)),
        Math.max(Math.min(4, tabSpace / 2), (tabSpace - tabWidth) / 2))
    readonly property real tabScale: tabWidth > 0 ? Math.min(1, (tabSpace - 2 * tabGap) / tabWidth) : 1
    readonly property real tabPadding: Math.min(tabStart, 12, Math.max(0, tabGap / 2 - 2))
    readonly property real toolSize: toolPitch < 38 ? 34 : 38
    readonly property real toolY: (stacked ? 61 : 40) - toolSize / 2
    readonly property bool showPlayer: !webOpen && wide
    readonly property var webButtons: [
        {id: "home", icon: "house.fill", title: Tr.t("Home"), enabled: true},
        {id: "back", icon: "chevron.left", title: Tr.t("Indietro"), enabled: !!web.back},
        {id: "forward", icon: "chevron.right", title: Tr.t("Avanti"), enabled: !!web.forward},
        {id: "reload", icon: "arrow.clockwise", title: Tr.t("Ricarica"), enabled: true},
        {id: "browser", icon: "safari", title: Tr.t("Apri nel browser"), enabled: true},
        {id: "close", icon: "xmark", title: Tr.t("Chiudi"), enabled: true}
    ]
    readonly property var playerButtons: [
        {id: "previous", icon: "backward.end.fill", title: Tr.t("Brano precedente"), enabled: !!playback.previous},
        {id: "toggle", icon: playback.playing ? "pause.fill" : "play.fill",
            title: playback.playing ? Tr.t("Pausa") : Tr.t("Riproduci"), enabled: true},
        {id: "next", icon: "forward.end.fill", title: Tr.t("Brano successivo"), enabled: !!playback.next}
    ]

    property bool trayRevealed: false
    property string automaticTime: ""
    readonly property bool needsTime: visible && !webOpen && !shownTime && progress > 0
    function showClock() {
        clock.stop()
        if (!needsTime) return
        const now = new Date()
        automaticTime = Qt.formatTime(now, "hh:mm")
        clock.interval = 60050 - now.getTime() % 60000
        clock.start()
    }
    Component.onCompleted: showClock()
    onNeedsTimeChanged: showClock()

    Timer {
        id: clock
        onTriggered: header.showClock()
    }

    Timer {
        objectName: "webMedia.clock"
        running: header.showPlayer && player.visible && !!header.playback.playing && header.playback.duration > 0
            && header.progress > 0
        repeat: true
        interval: Math.max(250, Math.min(5000, 1000 * header.playback.duration
            / (header.playback.rate || 1) / Math.max(1, player.labelWidth)))
        onRunningChanged: header.mediaNow = Date.now()
        onTriggered: header.mediaNow = Date.now()
    }
    onPlaybackChanged: mediaNow = Date.now()

    Timer {
        id: dismissTray
        interval: 1400
        onTriggered: header.trayRevealed = false
    }

    function updateTray() {
        if (!webOpen || !visible) {
            dismissTray.stop()
            trayRevealed = false
        } else if (pointerY >= 0 && pointerY <= 18) {
            trayRevealed = true
            dismissTray.stop()
        } else if (webTrayVisible) {
            const overTray = pointerY <= tray.y + tray.height
                && pointerX >= tray.x && pointerX <= tray.x + tray.width
            if (overTray) dismissTray.stop()
            else if (!dismissTray.running) dismissTray.start()
        }
    }

    onPointerYChanged: updateTray()
    onPointerXChanged: updateTray()
    onWebOpenChanged: updateTray()
    onVisibleChanged: updateTray()

    function containsControl(item, x, y) {
        return item.visible && item.enabled && item.contains(item.mapFromItem(header, x, y))
    }

    function pointsAtControl(x, y) {
        if (!visible || !enabled) return false
        if (webOpen) {
            if (!webTrayVisible) return false
            for (let i = 0; i < trayTools.count; ++i) {
                if (containsControl(trayTools.itemAt(i), x, y)) return true
            }
            return false
        }
        if (progress <= 0) return false
        const fixed = [audio, bluetooth, wifi, settings, record, homeTab, browseTab, socialTab]
        if (fixed.some(item => containsControl(item, x, y))) return true
        if (controlsOpen) return false
        if (containsControl(mediaTitle, x, y) || containsControl(seekArea, x, y)
            || containsControl(sourcesButton, x, y) || containsControl(sourcesPanel, x, y)) return true
        for (let i = 0; i < mediaTools.count; ++i) {
            if (containsControl(mediaTools.itemAt(i), x, y)) return true
        }
        return false
    }

    component HeaderTool: Rectangle {
        id: tool
        required property string actionID
        required property string iconKey
        required property string label
        // Toolbar glyphs are drawn at one point size, centered on a square of
        // 32 points (HeaderGlyph.swift), so none is fitted to the button.
        readonly property string glyph: header.icons["header-" + iconKey] || ""
        // The glyph's way from the middle of the button.
        property real glyphX: 0
        property real glyphOpacity: 1
        signal activated()

        radius: 10
        color: highlighted ? "#19ffffff" : "transparent"
        border.width: highlighted ? 1 : 0
        border.color: "#65ffffff"
        // Only what has nothing to do is dim, not a header whose input is
        // elsewhere: on the Mac, or in an open panel.
        property bool available: true
        opacity: (available ? 1 : 0.34) * (actionID.startsWith("web.") ? 1 : header.toolsShown)
        readonly property bool highlighted: actionID.startsWith("web.") && enabled &&
            (header.trayFocus ? actionID === "web." + header.trayFocus : pointer.containsMouse)
        Accessible.role: Accessible.Button
        Accessible.name: label
        Accessible.onPressAction: if (enabled) activated()

        Image {
            objectName: tool.objectName + ".glyph"
            x: tool.glyphX + (tool.glyphX ? (parent.width - width) / 2 : Math.round((parent.width - width) / 2))
            y: Math.round((parent.height - height) / 2)
            opacity: tool.glyphOpacity
            visible: header.openTool < 0 || tool.actionID !== header.toolNames[header.openTool]
            width: tool.glyph ? 32 : 22
            height: width
            source: tool.glyph || header.symbolIcon(tool.iconKey)
            fillMode: Image.PreserveAspectFit
            asynchronous: true
            mipmap: true
        }

        MouseArea {
            id: pointer
            anchors.fill: parent
            hoverEnabled: true
            cursorShape: Qt.PointingHandCursor
            onClicked: tool.activated()
        }
    }

    component HubTab: Item {
        id: tab
        required property string menuID
        required property string value
        required property string label
        required property real slotX
        readonly property bool selected: header.selectedTab === value
        readonly property bool hovered: standard.pointsAt(tab)
        readonly property real preferredWidth: Math.max(activeMetrics.advanceWidth, inactiveMetrics.advanceWidth)
        readonly property real slotWidth: preferredWidth * header.tabScale
        readonly property real centerX: slotX + slotWidth / 2
        readonly property real activeTextWidth: Math.min(slotWidth, activeMetrics.advanceWidth)
        readonly property real textWidth: selected ? activeTextWidth : Math.min(slotWidth, inactiveMetrics.advanceWidth)

        x: centerX - width / 2
        y: header.tabCenterY - height / 2
        width: textWidth + 2 * header.tabPadding
        height: 40
        enabled: header.enabled && !header.controlsOpen && textWidth > 0
        Accessible.name: label
        Accessible.role: Accessible.PageTab
        Accessible.selected: selected
        Accessible.onPressAction: if (enabled) open()
        function open() {
            if (value === "social") header.action("social", "")
            else header.action("hub-tab", value)
        }

        TextMetrics {
            id: activeMetrics
            text: tab.label
            font.pixelSize: header.tabFontSize
            font.weight: Font.DemiBold
        }
        TextMetrics {
            id: inactiveMetrics
            text: tab.label
            font.pixelSize: header.tabFontSize
            font.weight: Font.Normal
            font.letterSpacing: 0.45
        }
        Text {
            objectName: tab.menuID + ".label"
            renderType: Text.NativeRendering
            width: tab.textWidth
            height: tab.height
            anchors.horizontalCenter: parent.horizontalCenter
            text: tab.label
            textFormat: Text.PlainText
            elide: Text.ElideRight
            horizontalAlignment: Text.AlignHCenter
            verticalAlignment: Text.AlignVCenter
            color: tab.selected ? "white" : "#c2ffffff"
            font: tab.selected ? activeMetrics.font : inactiveMetrics.font
        }
        MouseArea {
            id: pointer
            anchors.fill: parent
            hoverEnabled: true
            cursorShape: Qt.PointingHandCursor
            onClicked: tab.open()
        }
    }

    Rectangle {
        id: standard
        // Track the row as a whole. Separate MouseAreas can retain the
        // previous button's containsMouse after a click or a layout change.
        HoverHandler { id: rowPointer }
        function pointsAt(item) {
            const point = rowPointer.point.position
            return rowPointer.hovered && item.contains(item.mapFromItem(standard, point.x, point.y))
        }
        objectName: "readyOverlayHeader"
        visible: (!header.webOpen || header.progress > 0 && header.progress < 1) && header.progress > 0
        enabled: !header.webOpen
        width: header.width
        height: header.height
        y: -(header.soft ? header.travel : height) * (1 - header.progress)
        opacity: header.soft ? header.progress : 1
        layer.enabled: header.soft && visible && header.progress < 1 && !header.reduceMotion
        layer.effect: MultiEffect {
            autoPaddingEnabled: false
            blurEnabled: true
            blurMax: 32
            blur: (1 - header.progress) * 0.7
        }
        gradient: Gradient {
            GradientStop { position: 0; color: "#720e1015" }
            GradientStop { position: 0.58; color: "#240e1015" }
            GradientStop { position: 1; color: "#000e1015" }
        }

        Item {
            id: captions
            objectName: "readyLibraryCaptions"
            width: Math.min(header.width, socialTab.x + socialTab.width + 26)
            height: header.stacked ? 44 : 76
            visible: opacity > 0
            enabled: !header.settingsPage
            opacity: header.captionOpacity
            transform: Translate { y: -3 * (1 - captions.opacity) }
            // Prepare the small text effect during the initial shelf draw.
            // Otherwise Qt builds its blur passes on the first Settings click.
            property bool prepareBlur: true
            FrameAnimation {
                running: captions.prepareBlur && captions.visible && !header.reduceMotion
                onTriggered: if (currentFrame >= 2) captions.prepareBlur = false
            }
            layer.enabled: visible && (prepareBlur || opacity < 1) && !header.reduceMotion
            layer.effect: MultiEffect {
                blurEnabled: true
                blurMax: 32
                blur: 1 - captions.opacity * captions.opacity
            }

            HubTab {
                id: homeTab
                objectName: "nav.library"
                menuID: objectName
                value: "home"
                label: Tr.t("Home")
                slotX: header.tabStart
            }

            HubTab {
                id: browseTab
                objectName: "nav.browse"
                menuID: objectName
                value: "browse"
                label: Tr.t("Sfoglia")
                slotX: homeTab.slotX + homeTab.slotWidth + header.tabGap
            }

            HubTab {
                id: socialTab
                objectName: "nav.friends"
                menuID: objectName
                value: "social"
                label: Tr.t("Social")
                slotX: browseTab.slotX + browseTab.slotWidth + header.tabGap
            }

            Rectangle {
                // Same place as ReadySocialBadge in HeaderTools.swift.
                id: friendsBadge
                objectName: "nav.friends.badge"
                readonly property int count: header.model.unread || 0
                visible: count > 0
                x: socialTab.slotX + socialTab.slotWidth + 3
                y: header.tabCenterY - Math.round(header.tabFontSize * 0.4) - 7
                width: count > 99 ? 23 : count > 9 ? 18 : 14
                height: 14
                radius: 7
                color: "#e5e5e5"
                Text {
                    renderType: Text.NativeRendering
                    anchors.centerIn: parent
                    text: friendsBadge.count > 99 ? "99+" : String(friendsBadge.count)
                    color: "#171717"
                    font.pixelSize: 9
                    font.weight: Font.Bold
                }
            }
        }

        ReadyFocusLine {
            id: underline
            objectName: "hubTabUnderline"
            viewport: Qt.size(header.width, header.height)
            navigating: header.navigating
            animate: standard.visible && header.progress === 1 && !header.reduceMotion
            withinRow: {
                if (!rowPointer.hovered) return false
                const p = rowPointer.point.position
                if (captions.enabled && p.x >= homeTab.x && p.x < socialTab.x + socialTab.width &&
                    p.y >= homeTab.y && p.y < homeTab.y + homeTab.height) return true
                return p.x >= (header.showPlayer && player.visible ? player.x : header.toolsLeft)
                    && p.x < wifi.x + wifi.width && p.y >= wifi.y && p.y < wifi.y + wifi.height
            }
            readonly property real lineTop: header.stacked ? 37
                : header.tabCenterY + Math.max(22, Math.round(header.tabFontSize * 0.63) + 4)
            readonly property rect empty: Qt.rect(0, 0, 0, 0)
            function tabFrame(tab) {
                return Qt.rect(tab.centerX - tab.activeTextWidth / 2, lineTop, tab.activeTextWidth, 2.5)
            }
            function matches(item, key) {
                return !header.controlsOpen && item && item.visible && item.enabled &&
                    (header.navigating ? header.keyboardFocus === key : standard.pointsAt(item))
            }

            resting: empty
            pointed: {
                if (!standard.visible || !standard.enabled || header.progress < 1) return empty
                if (header.settingsPage && header.backFrame.width > 0)
                    return Qt.rect(header.backFrame.x + header.backFrame.width / 2 - 11, lineTop, 23, 2.5)
                for (const tab of [homeTab, browseTab, socialTab]) {
                    if (matches(tab, tab.menuID)) return tabFrame(tab)
                }
                // A panel that closes still has its blur over the others, and
                // its icon on the way: a line there would look like a second,
                // blurred icon.
                if (header.openTool >= 0) return empty
                for (const tool of [record, settings, audio, bluetooth, wifi]) {
                    if (!matches(tool, tool.actionID)) continue
                    const length = header.toolSize - 16
                    return Qt.rect(tool.x + (tool.width - length) / 2, header.stacked ? 79 : lineTop, length, 2.5)
                }
                if (header.showPlayer && player.visible && !header.sourcesOpen) {
                    if (matches(mediaTitle, "media.open")) {
                        const length = Math.max(16, mediaTitle.width - 24)
                        return Qt.rect(player.x + (mediaTitle.width - length) / 2, lineTop, length, 2.5)
                    }
                    for (let i = 0; i <= mediaTools.count; ++i) {
                        const button = i < mediaTools.count ? mediaTools.itemAt(i) : sourcesButton
                        if (!button || !matches(button, button.actionID)) continue
                        const length = button.actionID === "media.toggle" ? 20 : button.actionID === "media.sources" ? 12 : 16
                        return Qt.rect(player.x + button.x + (button.width - length) / 2, lineTop, length, 2.5)
                    }
                }
                return empty
            }
        }

        // The icons and the clock. An open panel shows them over its blur, so
        // that nothing of them is ever out of focus.
        Item {
            id: row
            anchors.fill: parent

            HeaderTool {
                id: audio
                objectName: "toolbar.audio"
                actionID: objectName
                iconKey: "speaker.wave.2.fill"
                label: Tr.t("Audio")
                x: header.toolCenter(2) - width / 2
                y: header.toolY
                width: header.toolSize; height: width
                onActivated: header.action("audio-controls", "")
            }

            HeaderTool {
                id: bluetooth
                objectName: "toolbar.bluetooth"
                actionID: objectName
                readonly property bool off: !!header.model.bluetoothOff
                iconKey: off ? "bluetooth.slash" : "bluetooth"
                label: off ? Tr.t("Bluetooth disattivato") : "Bluetooth"
                x: header.toolCenter(1) - width / 2
                y: header.toolY
                width: header.toolSize; height: width
                onActivated: header.action("bluetooth-controls", "")
            }

            HeaderTool {
                id: wifi
                objectName: "toolbar.wifi"
                actionID: objectName
                iconKey: "wifi"
                label: "Wi-Fi"
                x: header.toolCenter(0) - width / 2
                y: header.toolY
                width: header.toolSize; height: width
                onActivated: header.action("wifi-controls", "")
            }

            HeaderTool {
                id: settings
                objectName: "nav.settings"
                actionID: objectName
                iconKey: "gearshape"
                label: Tr.t("Impostazioni")
                x: header.toolCenter(3) - width / 2
                y: header.toolY
                width: header.toolSize; height: width
                enabled: header.enabled && !header.controlsOpen
                onActivated: header.action("settings", "")
            }

            HeaderTool {
                id: record
                objectName: "toolbar.record"
                actionID: objectName
                readonly property var recording: header.recording
                iconKey: "record.circle"
                label: recording.recording ? Tr.t("Termina registrazione")
                    : recording.until ? Tr.t("Annulla registrazione") : Tr.t("Avvia registrazione")
                visible: header.showRecord
                // The middle of the glyph, and then of the square, stays.
                readonly property real middle: width - header.toolSize / 2
                readonly property real extra: Math.max(0, header.timerLeft - header.toolSize / 2)
                x: header.toolCenter(4) - header.toolSize / 2 - extra
                y: header.toolY
                width: header.toolSize + extra; height: header.toolSize
                glyphX: extra / 2
                // The red stays whole while the file is written.
                glyphOpacity: (1 - red.opacity) * (recording.enabled !== false ? 1 : 0.34)
                enabled: header.enabled && !header.controlsOpen && recording.enabled !== false
                opacity: header.toolsShown
                onActivated: header.action("record-toggle", "")

                Rectangle {
                    id: red
                    objectName: "toolbar.record.red"
                    readonly property bool shown: header.timerOpen
                    x: record.middle - header.timerLeft
                    y: (record.height - height) / 2
                    width: header.timerLeft + 10 + 4 * header.timerWay
                    height: 20 + 8 * header.timerWay
                    radius: height / 2
                    color: "#ff453b"
                    clip: true
                    opacity: 0
                    onShownChanged: {
                        turnover.stop()
                        pause.duration = shown || header.reduceMotion ? 0 : 220
                        level.to = shown ? 1 : 0
                        level.duration = header.reduceMotion ? 150 : shown ? 160 : 200
                        turnover.start()
                    }
                    SequentialAnimation {
                        id: turnover
                        PauseAnimation { id: pause }
                        Way { id: level; target: red; property: "opacity" }
                    }

                    Rectangle {
                        visible: header.timerWide
                        x: header.timerLeft - 4
                        y: (parent.height - height) / 2
                        width: 8; height: 8
                        radius: 1.5
                        color: "white"
                    }
                    component Digits: Text {
                        renderType: Text.NativeRendering
                        // From the right end, which does not move.
                        x: header.timerLeft + (header.timerWide ? -13 - digits.space / 2 : (14 - digits.reach) / 2) - width / 2
                        y: (parent.height - height) / 2
                        color: "white"
                        font.pixelSize: header.timerWide ? 15 : 11
                        font.weight: Font.DemiBold
                        font.features: ({ "tnum": 1 })
                    }
                    Item {
                        id: digits
                        objectName: "toolbar.record.time"
                        anchors.fill: parent
                        readonly property alias text: time.text
                        // Those of the last text, also while it leaves.
                        property real space: 0
                        property real reach: 14
                        opacity: 0
                        states: State {
                            name: "open"
                            when: header.timerOpen
                            PropertyChanges { target: digits; opacity: 1 }
                        }
                        transitions: [
                            Transition {
                                to: "open"
                                SequentialAnimation {
                                    PauseAnimation { duration: header.reduceMotion ? 0 : 120 }
                                    NumberAnimation { property: "opacity"; duration: header.reduceMotion ? 150 : 240; easing.type: Easing.InOutQuad }
                                }
                            },
                            Transition {
                                to: ""
                                NumberAnimation { property: "opacity"; duration: header.reduceMotion ? 150 : 130; easing.type: Easing.OutQuad }
                            }
                        ]

                        Digits { id: last; opacity: 0 }
                        Digits { id: time; objectName: "toolbar.record.digits" }
                        // A second of the countdown is worth seeing. Those of the
                        // recording only change.
                        Connections {
                            target: header
                            function onTimerTextChanged() {
                                const text = header.timerText, old = time.text
                                if (!text) return
                                tick.stop()
                                last.opacity = 0; time.opacity = 1; time.scale = 1
                                digits.space = header.timerWidth
                                digits.reach = header.timerReach
                                time.text = text
                                if (!digits.opacity || !(header.recording.until || header.recording.starting)) return
                                last.text = old
                                tick.start()
                            }
                        }
                        ParallelAnimation {
                            id: tick
                            NumberAnimation { target: last; property: "opacity"; from: 1; to: 0; duration: 140; easing.type: Easing.OutQuad }
                            NumberAnimation { target: time; property: "opacity"; from: 0; to: 1; duration: 200; easing.type: Easing.OutQuad }
                            NumberAnimation { target: time; property: "scale"; from: header.reduceMotion ? 1 : 1.35; to: 1; duration: 260
                                easing.type: Easing.BezierSpline; easing.bezierCurve: [0.2, 0.7, 0.25, 1, 1, 1] }
                        }
                    }
                }
            }

            Text {
                renderType: Text.NativeRendering
                x: header.width - 96
                y: header.toolY
                width: 64
                height: header.toolSize
                verticalAlignment: Text.AlignVCenter
                text: header.shownTime || header.automaticTime
                opacity: header.toolsShown
                color: "white"
                font.pixelSize: 16
                font.weight: Font.DemiBold
            }
        }

        // The site's icon, one title centered above its elapsed time and white
        // glyphs over the header's own shade, each part centered on the row.
        // As wide as the title needs, from a fixed right edge. No box or
        // border. The measurements match MediaWidgetLayout.
        Item {
            id: player
            objectName: "readyWebPlayback"
            visible: header.showPlayer && labelRoom >= 64
            readonly property bool picker: header.sources.length > 1
            readonly property real controlsWidth: 96 + (picker ? 24 : 0)
            readonly property real edge: header.toolsLeft - 18
            readonly property bool timed: header.playback.duration > 0
            readonly property real available: Math.min(420, edge - header.tabStart - 320)
            readonly property real labelRoom: available - 40 - controlsWidth
            readonly property real labelWidth: Math.min(labelRoom,
                Math.max(timed ? 120 : 64, Math.ceil(titleMetrics.advanceWidth) + 1))
            readonly property real toolsX: 40 + labelWidth
            x: edge - width
            y: header.tabCenterY - height / 2
            width: Math.max(0, toolsX + controlsWidth)
            height: 38
            layer.enabled: visible && !header.reduceMotion
            layer.effect: MultiEffect {
                shadowEnabled: true
                shadowColor: "#73000000"
                shadowBlur: 0.45
                shadowVerticalOffset: 2
                shadowHorizontalOffset: 0
            }

            TextMetrics {
                id: titleMetrics
                text: header.playback.title || ""
                font.pixelSize: 14
                font.weight: Font.DemiBold
            }
            ReadySiteIcon {
                objectName: "webMedia.icon"
                y: 8; width: 22; height: 22
                source: header.siteIcons[header.playback.icon || ""] || ""
                glyph: header.symbolIcon(header.playback.symbol)
            }
            Text {
                objectName: "webMedia.title"
                renderType: Text.NativeRendering
                // From the top of the capitals to the bottom of the line the
                // block is as tall as the icon beside it.
                x: 32; y: player.timed ? 5 : 10; width: Math.max(0, player.labelWidth); height: 18
                horizontalAlignment: Text.AlignHCenter
                verticalAlignment: Text.AlignVCenter
                text: titleMetrics.text
                textFormat: Text.PlainText
                elide: Text.ElideRight
                color: "white"
                font: titleMetrics.font
            }
            MouseArea {
                id: mediaTitle
                objectName: "webMedia.open"
                width: Math.max(0, 32 + player.labelWidth)
                height: player.timed ? 23 : 38
                enabled: !header.controlsOpen
                cursorShape: Qt.PointingHandCursor
                Accessible.role: Accessible.Button
                Accessible.name: [header.playback.title, header.playback.artist, header.playback.source].filter(part => !!part).join(", ")
                onClicked: header.action("web-open", header.playback.service)
            }
            Item {
                id: mediaProgress
                objectName: "webMedia.progress"
                readonly property bool seekable: !!header.playback.seekable && header.playback.duration > 0
                readonly property bool emphasized: seekable && seekArea.containsMouse
                visible: player.timed
                x: 32; y: 23; width: Math.max(0, player.labelWidth); height: 15
                Rectangle {
                    objectName: "webMedia.line"
                    y: 5.5 - height / 2
                    width: parent.width
                    height: mediaProgress.emphasized ? 5 : 3
                    radius: height / 2
                    color: "#38ffffff"
                    Behavior on height { enabled: !header.reduceMotion; NumberAnimation { duration: 120 } }
                    Rectangle {
                        objectName: "webMedia.elapsed"
                        width: Math.round(parent.width * header.elapsedFraction)
                        height: parent.height
                        radius: parent.radius
                        color: "#ebffffff"
                    }
                }
                MouseArea {
                    id: seekArea
                    anchors.fill: parent
                    enabled: mediaProgress.seekable && !header.controlsOpen
                    hoverEnabled: true
                    cursorShape: Qt.PointingHandCursor
                    onClicked: mouse => header.action("web-media",
                        "seek:" + Math.max(0, Math.min(1, mouse.x / width)).toFixed(4))
                }
            }
            Repeater {
                id: mediaTools
                model: player.visible ? header.playerButtons : []
                HeaderTool {
                    required property int index
                    required property var modelData
                    x: player.toolsX + index * 32
                    width: 32
                    height: 38
                    objectName: "webMedia." + modelData.id
                    actionID: "media." + modelData.id
                    iconKey: modelData.icon
                    label: modelData.title
                    enabled: header.enabled && !header.controlsOpen && modelData.enabled
                    available: modelData.enabled
                    opacity: available ? 1 : 0.32
                    onActivated: header.action("web-media", modelData.id)
                }
            }
            HeaderTool {
                id: sourcesButton
                objectName: "webMedia.sources"
                visible: player.picker
                x: player.toolsX + 96
                width: 24
                height: 38
                actionID: "media.sources"
                iconKey: "chevron.down"
                label: Tr.t("Sorgenti audio")
                enabled: header.enabled && !header.controlsOpen
                onActivated: header.sourcesOpen = !header.sourcesOpen
            }
        }

        // The only panel of the widget: a short list of the sessions.
        Rectangle {
            id: sourcesPanel
            objectName: "readyMediaSources"
            visible: header.sourcesOpen && player.visible && header.sources.length > 1
            enabled: visible && !header.controlsOpen
            x: player.x + player.width - width
            y: 78
            width: 288
            height: header.sources.length * 44 + 12
            radius: 14
            color: "#fb16191f"
            border.width: 1
            border.color: "#1affffff"
            Column {
                x: 6
                y: 6
                Repeater {
                    model: sourcesPanel.visible ? header.sources : []
                    Rectangle {
                        id: sourceRow
                        required property var modelData
                        readonly property string actionID: "media.source." + modelData.id
                        readonly property bool current: modelData.id === header.playback.service
                        readonly property bool highlighted: header.navigating
                            ? header.keyboardFocus === actionID : sourcePointer.containsMouse
                        objectName: "webMedia.source." + modelData.id
                        width: 276
                        height: 44
                        radius: 10
                        color: highlighted ? "#1fffffff" : current ? "#0fffffff" : "transparent"
                        Behavior on color { enabled: !header.reduceMotion; ColorAnimation { duration: 110 } }
                        Accessible.role: Accessible.MenuItem
                        Accessible.name: modelData.title + ", " + modelData.source
                        Accessible.onPressAction: sourcePointer.choose()
                        ReadySiteIcon {
                            x: 11; y: 11; width: 22; height: 22
                            source: header.siteIcons[sourceRow.modelData.icon || ""] || ""
                            glyph: header.symbolIcon(sourceRow.modelData.symbol)
                        }
                        Text {
                            renderType: Text.NativeRendering
                            x: 44; width: 195; height: 44
                            verticalAlignment: Text.AlignVCenter
                            text: sourceRow.modelData.title || ""
                            textFormat: Text.PlainText
                            elide: Text.ElideRight
                            color: "white"
                            font.pixelSize: 13
                            font.weight: Font.DemiBold
                        }
                        Image {
                            visible: !!sourceRow.modelData.playing
                            x: 248; y: 15; width: 16; height: 14
                            source: header.icons["speaker.wave.2.fill"] || ""
                            fillMode: Image.PreserveAspectFit
                            mipmap: true
                            opacity: 0.85
                        }
                        MouseArea {
                            id: sourcePointer
                            function choose() {
                                header.sourcesOpen = false
                                header.action("web-media-source", sourceRow.modelData.id)
                            }
                            anchors.fill: parent
                            hoverEnabled: true
                            cursorShape: Qt.PointingHandCursor
                            onClicked: choose()
                        }
                    }
                }
            }
        }
    }

    Rectangle {
        id: tray
        objectName: "readyWebTray"
        visible: header.webOpen && (header.webTrayVisible || opacity > 0)
        enabled: header.enabled && header.webTrayVisible
        opacity: header.webTrayVisible ? 1 : 0
        Behavior on opacity { NumberAnimation { duration: 130; easing.type: Easing.OutQuad } }
        width: Math.min(12 + header.webButtons.length * 44, Math.max(0, header.width - 12))
        height: 48
        y: 12
        anchors.horizontalCenter: parent.horizontalCenter
        radius: 12
        color: "#e61a1e26"
        border.width: 1
        border.color: "#40ffffff"

        Row {
            id: trayRow
            anchors.centerIn: parent
            spacing: Math.min(6, tray.width / 46)
            Repeater {
                id: trayTools
                model: header.webButtons
                HeaderTool {
                    required property var modelData
                    width: Math.max(0, Math.min(38, (tray.width - 18 - (header.webButtons.length - 1) * trayRow.spacing) / header.webButtons.length))
                    height: 38
                    objectName: "webCommand." + modelData.id
                    actionID: "web." + modelData.id
                    iconKey: modelData.icon
                    label: modelData.title
                    enabled: tray.enabled && modelData.enabled
                    available: modelData.enabled
                    onActivated: header.action("web-control", modelData.id)
                }
            }
        }
    }
}

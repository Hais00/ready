// SPDX-License-Identifier: GPL-3.0-only
pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Effects
import "ReadyStrings.js" as Tr

Item {
    id: sidebar
    objectName: "readySettingsHeader"
    property var tabs: []
    property point pointerInScene: Qt.point(-1,-1)
    property bool navigating: false
    property bool reduceMotion: false
    property bool initialFocusVisible: false
    property bool controlFocused: false
    property bool departing: false
    property real progress: 1
    property real titleLimit: width
    property int lastCategory: 1
    readonly property real titleX: Math.round(width * 0.048)
    readonly property real titleCenterY: width < 590 ? 23 : 40
    required property real titlePhase
    readonly property real contentPhase: {
        const t = Math.min(1, Math.max(0, (progress - 0.38) / 0.52))
        return t * t * (3 - 2 * t)
    }
    readonly property real listPhase: progress

    function arrival(index) {
        const delay = 0.2 + Math.max(0, Math.min(10, index)) * 0.018
        const elapsed = Math.max(0, Math.min(1, (listPhase - delay) / 0.56))
        return elapsed * elapsed * (3 - 2 * elapsed)
    }

    function restoreCategory() {
        focusIndex = Math.max(1, Math.min(tabs.length, lastCategory))
        if (projection) projection.selected = -1
    }
    // Read the destination and its focus together. A return must not
    // momentarily point to the first row while the other bindings update.
    required property string destination
    readonly property bool listOnly: !destination || destination.startsWith("list:")
    readonly property string currentTab: listOnly ? "" : destination
    readonly property int initialFocus: Math.max(1, tabs.findIndex(entry => entry.id === destination.slice(5)) + 1)
    property var projection
    property Flickable detailScroll
    property int focusIndex: -1
    property var sectionPositions: ({})
    property string keyboardTab: ""

    readonly property real inset: Math.max(18, Math.min(96, Math.floor(width * 0.075)))
    readonly property real innerWidth: Math.max(0, width - 2 * inset)
    readonly property real railWidth: Math.max(0, Math.min(innerWidth * 0.4,
        Math.max(138, Math.min(286, Math.floor(innerWidth * 0.27)))))
    readonly property real railX: inset
    readonly property int rowStep: Math.max(47, Math.min(64, Math.floor((detailHeight + 3) / Math.max(1, tabs.length))))
    readonly property real detailX: inset + railWidth + Math.min(34, innerWidth * 0.055)
    readonly property real detailY: Math.max(width < 590 ? 92 : 84, Math.min(132, Math.floor(height * 0.14)))
    readonly property real listTop: detailY - 18 * (1 - arrival(0))
    readonly property real detailWidth: Math.max(0, width - inset - detailX)
    readonly property real detailHeight: Math.max(0, height - detailY - Math.min(20, height * 0.03))

    signal tabRequested(string id)
    signal scrollSummary(int step)
    // Escape and the controller's B close what is open inside a category
    // first. The arrow has one purpose: the screen beneath Settings.
    signal backRequested()
    signal leaveRequested()
    // The header draws its line below the arrow, as below its own controls.
    readonly property rect backFrame: visible && !departing && !controlFocused && (navigating ? focusIndex === 0 : backPointer.containsMouse)
        ? Qt.rect(back.x, back.y, back.width, back.height) : Qt.rect(0, 0, 0, 0)

    function containsChrome(x, y) {
        return (x >= railX && x <= railX + railWidth && y >= listTop &&
            y < listTop + Math.min(detailHeight, list.contentHeight - list.contentY))
            || (x >= back.x && x <= back.x + back.width && y >= back.y && y <= back.y + back.height)
    }

    function revealTab(index) {
        if (index <= 0) return
        const first = (index - 1) * rowStep
        const last = first + rowStep - 3
        const offset = Math.min(first, Math.max(list.contentY, last - list.height))
        list.contentY = Math.max(0, Math.min(offset, list.contentHeight - list.height))
    }

    function rememberDetail() {
        if (!listOnly && currentTab && detailScroll && projection)
            sectionPositions[currentTab] = { y: detailScroll.contentY, target: projection.selected }
    }

    function requestBack() {
        rememberDetail()
        backRequested()
    }

    function openTab(id, remainInSidebar) {
        if (id === currentTab) {
            // From a page inside the category to the category itself. The
            // host does nothing when it is already there.
            tabRequested(id)
            return
        }
        rememberDetail()
        keyboardTab = remainInSidebar && !listOnly ? id : ""
        tabRequested(id)
    }

    function stepTab(step) {
        if (listOnly && tabs.length) {
            const start = focusIndex > 0 ? focusIndex : initialFocus
            focusIndex = 1 + (start - 1 + step + tabs.length) % tabs.length
            return
        }
        const index = tabs.findIndex(entry => entry.id === currentTab)
        if (index < 0 || tabs.length < 2) return
        openTab(tabs[(index + step + tabs.length) % tabs.length].id, focusIndex >= 0)
    }

    function handleNavigation(event, step, tabKey, activateKey) {
        const target = projection
        const current = tabs.findIndex(entry => entry.id === currentTab) + 1
        if (event.key === Qt.Key_Escape) return false
        if (listOnly && focusIndex < 0) focusIndex = initialFocus
        if (focusIndex >= 0) {
            if (activateKey) {
                if (focusIndex === 0) leaveRequested()
                else if (tabs[focusIndex - 1]) {
                    openTab(tabs[focusIndex - 1].id, true)
                }
                return true
            }
            if (listOnly) {
                if (tabKey) focusIndex = (focusIndex + step + tabs.length + 1) % (tabs.length + 1)
                else if (event.key === Qt.Key_Up || event.key === Qt.Key_Down)
                    focusIndex = Math.max(0, Math.min(tabs.length, focusIndex + step))
                else if (event.key === Qt.Key_Left || event.key === Qt.Key_Right) scrollSummary(step)
                else return false
                return true
            }
            if (event.key === Qt.Key_Right || (tabKey && step > 0 && focusIndex === tabs.length)) {
                if (target) {
                    focusIndex = -1
                    target.move(1, false)
                }
                return true
            }
            if (event.key === Qt.Key_Up || event.key === Qt.Key_Down || tabKey) {
                focusIndex = Math.max(0, Math.min(tabs.length, focusIndex + step))
                return true
            }
            return event.key === Qt.Key_Left
        }
        const items = target?.targets || []
        if (event.key === Qt.Key_Left && (!target || (target.settingsCanLeaveDetail ? target.settingsCanLeaveDetail() : target.atLeftEdge()))) {
            focusIndex = current
            return true
        }
        if (tabKey && step < 0 && (!items.length || items[0].id === target.selected)) {
            focusIndex = current
            return true
        }
        return false
    }

    onFocusIndexChanged: {
        if (focusIndex > 0) lastCategory = focusIndex
        revealTab(focusIndex)
    }
    onRowStepChanged: Qt.callLater(restoreVisibleRow)
    onDetailHeightChanged: Qt.callLater(restoreVisibleRow)

    function restoreVisibleRow() {
        if (!visible) return
        revealTab(focusIndex >= 0 ? focusIndex : tabs.findIndex(entry => entry.id === currentTab) + 1)
    }

    // Keep an unread count or a settings value refresh from resetting focus.
    onDestinationChanged: restoreDestination()
    function restoreDestination() {
        if (!destination) {
            focusIndex = -1
            initialFocusVisible = false
            sectionPositions = ({})
            keyboardTab = ""
            return
        }
        const toList = destination.startsWith("list:")
        const id = toList ? destination.slice(5) : destination
        const index = Math.max(1, tabs.findIndex(entry => entry.id === id) + 1)
        lastCategory = index
        focusIndex = toList || keyboardTab === id ? index : -1
        initialFocusVisible = toList
        keyboardTab = ""
        if (toList) {
            if (projection) projection.selected = -1
            Qt.callLater(restoreVisibleRow)
            return
        }
        const saved = sectionPositions[id]
        if (projection) projection.selected = saved?.target ?? -1
        if (detailScroll) detailScroll.contentY = saved?.y ?? 0
        Qt.callLater(restoreVisibleRow)
    }

    component SidebarRow: Rectangle {
        id: row
        required property string title
        required property bool focusedByNavigation
        property bool sectionSelected: false
        property bool category: false
        readonly property bool compact: width < 265
        readonly property bool bright: focusedByNavigation || sectionSelected
        property string symbol: ""
        signal activated()
        height: 44
        radius: 6
        color: "transparent"
        border.width: 0
        Accessible.role: Accessible.Button
        Accessible.name: title
        Accessible.selected: sectionSelected
        Accessible.onPressAction: activated()

        Image {
            visible: row.category && row.width >= 185 && !!row.symbol
            source: row.category ? row.symbol : ""
            asynchronous: true
            x: row.compact ? 11 : 16
            anchors.verticalCenter: parent.verticalCenter
            width: row.compact ? 19 : 22
            height: width
            fillMode: Image.PreserveAspectFit
            mipmap: true
            opacity: row.bright ? 1 : 0.78
        }
        Rectangle {
            visible: row.category
            x: 10
            y: parent.height - 1
            width: Math.max(0, parent.width - 20)
            height: 1
            color: "#1affffff"
        }
        Item {
            visible: row.category && !row.compact
            x: parent.width - 20
            y: parent.height / 2
            opacity: row.bright ? 1 : 0.64
            Rectangle { width: 8; height: 1.7; x: -4; y: -3.4; rotation: 45; radius: 0.85; antialiasing: true }
            Rectangle { width: 8; height: 1.7; x: -4; y: 1.7; rotation: -45; radius: 0.85; antialiasing: true }
        }
        Text {
            renderType: Text.NativeRendering
            anchors.fill: parent
            anchors.leftMargin: row.category ? (row.width < 185 ? 10 : row.compact ? 40 : 52) : 4
            anchors.rightMargin: row.category ? (row.compact ? 8 : 37) : 4
            text: row.title
            textFormat: Text.PlainText
            verticalAlignment: Text.AlignVCenter
            elide: Text.ElideRight
            wrapMode: Text.Wrap
            maximumLineCount: 2
            font.pixelSize: row.width < 185 ? 13 : row.compact ? 15 : 17
            font.weight: row.sectionSelected ? Font.DemiBold : Font.Medium
            color: row.bright ? "#f7f7f7"
                : row.category ? "#dbffffff" : "#b8ffffff"
        }
        MouseArea {
            anchors.fill: parent
            hoverEnabled: true
            cursorShape: Qt.PointingHandCursor
            onClicked: row.activated()
        }
    }

    component CaptionBlur: MultiEffect {
        blurEnabled: true
        blurMax: 32
        blur: 1 - sidebar.titlePhase * sidebar.titlePhase
    }

    Item {
        id: back
        objectName: "settingsBack"
        x: sidebar.titleX - 10
        y: sidebar.titleCenterY - 22
        width: 44
        height: 44
        opacity: sidebar.titlePhase
        transform: Translate { y: -3 * (1 - sidebar.titlePhase) }
        layer.enabled: opacity > 0 && opacity < 1 && !sidebar.reduceMotion
        layer.effect: CaptionBlur {}
        Accessible.role: Accessible.Button
        Accessible.name: Tr.t("Indietro")
        Accessible.onPressAction: sidebar.leaveRequested()
        ReadyBackArrow { anchors.centerIn: parent }
        MouseArea {
            id: backPointer
            anchors.fill: parent
            hoverEnabled: true
            cursorShape: Qt.PointingHandCursor
            onClicked: sidebar.leaveRequested()
        }
    }

    Text {
        id: heading
        objectName: "settingsTitle"
        renderType: Text.NativeRendering
        x: sidebar.titleX + 45
        y: sidebar.titleCenterY - 22
        width: Math.max(0, Math.min(320, sidebar.titleLimit - x - 12))
        height: 44
        verticalAlignment: Text.AlignVCenter
        text: Tr.t("Impostazioni")
        textFormat: Text.PlainText
        color: "white"
        font.pixelSize: Math.min(32, Math.max(24, Math.round(sidebar.width * 0.024)))
        fontSizeMode: Text.HorizontalFit
        minimumPixelSize: 16
        font.weight: Font.DemiBold
        elide: Text.ElideRight
        opacity: sidebar.titlePhase
        transform: Translate { y: -3 * (1 - sidebar.titlePhase) }
        layer.enabled: opacity > 0 && opacity < 1 && !sidebar.reduceMotion
        layer.effect: CaptionBlur {}
    }

    Flickable {
        id: list
        objectName: "readySettingsList"
        x: sidebar.railX
        y: sidebar.listTop
        opacity: sidebar.arrival(0)
        width: sidebar.railWidth
        height: sidebar.detailHeight
        contentWidth: width
        contentHeight: entries.height
        clip: true
        boundsBehavior: Flickable.StopAtBounds

        // Layout must also be correct before the next polish pass. A tab
        // change can rebuild the model and receive a click in the same frame.
        Item {
            id: entries
            width: list.width
            height: Math.max(0, sidebar.tabs.length * sidebar.rowStep - 3)
            ReadyListFocus {
                id: selectionFill
                objectName: "settingsListSelection"
                viewport: list
                navigating: false
                reduceMotion: sidebar.reduceMotion
                fullRow: true
                readonly property int index: sidebar.listOnly ? -1
                    : sidebar.tabs.findIndex(tab => tab.id === sidebar.currentTab)
                targetRect: index < 0 ? empty
                    : Qt.rect(0, index * sidebar.rowStep, entries.width, sidebar.rowStep - 3)
            }
            ReadyListFocus {
                id: listMarker
                barOnly: selectionFill.active && index === selectionFill.index
                objectName: "settingsListFocus"
                viewport: list
                pointerInScene: sidebar.pointerInScene
                navigating: sidebar.navigating || sidebar.initialFocusVisible
                reduceMotion: sidebar.reduceMotion
                acceptsInput: sidebar.visible && (sidebar.enabled || sidebar.departing) && !sidebar.controlFocused && !sidebar.projection?.menuTarget
                opacity: sidebar.arrival(index)
                readonly property int index: navigating ? sidebar.focusIndex - 1
                    : pointing ? Math.floor((pointerY + 1.5) / sidebar.rowStep) : -1
                targetRect: acceptsInput && index >= 0 && index < sidebar.tabs.length
                    ? Qt.rect(0, index * sidebar.rowStep, entries.width, sidebar.rowStep - 3) : empty
            }
            Repeater {
                model: sidebar.tabs.length
                SidebarRow {
                    required property int index
                    readonly property var modelData: sidebar.tabs[index] || ({id:"",title:""})
                    objectName: "settings.category." + modelData.id
                    width: entries.width
                    height: sidebar.rowStep - 3
                    opacity: sidebar.arrival(index)
                    y: index * sidebar.rowStep
                    title: modelData.title
                    category: true
                    symbol: modelData.icon || ""
                    sectionSelected: !sidebar.listOnly && modelData.id === sidebar.currentTab
                    focusedByNavigation: listMarker.active && listMarker.index === index
                    onActivated: {
                        sidebar.focusIndex = -1
                        sidebar.openTab(modelData.id, false)
                    }
                }
            }
        }
    }
}

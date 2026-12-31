// SPDX-License-Identifier: GPL-3.0-only
pragma ComponentBehavior: Bound
import QtQuick

// A single marker in content coordinates. Scrolling moves the contentItem
// itself, so the highlight stays with a row even during a flick.
Item {
    id: marker
    property Flickable viewport: null
    required property bool navigating
    required property bool reduceMotion
    property real density: 1
    property bool acceptsInput: true
    property bool fullRow: false
    property bool barOnly: false
    readonly property rect empty: Qt.rect(0, 0, 0, 0)
    property point pointerInScene: Qt.point(-1, -1)
    readonly property point cursor: viewport ? viewport.mapFromItem(null, pointerInScene.x, pointerInScene.y) : pointerInScene
    readonly property bool pointing: acceptsInput && pointerInScene.x >= 0 && pointerInScene.y >= 0 && (!viewport || viewport.contains(cursor))
    readonly property real pointerX: cursor.x + (viewport?.contentX || 0)
    readonly property real pointerY: cursor.y + (viewport?.contentY || 0)
    required property rect targetRect
    readonly property bool active: visible && acceptsInput && targetRect.width > 4 && targetRect.height > 4
    readonly property bool moving: travel.running
    property rect previous: empty
    property bool ready: false
    // A row has one moving centre. Both shapes use that exact coordinate
    // throughout the flight, including when a pointer changes direction.
    property real phase: 1
    property real startCenter: 0
    property real startHeight: 0
    property real startReveal: 1
    readonly property real center: startCenter + (previous.y + previous.height / 2 - startCenter) * phase
    readonly property real rowHeight: startHeight + (previous.height - startHeight) * phase
    readonly property real inset: Math.min(10, Math.max(5, Math.round(rowHeight * 0.17 / density))) * density
    readonly property real reveal: startReveal + (1 - startReveal) * phase
    z: 8

    function targetIndex(view: ListView, focused: bool): int {
        if (!acceptsInput || !view.visible || !view.count) return -1
        if (navigating) return focused ? view.currentIndex : -1
        return pointing ? view.indexAt(pointerX, pointerY) : -1
    }

    function itemRect(item: Item): rect {
        return item ? Qt.rect(item.x, item.y, item.width, item.height) : empty
    }

    Rectangle {
        id: wash
        objectName: marker.fullRow ? "listSelectionWash" : "listFocusWash"
        visible: marker.active && !marker.barOnly
        x: strip.x + strip.width + 4 * marker.density
        y: marker.center - height / 2
        readonly property real completion: marker.fullRow ? Math.max(0, (marker.reveal - 0.68) / 0.32) : 0
        readonly property real available: Math.max(0, marker.targetRect.x + marker.targetRect.width - x)
        width: (marker.fullRow ? available : Math.min(340 * marker.density, available * 0.68)) * marker.reveal
        height: Math.max(0, marker.rowHeight - 4 * marker.density)
        gradient: Gradient {
            orientation: Gradient.Horizontal
            GradientStop { position: 0; color: "#24ffffff" }
            GradientStop { position: 0.54; color: Qt.rgba(1,1,1,(18 + 18 * wash.completion) / 255) }
            GradientStop { position: 1; color: Qt.rgba(1,1,1,36 * wash.completion / 255) }
        }
    }

    Rectangle {
        id: strip
        objectName: "listFocusBar"
        visible: marker.active && !marker.fullRow
        x: marker.targetRect.x
        y: marker.center - height / 2
        width: 3 * marker.density
        height: Math.max(3,marker.rowHeight - 2 * marker.inset)
        color: "white"
        radius: width / 2
    }

    Component.onCompleted: {
        ready = true
        place(true)
    }
    onTargetRectChanged: place(false)
    onActiveChanged: place(!active)
    onReduceMotionChanged: if (reduceMotion) place(true)

    function place(snap) {
        if (!ready) return
        const rect = targetRect
        if (!snap && previous === rect) return
        const slide = !fullRow && previous.width === rect.width && previous.width > 0
        const resized = previous.width > 0 && previous.width !== rect.width
        const origin = slide ? center : rect.y + rect.height / 2
        const extent = slide ? rowHeight : rect.height
        const span = slide ? Math.min(0.76, reveal) : 0.5
        travel.stop()
        startCenter = origin
        startHeight = extent
        startReveal = fullRow ? 0.68 : span
        previous = active ? rect : empty
        if (!active || snap || reduceMotion || resized) {
            phase = 1
            return
        }
        // Never restart the wash from zero while crossing adjacent rows.
        phase = 0
        travel.start()
    }

    NumberAnimation {
        id: travel
        target: marker
        property: "phase"
        from: 0
        to: 1
        duration: 130
        easing.type: Easing.BezierSpline
        easing.bezierCurve: [0.2, 0.46, 0.26, 1, 1, 1]
    }
}

// SPDX-License-Identifier: GPL-3.0-only
pragma ComponentBehavior: Bound
import QtQuick

// One line for the whole row. The open page and the current input target
// are independent, so moving focus never sends a selection to the host.
Rectangle {
    id: line
    required property rect resting
    required property rect pointed
    required property size viewport
    required property bool navigating
    required property bool animate
    required property bool withinRow
    property bool ready: false
    property rect goal: Qt.rect(0, 0, 0, 0)
    property real center: 0
    readonly property bool moving: slide.running
    x: center - width / 2
    z: 1
    radius: height / 2
    color: "white"
    visible: width > 0 && opacity > 0

    Component.onCompleted: {
        ready = true
        place(true)
    }
    onRestingChanged: place(false)
    // A resize moves the row and its target in one turn, but their
    // bindings update in either order. The first target after the viewport
    // lands where it belongs instead of sliding from a stale position.
    property bool resized: false
    onPointedChanged: {
        if (resized) {
            resized = false
            place(true)
        } else if (withinRow && pointed.width <= 0 && goal.width > 0 && !navigating && animate && goal !== resting)
            gap.restart()
        else place(false)
    }
    onWithinRowChanged: if (!withinRow && gap.running) place(false)
    onNavigatingChanged: if (navigating) place(false)
    onViewportChanged: {
        place(true)
        resized = true
        Qt.callLater(() => line.resized = false)
    }
    onAnimateChanged: if (!animate) place(true)

    Timer {
        id: gap
        interval: 70
        onTriggered: line.place(false)
    }

    function land() {
        center = goal.x + goal.width / 2
        y = goal.y
        width = goal.width
        height = goal.height
    }

    function place(snap) {
        if (!ready) return
        gap.stop()
        const target = pointed.width > 0 ? pointed : resting
        if (!snap && goal === target) return
        slide.stop()
        fadeOut.stop()
        fadeIn.stop()
        const appeared = goal.width <= 0
        goal = target
        if (goal.width <= 0) {
            if (!snap && animate && opacity > 0 && width > 0) fadeOut.start()
            else {
                opacity = 0
                if (snap || !animate) width = 0
            }
            return
        }
        // Match TabUnderline's allowance for wrapped text. Compare to the
        // actual position, since the last slide may have been interrupted.
        const newRow = Math.abs(goal.y + goal.height / 2 - y - height / 2) > 4 * Math.max(goal.height, height)
        if (snap || !animate || width <= 0 || (appeared && !newRow)) {
            land()
            opacity = 1
            return
        }
        if (opacity <= 0) {
            land()
            fadeIn.start()
            return
        }
        if (newRow) {
            fadeOut.start()
            return
        }
        if (opacity < 1) fadeIn.start()
        const destination = goal.x + goal.width / 2
        height = goal.height
        y = goal.y
        // Use the interpolated coordinates, including on a rapid reversal.
        slide.travel = Math.min(255, Math.round(165 + 0.12 * Math.abs(destination - center)))
        slideCenter.from = center
        slideCenter.to = destination
        slideWidth.from = width
        slideWidth.to = goal.width
        slide.start()
    }

    NumberAnimation {
        id: fadeOut
        target: line; property: "opacity"
        to: 0
        duration: 80
        onFinished: {
            if (line.goal.width <= 0) return
            line.land()
            fadeIn.start()
        }
    }

    NumberAnimation {
        id: fadeIn
        target: line; property: "opacity"
        to: 1
        duration: 80
    }

    ParallelAnimation {
        id: slide
        property int travel: 180
        NumberAnimation {
            id: slideCenter
            target: line; property: "center"
            duration: slide.travel
            easing.type: Easing.BezierSpline
            easing.bezierCurve: [0.24, 0.1, 0.24, 1, 1, 1]
        }
        NumberAnimation {
            id: slideWidth
            target: line; property: "width"
            duration: slide.travel
            easing.type: Easing.BezierSpline
            easing.bezierCurve: [0.24, 0.1, 0.24, 1, 1, 1]
        }
    }
}

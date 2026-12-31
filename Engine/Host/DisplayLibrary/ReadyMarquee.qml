// SPDX-License-Identifier: GPL-3.0-only
pragma ComponentBehavior: Bound
import QtQuick

// One line of text that moves only while it is longer than its place.
// Same measures as MarqueeLayer in GameLaunchFailure.swift.
Item {
    id: marquee
    property string text
    property real size: 14
    property color ground: "transparent" // what the ends dissolve into
    property bool still: false
    readonly property real edge: size * 0.6
    readonly property bool longer: first.implicitWidth + 2 * edge > width
    readonly property bool moving: visible && longer && !still
    property real travel: 0
    clip: true

    component Line: Text {
        height: marquee.height
        text: marquee.text
        color: "white"
        textFormat: Text.PlainText
        verticalAlignment: Text.AlignVCenter
        maximumLineCount: 1
        font.pixelSize: marquee.size
        font.weight: Font.DemiBold
    }
    Line {
        id: first
        x: marquee.longer ? marquee.edge - marquee.travel : (marquee.width - implicitWidth) / 2
        width: marquee.longer && marquee.still ? marquee.width - 2 * marquee.edge : implicitWidth
        elide: marquee.longer && marquee.still ? Text.ElideRight : Text.ElideNone
    }
    Line {
        visible: marquee.moving
        x: first.x + turn.distance
    }
    SequentialAnimation {
        id: turn
        readonly property real distance: first.implicitWidth + marquee.size * 2.5
        running: marquee.moving
        loops: Animation.Infinite
        onRunningChanged: if (!running) marquee.travel = 0
        PropertyAction { target: marquee; property: "travel"; value: 0 }
        PauseAnimation { duration: 1300 }
        NumberAnimation {
            target: marquee
            property: "travel"
            from: 0
            to: turn.distance
            duration: turn.distance / (marquee.size * 4) * 1000
        }
    }
    onTextChanged: if (turn.running) turn.restart()

    Repeater {
        model: marquee.moving ? 2 : 0
        Rectangle {
            required property int index
            x: index ? marquee.width - width : 0
            width: marquee.edge
            height: marquee.height
            gradient: Gradient {
                orientation: Gradient.Horizontal
                GradientStop { position: index; color: marquee.ground }
                GradientStop { position: 1 - index; color: Qt.rgba(marquee.ground.r, marquee.ground.g, marquee.ground.b, 0) }
            }
        }
    }
}

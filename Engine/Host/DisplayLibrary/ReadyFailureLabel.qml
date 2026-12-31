// SPDX-License-Identifier: GPL-3.0-only
import QtQuick

// What a Play button shows after a launch that failed: the sign that it tries
// again, and the reason. Measures of GameLaunchFailure.layout.
Item {
    id: label
    property string message
    property string sign
    property real size: 14
    property color ground: "#b8332b"
    property bool still: false

    Image {
        x: label.height * 0.36
        anchors.verticalCenter: parent.verticalCenter
        width: label.height * 0.34
        height: width
        source: label.sign
        fillMode: Image.PreserveAspectFit
        mipmap: true
    }
    ReadyMarquee {
        objectName: "readyFailureText"
        x: label.height * 0.82
        width: Math.max(0, label.width - x - label.height * 0.3)
        height: label.height
        text: label.message
        size: label.size
        ground: label.ground
        still: label.still
    }
}

// SPDX-License-Identifier: GPL-3.0-only
pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Effects

Item {
    id: face
    required property real ratio
    required property string initial
    required property string source
    required property color presence

    Rectangle {
        id: circle
        anchors.fill: parent
        anchors.margins: 2 * face.ratio
        radius: width / 2
        color: "#292929"
        border.width: 1
        border.color: "#30ffffff"
        Text {
            anchors.centerIn: parent
            visible: image.status !== Image.Ready
            text: face.initial
            textFormat: Text.PlainText
            color: "#dbdbdb"
            font.pixelSize: 20 * face.ratio
            font.weight: Font.DemiBold
        }
        Image {
            id: image
            anchors.fill: parent
            fillMode: Image.PreserveAspectCrop
            source: face.source
            asynchronous: true
            layer.enabled: status === Image.Ready
            layer.effect: MultiEffect {
                maskEnabled: true
                maskSource: mask
                autoPaddingEnabled: false
            }
        }
        Rectangle {
            id: mask
            anchors.fill: parent
            radius: width / 2
            visible: false
            layer.enabled: image.status === Image.Ready
        }
    }
    Rectangle {
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        anchors.margins: face.ratio
        width: Math.min(14 * face.ratio, Math.max(10 * face.ratio, face.width * 0.26))
        height: width
        radius: width / 2
        visible: face.presence.a > 0
        color: face.presence
        border.color: "#191919"
        border.width: Math.max(1, 1.5 * face.ratio)
    }
}

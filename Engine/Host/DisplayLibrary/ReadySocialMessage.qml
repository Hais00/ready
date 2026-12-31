// SPDX-License-Identifier: GPL-3.0-only
pragma ComponentBehavior: Bound
import QtQuick

Item {
    id: message
    required property var entry
    required property real ratio
    required property bool highlight
    readonly property real maximum: Math.min(550 * ratio, Math.max(128 * ratio, width * 0.76))
    readonly property bool hasImage: !!entry.image
    readonly property real photoHeight: hasImage ? Math.min(250 * ratio, maximum * 0.65) : 0
    readonly property bool singleLine: !hasImage && body.lineCount <= 1
        && body.implicitWidth + stamp.implicitWidth + 68 * ratio <= maximum
    implicitHeight: bubble.height + 10 * ratio

    Rectangle {
        id: bubble
        objectName: message.entry.outgoing ? "social.sent" : "social.received"
        width: message.hasImage ? Math.min(388 * message.ratio, message.maximum) : Math.min(message.maximum, Math.max(80 * message.ratio,
            message.singleLine ? body.implicitWidth + stamp.implicitWidth + 36 * message.ratio
                : Math.max(body.implicitWidth + 28 * message.ratio, stamp.implicitWidth + 36 * message.ratio)))
        height: message.singleLine ? Math.max(38 * message.ratio, body.implicitHeight + 16 * message.ratio)
            : message.photoHeight + body.implicitHeight + stamp.implicitHeight + 20 * message.ratio
        x: message.entry.outgoing ? parent.width - width - 2 * message.ratio : 2 * message.ratio
        y: 5 * message.ratio
        radius: 15 * message.ratio
        color: message.entry.outgoing ? "#2effffff" : "#42000000"
        border.width: 1
        border.color: message.highlight ? "#adffffff" : message.entry.outgoing ? "#2effffff" : "#1fffffff"
        Accessible.role: Accessible.StaticText
        Accessible.name: [message.entry.title, message.entry.detail, message.entry.badge].filter(v => !!v).join(". ")

        Image {
            visible: message.hasImage
            source: message.entry.image || ""
            x: 14 * message.ratio
            y: 8 * message.ratio
            width: parent.width - 28 * message.ratio
            height: message.photoHeight
            fillMode: Image.PreserveAspectFit
        }

        Text {
            id: body
            x: 14 * message.ratio
            y: message.singleLine ? (parent.height - height) / 2 : 10 * message.ratio + message.photoHeight
            width: Math.min(implicitWidth + 2, Math.max(1, message.maximum - 28 * message.ratio))
            text: message.entry.detail || ""
            color: message.entry.outgoing ? "#fafafa" : "#ebebeb"
            wrapMode: Text.Wrap
            textFormat: Text.PlainText
            font.pixelSize: 15 * message.ratio
            renderType: Text.NativeRendering
        }
        Text {
            id: stamp
            x: parent.width - width - 12 * message.ratio
            y: message.singleLine ? (parent.height - height) / 2 : parent.height - height - 6 * message.ratio
            text: [message.entry.badge, message.entry.timestamp || message.entry.title].filter(v => !!v).join(" · ")
            textFormat: Text.PlainText
            color: "#a9ffffff"
            font.pixelSize: 11 * message.ratio
            renderType: Text.NativeRendering
        }
    }
}

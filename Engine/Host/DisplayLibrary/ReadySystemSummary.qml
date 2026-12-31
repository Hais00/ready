// SPDX-License-Identifier: GPL-3.0-only
pragma ComponentBehavior: Bound
import QtQuick

// Read-only geometry from the settings index. Rendering text and tracks here
// keeps the external display independent of the Mac's window and its pixels.
Flickable {
    id: summary
    objectName: "readySystemSummary"
    property var fields: ({})
    readonly property real ratio: fields.width > 0 ? width / fields.width : 1
    contentWidth: width
    contentHeight: Math.max(height, (fields.height || 0) * ratio)
    boundsBehavior: Flickable.StopAtBounds
    flickableDirection: Flickable.VerticalFlick
    clip: true
    onVisibleChanged: if (!visible) contentY = 0

    function pageBy(step) {
        const amount = Math.max(40, height - 72)
        contentY = Math.max(0, Math.min(contentHeight - height, contentY + step * amount))
    }

    Repeater {
        model: summary.fields.elements?.length || 0
        delegate: Item {
            id: element
            required property int index
            readonly property var node: summary.fields.elements?.[index] || ({})
            x: (node.x || 0) * summary.ratio
            y: (node.y || 0) * summary.ratio
            width: (node.width || 0) * summary.ratio
            height: (node.height || 0) * summary.ratio
            Text {
                anchors.fill: parent
                visible: element.node.role === "label"
                text: element.node.title || ""
                textFormat: Text.PlainText
                renderType: Text.NativeRendering
                font.pixelSize: Math.max(8, (element.node.fontSize || 14) * summary.ratio)
                font.weight: element.node.bold ? Font.DemiBold : Font.Normal
                color: element.node.color || "white"
                elide: Text.ElideRight
                horizontalAlignment: element.node.alignment === "right" ? Text.AlignRight : Text.AlignLeft
                verticalAlignment: Text.AlignVCenter
            }
            Rectangle {
                anchors.fill: parent
                visible: element.node.role === "panel"
                color: element.node.fill || "transparent"
                radius: (element.node.radius || 0) * summary.ratio
            }
        }
    }

    Rectangle {
        parent: summary
        visible: summary.contentHeight > summary.height
        x: summary.width - width
        y: summary.contentY * (summary.height - height) / Math.max(1, summary.contentHeight - summary.height)
        width: 3
        height: Math.max(18, summary.height * summary.height / Math.max(1, summary.contentHeight))
        radius: 1.5
        color: "#52ffffff"
    }
}

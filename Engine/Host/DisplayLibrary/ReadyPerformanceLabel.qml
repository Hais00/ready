// SPDX-License-Identifier: GPL-3.0-only
import QtQuick

Text {
    property var label: ({})
    property real ratio: 1
    readonly property var rect: label.rect || ({})
    x: (rect.x || 0) * ratio
    y: (rect.y || 0) * ratio
    width: (rect.width || 0) * ratio
    height: (rect.height || 0) * ratio
    text: label.title || ""
    color: label.color || "white"
    font.pixelSize: Math.max(1, Math.round((label.fontSize || 12) * ratio))
    font.weight: label.weight === "bold" ? Font.Bold : label.weight === "semibold" ? Font.DemiBold : Font.Normal
    font.features: label.digits ? ({ "tnum": 1 }) : ({})
    textFormat: Text.PlainText
    elide: Text.ElideRight
    renderType: Text.NativeRendering
}

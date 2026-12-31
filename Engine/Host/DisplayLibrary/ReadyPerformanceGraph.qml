// SPDX-License-Identifier: GPL-3.0-only
pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Shapes
import "ReadyStrings.js" as Tr

Item {
    id: graph
    property var dataModel: ({})
    property real ratio: 1
    readonly property var rect: dataModel.rect || ({})
    readonly property var lines: dataModel.lines || []
    x: (rect.x || 0) * ratio
    y: (rect.y || 0) * ratio
    width: (rect.width || 0) * ratio
    height: (rect.height || 0) * ratio
    visible: lines.length > 0 || dataModel.empty === true

    Rectangle {
        anchors.fill: parent
        radius: (graph.lines.length ? 3 : 6) * graph.ratio
        color: graph.lines.length ? "#14ffffff" : "#0dffffff"
    }

    Repeater {
        model: graph.lines.length
        Shape {
            id: trace
            required property int index
            readonly property var series: graph.lines[index]
            anchors.fill: parent
            readonly property var points: (series?.heights || []).map((value, index, values) =>
                Qt.point((series.positions?.[index] ?? index / Math.max(1, values.length - 1)) * width,
                         height - Math.max(1, height - 12 * graph.ratio) * value))
            ShapePath {
                startX: trace.points.length ? trace.points[0].x : 0
                startY: trace.points.length ? trace.points[0].y : 0
                joinStyle: ShapePath.RoundJoin
                fillColor: "transparent"
                strokeColor: trace.series?.color || "transparent"
                strokeWidth: (graph.dataModel.lineWidth || 1.2) * graph.ratio
                PathPolyline { path: trace.points }
            }
            Rectangle {
                readonly property point endpoint: trace.points.length ? trace.points[trace.points.length - 1] : Qt.point(0, 0)
                x: endpoint.x - width / 2
                y: endpoint.y - height / 2
                width: 3 * graph.ratio
                height: width
                radius: width / 2
                color: trace.series?.color || "transparent"
                visible: trace.points.length > 0
            }
        }
    }

    Text {
        visible: graph.lines.length > 0
        anchors.right: parent.right
        anchors.rightMargin: 3 * graph.ratio
        y: graph.ratio
        text: graph.dataModel.label || ""
        color: "#e5ffffff"
        width: Math.max(1, graph.width - 6 * graph.ratio)
        horizontalAlignment: Text.AlignRight
        fontSizeMode: Text.HorizontalFit
        minimumPixelSize: 1
        font.pixelSize: Math.max(1, Math.round(9 * graph.ratio))
        elide: Text.ElideRight
        font.weight: Font.Medium
        font.features: ({ "tnum": 1 })
        textFormat: Text.PlainText
        renderType: Text.NativeRendering
    }

    Text {
        visible: graph.dataModel.empty === true
        x: 12 * graph.ratio
        y: graph.height / 2 - 8 * graph.ratio
        width: Math.max(0, graph.width - 24 * graph.ratio)
        text: Tr.t("Grafico del frametime: nessun frame ancora")
        elide: Text.ElideRight
        color: "#808080"
        font.pixelSize: Math.max(1, Math.round(12 * graph.ratio))
        renderType: Text.NativeRendering
    }
}

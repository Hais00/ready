// SPDX-License-Identifier: GPL-3.0-only
pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Shapes

// The calibration of both sticks, the same pictures as ControllerDrawing.swift:
// the measured edge, or the directions and distances of the last step.
Item {
    id: maps
    property var dataModel: ({})
    property var live: ({})
    property real ratio: 1
    // 0 not seen, 1 outwards, 2 inwards, 3 both: which half is white.
    readonly property color missing: "#38ffffff"
    readonly property color done: "#ebffffff"

    Repeater {
        model: (maps.dataModel.maps || []).length
        Item {
            id: map
            required property int index
            readonly property var place: maps.dataModel.maps?.[index] || ({name: {}, rect: {}})
            readonly property var state: maps.live.sticks?.[index] || ({})
            readonly property bool flick: !!state.spokes
            // The pictures are 220 points wide on the Mac, whatever their place.
            readonly property real scaling: place.rect.width * maps.ratio / 220
            readonly property point center: Qt.point(110 * scaling, (flick ? 98 : 110) * scaling)
            readonly property real reach: 88 * scaling
            readonly property real unit: flick ? reach * 0.66 / 128 : 100 / 140 * scaling
            readonly property real ring: flick ? reach * 0.66 : 127.5 * unit
            readonly property var edge: {
                const radii = state.radii || []
                if (!radii.length) return []
                const points = radii.map((r, degree) => {
                    const angle = degree * Math.PI / 180
                    return Qt.point(center.x + Math.cos(angle) * r * unit, center.y + Math.sin(angle) * r * unit)
                })
                points.push(points[0])
                return points
            }
            x: place.rect.x * maps.ratio
            y: place.rect.y * maps.ratio
            width: place.rect.width * maps.ratio
            height: width

            Text {
                x: 0
                y: map.place.name.y * maps.ratio - map.y
                width: map.width
                horizontalAlignment: Text.AlignHCenter
                text: map.place.title || ""
                color: "#fafafa"
                font.pixelSize: Math.max(1, Math.round(12 * maps.ratio))
                font.weight: Font.DemiBold
                textFormat: Text.PlainText
                renderType: Text.NativeRendering
            }
            Rectangle {
                x: map.center.x - map.ring; y: map.center.y - map.ring
                width: map.ring * 2; height: width; radius: map.ring
                color: "transparent"
                border.width: Math.max(1, map.scaling)
                border.color: "#29ffffff"
            }
            Rectangle {
                x: map.center.x - map.ring; y: map.center.y
                width: map.ring * 2; height: Math.max(1, map.scaling)
                color: "#14ffffff"
            }
            Rectangle {
                x: map.center.x; y: map.center.y - map.ring
                width: Math.max(1, map.scaling); height: map.ring * 2
                color: "#14ffffff"
            }
            Shape {
                anchors.fill: parent
                visible: map.edge.length > 0
                ShapePath {
                    startX: map.edge.length ? map.edge[0].x : 0
                    startY: map.edge.length ? map.edge[0].y : 0
                    joinStyle: ShapePath.RoundJoin
                    fillColor: "#29ffffff"
                    strokeColor: maps.done
                    strokeWidth: 2 * map.scaling
                    PathPolyline { path: map.edge }
                }
            }
            Repeater {
                model: map.flick ? map.state.spokes.length : 0
                Rectangle {
                    id: spoke
                    required property int index
                    readonly property int seen: map.state.spokes?.[index] || 0
                    width: map.reach * 0.26 + height
                    height: 5 * map.scaling
                    radius: height / 2
                    color: seen === 3 ? maps.done : maps.missing
                    Rectangle {
                        visible: spoke.seen === 1 || spoke.seen === 2
                        x: spoke.seen === 1 ? map.reach * 0.15 : 0
                        width: map.reach * 0.11 + height
                        height: parent.height
                        radius: height / 2
                        color: maps.done
                    }
                    x: map.center.x + map.reach * 0.74 - height / 2
                    y: map.center.y - height / 2
                    transform: Rotation {
                        origin.x: map.center.x - spoke.x
                        origin.y: spoke.height / 2
                        angle: (spoke.index + 0.5) * 360 / map.state.spokes.length
                    }
                }
            }
            Repeater {
                model: map.flick ? map.state.bars.length : 0
                Rectangle {
                    id: bar
                    required property int index
                    readonly property int seen: map.state.bars?.[index] || 0
                    readonly property real pitch: 200 / map.state.bars.length
                    x: (10 + index * pitch) * map.scaling
                    y: 204 * map.scaling
                    width: Math.max(1, pitch - 0.5) * map.scaling
                    height: 10 * map.scaling
                    color: seen === 3 ? maps.done : maps.missing
                    Rectangle {
                        visible: bar.seen === 1 || bar.seen === 2
                        y: bar.seen === 2 ? parent.height / 2 : 0
                        width: parent.width
                        height: parent.height / 2
                        color: maps.done
                    }
                }
            }
            Rectangle {
                visible: !!map.state.point
                width: 8 * map.scaling; height: width; radius: width / 2
                x: map.center.x + (map.state.point?.[0] || 0) * map.unit - width / 2
                y: map.center.y + (map.state.point?.[1] || 0) * map.unit - height / 2
                color: "#ffffff"
            }
        }
    }
}

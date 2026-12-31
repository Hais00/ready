// SPDX-License-Identifier: GPL-3.0-only
pragma ComponentBehavior: Bound
import QtQuick

Item {
    id: osd
    property var performance: ({})
    property bool playing: false
    readonly property var counters: performance.osd || ({})
    readonly property var labels: counters.labels || []
    readonly property real margin: counters.margin || 0
    readonly property real fit: Math.max(0, Math.min(1,
        (width - 2 * margin) / Math.max(1, counters.width || 0),
        (height - 2 * margin) / Math.max(1, counters.height || 0)))

    Rectangle {
        width: osd.counters.width || 0
        height: osd.counters.height || 0
        x: osd.counters.left ? osd.margin : osd.width - width * osd.fit - osd.margin
        y: osd.counters.top ? osd.margin : osd.height - height * osd.fit - osd.margin
        scale: osd.fit
        transformOrigin: Item.TopLeft
        visible: osd.playing && !!osd.performance.osd && osd.fit > 0
        radius: 6
        color: Qt.rgba(0, 0, 0, osd.counters.opacity ?? 0)

        Repeater {
            model: osd.labels.length
            ReadyPerformanceLabel {
                required property int index
                label: osd.labels[index] || ({})
                elide: Text.ElideNone
                verticalAlignment: Text.AlignVCenter
            }
        }
        ReadyPerformanceGraph { dataModel: osd.counters.graph || ({}) }
    }
}

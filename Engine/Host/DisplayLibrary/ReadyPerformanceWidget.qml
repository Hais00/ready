// SPDX-License-Identifier: GPL-3.0-only
pragma ComponentBehavior: Bound
import QtQuick

Item {
    id: widget
    property var dataModel: ({})
    property real ratio: 1
    readonly property var tiles: dataModel.tiles || []
    readonly property var headings: dataModel.headings || []
    readonly property var rules: dataModel.rules || []

    ReadyPerformanceLabel { label: widget.dataModel.title || ({}); ratio: widget.ratio; verticalAlignment: Text.AlignVCenter }
    ReadyPerformanceLabel { label: widget.dataModel.subtitle || ({}); ratio: widget.ratio; verticalAlignment: Text.AlignVCenter }
    Repeater {
        model: widget.headings.length
        ReadyPerformanceLabel {
            required property int index
            label: widget.headings[index] || ({})
            ratio: widget.ratio
            verticalAlignment: Text.AlignVCenter
        }
    }
    Repeater {
        model: widget.rules.length
        Rectangle {
            required property int index
            readonly property var rule: widget.rules[index] || ({})
            readonly property var rect: rule.rect || ({})
            x: (rect.x || 0) * widget.ratio
            y: (rect.y || 0) * widget.ratio
            width: (rect.width || 0) * widget.ratio
            height: (rect.height || 0) * widget.ratio
            color: rule.color || "transparent"
        }
    }

    Repeater {
        model: widget.tiles.length
        Rectangle {
            id: tile
            required property int index
            readonly property var tileData: widget.tiles[index] || ({})
            readonly property var rect: tileData.rect || ({})
            x: (rect.x || 0) * widget.ratio
            y: (rect.y || 0) * widget.ratio
            width: (rect.width || 0) * widget.ratio
            height: (rect.height || 0) * widget.ratio
            radius: 8 * widget.ratio
            color: "#12ffffff"
            // Label positions in the shared model are relative to the widget.
            Item {
                x: -tile.x
                y: -tile.y
                ReadyPerformanceLabel {
                    label: tile.tileData.label || ({})
                    ratio: widget.ratio
                    wrapMode: Text.Wrap
                    maximumLineCount: 2
                }
                ReadyPerformanceLabel {
                    label: tile.tileData.value || ({})
                    ratio: widget.ratio
                    verticalAlignment: Text.AlignVCenter
                }
            }
        }
    }
    ReadyPerformanceGraph { dataModel: widget.dataModel.graph || ({}); ratio: widget.ratio }
}

// SPDX-License-Identifier: GPL-3.0-only
pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Effects

// The icon of a playing site with softly rounded corners. Until it is
// loaded a white glyph stands in, like the rest of the toolbar.
Item {
    id: mark
    property alias source: picture.source
    property string glyph: ""
    readonly property bool ready: picture.status === Image.Ready

    Image {
        anchors.fill: parent
        anchors.margins: 1
        visible: !mark.ready && !!mark.glyph
        source: mark.glyph
        fillMode: Image.PreserveAspectFit
        mipmap: true
    }
    Image {
        id: picture
        anchors.fill: parent
        visible: mark.ready
        fillMode: Image.PreserveAspectFit
        asynchronous: true
        mipmap: true
        layer.enabled: mark.ready
        layer.effect: MultiEffect { maskEnabled: true; maskSource: mask; autoPaddingEnabled: false }
    }
    Rectangle {
        id: mask
        anchors.fill: parent
        radius: width * 0.22
        visible: false
        layer.enabled: true
    }
}

// SPDX-License-Identifier: GPL-3.0-only
pragma ComponentBehavior: Bound
import QtQuick

Item {
    id: backdrop
    property url shader
    property real phase: 0
    // The selected item's shifts of the preset: colors, width and softness
    // of the bands. Mirrors BackdropMotion in CanvasColorBackdrop.swift.
    property var mood: [0, 0, 0, 0]
    property bool reduceMotion: false
    property bool initialized: false
    Component.onCompleted: initialized = true
    property vector4d place: Qt.vector4d(0, 0, 0, 0)
    property string placed: "0,0,0,0"
    onMoodChanged: {
        // Every model update brings a new array, usually with equal values.
        if (String(mood) === placed) return
        placed = String(mood)
        const next = Qt.vector4d(mood[0] || 0, mood[1] || 0, mood[2] || 0, mood[3] || 0)
        turn.stop()
        // Match ThemeTransition on Metal: keep the current phase and
        // take the shortest arc, even when interrupted by another choice.
        const angle = (next.x - place.x) * 0.75
        const hue = next.x - Math.atan2(Math.sin(angle), Math.cos(angle)) / 0.75
        turn.from = Qt.vector4d(hue, place.y, place.z, place.w)
        turn.to = next
        if (initialized && visible && !reduceMotion) turn.start()
        else place = next
    }
    PropertyAnimation { id: turn; target: backdrop; property: "place"; duration: 360; easing.type: Easing.InOutSine }
    onReduceMotionChanged: {
        if (reduceMotion && turn.running) { turn.stop(); place = turn.to }
    }
    readonly property real rasterScale: Math.min(1, 960 / Math.max(1, width), 540 / Math.max(1, height))
    readonly property size rasterExtent: Qt.size(Math.max(1, Math.round(width * rasterScale)),
                                                Math.max(1, Math.round(height * rasterScale)))

    Rectangle {
        anchors.fill: parent
        color: "#0b0b0c"
    }

    // Wait for the client's verified QSB. With no shader, ShaderEffect would
    // instantiate Qt's default texture pass with no source image.
    Loader {
        anchors.fill: parent
        active: String(backdrop.shader).length > 0
        sourceComponent: ShaderEffect {
            fragmentShader: backdrop.shader
            readonly property real time: backdrop.phase
            readonly property vector4d mood: backdrop.place
            readonly property size extent: backdrop.rasterExtent
            layer.enabled: backdrop.visible
            layer.textureSize: backdrop.rasterExtent
            layer.smooth: true
        }
    }
}

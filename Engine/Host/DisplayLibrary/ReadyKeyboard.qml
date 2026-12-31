// SPDX-License-Identifier: GPL-3.0-only
pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Effects
import QtQuick.Shapes

// The on-screen keyboard on the external monitor: a sheet of frosted glass over
// the page. ReadyKeyboardView has the same shapes, colors and times on the Mac.
// It stands beside the page, not in it: the glass shows the page out of focus.
Item {
    id: board
    objectName: "readyKeyboard"

    required property Item page
    // KeyboardPicture and KeyboardFocus. Empty: closed.
    property var picture: ({})
    property var selection: ({})
    property real density: 1
    // A game shows through the page. Its picture is not part of it.
    property bool transparentPage: false
    signal keyPressed(string id)
    signal dismissed()

    // Stays until it has left.
    property var shown: ({})
    property real amount: 0
    readonly property bool open: !!picture.keys
    readonly property rect place: fit(shown, width, height)
    readonly property real ratio: place.width / Math.max(1, shown.width || 1)
    readonly property bool still: !!shown.still
    readonly property bool above: place.y + place.height / 2 < height / 2
    readonly property var none: ({id: "", x: 0, y: 0, w: 0, h: 0, tone: 0, name: ""})

    onPictureChanged: {
        if (picture.keys) shown = picture
        amount = picture.keys ? 1 : 0
    }
    Behavior on amount { NumberAnimation { duration: 200; easing.type: Easing.OutCubic } }
    visible: amount > 0 && page.visible && !!shown.keys

    // KeyboardPicture.place has the same rule.
    function fit(p, w, h) {
        if (!p.keys || w <= 0 || h <= 0) return Qt.rect(0, 0, 0, 0)
        const scale = Math.max(0.4, Math.min(1.3, (w - 32) / p.width, h * 0.46 / p.height))
        const edge = 24 * Math.min(1, scale), high = p.height * scale, bottom = h - edge - high
        let y = bottom
        if (p.field?.length === 2) {
            const covered = top => Math.max(0, Math.min(top + high, p.field[1] * h) - Math.max(top, p.field[0] * h))
            if (covered(edge) < covered(bottom)) y = edge
        }
        return Qt.rect((w - p.width * scale) / 2, y, p.width * scale, high)
    }
    function contains(point) {
        return visible && open && point.x >= place.x && point.x < place.x + place.width
            && point.y >= place.y && point.y < place.y + place.height
    }
    function keyAt(x, y) {
        const half = 4 // no dead gap between two keys
        return (shown.keys || []).find(key => x / ratio >= key.x - half && x / ratio < key.x + key.w + half
            && y / ratio >= key.y - half && y / ratio < key.y + key.h + half)?.id || ""
    }

    // A click outside closes it and goes where it was aimed.
    MouseArea {
        anchors.fill: parent
        enabled: board.open
        acceptedButtons: Qt.AllButtons
        onPressed: mouse => {
            mouse.accepted = false
            board.dismissed()
        }
        onWheel: wheel => { wheel.accepted = false }
    }

    component Outline: Shape {
        id: outline
        property string path
        property color ink
        property real line: 1.7
        property real box: 24
        width: 24; height: 24
        scale: box / 24
        visible: !!path
        preferredRendererType: Shape.CurveRenderer
        ShapePath {
            strokeColor: outline.ink
            strokeWidth: outline.line
            fillColor: "transparent"
            capStyle: ShapePath.RoundCap
            joinStyle: ShapePath.RoundJoin
            PathSvg { path: outline.path }
        }
    }

    Item {
        id: sheet
        readonly property real around: 90 // for the shadow
        x: board.place.x - around
        y: board.place.y - around + (board.still ? 0 : (board.above ? -18 : 18) * (1 - board.amount))
        width: board.place.width + 2 * around
        height: board.place.height + 2 * around
        opacity: board.amount
        layer.enabled: board.amount < 1 // one sheet fades, not its parts
        layer.textureSize: Qt.size(Math.ceil(width * board.density), Math.ceil(height * board.density))

        Rectangle {
            x: panel.x; y: panel.y; width: panel.width; height: panel.height
            radius: panel.radius
            color: "#1c1c1e"
            opacity: board.transparentPage ? 0.72 : 1
            layer.enabled: true
            layer.effect: MultiEffect {
                shadowEnabled: true
                shadowColor: "#000000"
                shadowOpacity: 0.42
                blurMax: 64
                shadowBlur: 1
                shadowVerticalOffset: 12
                shadowHorizontalOffset: 0
            }
        }

        // Only what the monitor shows: past its edge there is nothing to blur.
        ShaderEffectSource {
            id: behind
            readonly property real reach: 64
            readonly property real fromX: Math.max(0, board.place.x - reach)
            readonly property real fromY: Math.max(0, board.place.y - reach)
            x: fromX - board.place.x + panel.x
            y: fromY - board.place.y + panel.y
            width: Math.min(board.width, board.place.x + board.place.width + reach) - fromX
            height: Math.min(board.height, board.place.y + board.place.height + reach) - fromY
            sourceItem: board.visible && !board.shown.solid ? board.page : null
            sourceRect: Qt.rect(fromX, fromY, width, height)
            textureSize: Qt.size(Math.max(1, Math.ceil(width / 2)), Math.max(1, Math.ceil(height / 2)))
            visible: false
        }
        Item {
            id: shape
            x: behind.x; y: behind.y; width: behind.width; height: behind.height
            visible: false
            layer.enabled: true
            layer.textureSize: Qt.size(Math.ceil(width * board.density), Math.ceil(height * board.density))
            Rectangle {
                x: panel.x - behind.x; y: panel.y - behind.y; width: panel.width; height: panel.height
                radius: panel.radius
            }
        }
        MultiEffect {
            objectName: "keyboardGlass"
            visible: !board.shown.solid
            x: behind.x; y: behind.y; width: behind.width; height: behind.height
            source: behind
            autoPaddingEnabled: false
            blurEnabled: true
            blurMax: 64
            blur: 1
            blurMultiplier: 0.5
            saturation: 0.4
            maskEnabled: true
            maskSource: shape
            maskThresholdMin: 0.5
            maskSpreadAtMin: 1
        }

        Rectangle {
            id: panel
            objectName: "keyboardPanel"
            x: sheet.around; y: sheet.around
            width: board.place.width; height: board.place.height
            radius: 26 * board.ratio
            color: board.shown.solid ? "#212123" : "#9e1c1c1e"
            border.width: Math.max(1 / board.density, board.ratio)
            border.color: "#2bffffff"

            MouseArea {
                anchors.fill: parent
                enabled: board.open
                hoverEnabled: true
                acceptedButtons: Qt.AllButtons
                onPressed: mouse => {
                    const id = mouse.button === Qt.LeftButton ? board.keyAt(mouse.x, mouse.y) : ""
                    if (id) board.keyPressed(id)
                }
                onWheel: wheel => { wheel.accepted = true }
            }

            Repeater {
                // By number: a key keeps its animation when its letter changes.
                model: board.shown.keys?.length || 0
                Item {
                    id: key
                    required property int index
                    readonly property var entry: board.shown.keys?.[index] ?? board.none
                    readonly property bool chosen: board.selection.selected === entry.id
                    readonly property int presses: board.selection.presses || 0
                    readonly property real quiet: [0.13, 0.07, 0.32, 0.5][entry.tone] || 0
                    readonly property color ink: chosen ? "#e0000000" : "#f2ffffff"
                    readonly property color faint: chosen ? "#80000000" : "#8cffffff"
                    objectName: "key." + entry.id
                    x: entry.x * board.ratio; y: entry.y * board.ratio
                    width: entry.w * board.ratio; height: entry.h * board.ratio
                    z: chosen ? 1 : 0
                    Accessible.role: Accessible.Button
                    Accessible.name: entry.name
                    onPressesChanged: if (presses > 0 && board.selection.pressed === entry.id) flash.restart()

                    Rectangle {
                        property real grown: key.chosen ? 3 * board.ratio : 0
                        anchors.fill: parent
                        anchors.margins: -grown
                        radius: 11 * board.ratio + grown
                        color: Qt.rgba(1, 1, 1, key.chosen ? 0.96 : key.quiet)
                        Behavior on grown { enabled: !board.still; NumberAnimation { duration: 90; easing.type: Easing.OutQuad } }
                        Behavior on color { ColorAnimation { duration: 90 } }
                        Rectangle {
                            id: light
                            anchors.fill: parent
                            radius: parent.radius
                            opacity: 0
                            NumberAnimation {
                                id: flash
                                target: light
                                property: "opacity"
                                from: key.chosen ? 0.28 : 0.5
                                to: 0
                                duration: 220
                                easing.type: Easing.OutQuad
                                onStarted: light.color = key.chosen ? "#000000" : "#ffffff"
                            }
                        }
                    }
                    Text {
                        visible: !!key.entry.text
                        anchors.centerIn: parent
                        text: key.entry.text || ""
                        textFormat: Text.PlainText
                        renderType: Text.QtRendering
                        color: key.ink
                        font.pixelSize: Math.round((key.entry.tone === 0 ? 21 : 16) * board.ratio)
                        font.weight: key.entry.tone === 0 ? Font.Normal : Font.Medium
                    }
                    Outline {
                        anchors.centerIn: parent
                        path: key.entry.icon || ""
                        ink: key.ink
                        box: 24 * board.ratio
                    }
                    Text {
                        visible: !!key.entry.hint
                        anchors { right: parent.right; rightMargin: 8 * board.ratio; verticalCenter: parent.top; verticalCenterOffset: 11 * board.ratio }
                        text: key.entry.hint || ""
                        textFormat: Text.PlainText
                        renderType: Text.QtRendering
                        color: key.faint
                        font.pixelSize: Math.round(11 * board.ratio)
                        font.weight: Font.DemiBold
                    }
                    Outline {
                        anchors { horizontalCenter: parent.right; horizontalCenterOffset: -13.5 * board.ratio
                                  verticalCenter: parent.top; verticalCenterOffset: 11 * board.ratio }
                        path: key.entry.hintIcon || ""
                        ink: key.faint
                        box: 11 * board.ratio
                        line: 1.3 * 24 / 11
                    }
                }
            }
        }
    }
}

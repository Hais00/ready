// SPDX-License-Identifier: GPL-3.0-only
pragma ComponentBehavior: Bound
import QtQuick
import "ReadyStrings.js" as Tr

// The letters below the actions of Browse: a quick filter for its rows. Same
// measures as LibraryAlphabetLayout in LibraryAlphabet.swift.
Item {
    id: bar
    property var rows: []
    property string letter: ""
    property real unit: 1
    property real margin: 0
    property real above: 0 // the lower edge of the actions
    property bool focused: false
    property bool interactive: true
    property bool reduceMotion: false
    signal chosen(string letter)

    readonly property bool shown: rows.length > 0
    // The letters stay as they were while they dissolve.
    property var last: []
    onRowsChanged: if (rows.length) last = rows
    readonly property var latin: "#ABCDEFGHIJKLMNOPQRSTUVWXYZ".split("")
    readonly property string filled: last.map(row => row.letter).join("\n")
    readonly property string others: filled.split("\n").filter(name => name && !latin.includes(name)).join("\n")
    readonly property var letters: others ? latin.concat(others.split("\n")) : latin
    readonly property string current: shown ? letter : ""

    // The space between the letters gives way first, then their size.
    readonly property real step: Math.min(44 * unit, (parent.width - 2 * margin) / letters.length)
    readonly property real fontSize: Math.min(Math.max(12, Math.round(18 * unit)), step * 0.78)
    // The first letter, not its target, stands on the margin.
    readonly property real indent: Math.round((step - 0.64 * fontSize) / 2)
    x: margin - indent
    width: step * letters.length
    height: Math.max(28, Math.round(36 * unit))
    // Between the actions and the line of the messages.
    y: Math.round(Math.min((above + parent.height) / 2, parent.height - 36 - height / 2) - height / 2)

    opacity: shown ? 1 : 0
    visible: opacity > 0
    enabled: shown
    Behavior on opacity {
        enabled: !bar.reduceMotion
        NumberAnimation { duration: 160 }
    }
    Accessible.role: Accessible.PageTabList
    Accessible.name: Tr.t("Alfabeto")

    // In the coordinates of the page. Only letters with games answer.
    function pointsAt(x, y) {
        if (!shown || y < bar.y || y >= bar.y + height) return false
        const name = letters[Math.floor((x - bar.x) / step)]
        return !!name && filled.split("\n").includes(name)
    }

    Repeater {
        model: bar.letters
        Text {
            id: key
            required property string modelData
            required property int index
            readonly property bool present: bar.filled.split("\n").includes(modelData)
            readonly property bool chosen: bar.current === modelData
            objectName: "alphabet." + modelData
            x: index * bar.step
            y: -1 // Core Text sets the same letters a little higher
            width: bar.step
            height: bar.height
            horizontalAlignment: Text.AlignHCenter
            verticalAlignment: Text.AlignVCenter
            textFormat: Text.PlainText
            renderType: Text.NativeRendering
            text: modelData
            color: "white"
            font.pixelSize: chosen && bar.focused ? bar.fontSize * 1.3 : bar.fontSize
            font.weight: chosen ? Font.DemiBold : Font.Medium
            opacity: chosen || (present && pointer.containsMouse) ? 1 : !present ? 0.2 : bar.focused ? 0.78 : 0.56
            Behavior on opacity {
                enabled: !bar.reduceMotion
                NumberAnimation { duration: 120 }
            }
            Accessible.role: Accessible.PageTab
            Accessible.name: modelData === "#" ? Tr.t("Numeri e simboli") : modelData
            Accessible.selected: chosen
            Accessible.focused: chosen && bar.focused
            Accessible.ignored: !present
            Accessible.onPressAction: if (present) bar.chosen(modelData)
            MouseArea {
                id: pointer
                anchors.fill: parent
                enabled: key.present && bar.interactive
                hoverEnabled: true
                cursorShape: Qt.PointingHandCursor
                onClicked: bar.chosen(key.modelData)
            }
        }
    }
    // The line of the header's tabs.
    ReadyFocusLine {
        objectName: "alphabetLine"
        readonly property int spot: bar.letters.indexOf(bar.current)
        readonly property real length: Math.round(bar.fontSize * 0.9)
        resting: spot < 0 ? Qt.rect(0, 0, 0, 0)
            : Qt.rect((spot + 0.5) * bar.step - length / 2, Math.round(bar.height / 2) + Math.round(bar.fontSize * 0.63) + 3, length, 2.5)
        pointed: Qt.rect(0, 0, 0, 0)
        viewport: Qt.size(bar.width, bar.height)
        navigating: false
        withinRow: false
        animate: !bar.reduceMotion && bar.visible
    }
}

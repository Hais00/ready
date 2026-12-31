import QtQuick
import "ReadyStrings.js" as Tr

Rectangle {
    id: library
    width: 1920
    height: 1080
    color: "#171923"
    focus: true

    property real pointerX: width * 0.5
    property real pointerY: height * 0.5
    property bool inputActive: false
    property string inputKind: ""
    property string activity: Tr.t("In attesa dei comandi")
    property int selected: 0
    property int activations: 0

    function select(index, source) {
        selected = (index + 3) % 3
        activity = source + " · " + titles[selected]
    }

    function activate(index, source) {
        select(index, source)
        activations++
        activity = source + " · " + titles[selected] + " · " + activations
    }

    readonly property var titles: [Tr.t("Giochi"), Tr.t("Preferiti"), Tr.t("Impostazioni")]

    Keys.onPressed: event => {
        if (event.key === Qt.Key_Left || event.key === Qt.Key_Up)
            select(selected - 1, inputKind)
        else if (event.key === Qt.Key_Right || event.key === Qt.Key_Down || event.key === Qt.Key_Tab)
            select(selected + 1, inputKind)
        else if (event.key === Qt.Key_Return || event.key === Qt.Key_Space)
            activate(selected, inputKind)
        else if (event.key === Qt.Key_Escape)
            select(0, inputKind)
        else
            return
        event.accepted = true
    }

    Text {
        x: parent.width * 0.08
        y: parent.height * 0.14
        text: Tr.t("Libreria Ready")
        color: "#f5f7ff"
        font.pixelSize: library.height * 0.07
        font.bold: true
    }

    Row {
        x: parent.width * 0.08
        y: parent.height * 0.36
        spacing: library.width * 0.025
        Repeater {
            model: library.titles
            Rectangle {
                required property string modelData
                required property int index
                width: library.width * 0.26
                height: library.height * 0.25
                radius: 18
                color: index === library.selected ? "#5755b3" : "#292d40"
                Text {
                    anchors.centerIn: parent
                    text: parent.modelData
                    color: "#ffffff"
                    font.pixelSize: library.height * 0.034
                }
                MouseArea {
                    anchors.fill: parent
                    hoverEnabled: true
                    onEntered: library.select(parent.index, "Mouse")
                    onClicked: library.activate(parent.index, "Mouse")
                    onWheel: wheel => library.select(library.selected + (wheel.angleDelta.y > 0 ? -1 : 1), "Mouse")
                }
            }
        }
    }

    Text {
        x: parent.width * 0.08
        y: parent.height * 0.72
        text: library.activity
        color: "#eef0fa"
        font.pixelSize: library.height * 0.036
    }

    Rectangle {
        x: library.pointerX - width / 2
        y: library.pointerY - height / 2
        visible: library.inputActive
        width: Math.max(20, library.height * 0.024)
        height: width
        radius: width / 2
        color: "#fff"
        border.width: 3
        border.color: "#15151e"
        z: 1
    }
}

// SPDX-License-Identifier: GPL-3.0-only
import QtQuick
import "ReadyStrings.js" as Tr

Item {
    id: sample
    property real pointerX: width * 0.5
    property real pointerY: height * 0.5
    property bool inputActive: false
    property bool syntheticGameActive: true
    property string inputKind: ""
    property int selected: 0
    property int activations: 0

    Rectangle {
        anchors.fill: parent
        color: "#171717"
        visible: !sample.syntheticGameActive
    }

    Rectangle {
        x: parent.width * 0.25
        y: parent.height * 0.25
        width: parent.width * 0.5
        height: parent.height * 0.5
        color: sample.syntheticGameActive ? "#80e05020" : "#333333"

        Text {
            anchors.centerIn: parent
            text: sample.syntheticGameActive ? Tr.t("Interfaccia Qt Quick") : Tr.t("Libreria Ready")
            color: "white"
            font.pixelSize: 44
        }
    }

    Text {
        x: 40
        y: 40
        visible: sample.syntheticGameActive
        text: Tr.t("Immagine Vulkan di prova")
        color: "white"
        font.pixelSize: 30
    }
}

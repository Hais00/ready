// SPDX-License-Identifier: GPL-3.0-only
import QtQuick
import "ReadyStrings.js" as Tr

Item {
    id: page
    property var fields: ({})
    property var icons: ({})
    property string selectedStore: ""
    signal activate(string store)
    readonly property var stores: fields.stores || []
    property string focusedEngine: ""
    readonly property var engineGroups: [
        { id: "steam", title: Tr.t("Motore Steam"), status: fields.steamEngineStatus || "", choices: fields.steamEngines || [] },
        { id: "epic", title: Tr.t("Motore Epic Games"), status: fields.epicEngineStatus || "", choices: fields.epicEngines || [] }
    ].filter(group => group.choices.length > 0)
    signal chooseEngine(string store, string id)
    implicitHeight: cards.y + cards.height + 20 + engineGroups.length * 68

    component Label: Text {
        color: "white"
        renderType: Text.NativeRendering
        textFormat: Text.PlainText
    }

    Label {
        width: parent.width
        height: 24
        text: fields.title || ""
        font.pixelSize: 18
        font.weight: Font.Bold
    }
    Label {
        y: 26
        width: parent.width
        text: fields.subtitle || ""
        font.pixelSize: 12
        color: "#d6ffffff"
        elide: Text.ElideRight
    }

    Grid {
        id: cards
        y: 52
        width: parent.width
        columns: 2
        columnSpacing: 12
        rowSpacing: 10
        Repeater {
            model: page.stores
            Rectangle {
                id: card
                required property var modelData
                width: (page.width - 12) / 2
                height: 66
                radius: 12
                color: "#665c5c5c"
                border.color: page.selectedStore === modelData.id ? "#f2ffffff" : "#33ffffff"
                border.width: page.selectedStore === modelData.id ? 2 : 1

                Image {
                    x: 11; y: 11; width: 44; height: 44
                    source: page.icons["store-" + card.modelData.id] || ""
                    fillMode: Image.PreserveAspectFit
                    asynchronous: true
                }
                Label {
                    x: 66; y: 12; width: parent.width - 180
                    text: card.modelData.title
                    font.pixelSize: 14
                    font.weight: Font.Bold
                    elide: Text.ElideRight
                }
                Label {
                    x: 66; y: 34; width: parent.width - 180
                    text: card.modelData.status
                    font.pixelSize: 12
                    font.weight: Font.Medium
                    color: "#d6ffffff"
                    elide: Text.ElideRight
                }
                Rectangle {
                    anchors.verticalCenter: parent.verticalCenter
                    anchors.right: parent.right
                    anchors.rightMargin: 12
                    width: 102; height: 32; radius: 16
                    color: card.modelData.button === Tr.t("Accedi") ? "#e8ffffff" : "#665c5c5c"
                    border.width: card.modelData.button === Tr.t("Accedi") ? 0 : 1
                    border.color: "#33ffffff"
                    Label {
                        anchors.centerIn: parent
                        text: card.modelData.button
                        color: card.modelData.button === Tr.t("Accedi") ? "#121212" : "white"
                        font.pixelSize: 13
                        font.weight: Font.DemiBold
                    }
                }
                MouseArea {
                    anchors.fill: parent
                    onClicked: page.activate(card.modelData.id)
                }
            }
        }
    }

    Column {
        y: cards.y + cards.height + 12
        width: page.width
        spacing: 10
        Repeater {
            model: page.engineGroups
            Rectangle {
                id: engineGroup
                required property var modelData
                width: page.width
                height: 58
                radius: 12
                color: "#665c5c5c"
                border.width: 1
                border.color: "#33ffffff"
                Label { x: 14; y: 9; text: engineGroup.modelData.title; font.pixelSize: 14; font.weight: Font.DemiBold }
                Label {
                    x: 14; y: 31; width: Math.max(0, choices.x - 26)
                    text: engineGroup.modelData.status
                    color: "#d6ffffff"
                    font.pixelSize: 12
                    elide: Text.ElideRight
                }
                Row {
                    id: choices
                    anchors.right: parent.right
                    anchors.rightMargin: 12
                    anchors.verticalCenter: parent.verticalCenter
                    spacing: 4
                    Repeater {
                        model: engineGroup.modelData.choices
                        Rectangle {
                            id: choice
                            required property var modelData
                            width: caption.implicitWidth + 26
                            height: 32
                            radius: 16
                            color: modelData.selected ? "#e8ffffff" : "#665c5c5c"
                            opacity: modelData.enabled || modelData.selected ? 1 : 0.5
                            border.width: page.focusedEngine === engineGroup.modelData.id + ":" + modelData.id ? 2 : modelData.selected ? 0 : 1
                            border.color: page.focusedEngine === engineGroup.modelData.id + ":" + modelData.id ? "#f2ffffff" : "#33ffffff"
                            Label {
                                id: caption
                                anchors.centerIn: parent
                                text: choice.modelData.title
                                color: choice.modelData.selected ? "#121212" : "white"
                                font.pixelSize: 13
                                font.weight: Font.DemiBold
                            }
                            MouseArea {
                                anchors.fill: parent
                                enabled: choice.modelData.enabled
                                onClicked: page.chooseEngine(engineGroup.modelData.id, choice.modelData.id)
                            }
                        }
                    }
                }
            }
        }
    }
}

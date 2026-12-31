// SPDX-License-Identifier: GPL-3.0-only
import QtQuick
import "ReadyStrings.js" as Tr

Flickable {
    id: page
    property point pointerInScene: Qt.point(-1,-1)
    property bool navigating: false
    property bool reduceMotion: false
    property var fields: ({})
    property string navigationTitle: Tr.t("Social")
    property bool hasSettingsHeader: true
    property var tabs: []
    property string selectedTab: "overview"
    property var accounts: ({})
    property var icons: ({})
    property var nativePage: ({})
    readonly property bool projectsPage: selectedTab !== "accounts" && !!nativePage.elements && nativePage.elements.length > 0
    property string selectedPreference: ""
    readonly property var navigation: (hasSettingsHeader ? [] : ["back"].concat(tabs.filter(entry => entry.id !== selectedTab)
        .map(entry => "tab:" + entry.id))).concat(selectedTab === "accounts"
        ? storeAccounts.stores.map(entry => "store:" + entry.id).concat(
            storeAccounts.engineGroups.reduce((ids, group) => ids.concat(group.choices
                .filter(entry => entry.enabled).map(entry => "engine:" + group.id + ":" + entry.id)), []))
        : (fields.rows || []).map(entry => "row:" + entry.id))
    signal back
    signal toggle(string id)
    signal tab(string id)
    signal pageInput(string payload)
    signal store(string id)
    signal storeEngine(string store, string id)

    contentWidth: width
    contentHeight: Math.max(height, body.y + body.height + 28)
    clip: true
    boundsBehavior: Flickable.StopAtBounds
    flickableDirection: Flickable.VerticalFlick

    onSelectedTabChanged: {
        selectedPreference = ""
        contentY = 0
    }

    function adjustSlider(step) { return projectsPage && projection.adjustSlider(step) }
    function atLeftEdge() { return projectsPage && projection.atLeftEdge() }

    function move(step, insideList) {
        if (projectsPage) {
            projection.move(step, insideList)
            return
        }
        if (!navigation.length) return
        const index = navigation.indexOf(selectedPreference)
        const next = index < 0 ? (step > 0 ? 0 : navigation.length - 1) : (index + navigation.length + step) % navigation.length
        selectedPreference = navigation[next]
        if ((selectedPreference.startsWith("store:") || selectedPreference.startsWith("engine:")) && storeAccounts.y + body.y + storeAccounts.height > contentY + height)
            contentY = Math.min(contentHeight - height, storeAccounts.y + body.y + storeAccounts.height - height)
        else if (selectedPreference === "back" || selectedPreference.startsWith("tab:")) contentY = 0
    }

    function activate() {
        if (projectsPage) {
            projection.activate()
            return
        }
        if (selectedPreference === "back") back()
        else if (selectedPreference.startsWith("tab:")) tab(selectedPreference.slice(4))
        else if (selectedPreference.startsWith("store:")) store(selectedPreference.slice(6))
        else if (selectedPreference.startsWith("engine:")) {
            const engine = selectedPreference.split(":")
            storeEngine(engine[1], engine[2])
        }
        else if (selectedPreference.startsWith("row:")) toggle(selectedPreference.slice(4))
        else move(1)
    }

    function cancelMenu() { return projectsPage && projection.cancelMenu() }

    component Label: Text {
        color: "white"
        renderType: Text.NativeRendering
        textFormat: Text.PlainText
    }
    component Card: Rectangle {
        color: "#09ffffff"
        border.width: 1
        border.color: "#14ffffff"
        radius: 14
    }

    Column {
        id: body
        width: parent.width - 64
        x: 32
        y: page.hasSettingsHeader ? 20 : 104
        spacing: 10

        Item {
            visible: !page.hasSettingsHeader
            width: parent.width
            height: 34
            Label {
                y: 7
                text: page.navigationTitle
                color: "#dddddd"
                font.pixelSize: 13
                font.weight: Font.DemiBold
            }
            Rectangle {
                anchors.right: parent.right
                width: 84
                height: 32
                radius: 16
                color: "#665c5c5c"
                border.width: page.selectedPreference === "back" ? 2 : 1
                border.color: page.selectedPreference === "back" ? "#f2ffffff" : "#33ffffff"
                Label { anchors.centerIn: parent; text: Tr.t("Indietro"); font.pixelSize: 14; font.weight: Font.DemiBold }
                MouseArea { anchors.fill: parent; onClicked: page.back() }
            }
        }
        Row {
            visible: !page.hasSettingsHeader
            spacing: 8
            Repeater {
                model: page.tabs
                Rectangle {
                    required property var modelData
                    width: tabTitle.implicitWidth + 28
                    height: 32
                    radius: 16
                    color: modelData.id === page.selectedTab ? "#e8ffffff" : "#665c5c5c"
                    border.width: page.selectedPreference === "tab:" + modelData.id ? 2 : 1
                    border.color: page.selectedPreference === "tab:" + modelData.id ? "#f2ffffff" : "#33ffffff"
                    Label {
                        id: tabTitle
                        anchors.centerIn: parent
                        text: modelData.title
                        font.pixelSize: 14
                        font.weight: Font.DemiBold
                        color: modelData.id === page.selectedTab ? "#121212" : "#fcfcfc"
                    }
                    MouseArea {
                        anchors.fill: parent
                        enabled: modelData.id !== page.selectedTab
                        onClicked: page.tab(modelData.id)
                    }
                }
            }
        }
        Label {
            visible: !page.hasSettingsHeader && !!page.nativePage.title
            height: 34
            text: page.nativePage.title || ""
            font.pixelSize: 23; font.weight: Font.Bold
        }
        Label {
            width: parent.width
            height: 28
            text: page.selectedTab === "accounts"
                ? Tr.t("Gestione accessi e sincronizzazione librerie. Seleziona uno store per gestire l'account. Le credenziali sono salvate esclusivamente in file privati protetti di Ready (zero Portachiavi).")
                : page.nativePage.message || ""
            visible: !page.hasSettingsHeader && text !== ""
            color: "#d6ffffff"
            font.pixelSize: 14
            wrapMode: Text.Wrap
        }

        ReadyProjectedPage {
            id: projection
            pointerInScene: page.pointerInScene
            navigating: page.navigating
            reduceMotion: page.reduceMotion
            viewportTop: page.contentY - body.y - y
            viewportBottom: viewportTop + page.height
            visible: page.projectsPage
            width: parent.width
            height: implicitHeight
            fields: page.nativePage
            onReveal: (top, bottom) => {
                const y = body.y + projection.y
                if (y + top < page.contentY) page.contentY = y + top
                else if (y + bottom > page.contentY + page.height)
                    page.contentY = Math.min(page.contentHeight - page.height, y + bottom - page.height)
            }
            onInput: payload => page.pageInput(payload)
        }
        ReadyStoreAccounts {
            id: storeAccounts
            visible: page.selectedTab === "accounts"
            width: parent.width
            height: implicitHeight
            fields: page.accounts
            selectedStore: page.selectedPreference.startsWith("store:") ? page.selectedPreference.slice(6) : ""
            icons: page.icons
            focusedEngine: page.selectedPreference.startsWith("engine:") ? page.selectedPreference.slice(7) : ""
            onActivate: id => page.store(id)
            onChooseEngine: (store, id) => page.storeEngine(store, id)
        }
        Repeater {
            model: page.projectsPage ? [] : fields.rows || []
            Card {
                id: row
                required property var modelData
                width: body.width
                height: 72
                border.color: page.selectedPreference === "row:" + modelData.id ? "#f2ffffff" : "#14ffffff"
                Label {
                    x: 12; y: 8; width: parent.width - 80
                    text: row.modelData.title
                    font.pixelSize: 14; font.weight: Font.DemiBold
                }
                Label {
                    x: 12; y: 28; width: parent.width - 80
                    text: row.modelData.description
                    font.pixelSize: 12; color: "#d6ffffff"
                    wrapMode: Text.Wrap
                }
                Rectangle {
                    width: 46
                    height: 26
                    anchors.right: parent.right
                    anchors.rightMargin: 12
                    anchors.verticalCenter: parent.verticalCenter
                    radius: 13
                    color: row.modelData.enabled ? "#e8ffffff" : "#38ffffff"
                    Rectangle {
                        width: 20; height: 20; radius: 10; y: 3
                        x: row.modelData.enabled ? 23 : 3
                        color: row.modelData.enabled ? "#121212" : "#ffffff"
                    }
                }
                MouseArea {
                    anchors.fill: parent
                    onClicked: {
                        page.selectedPreference = "row:" + row.modelData.id
                        page.toggle(row.modelData.id)
                    }
                }
            }
        }
    }
}

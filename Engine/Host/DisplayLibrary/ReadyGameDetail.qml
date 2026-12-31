// SPDX-License-Identifier: GPL-3.0-only
import QtQuick
import QtQuick.Shapes
import "ReadyStrings.js" as Tr

Flickable {
    id: detail
    property string gameID: ""
    property var fields: ({})
    property var artwork: ({})
    property bool artworkAspectFit: true
    property url backIcon
    property url optionsIcon
    property url retryIcon
    property bool reduceMotion: false
    property Item launchLayer
    property real launchProgress: 0
    property real launchTime: 0
    property bool launchReturning: false
    readonly property rect launchCancelRect: Qt.rect(hero.x + primaryButton.x,
        Math.min(detail.height - 46, hero.y + primaryButton.y + primaryButton.height + 10), primaryButton.width, 36)
    signal back
    signal primary
    signal options
    signal action(string name, string value)
    // Where the game goes, asked in place of the title.
    property var installChoice: null
    property var icons: ({})
    readonly property alias choice: installPlaces
    property string restingPrimary: ""
    onFieldsChanged: if (!installChoice) restingPrimary = fields.primaryTitle || ""
    onInstallChoiceChanged: {
        if (installChoice) contentY = 0
        else restingPrimary = fields.primaryTitle || ""
    }
    property string selectedControl: ""
    readonly property var actions: fields.primaryEnabled ? ["back", "options", "primary"] : ["back", "options"]
    readonly property bool narrow: width < 840
    readonly property real heroHeight: Math.min(620, Math.max(narrow ? 440 : 390, width * 0.40))
    readonly property real padding: 32
    readonly property real gap: 28
    readonly property real available: width - 2 * padding
    readonly property real panelWidth: narrow ? available : Math.min(360, Math.max(286, available * 0.32))
    readonly property real descriptionWidth: narrow ? available : Math.max(220, available - panelWidth - gap)
    readonly property real panelY: narrow ? about.y + about.height + gap : heroHeight + gap

    clip: true
    boundsBehavior: Flickable.StopAtBounds
    flickableDirection: Flickable.VerticalFlick
    contentWidth: width
    contentHeight: Math.max(height, about.y + about.height + 32, panel.y + panel.height + 32)

    onGameIDChanged: {
        selectedControl = ""
        contentY = 0
    }

    function move(step) {
        const index = actions.indexOf(selectedControl)
        const next = index < 0 ? (step > 0 ? 0 : actions.length - 1) : (index + actions.length + step) % actions.length
        selectedControl = actions[next]
        const button = selectedControl === "back" ? backButton : selectedControl === "options" ? optionsButton : primaryButton
        if (button.y < contentY) contentY = button.y
        else if (button.y + button.height > contentY + height)
            contentY = Math.min(contentHeight - height, button.y + button.height - height)
    }

    function activate() {
        if (selectedControl === "back") back()
        else if (selectedControl === "options") options()
        else if (selectedControl === "primary" && fields.primaryEnabled) primary()
        else move(1)
    }

    function cursorAt(source, x, y) {
        const place = installPlaces.mapFromItem(source, x, y)
        if (installPlaces.placeAt(place.x, place.y)) return "hand"
        const buttons = fields.primaryEnabled ? [backButton, optionsButton, primaryButton] : [backButton, optionsButton]
        return buttons.some(button => button.contains(button.mapFromItem(source, x, y))) ? "hand" : "arrow"
    }

    component Label: Text {
        color: "#ffffff"
        textFormat: Text.PlainText
        renderType: Text.NativeRendering
    }

    Rectangle {
        id: hero
        objectName: "readyGameHero"
        parent: detail.launchLayer || detail.contentItem
        visible: detail.visible
        x: detail.launchLayer ? detail.x * (1 - detail.launchProgress) : 0
        y: detail.launchLayer ? (detail.y - detail.contentY) * (1 - detail.launchProgress) : 0
        width: detail.launchLayer
            ? detail.width + (detail.launchLayer.width - detail.width) * detail.launchProgress : detail.width
        height: detail.launchLayer
            ? detail.heroHeight + (detail.launchLayer.height - detail.heroHeight) * detail.launchProgress : detail.heroHeight
        z: detail.launchLayer ? 1 : 0
        clip: true
        gradient: Gradient {
            GradientStop { position: 0; color: "#1a1a1a" }
            GradientStop { position: 0.5; color: "#090909" }
            GradientStop { position: 1; color: "#000000" }
        }

        Image {
            anchors.centerIn: parent
            readonly property real sourceWidth: detail.artwork.width || 0
            readonly property real sourceHeight: detail.artwork.height || 0
            readonly property bool panoramic: sourceWidth * 9 > sourceHeight * 16
            function fitScale(width, height) { return Math.min(width / sourceWidth, height / sourceHeight) }
            function coverScale(width, height) { return Math.max(width / sourceWidth, height / sourceHeight) }
            readonly property real sizing: {
                if (!sourceWidth || !sourceHeight) return 1
                const resting = detail.artworkAspectFit ? Math.min(1, fitScale(detail.width, detail.heroHeight))
                    : coverScale(detail.width, detail.heroHeight)
                if (!detail.launchLayer) return resting
                const width = detail.launchLayer.width
                const height = detail.launchLayer.height
                const expanded = detail.artworkAspectFit ? Math.min(1, fitScale(width, height))
                    : panoramic ? coverScale(width, height) : fitScale(width, height)
                return resting + (expanded - resting) * detail.launchProgress
            }
            width: sourceWidth ? sourceWidth * sizing : parent.width
            height: sourceHeight ? sourceHeight * sizing : parent.height
            source: detail.artwork.source || (typeof detail.artwork === "string" ? detail.artwork : "")
            fillMode: detail.artworkAspectFit ? Image.PreserveAspectFit : Image.PreserveAspectCrop
            asynchronous: true
        }
        Rectangle {
            anchors.fill: parent
            gradient: Gradient {
                GradientStop { position: 0; color: "#0a000000" }
                GradientStop { position: 0.48; color: "#2e000000" }
                GradientStop { position: 1; color: "#db000000" }
            }
        }
        Label {
            opacity: 1 - installPlaces.turned
            transform: Translate { y: -installPlaces.turned * installPlaces.rise }
            x: detail.padding + 2
            y: summary.y - height - 8
            width: parent.width - 2 * detail.padding - (detail.narrow ? 0 : 260)
            height: Math.min(108, Math.max(48, implicitHeight))
            text: fields.title || ""
            wrapMode: Text.Wrap
            maximumLineCount: 2
            elide: Text.ElideRight
            font.pixelSize: detail.width < 720 ? 29 : 40
            font.weight: Font.Bold
        }
        Label {
            id: summary
            opacity: 1 - installPlaces.turned
            transform: Translate { y: -installPlaces.turned * installPlaces.rise }
            x: detail.padding + 2
            y: parent.height - (detail.narrow ? 124 : 36) - height
            width: parent.width - 2 * detail.padding - (detail.narrow ? 0 : 260)
            height: 20
            text: fields.summary || ""
            font.pixelSize: 15
            font.weight: Font.Medium
            color: "#c8c8c8"
            elide: Text.ElideRight
        }

        ReadyInstallChoice {
            id: installPlaces
            anchors.fill: parent
            visible: !detail.launchLayer && (open || turned > 0)
            content: detail.installChoice
            icons: detail.icons
            reduceMotion: detail.reduceMotion
            page: true
            start: detail.padding
            end: detail.narrow ? hero.width - detail.padding : optionsButton.x - 24
            ground: detail.narrow ? primaryButton.y - 20 : primaryButton.y + primaryButton.height
            edge: hero.width
            onAction: (name, value) => detail.action(name, value)
        }

        Rectangle {
            id: primaryButton
            objectName: "readyGamePrimary"
            x: hero.width - detail.padding - width
            y: hero.height - 88 - 24 * detail.launchProgress
            width: Math.min(176 + 16 * detail.launchProgress, hero.width - 2 * detail.padding - 64)
            height: 52 + 4 * detail.launchProgress
            radius: 12
            readonly property string failure: detail.launchLayer ? "" : fields.primaryFailure || ""
            color: failure ? (primaryHit.containsMouse ? "#d2463c" : "#b8332b") : fields.primaryEnabled ? "#d4d4d4" : "#505050"
            Accessible.role: Accessible.Button
            Accessible.name: failure ? Tr.t("Riprova l’avvio del gioco") + ". " + failure : fields.primaryTitle || ""
            Loader {
                anchors.fill: parent
                active: !!primaryButton.failure
                sourceComponent: ReadyFailureLabel {
                    message: primaryButton.failure
                    sign: detail.retryIcon
                    ground: primaryButton.color
                    still: detail.reduceMotion
                }
            }
            border.width: detail.selectedControl === "primary" ? 2 : 0
            border.color: "#666666"
            Label {
                anchors.centerIn: parent
                visible: !primaryButton.failure
                text: detail.launchLayer && detail.launchTime >= 0.5 ? Tr.t("Caricamento")
                    : detail.launchLayer ? fields.primaryTitle || "" : detail.restingPrimary
                opacity: !detail.launchLayer ? 1 - installPlaces.swapped : Math.max(0, (Math.abs(detail.launchTime - 0.5) - 0.1) / 0.4)
                font.pixelSize: 16
                font.weight: Font.DemiBold
                color: fields.primaryEnabled ? "#161616" : "#eeeeee"
            }
            Label {
                objectName: "readyGameInstallHere"
                anchors.centerIn: parent
                visible: opacity > 0 && !detail.launchLayer
                opacity: installPlaces.swapped
                text: installPlaces.primary
                font.pixelSize: 16
                font.weight: Font.DemiBold
                color: fields.primaryEnabled ? "#161616" : "#eeeeee"
            }
            Shape {
                id: loadingIndicator
                x: 12
                width: 18
                height: 18
                anchors.verticalCenter: parent.verticalCenter
                visible: !!detail.launchLayer && !detail.launchReturning
                opacity: detail.launchTime
                ShapePath {
                    fillColor: "transparent"
                    strokeColor: "#303030"
                    strokeWidth: 2
                    capStyle: ShapePath.RoundCap
                    PathAngleArc { centerX: 9; centerY: 9; radiusX: 7; radiusY: 7; sweepAngle: 280 }
                }
                NumberAnimation on rotation {
                    running: loadingIndicator.visible
                    loops: Animation.Infinite
                    from: 0
                    to: 360
                    duration: 1000
                }
            }
            MouseArea {
                anchors.fill: parent
                id: primaryHit
                hoverEnabled: !!primaryButton.failure
                enabled: !!fields.primaryEnabled
                onClicked: detail.primary()
            }
        }

        Rectangle {
            id: optionsButton
            objectName: "readyGameOptions"
            Accessible.role: Accessible.Button
            Accessible.name: installPlaces.open ? Tr.t("Indietro") : Tr.t("Opzioni")
            Accessible.onPressAction: detail.options()
            opacity: 1 - detail.launchProgress
            x: primaryButton.x - 64
            y: primaryButton.y
            width: 52
            height: 52
            radius: 12
            color: "#333333"
            border.width: detail.selectedControl === "options" ? 2 : 0
            border.color: "#acacac"
            Image {
                anchors.fill: parent
                anchors.margins: 12
                source: detail.optionsIcon
                opacity: 1 - installPlaces.swapped
                fillMode: Image.PreserveAspectFit
            }
            Image {
                anchors.fill: parent
                anchors.margins: 12
                visible: opacity > 0
                opacity: installPlaces.swapped
                source: detail.icons["arrow.left"] || ""
                fillMode: Image.PreserveAspectFit
            }
            MouseArea { anchors.fill: parent; onClicked: detail.options() }
        }

        Rectangle {
            id: backButton
            opacity: 1 - detail.launchProgress
            x: 24
            y: 104 - 84 * detail.launchProgress
            width: 44
            height: 44
            radius: 10
            color: returnMouse.containsMouse ? "#882d2d2d" : "transparent"
            border.width: detail.selectedControl === "back" ? 2 : 0
            border.color: "#acacac"
            Image {
                anchors.fill: parent
                anchors.margins: 10
                source: detail.backIcon
                fillMode: Image.PreserveAspectFit
            }
            MouseArea {
                id: returnMouse
                anchors.fill: parent
                hoverEnabled: true
                onClicked: detail.back()
            }
        }
    }

    Column {
        id: about
        x: detail.padding
        y: detail.heroHeight + detail.gap
        width: detail.descriptionWidth
        spacing: 14
        Label {
            height: 28
            text: Tr.t("Informazioni sul gioco")
            font.pixelSize: 20
            font.weight: Font.DemiBold
        }
        Label {
            width: parent.width
            text: fields.description || ""
            wrapMode: Text.Wrap
            font.pixelSize: 15
            color: "#d1d1d1"
        }
        Label {
            visible: !!fields.dlc
            text: Tr.t("Contenuti aggiuntivi inclusi")
            font.pixelSize: 20
            font.weight: Font.DemiBold
        }
        Label {
            visible: !!fields.dlc
            width: parent.width
            text: fields.dlc || ""
            wrapMode: Text.Wrap
            font.pixelSize: 15
            color: "#d1d1d1"
        }
    }

    Rectangle {
        id: panel
        x: detail.narrow ? detail.padding : detail.width - detail.padding - width
        y: detail.panelY
        width: detail.panelWidth
        height: meter.visible ? meter.y + meter.height + 20 : status.y + status.height + 26
        radius: 16
        color: "#db292929"
        border.width: 1
        border.color: "#8c575757"

        Label {
            x: 22; y: 20; width: parent.width - 44; height: 28
            text: Tr.t("Dettagli")
            font.pixelSize: 20
            font.weight: Font.DemiBold
        }
        Label {
            x: 22; y: 64; width: parent.width - 44; height: 20
            text: fields.version || ""
            color: "#b1b1b1"
            font.pixelSize: 12
            font.weight: Font.DemiBold
        }
        Label {
            id: storage
            visible: !!fields.storage
            x: 22; y: 96; width: parent.width - 44
            height: Math.max(22, implicitHeight)
            text: fields.storage || ""
            wrapMode: Text.Wrap
            color: "#b2b2b2"
            font.pixelSize: 12
        }
        Label {
            id: facts
            x: 22; y: storage.visible ? storage.y + storage.height + 22 : 96
            width: parent.width - 44
            height: Math.max(24, implicitHeight)
            text: fields.facts || ""
            wrapMode: Text.Wrap
            color: "#b2b2b2"
            font.pixelSize: 12
        }
        Label {
            id: status
            x: 22; y: facts.y + facts.height + 22
            width: parent.width - 44
            height: Math.max(20, implicitHeight)
            text: fields.status || ""
            wrapMode: Text.Wrap
            color: "#c8c8c8"
            font.pixelSize: 12
        }
        Rectangle {
            id: meter
            visible: fields.progress !== undefined && fields.progress !== null
            x: 20; y: status.y + status.height + 18
            width: parent.width - 40
            height: 10
            radius: 5
            color: "#161616"
            Rectangle {
                width: parent.width * Math.min(1, Math.max(0, fields.progress || 0))
                height: parent.height
                radius: parent.radius
                color: "#dedede"
            }
        }
    }
}

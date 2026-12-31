// SPDX-License-Identifier: GPL-3.0-only
import QtQuick
import QtQuick.Effects
import QtQuick.Shapes
import "ReadyStrings.js" as Tr

Flickable {
    id: page
    property var fields: ({})
    property string selected: ""
    signal control(string request)
    signal scroll(real position)

    readonly property real inset: Math.max(128, width * 0.08)
    readonly property real heroHeight: Math.max(420, Math.min(590, width * 0.46))
    readonly property var actions: actionList()

    clip: true
    boundsBehavior: Flickable.StopAtBounds
    contentWidth: width
    contentHeight: Math.max(height, lists.y + lists.height + 24)

    onContentYChanged: if (visible && !scrollUpdate.running) scrollUpdate.start()

    Timer {
        id: scrollUpdate
        interval: 50
        onTriggered: if (page.visible) page.scroll(Math.round(page.contentY))
    }

    function actionList() {
        let result = []
        function append(row, top, height) {
            for (const action of row.actions) {
                if (action.enabled) result.push({id: row.id + ":" + action.id, y: top + height - 51})
            }
        }
        if (fields.active) append(fields.active, 0, heroHeight)
        let position = lists.y
        for (const group of [fields.queued || [], fields.completed || []]) {
            position += 44
            for (const row of group) {
                append(row, position, 176)
                position += 192
            }
            position += 24
        }
        return result
    }

    function move(step) {
        if (!actions.length) return
        const current = actions.findIndex(entry => entry.id === selected)
        const next = current < 0 ? (step > 0 ? 0 : actions.length - 1) : (current + step + actions.length) % actions.length
        const action = actions[next]
        selected = action.id
        if (action.y < contentY + 84) contentY = Math.max(0, action.y - 84)
        else if (action.y + 34 > contentY + height) contentY = Math.min(contentHeight - height, action.y + 34 - height)
    }

    function activate() {
        if (actions.some(entry => entry.id === selected)) control(selected)
        else move(1)
    }

    component Label: Text {
        color: "white"
        font.weight: Font.DemiBold
        renderType: Text.NativeRendering
        textFormat: Text.PlainText
    }
    component DownloadCard: Rectangle {
        id: card
        property var row: ({})
        property bool hero: false
        readonly property real padding: hero ? page.inset : 24

        height: hero ? page.heroHeight : 176
        radius: hero ? 0 : 12
        color: "#171717"

        Rectangle {
            id: artworkMask
            anchors.fill: parent
            visible: false
            layer.enabled: artwork.layer.enabled
            radius: card.radius
            color: "white"
        }
        Item {
            id: artwork
            anchors.fill: parent
            layer.enabled: !card.hero && (!!card.row.artworkGray || !!card.row.artworkColor)
            layer.effect: MultiEffect {
                autoPaddingEnabled: false
                maskEnabled: true
                maskSource: artworkMask
            }
            Image {
                anchors.fill: parent
                source: card.row.artworkGray || ""
                fillMode: Image.PreserveAspectCrop
                asynchronous: true
            }
            Item {
                height: parent.height
                width: parent.width * (card.row.fraction || 0)
                clip: true
                Image {
                    width: card.width
                    height: card.height
                    source: card.row.artworkColor || ""
                    fillMode: Image.PreserveAspectCrop
                    asynchronous: true
                }
            }
            Rectangle {
                anchors.fill: parent
                radius: card.radius
                gradient: Gradient {
                    GradientStop { position: 0.15; color: "#0a000000" }
                    GradientStop { position: 1; color: "#cc000000" }
                }
            }
        }
        Label { visible: card.hero; x: card.padding; y: 120; text: Tr.t("In corso"); font.pixelSize: 14 }
        Label {
            x: card.padding; y: parent.height - (card.hero ? 164 : 148)
            width: Math.max(100, parent.width - x - (card.hero ? 440 : 166))
            text: card.row.title || ""
            font.pixelSize: card.hero ? 34 : 21
            font.weight: Font.Bold
            elide: Text.ElideRight
        }
        Label {
            x: card.padding; y: parent.height - (card.hero ? 110 : 112)
            width: Math.max(100, parent.width - x - (card.hero ? 460 : 166))
            text: card.row.status || ""
            font.pixelSize: 13
            font.weight: Font.Normal
            elide: Text.ElideRight
        }
        Rectangle {
            visible: !card.hero
            x: parent.width - width - 24; y: parent.height - 88
            width: 100
            height: 56
            radius: 12
            color: "#8c000000"
            Label { anchors.centerIn: parent; text: card.row.percent || "—%"; font.pixelSize: 22 }
        }
        // The right side of the job in front, as the Mac draws it: phase, percentage, a hairline
        // bar, the speed as a soft area curve and two quiet figures in one translucent panel.
        Rectangle {
            id: panel
            visible: card.hero
            width: 380
            height: 212
            x: Math.max(card.padding, parent.width - 48 - width)
            y: parent.height - 24 - height
            radius: 18
            color: "#57000000"
            border.color: "#14ffffff"
            border.width: 1
            readonly property var curve: card.row.curve || ({})
            readonly property var points: curve.points || []
            readonly property bool verifying: !!card.row.verifying
            onPointsChanged: plot.requestPaint()
            Label {
                x: 20; y: 18
                text: (card.row.phase || "").toUpperCase()
                font.pixelSize: 11; font.weight: Font.DemiBold; font.letterSpacing: 1.1
                color: "#8cffffff"
            }
            Label {
                visible: !panel.verifying && !!card.row.rateCaption
                anchors.right: parent.right; anchors.rightMargin: 20; y: 18
                text: (card.row.rateCaption || "").toUpperCase()
                font.pixelSize: 11; font.weight: Font.DemiBold; font.letterSpacing: 1.1
                color: "#66ffffff"
            }
            Label {
                id: big
                x: 18; y: 30
                text: card.row.percent && card.row.percent !== "—%" ? card.row.percent : "—"
                font.pixelSize: 38; font.weight: Font.Light
                color: "#f5ffffff"
            }
            Label {
                visible: !panel.verifying
                anchors.right: parent.right; anchors.rightMargin: 20; anchors.baseline: big.baseline
                text: panel.curve.rate || ""
                font.pixelSize: 15; font.weight: Font.Medium
                color: panel.points.length > 1 ? "#e6ffffff" : "#73ffffff"
            }
            Rectangle {
                x: 20; y: 86; width: parent.width - 40; height: 3; radius: 1.5
                color: "#1fffffff"
                Rectangle {
                    width: Math.max(3, parent.width * Math.min(1, Math.max(0, card.row.fraction || 0)))
                    height: 3; radius: 1.5
                    color: "#e6ffffff"
                }
            }
            Item {
                visible: panel.verifying || panel.points.length < 2
                x: 20; y: 104; width: parent.width - 40; height: parent.height - 142
                Row {
                    y: parent.height - 1
                    spacing: 4
                    Repeater {
                        model: Math.floor(parent.parent.width / 6)
                        Rectangle { width: 2; height: 1; color: "#2effffff" }
                    }
                }
                Label {
                    anchors.centerIn: parent
                    text: panel.verifying ? Tr.t("Controllo dei file già installati") : Tr.t("In attesa di dati")
                    font.pixelSize: 11
                    color: "#73ffffff"
                }
            }
            Canvas {
                id: plot
                visible: !panel.verifying && panel.points.length > 1
                x: 20; y: 104; width: parent.width - 40; height: parent.height - 142
                onWidthChanged: requestPaint()
                onHeightChanged: requestPaint()
                onPaint: {
                    const ctx = getContext("2d")
                    ctx.reset()
                    const points = panel.points.map(p => ({ x: p.x * width, y: height - p.y * height * 0.92 }))
                    if (points.length < 2) return
                    const trace = () => {
                        ctx.moveTo(points[0].x, points[0].y)
                        for (let i = 1; i < points.length; ++i) {
                            const a = points[i - 1], b = points[i]
                            ctx.quadraticCurveTo(a.x, a.y, (a.x + b.x) / 2, (a.y + b.y) / 2)
                        }
                        ctx.lineTo(points[points.length - 1].x, points[points.length - 1].y)
                    }
                    const fill = ctx.createLinearGradient(0, 0, 0, height)
                    fill.addColorStop(0, "rgba(255,255,255,0.22)")
                    fill.addColorStop(1, "rgba(255,255,255,0)")
                    ctx.beginPath(); trace()
                    ctx.lineTo(points[points.length - 1].x, height); ctx.lineTo(points[0].x, height); ctx.closePath()
                    ctx.fillStyle = fill; ctx.fill()
                    ctx.beginPath(); trace()
                    ctx.lineWidth = 1.5; ctx.lineJoin = "round"; ctx.lineCap = "round"
                    ctx.strokeStyle = "rgba(255,255,255,0.88)"; ctx.stroke()
                    const last = points[points.length - 1]
                    ctx.beginPath(); ctx.arc(last.x, last.y, 3, 0, 2 * Math.PI)
                    ctx.fillStyle = "#ffffff"; ctx.fill()
                }
            }
            Label {
                x: 20; y: parent.height - 28
                text: card.row.received || ""
                font.pixelSize: 11
                color: "#8cffffff"
            }
            Label {
                anchors.right: parent.right; anchors.rightMargin: 20; y: parent.height - 28
                text: card.row.peak || ""
                font.pixelSize: 11
                color: "#8cffffff"
            }
        }
        Row {
            x: card.padding; y: parent.height - 51
            spacing: 8
            Repeater {
                model: card.row.actions || []
                Rectangle {
                    id: button
                    required property var modelData
                    readonly property string command: card.row.id + ":" + modelData.id
                    width: 104; height: 34; radius: 8
                    color: hit.containsMouse ? "#e0525252" : "#e0262626"
                    opacity: modelData.enabled ? 1 : 0.4
                    border.color: "#b1b1b1"
                    border.width: page.selected === command ? 2 : 0
                    Label { anchors.centerIn: parent; text: button.modelData.title; font.pixelSize: 13 }
                    MouseArea {
                        id: hit
                        anchors.fill: parent
                        hoverEnabled: true
                        enabled: button.modelData.enabled
                        onClicked: {
                            page.selected = button.command
                            page.control(button.command)
                        }
                    }
                }
            }
        }
    }

    Label {
        visible: !fields.active
        x: page.inset; y: 140
        text: fields.empty || ""
        font.pixelSize: 26
        font.weight: Font.Bold
    }
    DownloadCard { visible: !!fields.active; width: page.width; hero: true; row: fields.active || ({}) }
    Column {
        id: lists
        x: page.inset
        y: fields.active ? page.heroHeight + 34 : 240
        width: page.width - x - 32

        Repeater {
            model: [{title: Tr.t("In coda"), entries: fields.queued || []}, {title: Tr.t("Completati"), entries: fields.completed || []}]
            Column {
                id: group
                required property var modelData
                width: lists.width
                Label {
                    height: 44
                    text: group.modelData.title + " · " + group.modelData.entries.length
                    font.pixelSize: 21
                }
                Repeater {
                    model: group.modelData.entries
                    Item {
                        required property var modelData
                        width: group.width
                        height: 192
                        DownloadCard { width: parent.width; row: parent.modelData }
                    }
                }
                Item { width: 1; height: 24 }
            }
        }
    }
}

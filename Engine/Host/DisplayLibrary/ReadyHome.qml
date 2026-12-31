// SPDX-License-Identifier: GPL-3.0-only
pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Effects
import QtQuick.Shapes
import "ReadyStrings.js" as Tr

Item {
    id: home
    objectName: "readyHome"
    property var model: ({})
    property string keyboardFocus: ""
    property int selected: 0
    property real progress: 1
    property real sectionOpacity: 1
    property bool widgets: false
    property bool reduceMotion: false
    // Between Home and a web page everything dissolves almost in place.
    // The overlay above a game travels out of the window instead.
    property bool soft: false
    property real artProgress: progress

    signal action(string name, string value)
    signal step(int delta)
    signal letterChosen(string letter)

    // Where a game goes, asked in place of its title.
    readonly property alias choice: installChoice

    readonly property var items: model.libraryItems || []
    readonly property var cards: model.cards || []
    readonly property int firstSlot: model.hubFirst || 0
    readonly property int total: model.hubCount ?? items.length
    readonly property var icons: model.icons || ({})
    // A jump in the alphabet can be ahead of the part that Ready sent.
    readonly property int index: at(firstSlot + selected) ? selected : Math.max(0, Math.min(selected, items.length - 1))
    readonly property int slot: firstSlot + index
    readonly property var entry: at(slot)
    // Browse has a row for each letter (LibraryAlphabet.swift).
    readonly property var rows: model.hubRows || []
    readonly property var near: model.hubNear || []
    // They make room while a library is chosen, like the title.
    readonly property bool lettered: rows.length > 0 && !widgets && !choice.open
    readonly property string letter: shelf.letter
    // The letter that Ready has been asked for.
    property string awaitedLetter: ""
    // LibraryGeometry.unit: the row grows with the interface size too.
    readonly property real factor: model.interfaceFactor || 1
    // Pixels of the monitor per point, for the pictures.
    property real density: 1
    readonly property real unit: factor > 1 ? Math.max(fit(1), Math.min(fit(factor), (height * 0.777 - rowY) / 425)) : fit(factor)
    readonly property real margin: Math.round(width * 0.089)
    readonly property real rowY: Math.max(width < 590 ? 96 : 77, Math.round(height * 0.116))
    // Widths of the selected and of the other tiles. An application is a
    // square. A game is as wide and half as tall again, like a book.
    readonly property real big: Math.round(168 * unit)
    readonly property real small: Math.round(108 * unit)
    readonly property real gap: Math.max(8, Math.round(12 * unit))
    readonly property real rowHeight: cover(big)
    readonly property real stride: small + gap
    // The picture of a cover at the size of the selected tile.
    readonly property size coverSize: Qt.size(Math.round(big * Math.max(2, density)), Math.round(rowHeight * Math.max(2, density)))
    readonly property int visibleCount: Math.max(2, Math.ceil((width - margin - big) / stride) + 1)
    readonly property real travel: Math.round(26 * unit)
    // Same clearance and room for both cards as LibraryGeometry.sessionTop.
    readonly property real sessionTop: Math.max(rowY + rowHeight + Math.max(28, Math.round(34 * unit)),
        Math.min(305, Math.max(204, Math.floor(height * 0.32)), height - 420))
    readonly property real primaryY: Math.round(height * 0.777)
    readonly property real primaryWidth: Math.round(Math.max(174, 253 * unit))
    readonly property real primaryHeight: Math.round(Math.max(42, 57 * unit))
    readonly property real primaryGap: Math.max(10, 14 * unit)
    readonly property real heroTextWidth: Math.min(width * 0.76, 860 * unit)
    readonly property real labelY: primaryY - Math.max(36, 54 * unit)
    readonly property real titleHeight: Math.max(44, 80 * unit)
    readonly property real titleY: labelY - titleHeight - 5 * unit
    readonly property bool canInteract: visible && progress >= 0.96
    readonly property bool savedApp: (entry?.web || "").startsWith("web-")
    readonly property bool hasSecondary: !!entry && (!entry.web || !!entry.active || savedApp)

    readonly property string desiredArt: visible && !widgets && entry &&
        model.libraryHeroID === entry.id && model.libraryHero ? (model.libraryHero.source || "") : ""
    // The right picture is still on its way: the selection moved ahead of
    // the model, or Ready is reading the file.
    readonly property bool awaitsArt: visible && !widgets && !!entry && !desiredArt
        && model.libraryHeroAbsent !== entry.id
    readonly property bool coversBackdrop: visible && !widgets && progress > 0 && pictures.solid && pictures.opacity >= 0.999
    // The local contrast gradients belong to the artwork, never to an
    // empty Home. Keep them through a crossfade between two covers.
    readonly property real artOpacity: pictures.solid ? pictures.opacity : 0
    // A covered Home already has its own fade. Prepare a ready image
    // underneath it instead of starting a second fade.
    readonly property bool fadesArt: visible && opacity > 0 && artProgress > 0.98 && !reduceMotion && !widgets
    clip: true

    function fit(factor) { return Math.min(1.65, Math.max(0.65, Math.min(width * factor / 1440, height * factor / 810))) }
    function cover(side) { return Math.round(side * 1.5) }
    // The item of a slot, if Ready sent it.
    function at(place) {
        const item = items[place - firstSlot]
        if (item) return item
        for (const part of near) if (part.items[place - part.first]) return part.items[place - part.first]
        return null
    }
    // A tile's place in its row, from the slot at the margin.
    function tileX(distance) { return margin + distance * stride + (distance > 0 ? big - small : 0) }

    function pointsAtControl(x, y) {
        if (!canInteract) return false
        if (!widgets && y >= primaryY && y <= primaryY + primaryHeight &&
                ((x >= margin && x <= margin + primaryWidth)
                 || (more.visible && x >= more.x && x <= more.x + more.width))) return true
        if (!widgets && choice.placeAt(x, y)) return true
        for (let place = shelf.from; place < shelf.end; ++place) {
            const left = tileX(place - slot), side = place === slot ? big : small, item = at(place)
            if (item && x >= left && x <= left + side && y >= rowY && y <= rowY + (item.web ? side : cover(side))) return true
        }
        return lettered && letters.pointsAt(x, y)
    }

    // The covers stand still while the places move.
    function advance(delta) {
        if (choice.open) choice.moveBy(delta)
        else step(delta)
    }

    function triggerPrimary() {
        if (choice.open) choice.here()
        else if (entry) action("hub-primary", entry.id)
        else action(model.query ? "search" : "import", "")
    }

    onDesiredArtChanged: Qt.callLater(updateArt)
    onAwaitsArtChanged: Qt.callLater(updateArt)

    // PictureStack and LibraryScene.changeArt: a new picture is laid over
    // those below and takes over when it is opaque.
    function updateArt() {
        if (desiredArt) {
            patience.stop()
            if (artModel.count > 0 && artModel.get(artModel.count - 1).source === desiredArt) {
                if (pictures.solid) pictures.wanted = true
                return
            }
            // One that has not loaded yet was never seen.
            const last = pictures.newest()
            if (last && last.opacity === 0) artModel.remove(artModel.count - 1)
            artModel.append({source: desiredArt})
            // Four pictures cover each other almost completely.
            if (artModel.count > 5) artModel.remove(0)
        } else if (!awaitsArt || widgets) dropArt()
        else if (pictures.wanted && !patience.running) patience.start()
    }

    function dropArt() {
        patience.stop()
        pictures.wanted = false
        if (!fadesArt || pictures.opacity === 0) pictures.empty()
    }

    // The last picture does not stay behind a title it does not belong to.
    Timer {
        id: patience
        interval: 300
        onTriggered: home.dropArt()
    }

    ListModel { id: artModel }

    // Blend a complete, shaded picture with the shader. Fading the image
    // and both gradients separately can brighten the middle of the fade.
    Item {
        objectName: "readyHomeArtwork"
        anchors.fill: parent
        layer.enabled: !home.widgets && home.artOpacity > 0 && home.opacity > 0 && home.opacity < 1

        Item {
            anchors.fill: parent
            visible: !home.widgets
            opacity: home.artProgress
            Item {
                id: pictures
                objectName: "readyHomePictures"
                property bool wanted: false
                // One opaque picture at least.
                property bool solid: false
                anchors.fill: parent
                opacity: wanted ? 1 : 0
                Behavior on opacity {
                    enabled: home.fadesArt
                    NumberAnimation { duration: pictures.wanted ? 340 : 280; easing.type: Easing.InOutCubic }
                }
                onOpacityChanged: if (opacity === 0 && !wanted) empty()
                // A picture that is still loading comes after the one that left.
                function empty() {
                    const last = artModel.count - 1
                    solid = false
                    if (last < 0 || !home.desiredArt || artModel.get(last).source !== home.desiredArt) artModel.clear()
                    else if (last > 0) artModel.remove(0, last)
                }
                function newest() { return artRepeater.itemAt(artModel.count - 1) }
                function settle(slot) {
                    solid = true
                    if (slot > 0) artModel.remove(0, slot)
                }
                Repeater {
                    id: artRepeater
                    model: artModel
                    onCountChanged: if (count === 0) pictures.solid = false
                    delegate: Image {
                        id: art
                        required property int index
                        required source
                        anchors.fill: parent
                        opacity: 0
                        fillMode: Image.PreserveAspectCrop
                        asynchronous: true
                        cache: false
                        sourceSize: Qt.size(Math.min(1920, Math.ceil(home.width * home.density)), Math.min(1080, Math.ceil(home.height * home.density)))
                        onStatusChanged: {
                            if (status === Image.Ready) {
                                // Read again for another size, not a new picture.
                                if (opacity === 1) return
                                pictures.wanted = true
                                if (!pictures.solid || pictures.opacity === 0 || !home.fadesArt) {
                                    opacity = 1
                                    Qt.callLater(() => { if (art) pictures.settle(art.index) })
                                } else appear.start()
                            } else if (status === Image.Error && index === artModel.count - 1) home.dropArt()
                        }
                        NumberAnimation {
                            id: appear
                            target: art
                            property: "opacity"
                            from: 0; to: 1
                            duration: 340
                            easing.type: Easing.InOutCubic
                            onFinished: pictures.settle(art.index)
                        }
                    }
                }
            }
        }

        Shape {
            anchors.fill: parent
            opacity: (home.widgets ? 0.38 : home.artOpacity) * home.artProgress
            ShapePath {
                strokeWidth: -1
                fillGradient: LinearGradient {
                    x1: 0; x2: home.width
                    y1: 0; y2: 0
                    GradientStop { position: 0; color: "#b0000000" }
                    GradientStop { position: 0.36; color: "#69000000" }
                    GradientStop { position: 1; color: "#14000000" }
                }
                startX: 0; startY: 0
                PathLine { x: home.width; y: 0 }
                PathLine { x: home.width; y: home.height }
                PathLine { x: 0; y: home.height }
                PathLine { x: 0; y: 0 }
            }
        }

        Rectangle {
            anchors.fill: parent
            opacity: (home.widgets ? 0.65 : home.artOpacity) * home.artProgress
            gradient: Gradient {
                GradientStop { position: 0; color: "#7a000000" }
                GradientStop { position: 0.26; color: "#05000000" }
                GradientStop { position: 0.53; color: "#03000000" }
                GradientStop { position: 1; color: "#73000000" }
            }
        }
    }

    component SoftText: Text {
        color: "white"
        textFormat: Text.PlainText
        elide: Text.ElideRight
        verticalAlignment: Text.AlignVCenter
        renderType: Text.NativeRendering
        maximumLineCount: 1
    }

    readonly property bool moving: visible && !reduceMotion && progress > 0.01 && progress < 0.99
    component Dissolve: MultiEffect {
        autoPaddingEnabled: false
        blurEnabled: true
        blurMax: 32
        blur: (1 - home.progress) * 0.8
    }

    component Slide: NumberAnimation {
        duration: 185
        easing.type: Easing.OutCubic
    }

    Item {
        id: rail
        objectName: "readyHomeRail"
        width: home.width
        height: home.rowY + home.rowHeight + 23
        y: -(1 - home.progress) * (home.soft ? home.travel : height)
        opacity: home.progress * home.sectionOpacity
        layer.enabled: home.moving
        layer.effect: Dissolve {}
        ReadyShelf {
            id: shelf
            anchors.fill: parent
            rows: home.rows
            catalogue: (home.model.libraryTab || "") + "|" + (home.model.query || "")
            slot: home.slot
            ahead: home.visibleCount + 2
            // New functions with every model, so that the shelf looks again.
            record: { home.items; home.near; return place => home.at(place) }
            cover: {
                const covers = home.model.libraryCovers || ({})
                return place => covers[home.at(place)?.id]?.source || ""
            }
            coverSize: home.coverSize
            active: home.visible
            animate: home.canInteract && !home.reduceMotion
            travel: Math.round(54 * home.unit)
            delegate: Item {
                id: tile
                required property int slot
                readonly property int distance: slot - (parent?.anchor ?? home.slot)
                readonly property var record: home.at(slot) || ({})
                readonly property bool current: distance === 0
                readonly property var artwork: home.model.libraryCovers
                    ? home.model.libraryCovers[record.id] : home.cards[record.gameIndex]?.artwork
                readonly property string source: record.web === "browser"
                    ? (home.icons["dock-globe"] || "") : (artwork?.source || "")
                readonly property bool hasCover: cover.status === Image.Ready
                readonly property bool site: (record.web || "").startsWith("web-")
                // An opaque square site icon covers the rounded tile.
                readonly property bool fill: site && !!artwork?.fill
                readonly property bool loading: !!record.loading
                objectName: "readyHomeTile-" + slot
                x: home.tileX(distance)
                y: home.rowY
                readonly property real corner: width * (record.web ? 0.15 : 0.08)
                readonly property real side: current ? home.big : home.small
                width: side
                height: record.web ? side : home.cover(side)
                z: current ? 2 : 1
                Behavior on x { enabled: !home.reduceMotion && rail.visible; Slide {} }
                Behavior on width { enabled: !home.reduceMotion && rail.visible; Slide {} }
                Behavior on height { enabled: !home.reduceMotion && rail.visible; Slide {} }
                Accessible.role: Accessible.Button
                Accessible.name: record.title || ""
                Accessible.focused: current
                Accessible.onPressAction: tileHit.activate()

                Rectangle {
                    anchors.fill: parent
                    radius: tile.corner
                    color: tile.site && tile.artwork?.tint ? tile.artwork.tint
                        : tile.record.web ? "#f72e4070" : "#f0121212"
                    border.width: 1
                    border.color: "#24ffffff"
                    clip: true
                    SoftText {
                        anchors.fill: parent
                        horizontalAlignment: Text.AlignHCenter
                        visible: !tile.hasCover
                        text: tile.record.initials || (tile.record.web ? (tile.record.title || "").slice(0, 1) : "")
                        font.pixelSize: tile.width * 0.31
                        font.weight: Font.DemiBold
                    }
                    Image {
                        id: cover
                        objectName: "readyHomePicture"
                        anchors.fill: parent
                        anchors.margins: tile.record.web && !tile.fill ? tile.width * 0.2 : 0
                        source: tile.source
                        fillMode: tile.record.web && !tile.fill ? Image.PreserveAspectFit : Image.PreserveAspectCrop
                        asynchronous: true
                        smooth: true
                        // Site icons arrive at up to 1024 pixels. Mipmaps
                        // keep them sharp while the tile grows and shrinks.
                        mipmap: !!tile.record.web
                        sourceSize: tile.record.web ? Qt.size(home.coverSize.width, home.coverSize.width) : home.coverSize
                        layer.enabled: (!tile.record.web || tile.fill) && tile.hasCover
                        layer.effect: MultiEffect { maskEnabled: true; maskSource: coverMask; autoPaddingEnabled: false }
                    }
                    Rectangle {
                        id: coverMask
                        anchors.fill: cover
                        radius: tile.corner
                        visible: false
                        layer.enabled: cover.layer.enabled
                    }
                    Rectangle {
                        anchors.fill: parent
                        radius: parent.radius
                        visible: tile.loading
                        color: "#85000000"
                    }
                    Rectangle {
                        id: loader
                        anchors.centerIn: parent
                        width: Math.min(tile.width * 0.48, 36)
                        height: width
                        radius: width / 2
                        border.color: "#66ffffff"
                        border.width: 3
                        color: "transparent"
                        visible: tile.loading
                        Rectangle {
                            anchors.horizontalCenter: parent.horizontalCenter
                            y: 0; width: 5; height: 5; radius: 2.5
                            color: "white"
                        }
                        RotationAnimator on rotation {
                            from: 0; to: 360
                            duration: 900
                            loops: Animation.Infinite
                            running: tile.visible && loader.visible && home.progress > 0 && !home.reduceMotion
                        }
                    }
                }
                Rectangle {
                    anchors.fill: parent
                    anchors.margins: -4
                    radius: tile.corner + 4
                    color: "transparent"
                    border.width: 2
                    border.color: tile.current ? "#f5ffffff"
                        : tileHit.containsMouse || home.keyboardFocus === tile.record.id ? "#80ffffff" : "transparent"
                }
                Rectangle {
                    visible: !!tile.record.active
                    x: tile.width * 0.35
                    y: tile.height + 9
                    width: tile.width * 0.3
                    height: 3
                    radius: 1.5
                    color: "white"
                }
                MouseArea {
                    id: tileHit
                    anchors.fill: parent
                    enabled: home.canInteract
                    hoverEnabled: true
                    acceptedButtons: Qt.LeftButton | Qt.RightButton
                    function activate() {
                        if (!tile.record.id) return
                        if (tile.current && home.choice.open) home.choice.close()
                        else home.action(tile.current ? "hub-primary" : "hub-select", tile.record.id)
                    }
                    onClicked: mouse => {
                        if (!tile.record.id) return
                        if (mouse.button === Qt.RightButton) {
                            home.action(tile.record.web ? "hub-select" : "hub-options", tile.record.id)
                        } else activate()
                    }
                }
            }
        }

        WheelHandler {
            target: null
            enabled: home.canInteract && home.items.length > 1
            onWheel: event => {
                const delta = event.angleDelta.x || event.angleDelta.y || event.pixelDelta.x || event.pixelDelta.y
                if (delta) home.advance(delta > 0 ? -1 : 1)
            }
        }
        DragHandler {
            target: null
            enabled: home.canInteract && home.items.length > 1
            yAxis.enabled: false
            acceptedDevices: PointerDevice.TouchScreen | PointerDevice.TouchPad
            property real sent: 0
            onActiveChanged: sent = 0
            onTranslationChanged: {
                const next = Math.trunc(translation.x / Math.max(44, home.stride))
                if (next !== sent) {
                    home.advance(sent - next)
                    sent = next
                }
            }
        }
    }

    Item {
        id: details
        objectName: "readyHomeDetails"
        width: home.width
        height: home.height
        y: (1 - home.progress) * (home.soft ? home.travel : 84)
        visible: !home.widgets && home.progress > 0
        opacity: home.progress * home.sectionOpacity
        layer.enabled: home.moving
        layer.effect: Dissolve {}

        Item {
            id: titleWords
            width: parent.width; height: parent.height
            y: -installChoice.turned * installChoice.rise
            opacity: 1 - installChoice.turned
            visible: opacity > 0
        }
        ReadyInstallChoice {
            id: installChoice
            anchors.fill: parent
            content: home.model.page === "library" && home.model.installChoice || null
            icons: home.icons
            reduceMotion: home.reduceMotion
            canInteract: home.canInteract
            start: home.margin
            end: home.width - home.margin
            ground: home.primaryY - Math.max(16, Math.round(20 * home.unit))
            edge: home.width
            // Small windows shrink the covers further than words can be read,
            // as long as the places stay below the covers.
            unit: Math.min(Math.max(0.86, home.unit), (ground - home.rowY - home.rowHeight - 8) / 127)
            onAction: (name, value) => home.action(name, value)
        }

        // Only the words change: every line keeps its place. A long title
        // gets a smaller font on the same baseline.
        FontMetrics { id: heroMetrics; font: heroTitle.font }
        TextMetrics {
            id: heroMeasure
            font.pixelSize: 60 * home.unit
            font.weight: Font.Bold
            text: heroTitle.text
        }
        SoftText {
            id: heroTitle
            objectName: "readyHomeTitle"
            parent: titleWords
            readonly property real line: home.titleY + home.titleHeight * 0.5 + 21 * home.unit
            x: home.margin; y: Math.round(line - heroMetrics.ascent)
            width: home.heroTextWidth + 6
            verticalAlignment: Text.AlignTop
            text: home.entry?.title || (home.model.query ? Tr.t("Nessun risultato") : Tr.t("La tua libreria comincia qui"))
            font.pixelSize: Math.max(28 * home.unit, 60 * home.unit
                * Math.min(1, home.heroTextWidth * 0.97 / Math.max(1, heroMeasure.advanceWidth)))
            font.weight: Font.Bold
            onTextChanged: words.restartWords()
        }
        SoftText {
            id: heroNote
            parent: titleWords
            x: home.margin; y: home.labelY
            width: home.heroTextWidth
            height: 30 * home.unit
            text: home.entry?.subtitle || (home.model.query ? Tr.t("Prova un titolo o un ID differente.") : Tr.t("Collega uno store o importa un gioco."))
            font.pixelSize: Math.max(14, 18 * home.unit)
            color: "#dedede"
        }
        ParallelAnimation {
            id: words
            function restartWords() {
                if (home.reduceMotion || !details.visible || home.progress < 1) return
                restart()
            }
            onStopped: heroTitle.opacity = heroNote.opacity = 1
            NumberAnimation { targets: [heroTitle, heroNote]; property: "opacity"; from: 0.25; to: 1; duration: 160; easing.type: Easing.OutQuad }
        }
        Rectangle {
            id: primary
            objectName: "readyHomePrimary"
            x: home.margin; y: home.primaryY
            width: home.primaryWidth; height: home.primaryHeight
            opacity: installChoice.open && !installChoice.pickable ? 0.45 : 1
            radius: height / 2
            readonly property string failure: home.entry?.failure || ""
            readonly property bool picked: primaryHit.containsMouse || home.keyboardFocus === "hub.primary"
            color: failure ? (picked ? "#d2463c" : "#b8332b") : picked ? "white" : "#e8ffffff"
            Accessible.role: Accessible.Button
            Accessible.name: failure ? Tr.t("Riprova l’avvio del gioco") + ". " + failure
                : installChoice.open ? installChoice.primary : primaryLabel.text
            Accessible.onPressAction: home.triggerPrimary()
            Loader {
                anchors.fill: parent
                active: !!primary.failure
                sourceComponent: ReadyFailureLabel {
                    message: primary.failure
                    sign: home.icons["arrow.clockwise"] || ""
                    size: Math.max(14, 17 * home.unit)
                    ground: primary.color
                    still: home.reduceMotion
                }
            }
            SoftText {
                id: primaryLabel
                visible: !primary.failure
                opacity: 1 - installChoice.swapped
                anchors.fill: parent
                anchors.leftMargin: 14; anchors.rightMargin: 14
                horizontalAlignment: Text.AlignHCenter
                text: home.entry?.primary || (home.model.query ? Tr.t("Cerca") : Tr.t("Importa gioco"))
                font.pixelSize: Math.max(15, 19 * home.unit)
                font.weight: Font.DemiBold
                color: "#121212"
            }
            SoftText {
                objectName: "readyHomeInstallHere"
                visible: opacity > 0
                opacity: installChoice.swapped
                anchors.fill: primaryLabel
                horizontalAlignment: Text.AlignHCenter
                text: installChoice.primary
                font: primaryLabel.font
                color: primaryLabel.color
            }
            MouseArea {
                id: primaryHit
                anchors.fill: parent
                enabled: home.canInteract
                hoverEnabled: true
                onClicked: home.triggerPrimary()
            }
        }
        Rectangle {
            id: more
            objectName: "readyHomeMore"
            visible: home.hasSecondary || installChoice.open
            function activate() {
                if (installChoice.open) installChoice.close()
                else if (home.entry) home.action("hub-more", home.entry.id)
            }
            x: primary.x + primary.width + home.primaryGap
            y: primary.y
            width: primary.height
            height: width
            radius: height / 2
            color: moreHit.containsMouse || home.keyboardFocus === "hub.more" ? "#57ffffff" : "#30ffffff"
            Accessible.role: Accessible.Button
            Accessible.name: installChoice.open ? Tr.t("Indietro") : home.savedApp && !home.entry?.active ? Tr.t("Rimuovi dalla libreria")
                : home.entry?.web ? Tr.t("Chiudi") : Tr.t("Opzioni")
            Accessible.onPressAction: activate()
            SoftText {
                anchors.fill: parent
                horizontalAlignment: Text.AlignHCenter
                text: home.entry?.web && home.entry?.active ? "×" : "···"
                opacity: 1 - installChoice.swapped
                visible: !home.savedApp || !!home.entry?.active
                font.weight: Font.DemiBold
                font.pixelSize: Math.max(24, more.height * 0.57)
            }
            Image {
                anchors.centerIn: parent
                width: parent.height * 0.46; height: width
                visible: home.savedApp && !home.entry?.active
                source: home.icons.trash || ""
                fillMode: Image.PreserveAspectFit
            }
            Image {
                objectName: "readyHomeInstallBack"
                anchors.centerIn: parent
                width: parent.height * 0.48; height: width
                visible: opacity > 0
                opacity: installChoice.swapped
                source: home.icons["install-arrow.left"] || ""
                fillMode: Image.PreserveAspectFit
                mipmap: true
            }
            MouseArea {
                id: moreHit
                anchors.fill: parent
                enabled: home.canInteract
                hoverEnabled: true
                onClicked: more.activate()
            }
        }
        ReadyAlphabetBar {
            id: letters
            objectName: "readyAlphabet"
            rows: home.lettered ? home.rows : []
            letter: home.awaitedLetter || home.letter
            unit: home.unit
            margin: home.margin
            above: home.primaryY + home.primaryHeight
            focused: home.keyboardFocus === "hub.letters"
            interactive: home.canInteract
            reduceMotion: home.reduceMotion
            onChosen: letter => home.letterChosen(letter)
        }
    }
}

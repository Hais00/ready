// SPDX-License-Identifier: GPL-3.0-only
pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Effects
import QtQuick.Shapes
import "ReadyStrings.js" as Tr

Item {
    id: screen

    property var libraryModel: ({cards: [], icons: {}})
    property var livePerformance: ({})
    property var liveController: ({})
    property var liveControllerMaps: ({})
    // The on-screen keyboard and its chosen key (KeyboardPicture.swift).
    property var keyboardPicture: ({})
    property var keyboardSelection: ({})
    property bool liveGameBackdrop: false
    property real gameOverlayProgress: 1
    property var outbound: []
    // The monitor's own size. A point takes this many of its rows.
    property size pixelSize: Qt.size(width, height)
    readonly property real rowDensity: pixelSize.height / Math.max(1, height)
    property real pointerX: width * 0.5
    property real pointerY: height * 0.5
    property bool inputActive: false
    property string inputKind: ""
    property bool searchOpen: false
    readonly property bool setupVisible: !!libraryModel.setup
    readonly property color backdropShade: "#8a000000"
    readonly property bool setupLeaving: setupVisible && libraryModel.setup.leaving === true

    property bool backdropAvailable: false
    property url backdropShader
    property string shownTime: libraryModel.shownTime || ""
    property string previousPage: ""
    property string previousTab: ""
    property int hubIndex: 0
    property string awaitingItem: ""
    Timer {
        id: selectionTimeout
        interval: 450
        onTriggered: {
            screen.awaitingItem = ""
            home.awaitedLetter = ""
            screen.hubIndex = screen.libraryModel.hubIndex || 0
        }
    }
    property bool widgetFocus: false
    property int activations: 0
    property string keyboardFocus: ""
    property bool navigating: false
    readonly property string activeDockID: libraryModel.activeDockID || "nav.library"
    readonly property int selected: home.entry?.gameIndex ?? (libraryModel.selected || 0)
    readonly property int highlightedIndex: navigating && library && !modal.visible && !controls.open
        && !keyboardFocus && !widgetFocus ? selected : -1

    property string launchMotionID: ""
    property real launchTime: 0
    readonly property real launchProgress: launchTime * launchTime * (3 - 2 * launchTime)
    readonly property var launchMotion: libraryModel.launchMotion || ({})
    readonly property bool launchingGame: libraryModel.page === "game"
        && launchMotion.gameID === libraryModel.activeGame && !!launchMotion.id

    readonly property var cards: libraryModel.cards || []
    readonly property var icons: libraryModel.icons || ({})
    readonly property var cursorImage: libraryModel[cursorAt(pointerX, pointerY)] || libraryModel.arrow || ({})
    readonly property real contentLeft: Math.round(width * 0.048)
    readonly property real usable: width - 2 * contentLeft
    readonly property bool social: libraryModel.page === "social"
    function hasSocialNavigation(model) {
        return model.page === "social" && !!model.socialNavigation && !!model.nativePageCoversContent && !!model.nativePage
    }
    readonly property bool socialPage: hasSocialNavigation(libraryModel)
    readonly property bool settingsList: libraryModel.page === "settings-list"
    function isSettings(page) {
        return page === "settings" || page === "accounts" || (page || "").startsWith("settings-")
    }
    readonly property bool settingsPage: isSettings(libraryModel.page)
    // Keep the last complete page until it has actually faded. Only the
    // current model can receive input or emit actions.
    property var settingsModel: null
    property var socialModel: null
    property real settingsProgress: 0
    property real socialProgress: 0
    readonly property real sectionDepth: Math.min(1, settingsProgress + socialProgress)
    readonly property real homeOpacity: 1 - smooth(sectionDepth / 0.74)
    readonly property bool usesLibraryBackground: !gameSession && (settingsPage || socialPage || changingSettings || showingRail)
    readonly property bool changingSettings: sectionMotion.running
    readonly property bool showingSettingsList: settingsModel?.page === "settings-list"
    readonly property real socialArrival: smooth((socialProgress - 0.38) / 0.52)
    readonly property real homeContent: 1 - smooth((sectionDepth - 0.02) / 0.51)

    function smooth(value) {
        const t = Math.min(1, Math.max(0, value))
        return t * t * (3 - 2 * t)
    }
    function titleOpacity(weight) {
        return smooth((weight - 0.125) / 0.875)
    }
    function releaseOutgoing() {
        const page = libraryModel.page
        if (!isSettings(page)) {
            settingsModel = null
            detailMotion.update(null)
        }
        if (!hasSocialNavigation(libraryModel)) socialModel = null
        if (page !== "session" && page !== "library" && page !== "web") outgoingHome = ({})
        if (!settingsModel && page !== "session" && mainProjection.elements.length) mainProjection.fields = ({})
    }
    ParallelAnimation {
        id: sectionMotion
        NumberAnimation { id: settingsMotion; target: screen; property: "settingsProgress" }
        NumberAnimation { id: socialMotion; target: screen; property: "socialProgress" }
        onFinished: screen.releaseOutgoing()
    }

    function updateSections(page) {
        const next = isSettings(page)
        const social = hasSocialNavigation(libraryModel)
        const old = isSettings(previousPage)
        const wasSocial = !!socialModel && previousPage === "social"
        const fromShelf = (previousPage === "library" || previousPage === "session") && !!outgoingHome.libraryItems
        const toShelf = page === "library" || page === "session"
        const reopening = next && !old && !!settingsModel
        if (next) settingsModel = libraryModel
        if (reopening) settingsHeader.restoreDestination()
        if (social) socialModel = libraryModel
        if (previousPage && old === next && wasSocial === social && (next || social || toShelf && fromShelf)
                && !libraryModel.reduceMotion) return
        const targetSettings = next ? 1 : 0
        const targetSocial = social ? 1 : 0
        const span = Math.max(Math.abs(settingsProgress - targetSettings), Math.abs(socialProgress - targetSocial),
                              Math.abs(sectionDepth - targetSettings - targetSocial))
        sectionMotion.stop()
        if (libraryModel.reduceMotion || !(fromShelf || old || wasSocial) || !(toShelf || next || social) || span < 0.001) {
            settingsProgress = targetSettings
            socialProgress = targetSocial
            releaseOutgoing()
            return
        }
        settingsMotion.from = settingsProgress
        settingsMotion.to = targetSettings
        socialMotion.from = socialProgress
        socialMotion.to = targetSocial
        settingsMotion.duration = socialMotion.duration = Math.max(1, Math.round(320 * span))
        sectionMotion.start()
    }
    readonly property ReadyProjectedPage mainProjection: detailMotion.second ? secondary : primary
    readonly property ReadyProjectedPage fullProjection: socialPage ? socialProjection : mainProjection
    readonly property bool preferences: social || settingsPage
    readonly property bool downloads: libraryModel.page === "downloads"
    readonly property bool webOpen: libraryModel.page === "web" && !!libraryModel.web
    readonly property var web: libraryModel.web || ({})
    readonly property var playback: libraryModel.playback || ({})
    readonly property bool gameSession: libraryModel.page === "session"
    readonly property bool fullPage: !settingsList && (preferences && !!libraryModel.nativePageCoversContent || gameSession)
        && !!libraryModel.nativePage
    readonly property bool detail: launchingGame || (libraryModel.page === "game" && gameIndex >= 0)
    readonly property int gameIndex: cards.findIndex(game => game.id === libraryModel.activeGame)
    readonly property var game: gameIndex < 0 ? ({}) : cards[gameIndex]

    readonly property bool library: !detail && !preferences && !downloads && !webOpen
    readonly property bool reduceMotion: !!libraryModel.reduceMotion
    readonly property var entries: libraryModel.libraryItems || []
    // Keep only the outgoing rail for the short change of focus. Its
    // wallpaper, input and timers are suspended as soon as the transition ends.
    property var outgoingHome: ({})
    property real webProgress: 0
    // The shelf dissolves before the page is legible, and comes back once
    // the page is already soft. The two never read as overlapping text.
    readonly property real shelfProgress: 1 - smooth(webProgress / (webOpen ? 0.55 : 0.7))
    readonly property real pageProgress: smooth((webProgress - 0.25) / 0.75)
    readonly property real chromeProgress: gameOverlayProgress * shelfProgress
    // A page that Home replaces keeps its last frame below the shelf, where
    // it blurs into the backdrop. It receives no input.
    readonly property bool leavingWeb: !webOpen && libraryModel.page === "library" && webMotion.running && !!libraryModel.web
    readonly property bool showingRail: library || ((webOpen && webMotion.running || changingSettings)
        && !!outgoingHome.libraryItems)

    NumberAnimation {
        id: webMotion
        target: screen
        property: "webProgress"
        easing.type: Easing.Linear
        duration: 360
        onStopped: if (screen.webOpen && screen.webProgress === 1) screen.outgoingHome = ({})
    }

    function pointerInput() {
        if (settingsPage) {
            settingsHeader.initialFocusVisible = false
            if (!settingsList) settingsHeader.focusIndex = -1
        }
        if (!navigating && !keyboardFocus) return
        navigating = false
        keyboardFocus = ""
        if (library) home.choice.stand("places", true)
    }

    // The resident renderer publishes its relative cursor coordinates before
    // delivering mouse events. Also handle native Qt input and stationary clicks.
    property point listPointer: Qt.point(-1,-1)
    function moveResidentPointer() {
        if (inputActive) listPointer = Qt.point(pointerX, pointerY)
        pointerInput()
    }
    onPointerXChanged: moveResidentPointer()
    onPointerYChanged: moveResidentPointer()
    onInputActiveChanged: if (!inputActive) listPointer = Qt.point(-1,-1)

    // A part that has the keys can go: a page that is left is disabled. Qt then
    // gives them to nobody, and the keyboard and the controller do nothing until
    // something asks again. Without an editor they are the screen's.
    readonly property Item keyHolder: Window.activeFocusItem
    onKeyHolderChanged: {
        Qt.callLater(keepKeys)
        Qt.callLater(reportField)
    }
    function keepKeys() {
        for (let item = keyHolder; item; item = item.parent) if (item === screen) return
        screen.forceActiveFocus()
    }

    // The controller brought the focus to a text field: Ready opens its keyboard.
    // The keyboard of the Mac and the pointer do not need it.
    property bool fieldReported: false
    function reportField() {
        const field = keyHolder as TextInput
        const wanted = !!field && inputKind === "Controller"
        if (wanted) openKeyboard(field)
        else if (fieldReported) action("text-blur", "")
        fieldReported = wanted
    }
    function openKeyboard(field) {
        const top = field.mapToItem(screen, 0, 0).y, high = Math.max(1, height)
        action("text-focus", JSON.stringify({kind: field.keyboardKind || "text", stays: !!field.keepsKeyboard,
            top: top / high, bottom: (top + field.height) / high}))
    }
    // The controller's button on a field that already has the focus. While the
    // keyboard is open its own Return comes through here too.
    function fieldPressed(event, field) {
        const open = !keyboardPicture.keys && inputKind === "Controller"
            && (event.key === Qt.Key_Return || event.key === Qt.Key_Enter)
        event.accepted = open
        if (open) openKeyboard(field)
    }
    onKeyboardPictureChanged: if (keyboardPicture.left && keyHolder as TextInput) screen.forceActiveFocus()

    HoverHandler {
        id: pointerTracker
        // Publish the new point before switching from the controller. Otherwise
        // a binding pass can briefly aim at the mouse's previous row.
        property point lastPosition: Qt.point(-1, -1)
        onPointChanged: {
            const p = point.scenePosition
            screen.listPointer = p
            // A stationary pointer can be re-evaluated after layout. That
            // must not take keyboard or controller focus from the toolbar.
            if (p.x === lastPosition.x && p.y === lastPosition.y) return
            lastPosition = p
            screen.pointerInput()
        }
        onHoveredChanged: if (!hovered) screen.listPointer = Qt.point(-1,-1)
    }
    TapHandler {
        acceptedButtons: Qt.AllButtons
        onPressedChanged: if (pressed) screen.pointerInput()
    }
    WheelHandler {
        target: null
        blocking: false
        onWheel: screen.pointerInput()
    }

    function action(name, value) {
        outbound = outbound.concat([{name: name, value: value || ""}])
    }

    function cursorAt(x, y) {
        if (stopDisplayShare.visible && stopDisplayShare.contains(stopDisplayShare.mapFromItem(screen, x, y))) return "hand"
        if (keyboard.contains(Qt.point(x, y))) return "hand"
        if (modal.visible) return modalProjection.cursorAt(screen, x, y)
        if (setupVisible) return "arrow"
        if (controls.open) return "arrow"
        if (launchingGame) return cancelLaunch.visible
            && cancelLaunch.contains(cancelLaunch.mapFromItem(screen, x, y)) ? "hand" : "arrow"
        if (searchOpen) return search.contains(search.mapFromItem(screen, x, y)) ? "textCursor" : "arrow"
        if (socialPage && !socialHeader.menuTarget && header.pointsAtControl(x,y)) return "hand"
        if (socialPage && (y < socialHeader.bodyY || socialHeader.menuTarget))
            return socialHeader.cursorAt(screen, x, y)
        if (pointsAtControl(x, y)) return "hand"
        if (fullPage && (socialPage ? socialScroll.contains(socialScroll.mapFromItem(screen,x,y)) : projectedPage.contains(projectedPage.mapFromItem(screen,x,y))))
            return fullProjection.cursorAt(screen, x, y)
        if (detail) return detailPage.cursorAt(screen, x, y)
        return "arrow"
    }

    function pointsAtControl(x, y) {
        if (settingsPage && settingsHeader.containsChrome(x, y)) return true
        if (header.pointsAtControl(x, y)) return true
        return library && home.pointsAtControl(x, y)
    }

    // The choice of a library, wherever its game is shown.
    readonly property Item installChoice: library ? home.choice : detail ? detailPage.choice : null
    property string choiceEntry: ""
    function choiceMoved() {
        if (!installChoice?.open) return
        if (library) keyboardFocus = navigating ? ({here: "hub.primary", back: "hub.more"})[installChoice.stop] || "" : ""
        else detailPage.selectedControl = ({here: "primary", back: "options"})[installChoice.stop] || ""
    }
    // The focus returns to the button that asked, if its game is still there.
    function choiceEnded() {
        if (installChoice?.open) return
        if (library && navigating && home.entry?.id === choiceEntry) keyboardFocus = "hub.primary"
        else if (detail) detailPage.selectedControl = "primary"
    }
    Connections {
        target: screen.installChoice
        function onOpenChanged() {
            if (!screen.installChoice.open) return
            screen.choiceEntry = home.entry?.id || ""
            screen.choiceMoved()
        }
        function onStopChanged() { screen.choiceMoved() }
        function onEnded() { Qt.callLater(screen.choiceEnded) }
    }

    function takeActions() {
        if (!outbound.length) return ""
        const pending = JSON.stringify(outbound)
        outbound = []
        return pending
    }


    function command(name, value) {
        if (name === "search") {
            searchOpen = true
            return
        }
        if (name === "media-sources") {
            header.sourcesOpen = !header.sourcesOpen
            if (header.sourcesOpen && keyboardFocus && header.sources.length)
                keyboardFocus = "media.source." + (header.playback.service || header.sources[0].id)
            return
        }
        if (name === "web-media-source") {
            header.sourcesOpen = false
            if (keyboardFocus.startsWith("media.source.")) keyboardFocus = "media.sources"
        }
        if (name === "hub-select" || name === "hub-primary" || name === "hub-more" || name === "hub-options") {
            const index = placeOf(libraryModel, value)
            if (index === undefined) return
            if (name === "hub-select" && index === hubIndex) return
            hubIndex = index
            if (name === "hub-select") {
                awaitingItem = value
                selectionTimeout.restart()
            }
            widgetFocus = false
            keyboardFocus = ""
            if (name === "hub-primary") ++activations
        }
        action(name, value)
    }

    function move(step) {
        if (!entries.length) return
        const known = hubIndex >= 0 && hubIndex < entries.length
        const index = known ? Math.max(0, Math.min(hubIndex + step, entries.length - 1)) : hubIndex + step
        const entry = home.at((libraryModel.hubFirst || 0) + index)
        if (entry && index !== hubIndex) command("hub-select", entry.id)
    }

    // The place of an item beside hubFirst. The start of the rows next to the
    // current one can be outside the part of the library in `libraryItems`.
    function placeOf(model, id) {
        const index = (model.libraryItems || []).findIndex(item => item.id === id)
        if (index >= 0) return index
        for (const part of model.hubNear || []) {
            const near = part.items.findIndex(item => item.id === id)
            if (near >= 0) return part.first + near - (model.hubFirst || 0)
        }
        return undefined
    }

    // The alphabet of Browse. The focus stays on it. The row follows at once,
    // or with Ready's answer when its first covers are not here yet.
    function openLetter(letter) {
        const row = home.rows.find(row => row.letter === letter)
        if (!row) return
        const entry = home.at(row.first)
        if (entry) {
            home.awaitedLetter = ""
            hubIndex = row.first - (libraryModel.hubFirst || 0)
            awaitingItem = entry.id
            action("hub-select", entry.id)
        } else {
            home.awaitedLetter = letter
            action("hub-letter", letter)
        }
        selectionTimeout.restart()
    }

    function stepLetter(step) {
        const letter = home.awaitedLetter || home.letter
        const next = home.rows[home.rows.findIndex(row => row.letter === letter) + step]
        if (next) openLetter(next.letter)
    }

    function jump(last) {
        const first = libraryModel.hubFirst || 0
        if ((!last && first > 0) || (last && first + entries.length < home.total)) {
            awaitingItem = ""
            selectionTimeout.stop()
            action("hub-edge", last ? "last" : "first")
        } else move(last ? entries.length : -hubIndex)
    }

    function headerTargets() {
        const targets = settingsPage ? [] : [{id: "nav.library", action: "hub-tab", value: "home"},
                         {id: "nav.browse", action: "hub-tab", value: "browse"}, {id: "nav.friends", action: "social"}]
        if (header.sourcesOpen)
            return header.sources.map(source => ({id: "media.source." + source.id, action: "web-media-source", value: source.id}))
        if (header.showPlayer) {
            targets.push({id: "media.open", action: "web-open", value: playback.service})
            for (const button of header.playerButtons)
                if (button.enabled) targets.push({id: "media." + button.id, action: "web-media", value: button.id})
            if (header.sources.length > 1) targets.push({id: "media.sources", action: "media-sources"})
        }
        if (header.showRecord) targets.push({id: "toolbar.record", action: "record-toggle"})
        targets.push({id: "nav.settings", action: "settings"},
                     // Their panel opens with the focus on its first choice.
                     {id: "toolbar.audio", action: "audio-controls", value: "focus"},
                     {id: "toolbar.bluetooth", action: "bluetooth-controls", value: "focus"},
                     {id: "toolbar.wifi", action: "wifi-controls", value: "focus"})
        return targets
    }

    function setNavigation(id) {
        if (keyboardFocus !== id) action("hub-sound", "movement")
        keyboardFocus = id
    }

    // Page Up and Page Down walk Home, Browse and Social like the bumpers.
    // Social has its own sections in between, before Home comes again.
    function stepHeader(step) {
        const tab = socialPage ? "social" : libraryModel.libraryTab || "home"
        const row = ["home", "browse", "social"]
        const next = row[(row.indexOf(tab) + step + row.length) % row.length]
        if (next === "social") action("social", "")
        else action("hub-tab", next)
    }

    // Back and the controls form one row in Settings, the tabs and the
    // controls on Social. Going down restores the category or the section,
    // independently of the detail that is currently open.
    function navigatePageTools(key, step, tabKey, activateKey) {
        if (fullProjection.menuTarget || (socialPage && socialHeader.menuTarget)) return false
        const right = key === Qt.Key_Right || (tabKey && step > 0)
        const left = key === Qt.Key_Left || (tabKey && step < 0)
        if (settingsPage && !keyboardFocus && tabKey && left && settingsHeader.focusIndex === 1) {
            const last = headerTargets().pop()
            settingsHeader.focusIndex = -1
            setNavigation(last.id)
            return true
        }
        if (!keyboardFocus && (socialPage || settingsHeader.focusIndex !== 0 || !right)) return false
        const controls = headerTargets()
        const index = controls.findIndex(button => button.id === keyboardFocus)
        if (activateKey && index >= 0) {
            command(controls[index].action, controls[index].value || "")
        } else if (key === Qt.Key_Down || (tabKey && right && index === controls.length - 1)) {
            setNavigation("")
            if (socialPage) socialHeader.selected = socialHeader.current?.id ?? -1
            else settingsHeader.restoreCategory()
        } else if (settingsPage && left && index <= 0) {
            setNavigation("")
            settingsHeader.focusIndex = 0
        } else if (right || left) {
            if (settingsPage) settingsHeader.focusIndex = -1
            setNavigation(controls[Math.max(0, Math.min(controls.length-1, index+step))].id)
        } else return key === Qt.Key_Up
        return true
    }

    function navigateHome(key, step, tabKey, activateKey) {
        if (header.sourcesOpen) {
            // The picker is a short vertical list: every direction moves.
            const rows = headerTargets()
            const at = rows.findIndex(item => item.id === keyboardFocus)
            if (activateKey) {
                if (at >= 0) command(rows[at].action, rows[at].value)
            } else if (rows.length) {
                const back = key === Qt.Key_Up || key === Qt.Key_Left || (tabKey && step < 0)
                setNavigation(rows[Math.max(0, Math.min(rows.length - 1, at < 0 ? 0 : at + (back ? -1 : 1)))].id)
            }
            return true
        }
        const buttons = headerTargets()
        const index = buttons.findIndex(item => item.id === keyboardFocus)
        const bottom = keyboardFocus === "hub.primary" || keyboardFocus === "hub.more"
        const letters = keyboardFocus === "hub.letters"
        if (gameSession && fullPage && (widgetFocus || !entries.length)) {
            const active = fullProjection.targets.find(item => item.id === fullProjection.selected)
            if (key === Qt.Key_Up && !fullProjection.menuTarget && entries.length &&
                    (!active || active.context === "game.session.close")) {
                widgetFocus = false
                fullProjection.selected = -1
                action("hub-sound", "movement")
                return true
            }
            if (activateKey) fullProjection.activate()
            else {
                action("hub-sound", "movement")
                if (!fullProjection.moveSession(key)) fullProjection.move(step, !tabKey)
            }
        } else if (tabKey) {
            const order = buttons.map(item => item.id)
            order.push("")
            if (!gameSession) {
                order.push("hub.primary")
                if (home.hasSecondary) order.push("hub.more")
                if (home.lettered) order.push("hub.letters")
            }
            setNavigation(order[(order.indexOf(keyboardFocus) + step + order.length) % order.length])
        } else if (activateKey) {
            if (index >= 0) command(buttons[index].action, buttons[index].value || "")
            else if (letters) setNavigation("")
            else if ((keyboardFocus === "hub.more" || key === Qt.Key_Space) && home.hasSecondary)
                command("hub-more", home.entry.id)
            else home.triggerPrimary()
        } else if (key === Qt.Key_Up) {
            if (bottom) setNavigation("")
            else if (letters) setNavigation("hub.primary")
            else if (index < 0) setNavigation(libraryModel.libraryTab === "browse" ? "nav.browse" : "nav.library")
        } else if (key === Qt.Key_Down) {
            if (index >= 0) setNavigation("")
            else if (gameSession && fullPage) {
                widgetFocus = true
                settingsScroll.contentY = 0
                action("hub-sound", "movement")
                const close = fullProjection.targets.find(item => item.context === "game.session.close")
                if (close) fullProjection.selected = close.id
                else fullProjection.move(1, false)
            } else if (bottom && home.lettered) setNavigation("hub.letters")
            else if (!bottom && !letters) setNavigation("hub.primary")
        } else if (index >= 0) setNavigation(buttons[Math.max(0, Math.min(buttons.length - 1, index + step))].id)
        else if (bottom) setNavigation(step > 0 && home.hasSecondary ? "hub.more" : "hub.primary")
        else if (letters) stepLetter(step)
        else move(step)
        return true
    }

    onLibraryModelChanged: {
        const page = libraryModel.page || "library"
        const tab = libraryModel.libraryTab || "home"
        const onShelf = page === "library" || page === "session"
        updateSections(page)
        if (isSettings(page)) detailMotion.update(libraryModel)
        if (page === "session" || isSettings(page) || !settingsModel) {
            const projected = page === "session" || (page !== "settings-list" &&
                (isSettings(page) || (page === "social" && !socialModel)) && libraryModel.nativePageCoversContent)
            mainProjection.fields = projected ? libraryModel.nativePage || ({}) : ({})
        }
        if (previousPage !== page || previousTab !== tab) {
            keyboardFocus = ""
            widgetFocus = false
            if (!onShelf) searchOpen = false
        }
        if ((page === "web") !== (previousPage === "web")) {
            webMotion.stop()
            const target = page === "web" ? 1 : 0
            if (libraryModel.reduceMotion || !previousPage) webProgress = target
            else {
                webMotion.from = webProgress
                webMotion.to = target
                webMotion.start()
            }
        }
        // While scrolling quickly a cover export may acknowledge an older
        // position. Keep the more recent local cursor until its owner replies.
        const items = libraryModel.libraryItems || []
        const sent = libraryModel.hubIndex || 0
        const same = onShelf && previousPage === page && previousTab === tab
        const local = same && awaitingItem ? placeOf(libraryModel, awaitingItem) : undefined
        // Letters pass by faster than Ready answers. Wait for the last one.
        const place = sent + (libraryModel.hubFirst || 0)
        const row = (libraryModel.hubRows || []).find(row => place >= row.first && place < row.first + row.count)
        if (home.awaitedLetter && (!same || !row || row.letter === home.awaitedLetter)) home.awaitedLetter = ""
        if (local === undefined || local === sent) {
            if (!home.awaitedLetter) selectionTimeout.stop()
            awaitingItem = ""
        }
        if (keyboardFocus === "hub.letters" && !row) keyboardFocus = ""
        if (onShelf) {
            hubIndex = local ?? sent
            outgoingHome = libraryModel
        } else if (!changingSettings && (page !== "web" || !webMotion.running)) outgoingHome = ({})
        previousPage = page
        previousTab = tab
        updateLaunchMotion(libraryModel)
    }

    function updateLaunchMotion(model) {
        const motion = model.launchMotion
        if (model.page !== "game" || !motion?.id || motion.gameID !== model.activeGame) {
            heroMotion.stop()
            launchMotionID = ""
            launchTime = 0
        } else if (motion.id !== launchMotionID) {
            heroMotion.stop()
            heroMotion.from = launchMotionID ? launchTime : (motion.returning ? 1 : 0)
            heroMotion.to = motion.returning ? 0 : 1
            heroMotion.duration = Math.max(1, Math.round(1000 * motion.duration))
            launchMotionID = motion.id
            heroMotion.start()
        }
    }

    NumberAnimation {
        id: heroMotion
        target: screen
        property: "launchTime"
    }

    Keys.onPressed: event => {
        const step = event.key === Qt.Key_Left || event.key === Qt.Key_Up || event.key === Qt.Key_Backtab
            || (event.key === Qt.Key_Tab && (event.modifiers & Qt.ShiftModifier)) ? -1 : 1
        const tabKey = event.key === Qt.Key_Tab || event.key === Qt.Key_Backtab
        const moveKey = tabKey || [Qt.Key_Left, Qt.Key_Up, Qt.Key_Right, Qt.Key_Down].includes(event.key)
        const activateKey = event.key === Qt.Key_Return || event.key === Qt.Key_Enter || event.key === Qt.Key_Space
        const back = event.key === Qt.Key_Escape
        const stepPage = event.key === Qt.Key_PageUp || event.key === Qt.Key_PageDown
        if (setupVisible && !modal.visible) {
            if (moveKey) action("setup", step < 0 ? "prev" : "next")
            else if (!event.isAutoRepeat && (activateKey || back)) action("setup", back ? "back" : "activate")
            event.accepted = true
            return
        }
        if (activateKey && searchOpen && !modal.visible && inputKind === "Controller") {
            search.forceActiveFocus()
            event.accepted = true
            return
        }
        if (moveKey || activateKey || (stepPage && settingsPage) || ((library || socialPage) && (stepPage || back))) navigating = true
        if (event.key === Qt.Key_F35) {
            // Y or Triangle: from the shelf of Browse to its alphabet, and back.
            event.accepted = true
            if (!library || !home.lettered || modal.visible || controls.open || searchOpen || header.sourcesOpen) return
            navigating = true
            setNavigation(keyboardFocus === "hub.letters" ? "" : "hub.letters")
            return
        }
        if (back && !event.isAutoRepeat) action("hub-sound", "back")
        if (modal.visible) {
            if (back) {
                if (!modalProjection.cancelMenu()) action("close-modal", "")
            } else if (moveKey) {
                action("hub-sound", "movement")
                const horizontal = event.key === Qt.Key_Left || event.key === Qt.Key_Right
                if (!horizontal || !modalProjection.adjustSlider(step)) modalProjection.move(step, !tabKey)
            } else if (activateKey) modalProjection.activate()
            else return
        } else if (launchingGame) {
            if (back && !launchMotion.returning) action("cancel-launch", libraryModel.activeGame)
        } else if (searchOpen) {
            if (back) searchOpen = false
            else return
        } else if (webOpen) {
            // The page has every other key and the controller.
            if (back) action("web-control", "home")
            else return
        } else if (installChoice?.open && !header.sourcesOpen &&
                   installChoice.handleKey(event, step, tabKey, activateKey, back)) {
            navigating = true
            choiceMoved()
        } else if ((settingsPage || socialPage) && navigatePageTools(event.key, step, tabKey, activateKey)) {
            event.accepted = true
            return
        } else if (socialPage && socialHeader.handleNavigation(event, step, tabKey, activateKey)) {
            event.accepted = true
            return
        } else if (stepPage && !event.modifiers && (settingsPage || library)) {
            if (!event.isAutoRepeat) {
                if (settingsPage) {
                    keyboardFocus = ""
                    settingsHeader.stepTab(event.key === Qt.Key_PageUp ? -1 : 1)
                    action("hub-sound", "movement")
                } else stepHeader(event.key === Qt.Key_PageUp ? -1 : 1)
            }
        } else if (settingsPage && settingsHeader.handleNavigation(event, step, tabKey, activateKey)) {
            if (moveKey) action("hub-sound", "movement")
        } else if (back) {
            if (header.sourcesOpen) {
                header.sourcesOpen = false
                if (keyboardFocus.startsWith("media.source.")) keyboardFocus = "media.sources"
                event.accepted = true
                return
            }
            if ((fullPage ? fullProjection : settings).cancelMenu()) { event.accepted = true; return }
            if (settingsPage) settingsHeader.requestBack()
            else if (!library) action("back", "")
            else if (keyboardFocus) keyboardFocus = ""
            else if (widgetFocus) {
                widgetFocus = false
                fullProjection.selected = -1
                settingsScroll.contentY = 0
            }
            else if (libraryModel.query) action("search", "")
            else if (libraryModel.libraryTab === "browse") action("hub-tab", "home")
            else if (gameSession) action("session-resume", libraryModel.activeGame || "")
            else if (hubIndex > 0 || libraryModel.hubFirst) jump(false)
        } else if (downloads) {
            if (moveKey) { downloadPage.move(step); action("hub-sound", "movement") }
            else if (activateKey) downloadPage.activate()
            else return
        } else if (preferences) {
            const target = fullPage ? fullProjection : settings
            if (moveKey) {
                const horizontal = event.key === Qt.Key_Left || event.key === Qt.Key_Right
                if (!horizontal || !target.adjustSlider(step)) target.move(step, !tabKey && (!socialPage || !horizontal))
                action("hub-sound", "movement")
            } else if (activateKey) target.activate()
            else return
        } else if (detail) {
            if (moveKey) { detailPage.move(step); action("hub-sound", "movement") }
            else if (activateKey) detailPage.activate()
            else return
        } else if (moveKey || activateKey) navigateHome(event.key, step, tabKey, activateKey)
        else if (event.key === Qt.Key_Home) jump(false)
        else if (event.key === Qt.Key_End) jump(true)
        else return
        event.accepted = true
    }

    component Label: Text {
        color: "#ffffff"
        elide: Text.ElideRight
        renderType: Text.NativeRendering
    }

    Rectangle {
        anchors.fill: parent
        z: -4
        color: "#111113"
        visible: !screen.liveGameBackdrop
    }

    ReadyColorBackdrop {
        id: colorBackdrop
        objectName: "readyColorBackdrop"
        z: screen.setupVisible ? 2.6 : -4
        opacity: screen.setupVisible ? setupCover.opacity : 1
        mood: {
            const hue = screen.setupVisible ? screen.libraryModel.setup?.hueShift : screen.libraryModel.themeShift
            if (hue !== undefined) return [hue, 0, 0, 0]
            return home.entry?.mood || [0, 0, 0, 0]
        }
        reduceMotion: screen.reduceMotion
        anchors.fill: parent
        shader: screen.backdropShader
        visible: screen.backdropAvailable && (screen.setupVisible || (screen.usesLibraryBackground &&
            (screen.changingSettings || !home.coversBackdrop)))
    }

    // Only the artwork and controls fade. The shader keeps one constant
    // tint behind the whole library, even when a cover obscures it.
    Rectangle {
        objectName: "sectionShade"
        z: -3
        anchors.fill: parent
        visible: screen.usesLibraryBackground
        color: screen.backdropShade
    }

    ReadyHome {
        id: home
        anchors.fill: parent
        visible: screen.showingRail
        opacity: screen.homeOpacity
        sectionOpacity: screen.homeContent
        enabled: screen.library && !modal.visible && !controls.open && !screen.searchOpen
        model: screen.library ? screen.libraryModel : screen.outgoingHome
        keyboardFocus: screen.keyboardFocus
        selected: screen.hubIndex
        progress: screen.chromeProgress
        // The page appears over its own blurred picture.
        artProgress: screen.webOpen ? screen.gameOverlayProgress : screen.gameOverlayProgress * (1 - screen.webProgress)
        soft: screen.webProgress > 0
        widgets: screen.gameSession
        density: screen.rowDensity
        reduceMotion: screen.reduceMotion
        onAction: (name, value) => screen.command(name, value)
        onStep: delta => screen.move(delta)
        onLetterChosen: letter => screen.openLetter(letter)
    }

    ReadyGameDetail {
        id: detailPage
        visible: screen.detail
        opacity: screen.gameOverlayProgress
        x: 0
        y: 0
        width: screen.width - x
        height: screen.height
        gameID: screen.libraryModel.activeGame || ""
        fields: screen.libraryModel.gameDetail || ({ title: screen.game.title || "" })
        artwork: screen.libraryModel.gameHero || ({})
        artworkAspectFit: screen.libraryModel.gameHeroAspectFit !== false
        launchLayer: screen.launchingGame ? expandedHero : null
        launchProgress: screen.launchProgress
        launchTime: screen.launchTime
        launchReturning: !!screen.launchMotion.returning
        backIcon: screen.icons["chevron.left"] || ""
        optionsIcon: screen.icons.gearshape || ""
        retryIcon: screen.icons["arrow.clockwise"] || ""
        reduceMotion: !!screen.libraryModel.reduceMotion
        onBack: screen.action("back", "")
        onPrimary: screen.action("game-primary", screen.libraryModel.activeGame || "")
        onOptions: screen.action("game-options", screen.libraryModel.activeGame || "")
        installChoice: screen.libraryModel.installChoice || null
        icons: screen.icons
        onAction: (name, value) => screen.action(name, value)
    }

    Item {
        id: expandedHero
        anchors.fill: parent
        visible: screen.launchingGame
        z: 2
        clip: true

        Rectangle {
            anchors.fill: parent
            color: "#101010"
            opacity: screen.launchProgress
        }

        MouseArea {
            anchors.fill: parent
            z: 2
        }

        Rectangle {
            id: cancelLaunch
            objectName: "readyLaunchCancel"
            x: detailPage.launchCancelRect.x
            y: detailPage.launchCancelRect.y
            width: detailPage.launchCancelRect.width
            height: detailPage.launchCancelRect.height
            z: 3
            visible: !screen.launchMotion.returning
            opacity: screen.launchProgress
            radius: 8
            color: "#303030"
            Label { anchors.centerIn: parent; text: Tr.t("Annulla"); font.pixelSize: 14 }
            MouseArea {
                anchors.fill: parent
                onClicked: screen.action("cancel-launch", screen.libraryModel.activeGame)
            }
        }
    }

    ReadySettingsNavigation {
        id: settingsHeader
        z: 1.1
        pointerInScene: screen.listPointer
        navigating: screen.navigating
        reduceMotion: screen.reduceMotion
        visible: !!screen.settingsModel
        departing: !screen.settingsPage && screen.changingSettings
        enabled: screen.settingsPage && !modal.visible && !controls.open && !screen.searchOpen
        progress: screen.settingsProgress
        titlePhase: screen.titleOpacity(screen.settingsProgress)
        titleLimit: header.tabEnd
        controlFocused: !!screen.keyboardFocus
        opacity: screen.gameOverlayProgress
        anchors.fill: parent
        tabs: screen.settingsModel?.settingsTabs || []
        destination: {
            const model = screen.settingsModel
            if (!model) return ""
            return model.page === "settings-list" ? "list:" + (model.settingsListFocus || "overview")
                : model.settingsTab || "overview"
        }
        projection: screen.mainProjection
        detailScroll: settingsScroll
        onTabRequested: id => {
            detailMotion.rememberPosition()
            screen.action("settings-tab", id)
        }
        onScrollSummary: step => systemSummary.pageBy(step)
        onBackRequested: {
            detailMotion.rememberPosition()
            screen.action("settings-back", "")
        }
        onLeaveRequested: screen.action("settings-leave", "")
    }

    ReadySettingsDetailTransition {
        id: detailMotion
        x: settingsHeader.detailX
        y: settingsHeader.listTop
        width: settingsHeader.detailWidth
        height: settingsHeader.detailHeight
        opacity: screen.gameOverlayProgress * settingsHeader.contentPhase * previousOpacity
        summary: systemSummary
        document: settingsScroll
        preferences: settings
        firstPage: primary
        secondPage: secondary
    }

    component DetailBlur: MultiEffect {
        blurEnabled: true
        blurMax: 16
        blur: detailMotion.incomingBlur
        autoPaddingEnabled: false
    }

    ReadySystemSummary {
        id: systemSummary
        visible: screen.showingSettingsList && !!screen.settingsModel?.settingsSummary
        enabled: screen.settingsList
        opacity: screen.gameOverlayProgress * settingsHeader.contentPhase * detailMotion.amount
        layer.enabled: visible && detailMotion.moving
        layer.effect: DetailBlur {}
        x: settingsHeader.detailX
        y: settingsHeader.listTop
        width: settingsHeader.detailWidth
        height: settingsHeader.detailHeight
        fields: screen.showingSettingsList ? screen.settingsModel?.settingsSummary || ({}) : ({})
    }

    ReadySocialNavigation {
        id: socialHeader
        pointerInScene: screen.listPointer
        visible: !!screen.socialModel
        enabled: screen.socialPage
        width: screen.width
        height: screen.height
        z: 1.1
        // The header above stays as it is: the sections arrive with the page.
        opacity: socialScroll.opacity
        transform: Translate { y: -18 * (1 - screen.socialArrival) }
        fields: screen.socialModel?.socialNavigation || ({})
        section: screen.socialModel?.settingsTab || ""
        navigating: screen.navigating
        reduceMotion: screen.reduceMotion
        document: socialProjection
        onMoved: screen.action("hub-sound", "movement")
        onChangeSection: key => screen.action("social-tab", key)
        onLeftUpwards: screen.setNavigation("nav.friends")
        onLeftSideways: step => screen.stepHeader(step)
        onInput: payload => { if (screen.socialPage) screen.action("social-input", payload) }
    }

    // The conversation keeps its scroll position and image delegates until
    // the final frame, even when the new destination has its own document.
    Flickable {
        id: socialScroll
        objectName: screen.socialPage ? "readyOverlayWidgets" : ""
        visible: !!screen.socialModel
        enabled: screen.socialPage
        opacity: screen.gameOverlayProgress * screen.socialArrival
        x: Math.round((screen.width - width) / 2)
        y: socialHeader.bodyY
        transform: Translate { y: -18 * (1 - screen.socialArrival) }
        width: (screen.socialModel?.nativePage?.width || screen.width) * socialHeader.ratio
        height: Math.max(0,screen.height-y-Math.min(40,Math.max(16,Math.round(screen.height * 0.042))))
        contentWidth: width
        contentHeight: Math.max(height,socialProjection.implicitHeight)
        property string section: socialHeader.section
        onSectionChanged: contentY = 0
        clip: true
        boundsBehavior: Flickable.StopAtBounds
        flickableDirection: Flickable.VerticalFlick
        ReadyProjectedPage {
            id: socialProjection
            objectName: screen.socialPage ? "readySettingsProjection" : ""
            width: socialScroll.width
            height: implicitHeight
            viewportTop: socialScroll.contentY
            viewportBottom: viewportTop + socialScroll.height
            fields: screen.socialModel?.nativePage || ({})
            pointerInScene: screen.listPointer
            navigating: screen.navigating
            reduceMotion: screen.reduceMotion
            listsEnabled: !modal.visible && !controls.open && !socialHeader.menuTarget
            social: true
            onSelectedChanged: if (selected >= 0) socialHeader.selected = -1
            onEditorKey: (event, field) => screen.fieldPressed(event, field)
            onInput: payload => { if (screen.socialPage) screen.action("page-input", payload) }
            onReveal: (top, bottom) => {
                if (top < socialScroll.contentY) socialScroll.contentY = Math.max(0,top)
                else if (bottom > socialScroll.contentY + socialScroll.height)
                    socialScroll.contentY = Math.min(socialScroll.contentHeight - socialScroll.height,bottom - socialScroll.height)
            }
        }
    }

    ReadyPreferences {
        id: settings
        pointerInScene: screen.listPointer
        navigating: screen.navigating
        reduceMotion: screen.reduceMotion
        objectName: "readyPreferences"
        visible: screen.preferences && !screen.settingsList && !screen.fullPage
        opacity: screen.gameOverlayProgress * detailMotion.amount * (screen.settingsPage ? settingsHeader.contentPhase : 1)
        layer.enabled: visible && detailMotion.moving
        layer.effect: DetailBlur {}
        x: screen.settingsPage ? settingsHeader.detailX : 0
        y: screen.settingsPage ? settingsHeader.listTop : 0
        width: screen.settingsPage ? settingsHeader.detailWidth : screen.width
        height: screen.height - y
        fields: screen.libraryModel.preferences || ({})
        navigationTitle: Tr.t("Social")
        hasSettingsHeader: screen.settingsPage
        tabs: screen.libraryModel.settingsTabs || []
        selectedTab: screen.libraryModel.settingsTab || (screen.libraryModel.page === "accounts" ? "accounts" : "overview")
        nativePage: screen.libraryModel.nativePage || ({})
        accounts: screen.libraryModel.accounts || ({})
        icons: screen.icons
        onTab: id => screen.action(screen.social ? "social-tab" : "settings-tab", id)
        onPageInput: payload => screen.action("page-input", payload)
        onStore: id => screen.action("store", id)
        onStoreEngine: (store, id) => screen.action(store + "-engine", id)
        onBack: screen.action("back", "")
        onToggle: id => screen.action("preference", id)
    }


    Item {
        id: projectedPage
        objectName: screen.socialPage ? "" : "readyOverlayWidgets"
        readonly property bool settingsDocument: !!screen.settingsModel && !screen.showingSettingsList &&
            !!screen.settingsModel.nativePageCoversContent && !screen.gameSession
        visible: settingsDocument || (screen.fullPage && !screen.socialPage)
        enabled: screen.fullPage && !screen.socialPage
        opacity: screen.gameOverlayProgress * detailMotion.amount * (settingsDocument ? settingsHeader.contentPhase
            : screen.gameSession ? screen.homeOpacity : 1)
        // Position the session in the local monitor's geometry. The source
        // document may come from a different screen size or UI scale. Anchor
        // on the actual close/back control, including while closing the game.
        readonly property bool inHome: screen.gameSession && screen.entries.length > 0
        readonly property var sourcePage: settingsDocument ? screen.settingsModel?.nativePage || ({}) : screen.libraryModel.nativePage || ({})
        readonly property var origin: {
            if (!inHome || !sourcePage.elements) return null
            return sourcePage.elements.find(item => item.context === "game.session.close" ||
                item.context === "game.session.details.back") ||
                sourcePage.elements.find(item => item.role === "button") || null
        }
        readonly property real documentWidth: Math.max(1, sourcePage.width || screen.width)
        readonly property real sessionScale: origin
            ? Math.min(2, (screen.width - 2 * home.margin) / Math.max(1, documentWidth - 2 * origin.x)) : 1
        readonly property real sessionWidth: origin ? sessionScale * documentWidth : screen.width
        x: settingsDocument ? settingsHeader.detailX : Math.round((screen.width - width) / 2)
        y: settingsDocument ? settingsHeader.listTop : inHome ? home.sessionTop - 10 : 0
        width: settingsDocument ? settingsHeader.detailWidth : sessionWidth
        height: settingsDocument ? settingsHeader.detailHeight : Math.max(0,screen.height-y)
        transform: Translate { y: screen.gameSession ? 72 * (1 - screen.gameOverlayProgress) : 0 }
        layer.enabled: visible && (detailMotion.moving || (screen.gameSession && !screen.reduceMotion &&
            screen.gameOverlayProgress > 0.05 && screen.gameOverlayProgress < 0.95))
        layer.effect: MultiEffect {
            blurEnabled: true
            blurMax: 16
            blur: detailMotion.moving ? detailMotion.incomingBlur : (1 - screen.gameOverlayProgress) * 0.75
            autoPaddingEnabled: false
        }
        Rectangle {
            anchors.fill: parent
            visible: screen.fullPage && !screen.gameSession && !screen.settingsPage && !screen.socialPage
            color: screen.libraryModel.nativePage?.background || "transparent"
        }


        Flickable {
            id: settingsScroll
            objectName: "readyPageScroll"
            anchors.fill: parent
            contentWidth: width
            contentHeight: Math.max(height, screen.mainProjection.y + screen.mainProjection.implicitHeight)
            property bool inSession: screen.gameSession
            onInSessionChanged: contentY = 0
            clip: true
            boundsBehavior: Flickable.StopAtBounds
            flickableDirection: Flickable.VerticalFlick

            // Reparent the existing document for the fade instead of building
            // every editor and list a second time on the input frame.
            component Document: ReadyProjectedPage {
                id: view
                readonly property bool current: screen.mainProjection === view
                readonly property bool retiring: detailMotion.retiringPage === view
                onEditorKey: (event, field) => screen.fieldPressed(event, field)
                parent: retiring ? detailMotion : settingsScroll.contentItem
                visible: current || retiring
                enabled: current
                objectName: current && !screen.socialPage ? "readySettingsProjection" : ""
                pointerInScene: screen.listPointer
                listsEnabled: !modal.visible && !controls.open &&
                    (!screen.settingsPage || settingsHeader.focusIndex < 0)
                navigating: screen.navigating
                reduceMotion: screen.reduceMotion
                width: settingsScroll.width
                y: retiring ? -detailMotion.previousTop : projectedPage.origin ? 10 - projectedPage.origin.y * ratio : 0
                viewportTop: retiring ? detailMotion.previousTop : settingsScroll.contentY - y
                viewportBottom: viewportTop + settingsScroll.height
                height: implicitHeight
                performance: screen.livePerformance
                controller: screen.liveController
                controllerMaps: screen.liveControllerMaps
                onReveal: (top, bottom) => {
                    if (!current) return
                    if (y + top < settingsScroll.contentY) settingsScroll.contentY = Math.max(0, y + top)
                    else if (y + bottom > settingsScroll.contentY + settingsScroll.height)
                        settingsScroll.contentY = Math.max(0, Math.min(settingsScroll.contentHeight - settingsScroll.height,
                                                           y + bottom - settingsScroll.height))
                }
                onInput: payload => { if (current && projectedPage.enabled) screen.action("page-input", payload) }
            }
            Document { id: primary }
            Document { id: secondary }
        }
    }

    Item {
        id: browserBar
        objectName: "readyBrowserBar"
        visible: (screen.webOpen || screen.leavingWeb) && screen.web.service === "browser"
        z: screen.leavingWeb ? -1 : 0
        width: screen.width
        // Whole rows of the monitor: the page below is drawn pixel for pixel.
        height: visible ? Math.round(60 * screen.rowDensity) / screen.rowDensity : 0
        opacity: screen.leavingWeb ? Math.min(1, screen.webProgress * 2.5) : screen.pageProgress
        clip: true
        MouseArea {
            anchors.fill: parent
            enabled: webViewport.receivesInput
            onClicked: mouse => screen.action("web-input", [webViewport.token, "bar",
                mouse.x / Math.max(1,width), mouse.y / Math.max(1,height), 0, 0].join(","))
        }
    }

    Item {
        id: webViewport
        objectName: "readyWebSurface"
        visible: screen.webOpen || screen.leavingWeb
        z: screen.leavingWeb ? -1 : 0
        x: 0; y: browserBar.height
        // Leaving, it stays opaque while the blurred picture covers it.
        opacity: screen.leavingWeb ? Math.min(1, screen.webProgress * 2.5) : screen.pageProgress
        layer.enabled: screen.leavingWeb && !screen.reduceMotion
        layer.effect: MultiEffect {
            autoPaddingEnabled: false
            blurEnabled: true
            blurMax: 64
            blur: 1 - screen.webProgress * screen.webProgress
        }
        width: Math.max(0, screen.width - x); height: Math.max(0, screen.height - y)
        clip: true
        readonly property string token: screen.web.token || ""
        readonly property bool receivesInput: screen.webOpen && screen.inputActive && !modal.visible && !controls.open

        function reportSize() {
            if (receivesInput && token && width > 0 && height > 0)
                screen.action("web-input", [token, "size", width, height,
                    Math.round(width * screen.pixelSize.width / Math.max(1, screen.width)),
                    Math.round(height * screen.rowDensity)].join(","))
        }
        onTokenChanged: Qt.callLater(reportSize)
        onReceivesInputChanged: Qt.callLater(reportSize)
        onWidthChanged: Qt.callLater(reportSize)
        onHeightChanged: Qt.callLater(reportSize)
        Connections {
            target: screen
            function onPixelSizeChanged() { Qt.callLater(webViewport.reportSize) }
        }
        Rectangle {
            visible: !screen.web.surface || !!screen.web.message || !!screen.web.start
            anchors.fill: parent
            color: "#161616"
            Column {
                visible: !!screen.web.start
                anchors.centerIn: parent
                spacing: 16
                Image {
                    anchors.horizontalCenter: parent.horizontalCenter
                    width: 85; height: 85
                    mipmap: true
                    source: screen.icons["dock-globe"] || ""
                    fillMode: Image.PreserveAspectFit
                }
                Label {
                    anchors.horizontalCenter: parent.horizontalCenter
                    text: Tr.t("Browser")
                    font.pixelSize: 32
                    font.weight: Font.DemiBold
                    color: "white"
                }
                Label {
                    text: Tr.t("Cerca o inserisci un indirizzo") + "   ⌘L"
                    font.pixelSize: 15
                    color: "#bfffffff"
                }
            }
            MouseArea {
                anchors.fill: parent
                enabled: webViewport.receivesInput && !!screen.web.start
                onClicked: screen.action("web-input", [webViewport.token, "address", 0, 0, 0, 0].join(","))
            }
            Label {
                visible: !screen.web.start
                anchors.centerIn: parent
                width: Math.max(0, parent.width - 60)
                horizontalAlignment: Text.AlignHCenter
                text: screen.web.message || Tr.t("Caricamento…")
                wrapMode: Text.Wrap
                font.pixelSize: 16
                textFormat: Text.PlainText
            }
        }
        Rectangle {
            visible: !!screen.web.notice
            width: parent.width; height: 44
            color: "#242424"
            Label {
                anchors.centerIn: parent
                width: Math.max(0, parent.width - 32)
                text: screen.web.notice || ""
                textFormat: Text.PlainText
                font.pixelSize: 13
                horizontalAlignment: Text.AlignHCenter
                wrapMode: Text.Wrap
            }
        }
        MouseArea {
            id: webMouse
            anchors.fill: parent
            enabled: webViewport.receivesInput && !!screen.web.surface && !screen.web.start && !screen.web.message
            hoverEnabled: true
            preventStealing: true
            function report(kind, point, dx, dy) {
                const x = Math.max(0, Math.min(1, point.x / Math.max(1, width)))
                const y = Math.max(0, Math.min(1, point.y / Math.max(1, height)))
                screen.action("web-input", [webViewport.token, kind, x, y, dx || 0, dy || 0].join(","))
            }
            onPositionChanged: mouse => report(pressed ? "drag" : "move", mouse)
            onPressed: mouse => report("down", mouse)
            onReleased: mouse => report("up", mouse)
            onDoubleClicked: mouse => report("double", mouse)
            onWheel: wheel => {
                const pixel = wheel.pixelDelta
                const delta = pixel.x || pixel.y ? pixel : Qt.point(wheel.angleDelta.x / 3, wheel.angleDelta.y / 3)
                report("wheel", wheel, delta.x, delta.y)
                wheel.accepted = true
            }
        }
    }

    ReadyDownloads {
        id: downloadPage
        visible: screen.downloads
        opacity: screen.gameOverlayProgress
        x: 0
        width: screen.width - x
        height: screen.height
        fields: screen.libraryModel.downloads || ({})
        onControl: request => screen.action("download", request)
        onScroll: position => screen.action("downloads-scroll", String(position))
    }


    Rectangle {
        id: stopDisplayShare
        objectName: "readyStopDisplayShare"
        visible: screen.libraryModel.sharingDisplay === true && !modal.visible
        anchors.horizontalCenter: parent.horizontalCenter
        anchors.bottom: parent.bottom
        anchors.bottomMargin: 12
        z: 15
        color: "#b51932"
        radius: 18
        height: 36
        width: stopShareLabel.implicitWidth + 32
        Text {
            id: stopShareLabel
            anchors.centerIn: parent
            text: Tr.t("Interrompi condivisione")
            color: "white"
            font.pixelSize: 15
            font.bold: true
        }
        MouseArea {
            anchors.fill: parent
            enabled: screen.inputActive
            onClicked: screen.action("web-stop-sharing", "")
        }
    }

    ReadyHeader {
        id: header
        z: 1
        visible: !screen.launchingGame
        socialPage: screen.socialPage
        settingsPage: screen.settingsPage
        backFrame: settingsHeader.backFrame
        captionOpacity: screen.titleOpacity(1 - screen.settingsProgress)
        enabled: screen.inputActive && !modal.visible && !screen.searchOpen
            && !(screen.socialPage && (socialHeader.menuTarget || screen.fullProjection.menuTarget))
        width: screen.width
        height: 84
        model: screen.libraryModel
        keyboardFocus: screen.keyboardFocus
        navigating: screen.navigating || !!screen.keyboardFocus
        controlsOpen: controls.open
        openTool: controls.visible ? controls.shown.tool ?? -1 : -1
        progress: screen.chromeProgress
        soft: screen.webProgress > 0
        travel: home.travel
        pointerX: screen.pointerX
        pointerY: screen.pointerY
        shownTime: screen.shownTime
        onAction: (name, value) => screen.command(name, value)
    }

    Label {
        visible: screen.library && !!screen.libraryModel.query
        opacity: screen.chromeProgress
        x: home.margin
        y: home.rowY + home.rowHeight + 16
        width: screen.width - 2 * home.margin
        text: Tr.f("Risultati per “%1$@”", screen.libraryModel.query)
        textFormat: Text.PlainText
        font.pixelSize: 17
        font.weight: Font.Medium
    }

    Rectangle {
        visible: !!screen.libraryModel.footerError
        opacity: screen.gameOverlayProgress
        x: 0
        y: parent.height - height
        width: parent.width - x
        height: 55
        gradient: Gradient {
            GradientStop { position: 0; color: "#00101010" }
            GradientStop { position: 1; color: "#80101010" }
        }
        Label {
            x: screen.contentLeft
            y: 19
            width: screen.usable
            height: 25
            text: screen.libraryModel.footerError || ""
            textFormat: Text.PlainText
            font.pixelSize: 12
            color: "#f1b5a6"
        }
    }
    Rectangle {
        visible: screen.searchOpen
        z: 2
        opacity: screen.gameOverlayProgress
        anchors.fill: parent
        color: "#90000000"
        MouseArea {
            anchors.fill: parent
            onClicked: screen.searchOpen = false
            onWheel: wheel => { wheel.accepted = true }
        }
        Rectangle {
            anchors.centerIn: parent
            width: Math.min(580, screen.width - 30)
            height: 140
            radius: 16
            color: "#282828"
            Label {
                x: 20; y: 20; width: parent.width - 40
                font.pixelSize: 20; font.weight: Font.DemiBold
                text: Tr.t("Cerca nella libreria")
            }
            Rectangle {
                x: 20; y: 64; width: parent.width - 40; height: 39
                radius: 6
                color: "#141414"
                TextInput {
                    id: search
                    anchors.fill: parent
                    anchors.margins: 8
                    color: "white"
                    font.pixelSize: 16
                    text: screen.libraryModel.query || ""
                    maximumLength: 128
                    readonly property string keyboardKind: "text"
                    readonly property bool keepsKeyboard: false
                    Keys.onPressed: event => screen.fieldPressed(event, search)
                    onAccepted: {
                        screen.action("search", text)
                        screen.searchOpen = false
                    }
                }
            }
            onVisibleChanged: {
                if (visible) { search.text = screen.libraryModel.query || ""; search.forceActiveFocus() }
                else screen.forceActiveFocus()
            }
        }
    }
    // A native shader on this display, plus the same transparent surface
    // and hit coordinates the launcher uses in its Mac window.
    Rectangle {
        id: setupCover
        anchors.fill: parent
        z: 2.5
        visible: screen.setupVisible
        color: "black"
        opacity: screen.setupLeaving ? 0 : 1
        Behavior on opacity { NumberAnimation { duration: screen.reduceMotion ? 0 : 380; easing.type: Easing.InOutCubic } }
    }
    Item {
        id: setupPanel
        z: 2.9
        anchors.fill: parent
        visible: screen.setupVisible
        opacity: setupCover.opacity
        Rectangle { objectName: "setupShade"; anchors.fill: parent; color: screen.backdropShade }
        Rectangle {
            id: shaderIntro
            objectName: "readyShaderIntro"
            anchors.fill: parent
            color: "black"
            visible: screen.setupVisible && !screen.libraryModel.setup?.accountOverlay && !screen.reduceMotion
            opacity: 0
            NumberAnimation on opacity {
                from: 1; to: 0; duration: 760; easing.type: Easing.OutCubic
                running: shaderIntro.visible && !screen.reduceMotion
            }
        }
        // Both page bitmaps are stable for the slide. Qt animates position
        // and opacity on the external display's own frame clock.
        Item {
            id: setupSheet
            readonly property var setup: screen.libraryModel.setup || ({})
            readonly property real pixels: Math.max(0.5, screen.rowDensity)
            readonly property string priorName: setup.prior?.surface || ""
            readonly property real travel: (setup.prior?.direction || 1) * Math.min(width * 0.25, 248)
            property real progress: 1
            readonly property bool sliding: progress < 1 && priorName !== ""
            onPriorNameChanged: {
                slide.stop()
                if (priorName && !screen.reduceMotion) slide.restart()
                else progress = 1
            }
            NumberAnimation {
                id: slide
                target: setupSheet
                property: "progress"
                from: 0; to: 1; duration: 380
                easing.type: Easing.BezierSpline
                easing.bezierCurve: [0.29, 0.17, 0.30, 1, 1, 1]
            }
            width: setup.pointWidth || Math.min(1000, parent.width)
            height: setup.pointHeight || Math.min(600, parent.height)
            x: Math.round((parent.width - width) * pixels / 2) / pixels
            y: Math.round((parent.height - height) * pixels / 2) / pixels
            property real startTime: 0
            onVisibleChanged: if (visible) startTime = colorBackdrop.phase
            readonly property real age: Math.max(0, colorBackdrop.phase - startTime)
            readonly property real reveal: screen.reduceMotion ? 1 : 1 - Math.pow(Math.max(0, 1-age/1.6), 3)
            property point tilt: Qt.point(0,0)
            Behavior on tilt { PropertyAnimation { duration: 145; easing.type: Easing.OutQuad } }

            component SetupWordmark: Item {
                id: glyph
                required property var mark
                property color tint: mark?.color || "white"
                Behavior on tint {
                    enabled: !screen.reduceMotion && glyph.visible && !setupSheet.sliding
                    ColorAnimation { duration: 360; easing.type: Easing.InOutSine }
                }
                width: (mark?.width || 0) * 0.7
                height: width * 352 / 990
                x: (parent.width-width) / 2
                y: (mark?.center || 0) - height / 2
                visible: !!mark
                Image {
                    id: depth
                    source: glyph.mark ? Qt.resolvedUrl("../SetupPaint/ready.png") : ""
                    visible: false
                    mipmap: true
                    smooth: true
                    cache: true
                }
                Loader {
                    anchors.fill: parent
                    active: depth.status === Image.Ready
                    sourceComponent: ShaderEffect {
                        fragmentShader: Qt.resolvedUrl("../SetupPaint/Gold.frag.qsb")
                        readonly property var u_image: depth
                        readonly property vector4d u_colorTint: Qt.vector4d(glyph.tint.r, glyph.tint.g, glyph.tint.b, 1)
                        readonly property real resolution: (glyph.mark?.width || 0) * Math.max(2,setupSheet.pixels)
                        readonly property vector2d u_resolution: Qt.vector2d(resolution,resolution*0.5)
                        readonly property real u_reveal: setupSheet.reveal
                        readonly property real u_time: screen.reduceMotion ? 0 : setupSheet.age + 1.28*u_reveal
                        readonly property vector2d u_tilt: screen.reduceMotion ? Qt.vector2d(0,0)
                            : Qt.vector2d(setupSheet.tilt.x*0.5, setupSheet.tilt.y*0.5)
                    }
                }
            }

            component SetupPage: Item {
                id: body
                required property bool incoming
                readonly property var dataModel: incoming ? setupSheet.setup : (setupSheet.setup.prior || ({}))
                readonly property real delta: incoming ? 1-setupSheet.progress : -setupSheet.progress
                readonly property real split: dataModel.footer ?? height
                readonly property real otherSplit: incoming ? (setupSheet.setup.prior?.footer ?? split)
                                                             : (setupSheet.setup.footer ?? split)
                anchors.fill: parent
                opacity: incoming ? setupSheet.progress : 1-setupSheet.progress
                visible: incoming || setupSheet.sliding
                Item {
                    width: parent.width
                    height: setupSheet.sliding ? body.split : body.height
                    clip: setupSheet.sliding
                    Item {
                        id: surface
                        objectName: body.incoming ? "readySetupSurface" : "readyPreviousSetup"
                        width: body.width
                        height: body.height
                        x: setupSheet.travel * body.delta
                        clip: true
                        SetupWordmark { mark: body.dataModel.mark || null }
                    }
                }
                Loader {
                    active: setupSheet.sliding && body.split < body.height
                    width: body.width
                    height: body.height - body.split
                    y: body.split + Math.abs(body.delta) * (body.otherSplit-body.split)
                    sourceComponent: ShaderEffectSource {
                        sourceItem: surface
                        sourceRect: Qt.rect(0,body.split,body.width,body.height-body.split)
                        live: false
                    }
                }
            }
            SetupPage { incoming: false }
            SetupPage { incoming: true }
            // The blurred QR is already in the static page. Animate only
            // this vector arc, matching ReadyQRProgress on the Mac.
            Loader {
                id: qrOverlay
                objectName: "readySetupQRProgress"
                readonly property var box: setupSheet.setup.qrProgress
                active: screen.setupVisible && !screen.setupLeaving && !setupSheet.sliding
                        && box?.length === 4 && box[2] > 0 && box[3] > 0
                width: active ? Math.min(box[2], box[3]) * 0.22 : 0
                height: width
                x: active ? box[0] + (box[2] - width) / 2 : 0
                y: active ? box[1] + (box[3] - height) / 2 : 0
                sourceComponent: Shape {
                    id: arc
                    preferredRendererType: Shape.CurveRenderer
                    property real turn: 0
                    property real advance: 0
                    readonly property real sweep: screen.reduceMotion ? 252 : 288 - Math.abs(270 - advance)
                    rotation: screen.reduceMotion ? 0 : turn
                    ShapePath {
                        fillColor: "transparent"
                        strokeColor: "white"
                        strokeWidth: arc.width / 10
                        capStyle: ShapePath.RoundCap
                        PathAngleArc {
                            centerX: arc.width / 2; centerY: arc.height / 2
                            radiusX: arc.width * 0.45; radiusY: radiusX
                            startAngle: -90 + (screen.reduceMotion ? 0 : Math.max(0, arc.advance - 270))
                            sweepAngle: arc.sweep
                        }
                    }
                    ParallelAnimation {
                        running: arc.visible && !screen.reduceMotion
                        loops: Animation.Infinite
                        NumberAnimation { target: arc; property: "turn"; from: 0; to: 450; duration: 1334 }
                        SequentialAnimation {
                            NumberAnimation {
                                target: arc; property: "advance"; from: 0; to: 270; duration: 667
                                easing.type: Easing.BezierSpline
                                easing.bezierCurve: [0.4, 0, 0.2, 1, 1, 1]
                            }
                            NumberAnimation {
                                target: arc; property: "advance"; from: 270; to: 540; duration: 667
                                easing.type: Easing.BezierSpline
                                easing.bezierCurve: [0.4, 0, 0.2, 1, 1, 1]
                            }
                        }
                    }
                }
            }
            ReadyFocusLine {
                objectName: "readySetupUnderline"
                viewport: Qt.size(setupSheet.width, setupSheet.height)
                navigating: !!setupSheet.setup.navigating
                animate: screen.setupVisible && !screen.reduceMotion
                withinRow: true
                resting: Qt.rect(0, 0, 0, 0)
                pointed: {
                    const line = setupSheet.setup.indicator
                    return line?.length === 4 ? Qt.rect(line[0],line[1],line[2],line[3]) : resting
                }
            }
        }
        MouseArea {
            anchors.fill: parent
            hoverEnabled: true
            preventStealing: true
            enabled: !modal.visible && screen.inputActive
            function send(kind, mouse) {
                const p = setupSheet.mapFromItem(setupPanel, mouse.x, mouse.y)
                if (setupSheet.setup.mark && !screen.reduceMotion)
                    setupSheet.tilt = Qt.point(Math.max(-1,Math.min(1,2*p.x/setupSheet.width-1)),
                                               Math.max(-1,Math.min(1,2*p.y/setupSheet.height-1)))
                screen.action("setup", [kind, p.x / Math.max(1, setupSheet.width),
                                         p.y / Math.max(1, setupSheet.height)].join(","))
            }
            onPositionChanged: mouse => send("move", mouse)
            onClicked: mouse => send("click", mouse)
            onWheel: wheel => { wheel.accepted = true }
        }
    }
    Item {
        id: modal
        x: screen.libraryModel.modalInset || 0
        width: parent.width - x
        height: parent.height
        visible: !!screen.libraryModel.modalPage
        opacity: screen.gameOverlayProgress
        z: 3
        MouseArea {
            anchors.fill: parent
            // The projected controls above get the first chance to scroll.
            // Do not pass an unhandled wheel event to the covered library.
            onWheel: wheel => { wheel.accepted = true }
            onPressed: mouse => {
                const panel = screen.libraryModel.modalDismissOutside
                if (!panel) return
                const x = mouse.x / modalProjection.ratio
                const y = mouse.y / modalProjection.ratio
                if (x < panel.left || x >= panel.right || y < panel.top || y >= panel.bottom)
                    screen.action("close-modal", "")
            }
        }
        ReadyProjectedPage {
            id: modalProjection
            pointerInScene: screen.listPointer
            navigating: screen.navigating
            reduceMotion: screen.reduceMotion
            width: parent.width
            height: implicitHeight
            fields: screen.libraryModel.modalPage || ({})
            onEditorKey: (event, field) => screen.fieldPressed(event, field)
            onInput: payload => screen.action("modal-input", payload)
        }
    }
    // Only the name and geometry of the ephemeral sign-in surface are
    // projected. WebKit receives physical keyboard events on the Mac.
    Item {
        objectName: "readyStoreLogin"
        readonly property var page: screen.libraryModel.storeLogin || ({})
        readonly property bool inlineLogin: !!screen.libraryModel.setup?.browser
        readonly property real unit: inlineLogin ? 1 : modalProjection.ratio
        visible: (inlineLogin || modal.visible) && !!page.surface
        z: 4
        x: (inlineLogin ? setupSheet.x : modal.x) + (page.x || 0) * unit
        y: (inlineLogin ? setupSheet.y : modal.y) + (page.y || 0) * unit
        width: (page.displayWidth || 0) * unit
        height: (page.displayHeight || 0) * unit
        clip: true
        MouseArea {
            anchors.fill: parent
            enabled: parent.visible && !!parent.page.interactive && screen.inputActive
            hoverEnabled: true
            preventStealing: true
            function report(kind, point, dx, dy) {
                const x = Math.max(0, Math.min(1, point.x / Math.max(1, width)))
                const y = Math.max(0, Math.min(1, point.y / Math.max(1, height)))
                screen.action("store-login", [parent.page.surface, kind, x, y, dx || 0, dy || 0].join(","))
            }
            onPositionChanged: mouse => report(pressed ? "drag" : "move", mouse)
            onPressed: mouse => report("down", mouse)
            onReleased: mouse => report("up", mouse)
            onDoubleClicked: mouse => report("double", mouse)
            onWheel: wheel => {
                const pixel = wheel.pixelDelta
                const delta = pixel.x || pixel.y ? pixel : Qt.point(wheel.angleDelta.x / 3, wheel.angleDelta.y / 3)
                report("wheel", wheel, delta.x, delta.y)
                wheel.accepted = true
            }
        }
    }
    ReadyControls {
        id: controls
        parent: screen.parent
        z: screen.z + 0.5
        x: screen.x; y: screen.y
        width: screen.width; height: screen.height
        page: screen
        tools: header
        controls: screen.libraryModel.controls || null
        covered: modal.visible
        density: screen.rowDensity
        reduceMotion: screen.reduceMotion
        transparentPage: screen.liveGameBackdrop
        pageOpacity: screen.gameOverlayProgress
        onPointed: payload => screen.action("control-pointer", payload)
        onOpenChanged: if (open) screen.forceActiveFocus()
    }
    ReadyKeyboard {
        id: keyboard
        parent: screen.parent
        z: screen.z + 1
        x: screen.x; y: screen.y
        width: screen.width; height: screen.height
        // Its glass shows the open panel, which has the page in it.
        page: screen
        picture: screen.keyboardPicture
        selection: screen.keyboardSelection
        density: screen.rowDensity
        transparentPage: screen.liveGameBackdrop
        onKeyPressed: id => screen.action("keyboard-press", id)
        onDismissed: screen.action("keyboard-close", "")
    }
    // Over the keyboard, and never blurred in its glass.
    Image {
        parent: screen.parent
        visible: screen.visible && screen.inputActive && !!screen.cursorImage.source
        z: screen.z + 2
        source: screen.cursorImage.source || ""
        x: screen.pointerX - (screen.cursorImage.hotX || 0)
        y: screen.pointerY - (screen.cursorImage.hotY || 0)
        width: screen.cursorImage.width || 0
        height: screen.cursorImage.height || 0
        readonly property real detail: Math.max(2, Math.ceil(screen.rowDensity))
        sourceSize: Qt.size(width * detail, height * detail)
        smooth: true
    }
    Rectangle {
        x: screen.pointerX - 7
        y: screen.pointerY - 7
        parent: screen.parent
        visible: screen.visible && screen.inputActive && !screen.cursorImage.source
        z: screen.z + 2
        width: 14
        height: 14
        radius: 7
        color: "#ffffff"
        border.width: 2
        border.color: "#242424"
    }
}

// SPDX-License-Identifier: GPL-3.0-only
pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Effects
import QtQuick.Shapes

// The controls of the header on the external monitor. They take the place of
// its icons and its clock; the tabs, the media widget and the page stay as they
// are. The pressed icon goes to the middle of that place, its name comes out of
// it to the left, its switch to the right, and the other elements below, one
// after the other. Behind them the page goes out of focus and gets a little
// darker, without an edge.
// Closing is the same backwards.
// ControlStage has these shapes and times on the Mac. It stands beside the
// page, not in it: it shows it blurred.
Item {
    id: panel
    objectName: "readyControls"

    required property Item page
    required property ReadyHeader tools
    // DisplayLibraryState.Controls. Null: closed.
    property var controls: null
    property real density: 1
    property bool reduceMotion: false
    // Something else is over the page: nothing to show and nothing to animate.
    property bool covered: false
    // A game shows through the page. Its picture is not part of it.
    property bool transparentPage: false
    property real pageOpacity: 1
    signal pointed(string payload)

    // The blur is there before the elements, and leaves after them.
    readonly property int soften: 240
    readonly property int linger: 60
    readonly property int sharpen: 340
    readonly property int gather: 460
    readonly property int glide: 460
    readonly property int beside: 100
    readonly property int wait: 200
    readonly property int stagger: 35
    readonly property int arrival: 340
    readonly property int departure: 200
    readonly property int travel: 20
    // Less than there is between the icon and what stands beside it.
    readonly property int sideways: 8
    // ControlFrame.zone: how far beside the elements and below them the page is
    // sharp again. Behind all of them alike it is not.
    readonly property int besides: 104
    readonly property int under: 104
    // The shade. Without transparency it is all there is.
    readonly property real dim: 0.2
    readonly property real solid: 0.94
    readonly property list<real> round: [0.4, 0, 0.25, 1, 1, 1]
    readonly property list<real> outward: [0.2, 0.7, 0.25, 1, 1, 1]
    readonly property list<real> back: [0.5, 0, 0.8, 0.4, 1, 1]

    readonly property bool open: !!controls && !covered
    readonly property bool whole: open && amount === 1
    // Stays until it has left.
    property var shown: ({})
    property bool leaving: false
    // How much of the blur is seen, and where the elements end.
    property real amount: 0
    property real foot: 0
    property real opened: 0
    // The way of the icon, and with it of what stands beside it.
    property real glided: 0
    // From where the icon was to where it goes, when that changes.
    property real nudge: 0
    readonly property real rest: originX + (shown.icon ?? width / 2)
    readonly property real pull: reduceMotion ? 0 : (center.x - rest) * (1 - glided) + nudge
    // The strips of the last page, on their way out.
    property var gone: ({})
    readonly property bool blurred: !shown.solid
    readonly property real originX: width - (shown.right || 0)
    readonly property real originY: (shown.top || 0) + center.y - 40
    readonly property point center: Qt.point(tools.toolCenter(shown.tool || 0), tools.toolY + tools.toolSize / 2)
    readonly property rect zone: {
        const left = originX + 36 - besides
        return Qt.rect(left, 0, Math.max(0, width - left), Math.max(0, originY + foot + under))
    }
    // What the blur can reach. Nothing else of the page is drawn for it.
    readonly property rect area: {
        const left = Math.max(0, Math.floor(zone.x) - 64)
        return Qt.rect(left, 0, Math.max(1, width - left), Math.max(1, height))
    }

    // On the way back the icon is the last.
    visible: (amount > 0 || leaving) && page.visible && !covered

    onControlsChanged: refresh()
    onCoveredChanged: refresh()

    function refresh() {
        // Not OPEN, which may still have its value from before.
        if (controls && !covered) show(controls)
        else if (covered || !page.visible || (amount === 0 && !leaving)) clear()
        else if (!leaving) leave()
    }

    function show(model) {
        const elements = model.elements || []
        const opening = amount === 0 || leaving
        const renewed = !opening && shown.place !== model.place
        const other = !opening && shown.tool !== model.tool
        // The name and the switch stay when only the page below them changes.
        const kept = elements.filter(element => element.side).map(element => element.id)
        const before = opening || other ? [] : (shown.elements || []).map(element => element.id)
            .filter(id => !renewed || kept.includes(id))
        if (renewed) retire(before)
        const moved = opening || other || shown.icon === undefined ? 0 : pull + shown.icon - model.icon
        leaving = false
        shown = model
        arrange(elements)
        stretch.stop()
        const bottom = model.bottom ?? model.height ?? 0
        if (opening || reduceMotion) foot = bottom
        else if (foot !== bottom) {
            stretch.to = bottom
            stretch.start()
        }
        if (opening) {
            opened = Date.now()
            turn(1)
        } else if (other) {
            glided = 0
            slide(1)
        }
        regroup.stop()
        nudge = 0
        if (Math.abs(moved) > 0.5 && glided === 1 && !reduceMotion) {
            regroup.from = moved
            regroup.start()
        }
        const elapsed = Date.now() - opened
        let below = 0
        let fresh = 0
        for (let i = 0; i < bands.count; ++i) {
            const element = elements[i]
            const turn = opening || renewed ? below : fresh
            if (!element.side) below += 1
            if (before.includes(element.id)) continue
            if (!element.side) fresh += 1
            const due = element.side ? beside : wait + Math.min(turn, 10) * stagger
            bands.itemAt(i).along = opening || other
            bands.itemAt(i).move(true, renewed ? (element.side ? 0 : due - wait) : Math.max(0, due - elapsed))
        }
        if (opening || renewed) {
            focusPause.duration = (renewed ? 0 : wait) + 3 * stagger
            focusArrival.restart()
        }
    }

    // One strip for each element, by its name: it stays the same while its
    // picture changes, and while others come and go.
    function arrange(elements) {
        const names = elements.map(element => element.id)
        for (let i = slots.count - 1; i >= 0; --i) if (!names.includes(slots.get(i).key)) slots.remove(i)
        for (let i = 0; i < names.length; ++i) {
            let at = i
            while (at < slots.count && slots.get(at).key !== names[i]) ++at
            if (at === slots.count) slots.insert(i, {key: names[i]})
            else if (at !== i) slots.move(at, i, 1)
        }
    }

    function leave() {
        leaving = true
        for (let i = 0; i < bands.count; ++i) {
            bands.itemAt(i).along = true
            bands.itemAt(i).move(false, Math.min(bands.count - 1 - i, 6) * 12)
        }
        turn(0)
    }

    function slide(to) {
        way.stop()
        way.to = to
        way.duration = reduceMotion ? 150 : to ? glide : gather
        way.start()
    }

    function clear() {
        focusing.stop()
        way.stop()
        regroup.stop()
        stretch.stop()
        amount = 0
        glided = 0
        nudge = 0
        leaving = false
        shown = {}
        gone = {}
        slots.clear()
    }

    function turn(to) {
        focusing.stop()
        lingering.duration = reduceMotion || to ? 0 : linger
        fade.to = to
        fade.duration = reduceMotion ? 150 : to ? soften : sharpen
        focusing.start()
        slide(to)
    }

    // Other elements take their place: these go at once, where they are.
    function retire(kept) {
        gone = Object.assign({}, shown, {elements: (shown.elements || []).filter(element => !kept.includes(element.id))})
        retirement.from = bands.count ? bands.itemAt(bands.count - 1).arrived : 0
        retirement.restart()
    }

    SequentialAnimation {
        id: focusing
        PauseAnimation { id: lingering }
        NumberAnimation { id: fade; target: panel; property: "amount"; easing.type: Easing.BezierSpline; easing.bezierCurve: [0.42, 0, 0.58, 1, 1, 1] }
    }
    NumberAnimation {
        id: stretch
        target: panel
        property: "foot"
        duration: panel.arrival
        easing.type: Easing.BezierSpline
        easing.bezierCurve: panel.round
    }

    NumberAnimation {
        id: way
        target: panel
        property: "glided"
        easing.type: Easing.BezierSpline
        easing.bezierCurve: panel.round
        // The blur has left before it.
        onFinished: if (panel.leaving) panel.clear()
    }
    NumberAnimation {
        id: regroup
        target: panel
        property: "nudge"
        to: 0
        duration: panel.glide
        easing.type: Easing.BezierSpline
        easing.bezierCurve: panel.round
    }

    component Strip: Item {
        id: strip
        required property var element
        required property var picture
        x: element.left || 0
        y: element.top || 0
        width: element.width ?? (picture.width || 0)
        height: element.height || 0
        clip: true
        Image {
            x: -(strip.element.left || 0)
            y: -(strip.element.top || 0)
            width: strip.picture.width || 0
            height: strip.picture.height || 0
            source: strip.picture.source || ""
        }
    }

    // The zone in four pieces: its inside, its two soft edges and their corner.
    component Zone: Item {
        id: shape
        property color ink: "white"
        // The page is sharp again over this much.
        property int soft: 60
        // MultiEffect takes its mask as a smooth step. The shade is one itself.
        property bool smoothed: true
        // The page over a game lets it through. Where it gives way to its blur,
        // the two together must not let more of it through than one: the page
        // goes a little later.
        property bool late: false
        readonly property real inner: panel.zone.x + soft
        readonly property real lower: panel.zone.height - soft
        function tone(part) {
            if (late) part *= 0.5 + 0.5 * part * part
            return Qt.rgba(ink.r, ink.g, ink.b, ink.a * (smoothed ? part * part * (3 - 2 * part) : part))
        }
        Rectangle {
            x: shape.inner
            width: panel.width - x; height: shape.lower
            color: shape.tone(1)
        }
        Rectangle {
            x: panel.zone.x
            width: shape.soft; height: shape.lower
            gradient: Gradient {
                orientation: Gradient.Horizontal
                GradientStop { position: 0; color: shape.tone(0) }
                GradientStop { position: 0.25; color: shape.tone(0.25) }
                GradientStop { position: 0.5; color: shape.tone(0.5) }
                GradientStop { position: 0.75; color: shape.tone(0.75) }
                GradientStop { position: 1; color: shape.tone(1) }
            }
        }
        Rectangle {
            x: shape.inner; y: shape.lower
            width: panel.width - x; height: shape.soft
            gradient: Gradient {
                GradientStop { position: 0; color: shape.tone(1) }
                GradientStop { position: 0.25; color: shape.tone(0.75) }
                GradientStop { position: 0.5; color: shape.tone(0.5) }
                GradientStop { position: 0.75; color: shape.tone(0.25) }
                GradientStop { position: 1; color: shape.tone(0) }
            }
        }
        Shape {
            x: panel.zone.x; y: shape.lower
            width: shape.soft; height: shape.soft
            preferredRendererType: Shape.GeometryRenderer
            ShapePath {
                strokeWidth: -1
                PathLine { x: shape.soft; y: 0 }
                PathLine { x: shape.soft; y: shape.soft }
                PathLine { x: 0; y: shape.soft }
                PathLine { x: 0; y: 0 }
                fillGradient: RadialGradient {
                    centerX: shape.soft; centerY: 0
                    focalX: centerX; focalY: centerY
                    centerRadius: shape.soft
                    GradientStop { position: 0; color: shape.tone(1) }
                    GradientStop { position: 0.25; color: shape.tone(0.75) }
                    GradientStop { position: 0.5; color: shape.tone(0.5) }
                    GradientStop { position: 0.75; color: shape.tone(0.25) }
                    GradientStop { position: 1; color: shape.tone(0) }
                }
            }
        }
    }

    // A sharp letter would show under its own blur where the page is not
    // opaque. There the page itself gives way to the zone.
    ShaderEffectSource {
        id: sharp
        anchors.fill: parent
        visible: false
        sourceItem: panel.visible && panel.blurred && panel.transparentPage ? panel.page : null
        hideSource: true
        textureSize: Qt.size(Math.max(1, Math.ceil(width * panel.density)), Math.max(1, Math.ceil(height * panel.density)))
    }
    Zone {
        id: hole
        objectName: "controlsHole"
        anchors.fill: parent
        smoothed: false
        late: true
        visible: false
        ink: Qt.rgba(1, 1, 1, Math.ceil(panel.amount))
    }
    ShaderEffectSource {
        id: gap
        anchors.fill: parent
        visible: false
        sourceItem: sharp.sourceItem ? hole : null
        textureSize: Qt.size(Math.max(1, Math.ceil(width / 2)), Math.max(1, Math.ceil(height / 2)))
    }
    MultiEffect {
        objectName: "controlsPage"
        anchors.fill: parent
        visible: !!sharp.sourceItem
        source: sharp
        autoPaddingEnabled: false
        maskEnabled: true
        maskSource: gap
        maskInverted: true
        maskThresholdMin: 0.5
        maskSpreadAtMin: 1
    }

    ShaderEffectSource {
        id: behind
        x: panel.area.x; y: panel.area.y
        width: panel.area.width; height: panel.area.height
        visible: false
        sourceItem: panel.visible && panel.blurred ? panel.page : null
        sourceRect: panel.area
        // Half the size is enough for a blur. Over a game it is the page itself.
        readonly property real detail: panel.transparentPage ? panel.density : 0.5
        textureSize: Qt.size(Math.ceil(panel.area.width * detail), Math.ceil(panel.area.height * detail))
    }
    component Glass: MultiEffect {
        id: glass
        property int soft: 60
        readonly property alias ink: form.ink
        x: panel.area.x; y: panel.area.y
        width: panel.area.width; height: panel.area.height
        visible: panel.blurred
        source: behind
        autoPaddingEnabled: false
        blurEnabled: true
        // The page itself goes out of focus and comes back. A blur that is laid
        // over the page little by little would change its brightness.
        blur: panel.amount
        maskEnabled: true
        maskSource: mask
        maskThresholdMin: 0.5
        maskSpreadAtMin: 1
        Zone {
            id: form
            width: panel.width; height: panel.height
            soft: glass.soft
            smoothed: false
            visible: false
            // Whole from the first moment on. An opaque page can also take on
            // its picture of half the size.
            ink: Qt.rgba(1, 1, 1, panel.transparentPage ? Math.ceil(panel.amount) : Math.min(1, 5 * panel.amount))
        }
        ShaderEffectSource {
            id: mask
            anchors.fill: parent
            visible: false
            sourceItem: panel.visible && glass.visible ? form : null
            sourceRect: panel.area
            textureSize: Qt.size(Math.ceil(panel.area.width / 2), Math.ceil(panel.area.height / 2))
        }
    }
    // A little out of focus soon behind the edge, and more and more further in.
    // With one alone, the sharp page would show through its soft edge. Behind
    // the elements all are whole. A page that lets a game through can only be
    // there once. They look like the radii 1, 2 and 4 on the Mac. A
    // multiplier would leave a grain.
    Glass {
        objectName: "controlsMist"
        visible: panel.blurred && !panel.transparentPage
        soft: 48
        blurMax: 6
    }
    Glass {
        objectName: "controlsHaze"
        visible: panel.blurred && !panel.transparentPage
        soft: 72
        blurMax: 16
    }
    Glass {
        objectName: "controlsGlass"
        soft: panel.transparentPage ? 60 : panel.besides - 8
        blurMax: 32
    }

    Item {
        id: front
        anchors.fill: parent
        opacity: panel.pageOpacity

        Zone {
            objectName: "controlsShade"
            anchors.fill: parent
            soft: panel.besides - 8
            opacity: panel.amount
            ink: Qt.rgba(8 / 255, 8 / 255, 10 / 255, panel.blurred ? panel.dim : panel.solid)
        }
        // The header's own icons and its clock while they give their place
        // away and come back. They are not in the page as long as this is here.
        ShaderEffectSource {
            objectName: "controlsHeader"
            readonly property Item row: panel.tools.toolRow
            x: panel.area.x; y: panel.tools.y + panel.tools.rowY
            width: panel.area.width; height: panel.tools.height
            opacity: panel.tools.rowOpacity
            sourceItem: panel.visible ? row : null
            sourceRect: Qt.rect(x, 0, width, height)
            hideSource: true
            textureSize: Qt.size(Math.max(1, Math.ceil(width * panel.density)), Math.max(1, Math.ceil(height * panel.density)))
        }

        MouseArea {
            anchors.fill: parent
            enabled: panel.open
            hoverEnabled: true
            acceptedButtons: Qt.AllButtons
            function forward(kind, mouse) {
                if (!panel.shown.token) return
                panel.pointed([panel.shown.token, kind, Math.round(mouse.x - panel.originX), Math.round(mouse.y - panel.originY)].join(","))
            }
            onPositionChanged: mouse => forward(pressed ? "drag" : "move", mouse)
            onPressed: mouse => forward("down", mouse)
            onReleased: mouse => forward("up", mouse)
            onWheel: wheel => { wheel.accepted = true }
        }

        Item {
            id: icon
            objectName: "controlsIcon"
            width: panel.tools.toolSize; height: width
            x: panel.rest + panel.pull - width / 2
            y: panel.center.y - height / 2
            opacity: panel.reduceMotion ? panel.amount : 1
            Image {
                anchors.centerIn: parent
                width: 32; height: 32
                source: panel.shown.symbol ? panel.tools.icons["header-" + panel.shown.symbol] || "" : ""
                mipmap: true
            }
        }

        Item {
            objectName: "readyControlImage"
            x: panel.originX
            y: panel.originY
            width: panel.shown.width || 0
            height: panel.shown.height || 0

            Item {
                id: old
                opacity: 0
                Repeater {
                    model: panel.gone.elements || []
                    Strip {
                        required property var modelData
                        element: modelData
                        picture: panel.gone
                    }
                }
                NumberAnimation on opacity {
                    id: retirement
                    running: false
                    to: 0
                    duration: 120
                    easing.type: Easing.OutQuad
                    onFinished: panel.gone = {}
                }
            }

            Repeater {
                id: bands
                model: ListModel { id: slots }
                Strip {
                    id: band
                    required property int index
                    required property string key
                    readonly property int side: element.side || 0
                    property real arrived: 0
                    // It moves with the icon, not on its own.
                    property bool along: false
                    readonly property real there: panel.reduceMotion ? 1 : along ? panel.glided : arrived

                    function move(arriving, after) {
                        if (arriving && !motion.running) arrived = 0
                        motion.stop()
                        pause.duration = after
                        course.to = arriving ? 1 : 0
                        course.duration = panel.reduceMotion ? 150 : arriving ? panel.arrival : panel.departure
                        course.easing.bezierCurve = arriving ? panel.outward : panel.back
                        motion.start()
                    }

                    objectName: "controls." + key
                    element: panel.shown.elements?.[index] || ({})
                    picture: panel.shown
                    x: (element.left || 0) + (side ? panel.pull - side * panel.sideways * (1 - there) : 0)
                    y: (element.top || 0) - (side || panel.reduceMotion ? 0 : panel.travel * (1 - arrived))
                    opacity: arrived
                    SequentialAnimation {
                        id: motion
                        PauseAnimation { id: pause }
                        NumberAnimation {
                            id: course
                            target: band
                            property: "arrived"
                            easing.type: Easing.BezierSpline
                        }
                    }
                }
            }

            ReadyListFocus {
                id: focus
                objectName: "systemChoiceFocus"
                navigating: true
                reduceMotion: panel.reduceMotion
                targetRect: {
                    const row = panel.shown.choice
                    return panel.open && row ? Qt.rect(row.left, row.top, row.right - row.left, row.bottom - row.top) : empty
                }
                SequentialAnimation {
                    id: focusArrival
                    PropertyAction { target: focus; property: "opacity"; value: 0 }
                    PauseAnimation { id: focusPause }
                    NumberAnimation {
                        target: focus
                        property: "opacity"
                        to: 1
                        duration: panel.reduceMotion ? 150 : panel.arrival
                        easing.type: Easing.BezierSpline
                        easing.bezierCurve: panel.outward
                    }
                }
            }
        }
    }
}

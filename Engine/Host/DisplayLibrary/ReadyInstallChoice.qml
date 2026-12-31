// SPDX-License-Identifier: GPL-3.0-only
pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Effects

// Where a game goes, asked in place of its title. The twin of
// InstallChoice.swift: measures, times and keys are the same.
Item {
    id: choice
    objectName: "readyInstallChoice"

    // The question, or null. What it said stays until it has left.
    property var content: null
    property var icons: ({})
    property bool reduceMotion: false
    property bool canInteract: true
    // On a game's page the back button stands on the left of the other.
    property bool page: false
    // InstallChoiceGeometry: the places stand on `ground`, from `start`.
    property real start: 0
    property real end: width
    property real ground: height
    property real edge: width
    property real unit: 1
    // Pictures of a moment of the transition. Never set in the app.
    property real still: -1

    signal action(string name, string value)
    signal ended

    readonly property bool open: !!content
    readonly property var places: (content || last).places || []
    readonly property bool pickable: open && places.some(place => place.id === focusedID)
    readonly property string primary: (content || last).primary || ""
    property var last: ({})
    property string focusedID: ""
    property string stop: "places"
    property bool asked: false
    property bool awaiting: false
    readonly property int focused: places.findIndex(place => place.id === focusedID)

    // How far the title is gone, and how far the buttons changed.
    readonly property alias turned: words.value
    property real swapped: open ? 1 : 0
    Behavior on swapped { enabled: !choice.reduceMotion && choice.still < 0; NumberAnimation { duration: 160 } }

    readonly property real cardWidth: Math.min(Math.round(300 * unit), Math.max(120, end - start))
    readonly property real cardHeight: Math.round(92 * unit)
    readonly property real gap: Math.round(14 * unit)
    readonly property real topY: ground - cardHeight
    readonly property real rise: Math.round(14 * unit)
    readonly property real bleed: 6
    readonly property bool fades: end < edge - start - 1
    readonly property real offset: {
        const all = places.length * (cardWidth + gap) - gap, room = end - start
        if (all <= room || focused < 0) return 0
        const centered = focused * (cardWidth + gap) - (room - cardWidth) / 2
        return Math.round(Math.max(0, Math.min(centered, all - room)))
    }
    readonly property bool overflows: start + places.length * (cardWidth + gap) - gap - offset > end + 1

    visible: open || words.value > 0

    onContentChanged: {
        if (!content) {
            awaiting = false
            echo.stop()
            if (asked) ended()
            asked = false
            return
        }
        const fresh = !asked || content.id !== last.id
        asked = true
        last = content
        const same = content.places[content.focused]?.id === focusedID && content.stop === stop
        if (fresh || same || !awaiting) adopt()
        sync()
    }

    function adopt() {
        awaiting = false
        echo.stop()
        if (!content) return
        focusedID = content.places[content.focused]?.id || ""
        stop = content.stop || "places"
    }

    // The owner of the choice answers every movement. Until then the
    // newest one counts, also when an older answer arrives first.
    Timer {
        id: echo
        interval: 450
        onTriggered: choice.adopt()
    }

    function focusPlace(id) {
        const place = places.find(place => place.id === id)
        if (!open || !place || !place.enabled || (focusedID === id && stop === "places")) return
        focusedID = id
        stop = "places"
        awaiting = true
        echo.restart()
        action("install-focus", id)
        action("hub-sound", "movement")
    }

    function moveBy(step) {
        const usable = places.filter(place => place.enabled)
        const index = usable.findIndex(place => place.id === focusedID)
        if (index >= 0) focusPlace(usable[Math.max(0, Math.min(usable.length - 1, index + step))].id)
    }

    function stand(next, silent) {
        if (!open || next === stop || (next !== "back" && focused < 0)) return
        stop = next
        awaiting = true
        echo.restart()
        action("install-stop", next)
        if (!silent) action("hub-sound", "movement")
    }

    function here() { if (pickable) action("install-here", "") }
    function close(silent) {
        if (!open) return
        if (!silent) action("hub-sound", "back")
        action("install-close", "")
    }

    // False for what still belongs to the surface below. The sound of
    // Escape has already been asked for.
    function handleKey(event, step, tabKey, activateKey, back) {
        if (!open) return false
        if (back) {
            if (!event.isAutoRepeat) close(true)
        } else if (activateKey) {
            if (event.isAutoRepeat) return true
            if (stop === "back") close()
            else here()
        } else if (tabKey) {
            const order = focused < 0 ? ["back"] : ["places", "here", "back"]
            stand(order[(order.indexOf(stop) + step + order.length) % order.length])
        } else switch (event.key) {
        case Qt.Key_Left:
        case Qt.Key_Right:
            if (stop === "places") moveBy(step)
            else stand((step > 0) === !page ? "back" : "here")
            break
        case Qt.Key_Down:
            if (stop === "places") stand(focused < 0 ? "back" : "here")
            break
        case Qt.Key_Up: stand("places"); break
        case Qt.Key_Home: moveBy(-places.length); break
        case Qt.Key_End: moveBy(places.length); break
        case Qt.Key_PageUp:
        case Qt.Key_PageDown:
            // On the shelf these walk the header, which ends the choice.
            if (!page) return false
            moveBy(event.key === Qt.Key_PageUp ? -1 : 1)
            break
        default: return false
        }
        return true
    }

    function placeX(index) { return start + index * (cardWidth + gap) - offset }
    function placeAt(x, y) {
        if (!open || y < topY || y > ground || x > strip.width) return null
        return places.find((place, index) => place.enabled && x >= placeX(index) && x <= placeX(index) + cardWidth) || null
    }

    // Entrance: 220 ms in all, one place after the other. The way out is
    // the same backwards, from wherever the way in has got to.
    component Phase: Item {
        id: phase
        property bool shown: false
        property int order: 0
        property real value: 0
        signal withdrawn
        readonly property real wait: Math.min(Math.max(order, 0), 4) * 18
        onShownChanged: turn()
        Component.onCompleted: turn()
        function turn() {
            glide.stop()
            if (shown && choice.still >= 0) {
                const t = Math.max(0, Math.min(1, (choice.still * 220 - wait) / 148))
                value = 1 - (1 - t) * (1 - t)
                return
            }
            if (choice.reduceMotion || value === (shown ? 1 : 0)) {
                value = shown ? 1 : 0
                if (!shown) withdrawn()
                return
            }
            hold.duration = shown ? wait : 72 - wait
            travel.to = shown ? 1 : 0
            travel.easing.type = shown ? Easing.OutQuad : Easing.InQuad
            glide.start()
        }
        SequentialAnimation {
            id: glide
            PauseAnimation { id: hold }
            NumberAnimation { id: travel; target: phase; property: "value"; duration: 148 }
            onFinished: if (!phase.shown) phase.withdrawn()
        }
    }
    Phase { id: words; shown: choice.open }

    component Words: Text {
        color: "white"
        textFormat: Text.PlainText
        elide: Text.ElideRight
        verticalAlignment: Text.AlignVCenter
        // Core Text sets the same line one point higher.
        bottomPadding: 2
        renderType: Text.NativeRendering
        maximumLineCount: 1
    }

    Words {
        id: heading
        objectName: "readyInstallHeading"
        x: choice.start
        y: choice.topY - Math.round(35 * choice.unit) + (1 - words.value) * choice.rise
        width: Math.min(Math.max(0, choice.end - choice.start), Math.ceil(implicitWidth) + 4)
        height: Math.round(26 * choice.unit)
        opacity: words.value
        text: (choice.content || choice.last).heading || ""
        font.pixelSize: Math.round(20 * choice.unit)
        font.weight: Font.DemiBold
    }
    Words {
        id: size
        objectName: "readyInstallSize"
        x: heading.x + heading.width + Math.round(14 * choice.unit)
        anchors.baseline: heading.baseline
        width: Math.max(0, choice.end - x)
        opacity: words.value
        text: (choice.content || choice.last).size || ""
        color: "#d1d1d1"
        font.pixelSize: Math.max(13, Math.round(15 * choice.unit))
        font.weight: Font.Medium
    }

    ListModel { id: rows }
    function sync() {
        const present = new Set(content ? content.places.map(place => place.id) : [])
        for (let i = rows.count - 1; i >= 0; --i) {
            const card = cards.itemAt(i)
            if (!present.has(rows.get(i).key) && (!card || card.gone)) rows.remove(i)
            else present.delete(rows.get(i).key)
        }
        if (content) for (const place of content.places) if (present.has(place.id)) rows.append({key: place.id})
    }

    Item {
        id: strip
        y: choice.topY - choice.bleed
        width: choice.fades ? choice.end + choice.bleed : choice.edge
        height: choice.cardHeight + 2 * choice.bleed
        clip: true
        layer.enabled: choice.visible && choice.fades && choice.overflows
        layer.effect: MultiEffect { maskEnabled: true; maskSource: fade; maskThresholdMin: 0.5; maskSpreadAtMin: 1; autoPaddingEnabled: false }

        Repeater {
            id: cards
            model: rows
            delegate: Item {
                id: card
                required property string key
                readonly property int found: choice.places.findIndex(place => place.id === key)
                readonly property bool present: choice.open && found >= 0
                // A place that leaves keeps what it said and where it was.
                property int ordinal: 0
                property var record: ({})
                readonly property bool gone: !present && arrival.value === 0
                readonly property bool usable: !!record.enabled
                readonly property bool current: found >= 0 && found === choice.focused
                readonly property bool hovered: hit.containsMouse && usable
                function read() {
                    if (found < 0) return
                    ordinal = found
                    record = choice.places[found]
                }
                onFoundChanged: read()
                Component.onCompleted: read()
                Connections {
                    target: choice
                    function onPlacesChanged() { card.read() }
                }
                Phase { id: arrival; order: card.ordinal; shown: card.present; onWithdrawn: Qt.callLater(choice.sync) }

                objectName: "readyInstallPlace-" + key
                x: choice.placeX(ordinal)
                y: choice.bleed + (1 - arrival.value) * choice.rise
                z: found < 0 ? -1 : current ? 1 : 0
                width: choice.cardWidth
                height: choice.cardHeight
                opacity: arrival.value
                Behavior on x {
                    enabled: !choice.reduceMotion && choice.still < 0 && arrival.value === 1
                    NumberAnimation { duration: 185; easing.type: Easing.OutCubic }
                }
                Accessible.role: Accessible.Button
                Accessible.name: [record.title, record.subtitle, record.mark, record.note].filter(text => !!text).join(", ")
                Accessible.focused: current && choice.stop === "places"
                Accessible.onPressAction: choice.action("install-place", key)

                readonly property real unit: choice.unit
                readonly property real pad: Math.round(16 * unit)
                readonly property real side: Math.round(20 * unit)
                readonly property real textX: pad + side + Math.round(9 * unit)

                Rectangle {
                    anchors.fill: parent
                    radius: Math.round(16 * card.unit)
                    color: card.current || card.hovered ? "#db2b2b2b" : "#db171717"
                    border.width: 1
                    border.color: card.usable ? "#29ffffff" : "#17ffffff"
                }
                Rectangle {
                    objectName: "readyInstallRing"
                    anchors.fill: parent
                    anchors.margins: -4
                    radius: Math.round(16 * card.unit) + 4
                    color: "transparent"
                    border.width: 2
                    border.color: card.current ? "#f5ffffff" : card.hovered ? "#80ffffff" : "transparent"
                }
                Item {
                    anchors.fill: parent
                    opacity: card.usable ? 1 : 0.5
                    Image {
                        x: card.pad; y: Math.round(15 * card.unit)
                        width: card.side; height: card.side
                        source: choice.icons["install-" + card.record.symbol] || ""
                        fillMode: Image.PreserveAspectFit
                        mipmap: true
                    }
                    TextMetrics {
                        id: measure
                        font.pixelSize: 17 * card.unit
                        font.weight: Font.DemiBold
                        text: title.text
                    }
                    Words {
                        id: title
                        objectName: "readyInstallTitle"
                        x: card.textX; y: Math.round(14 * card.unit)
                        width: (pill.visible ? pill.x - Math.round(8 * card.unit) : card.width - card.pad) - x
                        height: 22 * card.unit
                        text: card.record.title || ""
                        elide: Text.ElideMiddle
                        // A long name shrinks by a fifth before it loses its end.
                        font.pixelSize: measure.advanceWidth <= width ? 17 * card.unit
                            : Math.max(13.6 * card.unit, 17 * card.unit * width / Math.max(1, measure.advanceWidth) - 0.2)
                        font.weight: Font.DemiBold
                    }
                    Words {
                        x: card.textX; y: Math.round(38 * card.unit)
                        width: card.width - card.pad - x
                        height: 18 * card.unit
                        text: card.record.subtitle || ""
                        elide: Text.ElideMiddle
                        color: "#c7c7c7"
                        font.pixelSize: Math.max(11, 13 * card.unit)
                    }
                    Rectangle {
                        id: pill
                        visible: !!card.record.mark
                        x: card.width - card.pad - width; y: Math.round(16 * card.unit)
                        width: Math.ceil(mark.implicitWidth) + Math.round(14 * card.unit)
                        height: Math.round(19 * card.unit)
                        radius: height / 2
                        color: "#2effffff"
                        Words {
                            id: mark
                            anchors.centerIn: parent
                            text: card.record.mark || ""
                            font.pixelSize: Math.max(10, 11 * card.unit)
                            font.weight: Font.DemiBold
                        }
                    }
                    Rectangle {
                        id: track
                        objectName: "readyInstallBar"
                        visible: card.record.used !== undefined && card.record.used !== null
                        x: card.pad; y: card.height - Math.round(43 * card.unit)
                        width: card.width - 2 * card.pad
                        height: Math.max(3, Math.round(4 * card.unit))
                        radius: height / 2
                        color: "#33ffffff"
                        Rectangle {
                            width: Math.max(parent.height, parent.width * (card.record.used || 0))
                            height: parent.height
                            radius: parent.radius
                            color: "#e0ffffff"
                        }
                    }
                }
                // The reason stays readable on a place that cannot be chosen.
                Words {
                    objectName: "readyInstallNote"
                    x: card.pad; y: card.height - Math.round(32 * card.unit)
                    width: card.width - 2 * card.pad
                    height: 18 * card.unit
                    text: card.record.note || ""
                    color: card.usable ? "#ebebeb" : "#d1d1d1"
                    font.pixelSize: Math.max(11, 13 * card.unit)
                }
                MouseArea {
                    id: hit
                    anchors.fill: parent
                    enabled: card.present && card.usable && choice.canInteract
                    hoverEnabled: true
                    onClicked: choice.action("install-place", card.key)
                }
            }
        }

        WheelHandler {
            target: null
            enabled: choice.open && choice.canInteract
            onWheel: event => {
                // A page scrolls vertically, the places only sideways.
                const delta = event.angleDelta.x || event.pixelDelta.x || (choice.page ? 0 : event.angleDelta.y || event.pixelDelta.y)
                if (delta) choice.moveBy(delta > 0 ? -1 : 1)
                else event.accepted = false
            }
        }
    }

    Rectangle {
        id: fade
        width: strip.width; height: strip.height
        visible: false
        layer.enabled: strip.layer.enabled
        gradient: Gradient {
            orientation: Gradient.Horizontal
            GradientStop { position: 0; color: "white" }
            GradientStop { position: 1 - 44 / Math.max(44, fade.width); color: "white" }
            GradientStop { position: 1; color: "transparent" }
        }
    }
}

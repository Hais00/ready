// SPDX-License-Identifier: GPL-3.0-only
pragma ComponentBehavior: Bound
import QtQuick

// The covers of one row at a time. In Browse the row of the next letter snaps
// into its place from below while the previous one leaves upwards, and the
// other way round going back (LibraryRows.swift). A slot is a place in the
// whole catalogue, so that a cover stays alive when Ready sends another part.
Item {
    id: shelf
    // Tiles with a required `slot`. Their parent has the row's `anchor`, the
    // slot at the margin.
    required property Component delegate
    // Rows of Browse: letter, first slot and count. Home has none.
    property var rows: []
    property string catalogue: ""
    property int slot: 0
    property int ahead: 0
    // One slot: its item or nothing, and the address of its cover.
    required property var record
    required property var cover
    property size coverSize
    property bool active: true
    property bool animate: false
    property real travel: 54

    readonly property int rowIndex: rows.findIndex(row => slot >= row.first && slot < row.first + row.count)
    readonly property string letter: rows[rowIndex]?.letter || ""
    readonly property int from: Math.max(rows[rowIndex]?.first || 0, slot - 2)
    readonly property int end: rowIndex < 0 ? slot + ahead : Math.min(rows[rowIndex].first + rows[rowIndex].count, slot + ahead)
    property Item resting: first
    property string shownCatalogue: ""
    property int shownSlot: 0

    // Several properties change with one new model. Look at them together.
    onSlotChanged: Qt.callLater(sync)
    onFromChanged: Qt.callLater(sync)
    onEndChanged: Qt.callLater(sync)
    onLetterChanged: Qt.callLater(sync)
    onCatalogueChanged: Qt.callLater(sync)
    onRecordChanged: Qt.callLater(sync)
    onActiveChanged: Qt.callLater(sync)
    Component.onCompleted: Qt.callLater(sync)

    function fill(list, slots) {
        const wanted = new Set(slots)
        for (let i = list.count - 1; i >= 0; --i) {
            const place = list.get(i).slot
            if (!wanted.delete(place)) list.remove(i)
        }
        for (const place of slots) if (wanted.has(place)) list.append({slot: place})
    }

    function span(first, end) {
        const slots = []
        for (let place = first; place < end; ++place) if (record(place)) slots.push(place)
        return slots
    }

    function sync() {
        const strips = [first, second, third]
        if (!active || !animate || catalogue !== shownCatalogue) {
            for (const strip of strips) if (strip !== resting) strip.clear()
            resting.settle(letter)
        } else if (letter !== resting.letter) {
            const old = resting
            const side = slot > shownSlot ? 1 : -1
            // A quick step back finds the row still on its way out.
            let next = strips.find(strip => strip !== old && strip.letter === letter && strip.moving)
            if (!next) {
                const others = strips.filter(strip => strip !== old)
                next = others.find(strip => !strip.moving) || (others[0].opacity < others[1].opacity ? others[0] : others[1])
                next.clear()
                next.letter = letter
                next.y = side * travel
            }
            old.anchorLeft = shownSlot
            resting = next
            old.move(-side * travel, 0)
            next.move(0, 1)
        }
        resting.fill(active ? span(from, end) : [])
        shownCatalogue = catalogue
        shownSlot = slot
        // After the covers of this row, those that one step can show.
        const row = active ? rows[rowIndex] : null
        const before = row ? rows[rowIndex - 1] : null, after = row ? rows[rowIndex + 1] : null, room = ahead - 2
        const next = after ? span(after.first, after.first + Math.min(room, after.count)) : []
        const start = before ? span(before.first, before.first + Math.min(room, before.count)) : []
        const last = before ? span(Math.max(before.first, row.first - 3), row.first) : []
        fill(near, Array.from(new Set(next.concat(start, last))))
    }

    component Strip: Item {
        id: strip
        property string letter: ""
        property int anchorLeft: 0
        readonly property bool rests: shelf.resting === strip
        readonly property int anchor: rests ? shelf.slot : anchorLeft
        readonly property bool moving: turn.running
        width: shelf.width
        height: shelf.height
        z: rests ? 1 : 0
        opacity: 0
        enabled: rests

        function fill(slots) { shelf.fill(tiles, slots) }
        function clear() {
            turn.stop()
            opacity = 0
            letter = ""
            tiles.clear()
        }
        function settle(name) {
            turn.stop()
            letter = name
            y = 0
            opacity = 1
        }
        // From where it is, also in the middle of another movement.
        function move(top, level) {
            turn.stop()
            slide.to = top
            fade.to = level
            turn.start()
        }

        ListModel { id: tiles }
        Repeater {
            model: tiles
            delegate: shelf.delegate
        }
        ParallelAnimation {
            id: turn
            onFinished: if (!strip.rests) strip.clear()
            NumberAnimation {
                id: slide
                target: strip; property: "y"
                duration: 200
                easing.type: Easing.BezierSpline
                easing.bezierCurve: [0.16, 0.84, 0.3, 1, 1, 1]
            }
            NumberAnimation {
                id: fade
                target: strip; property: "opacity"
                duration: 120
                easing.type: Easing.BezierSpline
                easing.bezierCurve: [0, 0, 0.58, 1, 1, 1]
            }
        }
    }
    Strip { id: first }
    Strip { id: second }
    Strip { id: third }

    // The same address and size as in a tile: it finds the decoded picture.
    ListModel { id: near }
    Repeater {
        model: near
        Image {
            required property int slot
            objectName: "readyShelfAhead-" + slot
            visible: false
            source: shelf.cover(slot)
            sourceSize: shelf.coverSize
            fillMode: Image.PreserveAspectCrop
            asynchronous: true
        }
    }
}

// SPDX-License-Identifier: GPL-3.0-only
pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Shapes
import "ReadyStrings.js" as Tr

Item {
    id: page
    property var fields: ({})
    property bool social: false
    property bool navigating: false
    property bool reduceMotion: false
    property bool listsEnabled: true
    property point pointerInScene: Qt.point(-1,-1)
    property bool underlinedTabs: false
    property var performance: ({})
    property var controller: ({})
    property var controllerMaps: ({})
    property int revealed: -1
    property int selected: -1
    // Coordinates in this document, including the offset of a fixed header.
    property real viewportTop: 0
    property real viewportBottom: height
    property int menuID: -1
    property int menuSelected: -1
    property string menuVersion: ""
    property string pickerFocus: ""
    signal input(string payload)
    // A key for a text field, before the field has it.
    signal editorKey(var event, var field)
    signal reveal(real top, real bottom)

    // The surfaces of ReadyControlStyle.swift.
    readonly property color note: "#d6ffffff"
    readonly property color surface: "#665c5c5c"
    readonly property color raised: "#80808080"
    readonly property color outline: "#33ffffff"
    readonly property color track: "#38ffffff"
    readonly property color bright: "#e8ffffff"
    readonly property color focusRing: "#f2ffffff"

    readonly property real ratio: fields.width > 0 ? Math.min(width / fields.width, 2) : 1
    readonly property var elements: fields.elements || []
    readonly property var targets: elements.filter(node => node.enabled && ["button", "card", "checkbox", "toggle", "menu", "input", "password", "slider", "segments", "list", "performancePicker"].includes(node.role)
        && (node.role !== "list" || node.rows.some(row => row.kind !== "header")))
    readonly property var verticalRows: targets.filter(node => node.verticalRow)
    readonly property var menuTarget: menuID < 0 ? null : targets.find(node => node.id === menuID && node.role === "menu") || null
    implicitHeight: Math.max(0, fields.height || 0) * ratio

    property string renameEditorKey: ""

    onFieldsChanged: Qt.callLater(reconcileFields)

    function reconcileFields() {
        if (!enabled) return
        if (menuID >= 0 && (menuVersion !== fields.version || !menuTarget)) closeFloatingMenu()
        if (pickerFocus) {
            const fallback = pickerFocus.replace(/\.(up|down)$/, "")
                .replace(/^performance\.picker\.group\./, "performance.picker.menu.")
                .replace(/^performance\.picker\.option\.([^.]+)\.\d+$/, "performance.picker.menu.$1")
            const picker = targets.find(node => node.focusKey === pickerFocus)
                || targets.find(node => node.focusKey === fallback)
                || targets.find(node => node.context === "performanceMenuOpen")
            const moved = picker && selected !== picker.id
            selected = picker ? picker.id : -1
            pickerFocus = picker?.focusKey || ""
            if (moved) reveal(picker.y * ratio, (picker.y + picker.height) * ratio)
        }
        if (!targets.some(node => node.id === selected)) selected = -1
        const name = targets.find(node => node.context === "gpuProfileName")
        const renameKey = name?.focusKey || ""
        if (renameKey !== renameEditorKey) {
            renameEditorKey = renameKey
            if (name) {
                selected = name.id
                reveal(name.y * ratio, (name.y + name.height) * ratio)
                const item = projected.itemAt(elements.findIndex(control => control.id === name.id))
                if (item) item.focusEditor(true)
                return
            }
            const rename = targets.find(node => node.focusKey === "gpu.profile.rename")
            if (rename) {
                selected = rename.id
                page.forceActiveFocus()
            }
        }
        const part = fields.reveal
        if ((part?.version ?? -1) === revealed) return
        revealed = part?.version ?? -1
        if (!part) return
        if (part.select !== undefined) selected = part.select
        page.reveal(part.y * ratio, (part.y + part.height) * ratio)
    }

    onSelectedChanged: pickerFocus = targets?.find(node => node.id === selected)?.focusKey || ""

    function submit(node, value, text, activate, scroll) {
        if (!node.enabled || !fields.version) return
        input(JSON.stringify({version: fields.version, id: node.id, value: value || 0,
            text: text, activate: !!activate, context: node.context || "", scroll: scroll}))
    }

    function utf8Prefix(text, limit) {
        let bytes = 0
        let end = 0
        while (end < text.length) {
            const point = text.codePointAt(end)
            const width = point < 0x80 ? 1 : point < 0x800 ? 2 : point < 0x10000 ? 3 : 4
            if (bytes + width > limit) break
            bytes += width
            end += width === 4 ? 2 : 1
        }
        return text.slice(0, end)
    }

    function submitEditor(node, text, activate) {
        const value = node.maxUTF8Bytes ? utf8Prefix(text, node.maxUTF8Bytes) : text
        submit(node, 0, value, activate)
        return value
    }

    function cursorAt(source, x, y) {
        const point = mapFromItem(source, x, y)
        if (menuTarget && point.x >= menu.x && point.x < menu.x + menu.width
            && point.y >= menu.y && point.y < menu.y + menu.height) return "hand"
        const px = point.x / ratio, py = point.y / ratio
        const node = targets.find(control =>
            px >= control.x && px < control.x + control.width
            && py >= control.y && py < control.y + control.height)
        if (!node) return "arrow"
        return node.role === "input" || node.role === "password" ? "textCursor" : "hand"
    }

    function adjustSlider(step) {
        const node = targets.find(control => control.id === selected)
        if (menuTarget || !node || node.role !== "slider") return false
        const value = node.value + step * (node.step || (node.maximum - node.minimum) / 20)
        submit(node, Math.min(node.maximum, Math.max(node.minimum, value)))
        return true
    }

    // Left leaves the page for the dock when nothing on the page lies to the left of
    // the selected control, and that control does not use left itself.
    function atLeftEdge() {
        if (menuTarget) return false
        const node = targets.find(control => control.id === selected)
        if (!node) return true
        if (["slider", "segments", "list", "performancePicker", "input", "password"].includes(node.role)) return false
        return !targets.some(other => other.id !== node.id && other.x + other.width <= node.x
            && other.y < node.y + node.height && other.y + other.height > node.y)
    }

    function settingsCanLeaveDetail() {
        if (menuTarget) return false
        const node = targets.find(control => control.id === selected)
        return !node || !["slider", "segments", "input", "password"].includes(node.role)
    }

    // The session has an independently scrolling list and a short column
    // of controls. Horizontal movement must be able to leave the list.
    function moveSession(key) {
        if (menuTarget) return false
        const close = targets.find(node => node.context === "game.session.close")
        if (!close) return false
        const list = targets.find(node => node.role === "list")
        const profile = targets.find(node => node.context === "game.session.controller.profile")
        const edit = targets.find(node => node.context === "game.session.controller.edit")
        const details = targets.find(node => node.context === "game.session.sensors.details")
        const side = profile || details
        const current = targets.find(node => node.id === selected) || close
        let next
        if (current === close && key === Qt.Key_Down) next = list || side
        else if ((current === close || current === list) && key === Qt.Key_Right) next = side
        else if (current === list && (key === Qt.Key_Left || (key === Qt.Key_Up && current.value <= 0))) next = close
        else if (current === side && key === Qt.Key_Up) next = close
        else if (current === profile && key === Qt.Key_Down) next = edit || details
        else if (current === edit && key === Qt.Key_Up) next = profile
        else if (current === edit && key === Qt.Key_Down) next = details
        else if (current === details && key === Qt.Key_Up) next = edit || profile || close
        else if (current !== close && key === Qt.Key_Left) next = list || close
        if (!next) return false
        selected = next.id
        reveal(next.y * ratio, (next.y + Math.min(next.height, 100)) * ratio)
        return true
    }

    function move(step, insideList) {
        if (menuTarget) {
            moveMenu(step)
            return
        }
        if (!targets.length) return
        const base = targets.findIndex(node => node.id === selected)
        if (base >= 0 && insideList && targets[base].role === "list") {
            const list = targets[base]
            const first = list.value < 0 && step < 0 ? list.rows.length - 1 : list.value + step
            for (let index = first; index >= 0 && index < list.rows.length; index += step) {
                if (list.rows[index].kind !== "header") {
                    submit(list, index)
                    return
                }
            }
            return
        }
        const next = base < 0 ? (step > 0 ? 0 : targets.length - 1) : (base + targets.length + step) % targets.length
        const node = targets[next]
        selected = node.id
        reveal(node.y * ratio, (node.y + node.height) * ratio)
    }

    function moveMenu(step) {
        const options = menuTarget.options
        const start = menuSelected >= 0 ? menuSelected : (step > 0 ? -1 : 0)
        for (let offset = 1; offset <= options.length; ++offset) {
            const index = (start + options.length + offset * step) % options.length
            if (options[index].enabled) {
                menuSelected = index
                menu.positionViewAtIndex(index, ListView.Contain)
                return
            }
        }
    }

    function closeFloatingMenu() {
        if (menuID < 0) return false
        menuID = -1
        menuSelected = -1
        return true
    }

    function cancelMenu() {
        if (closeFloatingMenu()) return true
        const renameCancel = targets.find(node => node.context === "gpuProfileRenameCancel")
        if (renameCancel) {
            submit(renameCancel, 0)
            return true
        }
        const expanded = targets.find(node => node.context === "performanceMenuOpen")
            || targets.find(node => node.context === "game.session.details.back")
        if (!expanded) return false
        selected = expanded.id
        submit(expanded, 0)
        reveal(expanded.y * ratio, (expanded.y + expanded.height) * ratio)
        return true
    }

    function chooseMenu(index) {
        if (!menuTarget || menuVersion !== fields.version || !menuTarget.options[index]?.enabled) return
        submit(menuTarget, index)
        closeFloatingMenu()
    }

    function activate() {
        if (menuTarget) {
            chooseMenu(menuSelected)
            return
        }
        const node = targets.find(node => node.id === selected)
        if (!node) {
            move(1)
            return
        }
        if (node.role === "menu") {
            if (!node.options.some(option => option.enabled)) return
            menuVersion = fields.version
            menuID = node.id
            menuSelected = node.value >= 0 && node.options[node.value]?.enabled ? node.value : -1
            if (menuSelected < 0) moveMenu(1)
            else menu.positionViewAtIndex(menuSelected, ListView.Contain)
        }
        else if (node.role === "input" || node.role === "password") {
            const item = projected.itemAt(elements.findIndex(control => control.id === node.id))
            if (item) item.focusEditor()
        } else if (node.role === "segments") {
            if (node.options.length) {
                let next = (Math.max(-1, node.value) + 1) % node.options.length
                for (let n = 0; n < node.options.length; n++, next = (next + 1) % node.options.length) {
                    if (node.options[next].enabled) {
                        submit(node, next)
                        break
                    }
                }
            }
        } else if (node.role === "list") {
            if (node.value >= 0) submit(node, node.value, undefined, true)
        } else if (node.role === "slider") {
            submit(node, Math.min(node.maximum, node.value + (node.step || (node.maximum - node.minimum) * 0.1)))
        } else submit(node, 0)
    }

    // Another number of elements would build the whole page again. Choosing a
    // contact adds a conversation: the contacts beside it stay, with their
    // place in the list, and only what is new is built.
    property var shown: []
    // What an element shows between its removal and its end.
    readonly property var nothing: ({id: -1, role: "", title: "", x: 0, y: 0, width: 0, height: 0, enabled: false, fontSize: 1, value: 0,
        color: "transparent", fill: "#00000000", stroke: "transparent", options: [], rows: []})
    ListModel { id: slots }
    onElementsChanged: fitElements()
    Component.onCompleted: fitElements()
    function fitElements() {
        const next = elements, old = shown
        if (next === old) return
        const same = index => social && old[index].role === next[index].role && (old[index].context || "") === (next[index].context || "")
        let kept = Math.min(old.length, next.length)
        if (old.length !== next.length) for (let i = 0; i < kept; i++) if (!same(i)) kept = i
        if (slots.count > kept) slots.remove(kept, slots.count - kept)
        shown = next
        while (slots.count < next.length) slots.append({slot: slots.count})
    }

    Repeater {
        id: projected
        model: slots
        Item {
            id: element
            required property int index
            readonly property var node: page.shown[index] ?? page.nothing
            readonly property bool socialTab: page.social && (node.context || "").startsWith("social.nav.")
            readonly property bool underlined: page.underlinedTabs && socialTab
            readonly property bool editable: node.role === "input" || node.role === "password"
            readonly property bool actionable: ["button", "checkbox", "toggle", "menu", "performancePicker"].includes(node.role)
            readonly property bool picked: actionable && node.enabled && !node.verticalRow && !socialTab
                && (page.selected === node.id || (controlHit.containsMouse && !page.navigating))
            readonly property bool ringed: page.selected === node.id && !node.verticalRow && !socialTab && node.role !== "slider"
            readonly property color ground: {
                if (node.role === "progress") return page.track
                if (node.role === "toggle") return node.fill !== "#00000000" ? node.fill : node.value ? page.bright : page.track
                if (editable || node.role === "menu") {
                    if (picked) return page.raised
                    return node.fill !== "#00000000" ? node.fill : page.surface
                }
                if (picked && (node.pickedFill || node.role === "performancePicker")) return node.pickedFill || page.raised
                return node.fill || "transparent"
            }
            // White on white: its ring stands off the pill.
            readonly property bool filled: ground.a > 0.75 && ground.hslLightness > 0.3 && node.role !== "toggle"
            readonly property int textAlignment: node.alignment === "right" ? Text.AlignRight
                : node.alignment === "center" ? Text.AlignHCenter : Text.AlignLeft
            function focusEditor(selectAll) {
                const editor = editorLoader.item as TextInput
                if (!editor) return
                editor.forceActiveFocus()
                if (selectAll) editor.selectAll()
            }
            x: node.x * page.ratio
            y: node.y * page.ratio
            width: node.width * page.ratio
            height: node.height * page.ratio
            opacity: node.enabled ? 1 : 0.45

            Loader {
                anchors.fill: parent
                active: node.role === "performance" && !!page.performance.widget
                sourceComponent: ReadyPerformanceWidget {
                    dataModel: page.performance.widget || ({})
                    ratio: page.ratio
                }
            }

            Loader {
                anchors.fill: parent
                active: node.role === "controller"
                sourceComponent: ReadyControllerWidget {
                    dataModel: node.controller || ({})
                    live: page.controller
                    ratio: page.ratio
                }
            }
            Loader {
                anchors.fill: parent
                active: node.role === "controllerMaps"
                sourceComponent: ReadyControllerMaps {
                    dataModel: node.controller || ({})
                    live: page.controllerMaps
                    ratio: page.ratio
                }
            }

            Text {
                anchors.centerIn: parent
                z: 1
                width: Math.max(0, parent.width - 22 * page.ratio)
                visible: node.role === "performancePreview" && !node.preview
                text: Tr.t("Nessun sensore selezionato")
                color: page.note
                font.pixelSize: 13 * page.ratio
                horizontalAlignment: Text.AlignHCenter
                elide: Text.ElideRight
            }

            Rectangle {
                id: box
                objectName: "projectedGround"
                anchors.fill: parent
                anchors.margins: node.compact && (node.role === "menu" || element.editable) ? 3 * page.ratio : 0
                readonly property bool standsOff: element.ringed && element.filled
                visible: node.role !== "label" && node.role !== "slider" && (node.role !== "checkbox" || page.selected === node.id)
                color: element.underlined || standsOff ? "transparent"
                    : element.socialTab ? (controlHit.containsMouse || page.selected === element.node.id
                      ? "#1affffff" : "transparent")
                    : element.ground
                radius: node.role === "toggle" || node.role === "progress" ? height / 2
                    : element.actionable && !node.radius || node.compact || element.editable && !node.radius ? 10 * page.ratio
                    : Math.min(height / 2, node.radius * page.ratio)
                border.width: element.underlined || element.node.role === "list" || node.role === "toggle" && element.ringed ? 0
                    : element.ringed ? 2 : element.socialTab && page.selected === element.node.id ? 1
                    : (node.borderWidth || (element.editable || node.role === "menu" ? 1 : 0)) * page.ratio
                border.color: element.ringed || element.socialTab && page.selected === element.node.id ? page.focusRing
                    : (element.editable || node.role === "menu") && node.stroke === "#00000000" ? page.outline : node.stroke

                Rectangle {
                    visible: box.standsOff
                    anchors.fill: parent
                    anchors.margins: 3.5
                    radius: Math.max(0, parent.radius - 3.5)
                    color: element.ground
                }
                Rectangle {
                    visible: node.role === "toggle" && element.ringed
                    anchors.fill: parent
                    anchors.margins: -3
                    radius: height / 2
                    color: "transparent"
                    border.width: 2
                    border.color: page.focusRing
                }
                Rectangle {
                    objectName: "projectedThumb"
                    visible: node.role === "toggle"
                    width: Math.max(0, parent.height - 6)
                    height: width
                    radius: width / 2
                    color: node.value ? "#121212" : "#ffffff"
                    x: node.value ? parent.width - width - 3 : 3
                    anchors.verticalCenter: parent.verticalCenter
                }
                Rectangle {
                    visible: node.role === "progress"
                    height: parent.height
                    width: parent.width * Math.min(1, Math.max(0, node.value))
                    color: page.bright
                    radius: height / 2
                }
            }
            // A row of a list has only a line below, like the list of Settings.
            Rectangle {
                visible: !!node.verticalRow
                width: parent.width
                height: 1
                anchors.bottom: parent.bottom
                color: "#21ffffff"
            }

            Loader {
                anchors.fill: parent
                active: node.role === "performancePreview" && !!node.preview
                sourceComponent: Item {
                    id: previewContent
                    readonly property var preview: element.node.preview || ({})
                    readonly property real margin: (preview.margin || 14) * page.ratio
                    readonly property real zoom: Math.min(page.ratio,
                        Math.max(0, width - 2 * margin) / Math.max(1, preview.width || 0),
                        Math.max(0, height - 2 * margin) / Math.max(1, preview.height || 0))
                    Rectangle {
                        id: previewPanel
                        width: parent.zoom * (parent.preview.width || 0)
                        height: parent.zoom * (parent.preview.height || 0)
                        x: parent.preview.left ? parent.margin : parent.width - width - parent.margin
                        y: parent.preview.top ? parent.margin : parent.height - height - parent.margin
                        color: Qt.rgba(0, 0, 0, parent.preview.opacity ?? 0)
                        radius: 6 * parent.zoom
                        readonly property var labels: parent.preview.labels || []
                        Repeater {
                            model: previewPanel.labels.length
                            ReadyPerformanceLabel {
                                required property int index
                                label: previewPanel.labels[index]
                                ratio: previewContent.zoom
                                elide: Text.ElideNone
                            }
                        }
                        ReadyPerformanceGraph {
                            dataModel: previewContent.preview.graph || ({})
                            ratio: previewContent.zoom
                        }
                    }
                }
            }

            Rectangle {
                visible: node.role === "checkbox"
                x: page.ratio
                anchors.verticalCenter: parent.verticalCenter
                width: 12 * page.ratio
                height: width
                radius: 3 * page.ratio
                color: node.value ? page.bright : page.surface
                border.color: page.outline
                border.width: node.value ? 0 : page.ratio
                Text {
                    anchors.centerIn: parent
                    visible: !!node.value
                    text: "✓"
                    font.pixelSize: 11 * page.ratio
                    font.weight: Font.Bold
                    color: "#121212"
                }
            }

            Loader {
                anchors.fill: parent
                active: element.node.role === "socialAvatar"
                sourceComponent: ReadySocialAvatar {
                    initial: element.node.title || "?"
                    source: element.node.source || ""
                    presence: element.node.color || "transparent"
                    ratio: page.ratio
                }
            }

            Image {
                anchors.fill: parent
                visible: node.role === "image" && !!node.source
                source: node.source || ""
                fillMode: Image.PreserveAspectFit
                asynchronous: true
            }

            Text {
                // A button without a surface is a line of text, from its left end.
                readonly property bool line: node.role === "button" && node.alignment === "left"
                readonly property real edge: node.role === "button" ? Math.min(8 * page.ratio, parent.width * 0.1) : 8 * page.ratio
                anchors.fill: parent
                anchors.leftMargin: node.role === "checkbox" ? 17 * page.ratio : line ? 0
                    : node.role === "performancePicker" ? 11 * page.ratio
                    : node.role === "menu" && node.alignment !== "center" ? 12 * page.ratio : element.actionable ? edge : 0
                anchors.rightMargin: node.role === "menu" && node.alignment !== "center" ? 28 * page.ratio
                    : node.role === "performancePicker" ? (pickerAccessory.visible ? pickerAccessory.implicitWidth + 21 * page.ratio
                        : 11 * page.ratio)
                    : element.actionable ? edge : 0
                // The title of a field is only its spoken name.
                visible: element.node.title !== "" && element.node.role !== "socialAvatar" && !element.editable
                text: node.role === "menu" && node.alignment === "center" ? node.title + " ▾"
                    : node.context === "controllerProgress" ? page.controllerMaps.progress || node.title : node.title
                color: element.socialTab && !element.underlined && controlHit.containsMouse ? "white"
                    : element.picked && node.pickedFill && !element.filled ? "white" : element.node.color
                wrapMode: node.wraps ? Text.Wrap : Text.NoWrap
                elide: node.wraps ? Text.ElideNone : Text.ElideRight
                clip: !!node.wraps
                verticalAlignment: element.actionable || (node.context === "performanceLabel" && !node.wraps)
                    ? Text.AlignVCenter : Text.AlignTop
                horizontalAlignment: node.role === "button" && !line && node.alignment !== "right" ? Text.AlignHCenter
                    : element.textAlignment
                font.pixelSize: Math.max(8, node.fontSize * page.ratio)
                // AppKit measured this frame. Qt's small text can be slightly
                // wider, and one word more in a line would hide the last one.
                fontSizeMode: node.wraps ? Text.Fit : node.role === "button" ? Text.HorizontalFit : Text.FixedSize
                minimumPixelSize: Math.floor(font.pixelSize * 0.9)
                font.weight: node.bold ? Font.DemiBold : Font.Normal
                textFormat: Text.PlainText
                renderType: Text.NativeRendering
            }

            Text {
                id: pickerAccessory
                visible: node.role === "performancePicker" && !!node.accessory
                anchors.right: parent.right
                anchors.rightMargin: 11 * page.ratio
                anchors.verticalCenter: parent.verticalCenter
                text: node.accessory || ""
                color: element.node.emphasized ? "white" : page.note
                font.pixelSize: 12 * page.ratio
                font.weight: Font.DemiBold
                renderType: Text.NativeRendering
            }

            Loader {
                active: node.role === "menu" && node.alignment !== "center"
                anchors.right: parent.right
                anchors.rightMargin: 12 * page.ratio
                anchors.verticalCenter: parent.verticalCenter
                sourceComponent: Shape {
                    width: 8 * page.ratio
                    height: 4.5 * page.ratio
                    preferredRendererType: Shape.CurveRenderer
                    ShapePath {
                        strokeWidth: 1.6 * page.ratio
                        strokeColor: page.note
                        fillColor: "transparent"
                        capStyle: ShapePath.RoundCap
                        joinStyle: ShapePath.RoundJoin
                        startX: 0; startY: 0
                        PathLine { x: 4 * page.ratio; y: 4.5 * page.ratio }
                        PathLine { x: 8 * page.ratio; y: 0 }
                    }
                }
            }

            // A label or picker should not create a scroll view, validator,
            // editor and slider. Instantiate only the requested control.
            Loader {
                anchors.fill: parent
                active: element.node.role === "slider"
                sourceComponent: Item {
                    Rectangle {
                        id: bar
                        anchors.verticalCenter: parent.verticalCenter
                        anchors.horizontalCenter: parent.horizontalCenter
                        readonly property bool readyStyle: element.node.context === "performanceSlider"
                        width: Math.max(0, parent.width - (readyStyle ? 16 * page.ratio : 0))
                        height: 4 * page.ratio
                        radius: 3
                        color: page.track
                        Rectangle {
                            width: Math.max(0, Math.min(parent.width, parent.width * (element.node.value - element.node.minimum)
                                                       / Math.max(0.001, element.node.maximum - element.node.minimum)))
                            height: parent.height
                            radius: parent.radius
                            color: page.bright
                        }
                        Rectangle {
                            visible: page.selected === element.node.id && element.width > 12
                            anchors.centerIn: knob
                            width: knob.width + 7 * page.ratio
                            height: width
                            radius: width / 2
                            color: "transparent"
                            border.width: 1.5 * page.ratio
                            border.color: page.focusRing
                        }
                        Rectangle {
                            id: knob
                            visible: element.width > 12
                            x: Math.max(0, Math.min(parent.width - width, parent.width * (element.node.value - element.node.minimum)
                                                   / Math.max(0.001, element.node.maximum - element.node.minimum) - width / 2))
                            anchors.verticalCenter: parent.verticalCenter
                            width: 14 * page.ratio; height: width; radius: width / 2
                            color: "white"
                        }
                    }

                    MouseArea {
                        anchors.fill: parent
                        enabled: element.node.enabled && element.node.role === "slider"
                        onReleased: mouse => {
                            page.selected = element.node.id
                            const inset = element.node.context === "performanceSlider" ? 8 * page.ratio : 0
                            const fraction = Math.min(1, Math.max(0, (mouse.x - inset) / Math.max(1, width - 2 * inset)))
                            page.submit(element.node, element.node.minimum + (element.node.maximum - element.node.minimum) * fraction)
                        }
                    }
                }
            }

            Loader {
                anchors.fill: parent
                active: element.node.role === "segments"
                sourceComponent: Row {
                    anchors.fill: parent
                    Repeater {
                        model: element.node.role === "segments" ? element.node.options : []
                        Rectangle {
                            required property int index
                            required property var modelData
                            width: element.width / Math.max(1, element.node.options.length)
                            height: element.height
                            color: element.node.value === index ? page.bright : page.surface
                            radius: height / 2
                            Text {
                                anchors.centerIn: parent
                                text: modelData.title
                                color: element.node.value === index ? "#121212" : "#ffffff"
                                font.pixelSize: 13
                            }
                            MouseArea {
                                anchors.fill: parent
                                enabled: element.node.enabled && modelData.enabled
                                onClicked: {
                                    page.selected = element.node.id
                                    page.submit(element.node, index)
                                }
                            }
                        }
                    }
                }
            }

            Loader {
                id: editorLoader
                anchors.fill: parent
                active: element.editable
                anchors.margins: 5
                anchors.leftMargin: 12 * page.ratio
                anchors.rightMargin: 12 * page.ratio
                sourceComponent: ProjectedEditor {}
            }

            component ProjectedEditor: TextInput {
                id: editor
                objectName: element.node.maxUTF8Bytes ? "readyChatDraft" : ""
                enabled: element.node.enabled
                // Keep edits local across projection refreshes. Never put a
                // password into the serialized library model.
                property string secretID: element.node.role === "password" ? (element.node.context || page.fields.version) : ""
                onSecretIDChanged: if (secretID) clear()
                Binding on text {
                    when: !editor.secretID
                    value: element.node.text || ""
                    restoreMode: Binding.RestoreNone
                }
                color: element.node.color
                clip: true
                echoMode: element.node.role === "password" ? TextInput.Password : TextInput.Normal
                font.pixelSize: Math.max(10, element.node.fontSize * page.ratio)
                maximumLength: element.node.numeric ? 5 : (element.node.maxUTF8Bytes || 256)
                readonly property string keyboardKind: element.node.role === "password" ? "password" : element.node.numeric ? "number" : "text"
                // A message is sent and the next one follows.
                readonly property bool keepsKeyboard: !!element.node.maxUTF8Bytes
                Keys.onPressed: event => page.editorKey(event, editor)
                readonly property bool renamesGPUProfile: element.node.context === "gpuProfileName"
                selectByMouse: renamesGPUProfile || !!element.node.maxUTF8Bytes
                Accessible.name: renamesGPUProfile ? element.node.title : ""
                validator: element.node.numeric ? numberValidator : renamesGPUProfile ? profileNameValidator : null
                RegularExpressionValidator {
                    id: profileNameValidator
                    regularExpression: /[^\x00-\x1f\x7f-\x9f\x{2028}\x{2029}\x{202a}-\x{202e}\x{2066}-\x{2069}]*/
                }
                Keys.onEscapePressed: event => {
                    event.accepted = renamesGPUProfile && page.cancelMenu()
                }
                IntValidator { id: numberValidator; bottom: 0; top: 99999 }
                horizontalAlignment: element.textAlignment
                verticalAlignment: TextInput.AlignVCenter
                onTextEdited: {
                    const bounded = page.submitEditor(element.node, text, false)
                    if (bounded !== text) text = bounded
                }
                onAccepted: page.submitEditor(element.node, text, true)
                Text {
                    anchors.fill: parent
                    visible: !editor.text.length && !!element.node.placeholder
                    text: element.node.placeholder || ""
                    elide: Text.ElideRight
                    color: "#a8ffffff"
                    font.pixelSize: editor.font.pixelSize
                    verticalAlignment: Text.AlignVCenter
                    textFormat: Text.PlainText
                }
            }

            Loader {
                anchors.fill: parent
                active: element.node.role === "list"
                sourceComponent: Item { ProjectedList {} }
            }

            component ProjectedList: ListView {
                id: rows
                readonly property bool conversation: page.social && element.node.role === "list" && element.node.rows[0]?.kind === "message"
                readonly property string peer: conversation ? (page.fields.version || "") : ""
                property bool followTail: true
                function revealLatest() {
                    if (conversation && followTail && count > 0) positionViewAtEnd()
                }
                onPeerChanged: { followTail = true; Qt.callLater(revealLatest) }
                onContentHeightChanged: if (conversation && followTail) Qt.callLater(revealLatest)
                onHeightChanged: if (conversation && followTail) Qt.callLater(revealLatest)
                onMovementEnded: if (conversation) followTail = atYEnd
                width: parent.width
                height: conversation ? Math.min(parent.height, contentHeight + 22 * page.ratio) : parent.height
                anchors.bottom: parent.bottom
                topMargin: conversation ? 11 * page.ratio : 0
                bottomMargin: topMargin
                visible: element.node.role === "list"
                clip: true
                model: element.node.rows?.length || 0
                currentIndex: element.node.value ?? -1
                boundsBehavior: Flickable.StopAtBounds
                onContentYChanged: if (visible && !reportScroll.running) reportScroll.start()

                Timer {
                    id: reportScroll
                    interval: 70
                    onTriggered: {
                        const maximum = rows.contentHeight - rows.height
                        if (rows.visible && maximum > 0) {
                            const fraction = Math.max(0, Math.min(1, (rows.contentY - rows.originY) / maximum))
                            page.submit(element.node, fraction, undefined, false, true)
                        }
                    }
                }

                Loader {
                    parent: rows.contentItem
                    active: rows.visible && !rows.conversation
                    z: 5
                    sourceComponent: ReadyListFocus {
                        objectName: "projectedListFocus"
                        viewport: rows
                        pointerInScene: page.pointerInScene
                        navigating: page.navigating
                        reduceMotion: page.reduceMotion
                        density: page.ratio
                        acceptsInput: page.listsEnabled && !page.menuTarget && element.node.enabled
                        targetRect: {
                            const i = targetIndex(rows, page.selected === element.node.id)
                            const kind = element.node.rows[i]?.kind
                            if (!kind || kind === "header" || kind === "message") return empty
                            return itemRect(navigating ? rows.currentItem : rows.itemAtIndex(i))
                        }
                    }
                }

                delegate: conversation ? messageRow : plainRow

                // A conversation has nothing but messages. The parts of every
                // other row, once per message, are felt when a contact is chosen.
                Component {
                    id: messageRow
                    ReadySocialMessage {
                        id: line
                        required property int index
                        width: rows.width
                        height: implicitHeight
                        entry: element.node.rows[index] || ({})
                        ratio: page.ratio
                        highlight: page.selected === element.node.id && rows.currentIndex === index
                        MouseArea {
                            anchors.fill: parent
                            onClicked: {
                                page.selected = element.node.id
                                page.submit(element.node, line.index)
                            }
                            onDoubleClicked: page.submit(element.node, line.index, undefined, true)
                        }
                    }
                }

                Component {
                    id: plainRow
                    Rectangle {
                        id: listRow
                        required property int index
                        readonly property var record: element.node.rows[index] || ({title: ""})
                        readonly property bool cloudSave: record.kind === "cloudSave"
                        readonly property bool file: record.kind === "file" || cloudSave
                        readonly property bool header: record.kind === "header"
                        readonly property bool contact: record.kind === "contact"
                        readonly property bool achievement: record.kind === "achievement"
                        readonly property bool withImage: contact || achievement
                        readonly property bool message: record.kind === "message"
                        width: rows.width
                        height: message ? (29 * page.ratio + rowDetail.implicitHeight)
                            : (achievement ? 66 : contact ? 64 : header ? 36 : cloudSave && record.detail ? 46 : 30) * page.ratio
                        color: "transparent"

                        Rectangle {
                            visible: !listRow.header && listRow.index === rows.currentIndex
                            anchors.fill: parent
                            color: "#0effffff"
                        }

                        Loader {
                            x: 10 * page.ratio
                            anchors.verticalCenter: parent.verticalCenter
                            width: 48 * page.ratio
                            height: width
                            active: page.social && listRow.contact
                            sourceComponent: ReadySocialAvatar {
                                initial: (listRow.record.title || "?").charAt(0).toUpperCase()
                                source: listRow.record.image || ""
                                presence: listRow.record.tint || "transparent"
                                ratio: page.ratio
                            }
                        }
                        Rectangle {
                            visible: page.social && listRow.contact && rows.currentIndex !== listRow.index
                            width: parent.width
                            height: 1
                            anchors.bottom: parent.bottom
                            color: "#21ffffff"
                        }

                        Rectangle {
                            id: avatar
                            visible: listRow.withImage && !(page.social && listRow.contact)
                            x: (listRow.achievement ? 8 : 10) * page.ratio
                            anchors.verticalCenter: parent.verticalCenter
                            width: (listRow.achievement ? 44 : 48) * page.ratio
                            height: width
                            radius: 8 * page.ratio
                            color: listRow.achievement ? "transparent" : page.surface
                            border.width: listRow.achievement ? 0 : 1
                            border.color: listRow.record.tint || "transparent"

                            Image {
                                anchors.fill: parent
                                anchors.margins: 2 * page.ratio
                                source: listRow.record.image || ""
                                fillMode: Image.PreserveAspectCrop
                                asynchronous: true
                            }
                            Text {
                                anchors.centerIn: parent
                                visible: listRow.contact && !listRow.record.image
                                text: listRow.record.title.charAt(0).toUpperCase()
                                color: "white"
                                font.pixelSize: 18 * page.ratio
                            }
                            Rectangle {
                                visible: listRow.contact
                                anchors.right: parent.right
                                anchors.bottom: parent.bottom
                                width: 10 * page.ratio
                                height: width
                                radius: width / 2
                                color: listRow.record.tint || "transparent"
                            }
                            Loader {
                                anchors.centerIn: parent
                                active: listRow.achievement && !listRow.record.image
                                sourceComponent: Shape {
                                    width: 32
                                    height: 32
                                    scale: page.ratio
                                    ShapePath {
                                        strokeWidth: 2
                                        strokeColor: listRow.record.tint || "#cccccc"
                                        fillColor: "transparent"
                                        capStyle: ShapePath.RoundCap
                                        joinStyle: ShapePath.RoundJoin
                                        PathSvg { path: "M8 4 H24 V11 C24 23 8 23 8 11 Z M8 6 H3 Q3 15 10 16 M24 6 H29 Q29 15 22 16 M16 20 V26 M10 29 V26 H22 V29 Z" }
                                    }
                                }
                            }
                        }

                        Text {
                            id: rowTitle
                            x: (listRow.achievement ? 64 : listRow.contact ? 68 : 10) * page.ratio
                            y: listRow.message || listRow.cloudSave && listRow.record.detail ? 3 * page.ratio : listRow.record.detail ? 13 * page.ratio : 0
                            width: parent.width - x - (listRow.message || listRow.cloudSave ? Math.max(8 * page.ratio, rowBadge.implicitWidth + 18 * page.ratio)
                                : (listRow.file || listRow.achievement ? 8 : 62) * page.ratio)
                            height: listRow.record.detail ? 20 * page.ratio : parent.height
                            text: listRow.record.title
                            verticalAlignment: Text.AlignVCenter
                            color: page.social && listRow.header ? "#b8ffffff" : "#eeeeee"
                            font.pixelSize: (listRow.contact ? 15 : listRow.header ? (page.social ? 12 : 13) : 14) * page.ratio
                            font.weight: listRow.file ? Font.Normal : Font.DemiBold
                            elide: listRow.file ? Text.ElideMiddle : Text.ElideRight
                            textFormat: Text.PlainText
                        }
                        Image {
                            visible: listRow.contact && !!listRow.record.icon
                            x: Math.min(rowTitle.x + rowTitle.implicitWidth + 5 * page.ratio, rowTitle.x + rowTitle.width)
                            y: rowTitle.y + (rowTitle.height - height) / 2
                            width: 14 * page.ratio
                            height: width
                            source: listRow.record.icon || ""
                            fillMode: Image.PreserveAspectFit
                            asynchronous: true
                        }
                        Text {
                            id: rowDetail
                            visible: (listRow.withImage || listRow.message || listRow.cloudSave) && !!listRow.record.detail
                            x: rowTitle.x
                            y: (listRow.message || listRow.cloudSave ? 23 : 34) * page.ratio
                            width: listRow.message ? parent.width - x - 8 * page.ratio : rowTitle.width
                            text: listRow.record.detail || ""
                            color: listRow.achievement ? listRow.record.tint || "#cccccc"
                                : page.social ? "#b3ffffff" : listRow.message ? "#eeeeee" : page.note
                            wrapMode: listRow.message ? Text.Wrap : Text.NoWrap
                            elide: listRow.message ? Text.ElideNone : Text.ElideRight
                            font.pixelSize: 13 * page.ratio
                            textFormat: Text.PlainText
                        }
                        Text {
                            id: rowBadge
                            visible: !!listRow.record.badge
                            anchors.right: parent.right
                            anchors.rightMargin: (page.social && listRow.contact ? 19 : 12) * page.ratio
                            y: listRow.message ? 5 * page.ratio : (parent.height - height) / 2
                            text: listRow.record.badge || ""
                            Rectangle {
                                anchors.centerIn: parent
                                visible: page.social && listRow.contact
                                z: -1
                                width: Math.max(29 * page.ratio, parent.width + 12 * page.ratio)
                                height: 20 * page.ratio
                                radius: 5 * page.ratio
                                color: "#23ffffff"
                                border.width: 1
                                border.color: "#42ffffff"
                            }
                            color: page.social || listRow.contact ? "#e5e5e5" : page.note
                            font.pixelSize: 12 * page.ratio
                            font.weight: Font.DemiBold
                        }
                        MouseArea {
                            anchors.fill: parent
                            enabled: !listRow.header
                            onClicked: {
                                page.selected = element.node.id
                                page.submit(element.node, index)
                            }
                            onDoubleClicked: page.submit(element.node, index, undefined, true)
                        }
                    }
                }
            }

            MouseArea {
                id: controlHit
                anchors.fill: parent
                hoverEnabled: true
                enabled: (element.actionable || node.role === "card") && node.enabled
                onClicked: {
                    if (page.menuID >= 0) {
                        const closesCurrent = page.menuID === element.node.id
                        page.closeFloatingMenu()
                        if (closesCurrent) return
                    }
                    page.selected = node.id
                    page.activate()
                }
            }
        }
    }

    Loader {
        active: page.visible && page.verticalRows.length > 0
        z: 1
        sourceComponent: ReadyListFocus {
            objectName: "projectedChoiceFocus"
            navigating: page.navigating
            reduceMotion: page.reduceMotion
            density: page.ratio
            acceptsInput: page.listsEnabled && !page.menuTarget
            targetRect: {
                if (!acceptsInput || page.ratio <= 0) return empty
                const point = page.mapFromItem(null,page.pointerInScene.x,page.pointerInScene.y)
                if (!navigating && (page.pointerInScene.x < 0 || point.y < page.viewportTop ||
                                    point.y >= page.viewportBottom)) return empty
                const x = point.x / density
                const y = point.y / density
                const item = page.verticalRows.find(option => navigating ? option.id === page.selected
                    : x >= option.x && x < option.x + option.width && y >= option.y && y < option.y + option.height)
                return item ? Qt.rect(item.x*density, item.y*density, item.width*density, item.height*density) : empty
            }
        }
    }

    MouseArea {
        anchors.fill: parent
        visible: page.social && !!page.menuTarget
        z: 1
        onPressed: page.closeFloatingMenu()
    }

    Rectangle {
        objectName: "readyOptionsPanel"
        visible: menu.visible
        z: 2
        x: menu.x
        y: menu.y - inset
        width: menu.width
        height: menu.height + 2 * inset
        readonly property real inset: 4 * page.ratio
        radius: 12 * page.ratio
        color: "#fa252525"
        border.width: 1
        border.color: "#30ffffff"
    }

    ListView {
        id: menu
        objectName: "readyOptionsMenu"
        readonly property real anchorY: page.menuTarget ? page.menuTarget.y * page.ratio : 0
        readonly property real below: anchorY + (page.menuTarget ? page.menuTarget.height * page.ratio : 0)
        readonly property real availableAbove: Math.max(0, anchorY - Math.max(0, page.viewportTop) - gap)
        readonly property real availableBelow: Math.max(0, Math.min(page.height, page.viewportBottom) - below - gap)
        readonly property real gap: 8 * page.ratio
        readonly property real rowHeight: Math.max(24, Math.round(32 * page.ratio))
        visible: !!page.menuTarget && below > page.viewportTop && anchorY < page.viewportBottom
        height: Math.min(Math.min(count, 8) * rowHeight, Math.max(availableAbove, availableBelow))
        y: height <= availableBelow ? below + gap : anchorY - gap - height
        width: page.menuTarget ? Math.min(page.width, Math.max(160, page.menuTarget.width) * page.ratio) : 0
        x: page.menuTarget ? Math.max(0, Math.min(page.width - width, page.menuTarget.x * page.ratio)) : 0
        onVisibleChanged: if (!visible && page.menuID >= 0) page.closeFloatingMenu()
        clip: true
        z: 2
        model: page.menuTarget ? page.menuTarget.options : []
        currentIndex: page.menuSelected
        ReadyListFocus {
            parent: menu.contentItem
            objectName: "menuListFocus"
            viewport: menu
            pointerInScene: page.pointerInScene
            navigating: page.navigating
            reduceMotion: page.reduceMotion
            density: page.ratio
            acceptsInput: page.listsEnabled && menu.visible
            targetRect: {
                const i = targetIndex(menu, true)
                if (i < 0 || !page.menuTarget?.options[i]?.enabled) return empty
                return itemRect(navigating ? menu.currentItem : menu.itemAtIndex(i))
            }
        }
        delegate: Rectangle {
            required property int index
            required property var modelData
            width: menu.width
            height: menu.rowHeight
            readonly property bool chosen: page.menuTarget?.value === index
            color: "transparent"
            Text {
                anchors.fill: parent
                anchors.leftMargin: 14 * page.ratio
                anchors.rightMargin: 8 * page.ratio
                color: modelData.enabled ? "#fafafa" : "#888888"
                text: (parent.chosen ? "✓  " : "") + modelData.title
                textFormat: Text.PlainText
                verticalAlignment: Text.AlignVCenter
                elide: Text.ElideRight
                font.pixelSize: Math.max(10, Math.round(14 * page.ratio))
                font.weight: parent.chosen ? Font.Bold : Font.Medium
                renderType: Text.NativeRendering
            }
            MouseArea {
                id: hit
                anchors.fill: parent
                enabled: modelData.enabled
                hoverEnabled: true
                onClicked: page.chooseMenu(index)
            }
        }
    }
}

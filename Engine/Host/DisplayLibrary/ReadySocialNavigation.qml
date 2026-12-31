// SPDX-License-Identifier: GPL-3.0-only
pragma ComponentBehavior: Bound
import QtQuick

// The sections of Social, below the header. They use the measured row from
// the same presenter as the Mac and stay outside the document's Flickable,
// including in the narrow stacked layout.
ReadyProjectedPage {
    id: navigation
    objectName: "readySocialHeader"
    required property var document
    required property string section
    signal changeSection(string key)
    signal moved()
    // Up from the sections, or past either end of them.
    signal leftUpwards()
    signal leftSideways(int step)
    social: true
    underlinedTabs: true
    readonly property real bodyY: (fields.height || 0) * ratio
    readonly property var tabs: targets.filter(item => item.context?.startsWith("social.nav."))
    readonly property var current: tabs.find(item => item.context === "social.nav." + section)
    onSelectedChanged: if (selected >= 0) document.selected = -1
    onSectionChanged: {
        selected = -1
        if (document) document.selected = -1
        closeFloatingMenu()
    }

    HoverHandler { id: pointer }

    // Only the measured button geometry crosses the process boundary.
    // The local renderer handles input and animation between projections.
    ReadyFocusLine {
        objectName: "socialTabUnderline"
        viewport: Qt.size(navigation.width, navigation.height)
        navigating: navigation.navigating
        animate: navigation.visible && navigation.opacity === 1 && !navigation.reduceMotion
        withinRow: {
            if (!pointer.hovered || !navigation.tabs.length) return false
            const first = navigation.tabs[0]
            const last = navigation.tabs[navigation.tabs.length - 1]
            const p = pointer.point.position
            return p.x >= first.x * navigation.ratio && p.x < (last.x + last.width) * navigation.ratio &&
                p.y >= first.y * navigation.ratio && p.y < (first.y + first.height) * navigation.ratio
        }
        function frame(node) {
            if (!node) return Qt.rect(0, 0, 0, 0)
            const scale = navigation.ratio
            return Qt.rect((node.x + 12) * scale, (node.y + node.height + 1.5) * scale,
                           Math.max(0, node.width - 24) * scale, 2.5 * scale)
        }
        resting: frame(navigation.current)
        pointed: {
            if (!navigation.visible || navigation.menuTarget || navigation.document?.menuTarget) return frame(null)
            if (navigating) return frame(navigation.tabs.find(button => button.id === navigation.selected))
            if (!pointer.hovered || navigation.ratio <= 0) return frame(null)
            const x = pointer.point.position.x / navigation.ratio
            const y = pointer.point.position.y / navigation.ratio
            return frame(navigation.tabs.find(button => x >= button.x && x < button.x + button.width &&
                y >= button.y && y < button.y + button.height))
        }
    }

    function focusControl(node) {
        if (!node) return
        selected = -1
        document.selected = node.id
        document.reveal(node.y * document.ratio, (node.y + node.height) * document.ratio)
        if (node.role === "input") document.activate()
        else document.forceActiveFocus()
    }

    function focusDocument() {
        const first = document.targets.find(row => row.role === "list") || document.targets[0]
        if (!first) return
        focusControl(first)
        if (section === "friends" && first.role === "list" && first.value < 0) {
            const index = first.rows.findIndex(row => row.kind === "contact")
            if (index >= 0) document.submit(first, index)
        }
    }

    // The friends pane has its own vertical list, separate from the chat.
    // Moving into the editor never submits a draft or activates an option.
    function moveInFriends(target, key, activateKey) {
        const item = context => document.targets.find(node => node.context === context)
        const filter = item("social.filter")
        const refresh = item("social.nav.refresh")
        const options = item("social.options")
        const draft = document.targets.find(node => node.role === "input" && node.maxUTF8Bytes)
        const roster = document.targets.find(node => node.role === "list" && node.rows.some(row => row.kind === "contact"))
        let next
        if (target === roster) {
            if (key === Qt.Key_Right || activateKey) {
                if (roster.value < 0) { focusDocument(); return true }
                next = draft || options || filter
            } else if (key === Qt.Key_Left || (key === Qt.Key_Up &&
                !roster.rows.some((row, i) => row.kind === "contact" && i < roster.value))) next = filter
        } else if (target === filter || target === refresh) {
            if (key === Qt.Key_Down && roster) { focusDocument(); return true }
            if (key === Qt.Key_Left) next = filter
            else if (key === Qt.Key_Right) next = refresh
        } else if (target === options || target === draft) {
            if (key === Qt.Key_Left) next = roster
            else if (target === options && key === Qt.Key_Down) next = draft
            else if (target === draft && key === Qt.Key_Up) next = options
        }
        if (!next) return false
        focusControl(next)
        return true
    }

    function handleNavigation(event, step, tabKey, activateKey) {
        const key = event.key
        const forwards = key === Qt.Key_PageDown
        if (menuTarget) {
            if (key === Qt.Key_Escape) return closeFloatingMenu()
            if (activateKey) activate()
            else if (tabKey || [Qt.Key_Up, Qt.Key_Down, Qt.Key_Left, Qt.Key_Right].includes(key)) moveMenu(step)
            else return false
            return true
        }
        if (document.menuTarget || key === Qt.Key_Escape) return false
        if ((key === Qt.Key_PageUp || forwards) && tabs.length) {
            if (!event.isAutoRepeat) {
                const index = tabs.findIndex(item => item.id === current?.id)
                const next = tabs[index + (forwards ? 1 : -1)]
                if (next) changeSection(next.context.slice("social.nav.".length))
                else leftSideways(forwards ? 1 : -1)
            }
            return true
        }
        const target = document.targets.find(item => item.id === document.selected)
        if (target) {
            if (section === "friends" && !tabKey && moveInFriends(target, key, activateKey)) {
                moved()
                return true
            }
            const upFromTop = key === Qt.Key_Up && (target.role === "list"
                ? target.value < 0 || !target.rows.some((row, i) => row.kind !== "header" && i < target.value)
                : !document.targets.some(other => other.y + other.height <= target.y))
            const edge = tabKey && ((step < 0 && target === document.targets[0]) ||
                (step > 0 && target === document.targets[document.targets.length - 1]))
            if (upFromTop || edge) {
                selected = current?.id ?? -1
                document.selected = -1
                moved()
                return true
            }
            return false
        }
        if (activateKey) {
            if (selected === -1 || current?.id === selected) focusDocument()
            else activate()
            return true
        }
        if (!tabKey && ![Qt.Key_Up, Qt.Key_Down, Qt.Key_Left, Qt.Key_Right].includes(key)) return false
        const index = targets.findIndex(item => item.id === (selected >= 0 ? selected : current?.id))
        if (key === Qt.Key_Up || (tabKey && index + step < 0)) {
            selected = -1
            leftUpwards()
            return true
        }
        if (key === Qt.Key_Down || (tabKey && index + step >= targets.length)) focusDocument()
        else if (targets.length) selected = targets[Math.max(0, Math.min(targets.length - 1, index + step))].id
        moved()
        return true
    }
}

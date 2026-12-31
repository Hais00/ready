// SPDX-License-Identifier: GPL-3.0-only
// The controls of a projected page: the surfaces of ReadyControlStyle.swift.
import QtQuick
import QtTest
import ".."

Item {
    id: root
    width: 700
    height: 420
    // The brightest band of the backdrop below a page.
    Rectangle { anchors.fill: parent; color: "#666666" }
    ReadyProjectedPage {
        id: page
        width: parent.width
        height: implicitHeight
    }
    TestCase {
        name: "ProjectedLook"
        when: windowShown

        readonly property string pill: "#e8ffffff"
        readonly property string fill: "#665c5c5c"
        readonly property string outline: "#33ffffff"

        function node(id, role, y, more) {
            return Object.assign({id: id, role: role, x: 20, y: y, width: 200, height: 32, title: "", text: "", placeholder: "",
                color: "#ffffff", fill: "#00000000", stroke: "#00000000", borderWidth: 0, radius: 0, fontSize: 13, bold: false,
                alignment: role === "button" ? "center" : "left", enabled: true, value: 0, minimum: 0, maximum: 1, context: "", options: [], rows: []}, more)
        }
        function show(elements) {
            page.navigating = true
            page.closeFloatingMenu()
            page.selected = -1
            page.fields = {version: "look", width: 700, height: 420, elements: elements}
            waitForRendering(page)
        }
        function every(item, name, found) {
            found = found || []
            if (item.objectName === name) found.push(item)
            for (const child of item.children) every(child, name, found)
            return found
        }
        function luminance(value) {
            const part = c => c <= 0.04045 ? c / 12.92 : Math.pow((c + 0.055) / 1.055, 2.4)
            return 0.2126 * part(value.r) + 0.7152 * part(value.g) + 0.0722 * part(value.b)
        }
        function contrast(a, b) {
            const x = luminance(a), y = luminance(b)
            return (Math.max(x, y) + 0.05) / (Math.min(x, y) + 0.05)
        }

        function test_controlsAreNeutralWithoutAFill() {
            // Even a control that exports nothing never falls back to a grey box.
            show([node(0, "button", 10, {title: "Uno"}), node(1, "menu", 50, {title: "Due"}), node(2, "input", 90),
                node(3, "toggle", 130, {value: 1, width: 46, height: 26}), node(4, "toggle", 170, {width: 46, height: 26}),
                node(5, "checkbox", 210, {title: "Tre", value: 1}), node(6, "progress", 250, {value: 0.5, height: 6}),
                node(7, "slider", 280, {value: 0.5}), node(8, "segments", 320, {options: [{title: "A", enabled: true}, {title: "B", enabled: true}]})])
            for (const surface of every(page, "projectedGround")) {
                const c = surface.color
                verify(c.a < 0.6 || c.hslLightness > 0.9, "opaque grey " + c)
                verify(c.a === 0 || c.hslSaturation < 0.02, "coloured " + c)
            }
            const image = grabImage(root)
            for (let x = 10; x < 240; x += 3) for (let y = 6; y < 360; y += 3) {
                const r = image.red(x, y), g = image.green(x, y), b = image.blue(x, y)
                verify(Math.max(r, g, b) - Math.min(r, g, b) < 24, "colour at " + x + "," + y)
            }
        }
        function test_badgesAndPanelsOfSettingsAreDrawn() {
            show([node(0, "panel", 10, {fill: fill, stroke: outline, borderWidth: 1, radius: 11, width: 90, height: 22})])
            const surface = every(page, "projectedGround")[0]
            verify(surface.visible)
            verify(Qt.colorEqual(surface.color, fill))
            compare(surface.border.width, 1)
            compare(surface.radius, 11)
        }
        function test_switchIsWhiteWithADarkThumb() {
            show([node(0, "toggle", 10, {value: 1, width: 46, height: 26, fill: pill}),
                node(1, "toggle", 50, {width: 46, height: 26, fill: fill, stroke: "#57ffffff", borderWidth: 1})])
            const surfaces = every(page, "projectedGround"), thumbs = every(page, "projectedThumb").filter(item => item.visible)
            verify(Qt.colorEqual(surfaces[0].color, pill))
            verify(luminance(thumbs[0].color) < 0.02)
            verify(luminance(thumbs[1].color) > 0.9)
            verify(thumbs[0].x > thumbs[1].x)
        }
        function test_focusIsAWhiteRingOnEveryRole() {
            show([node(0, "button", 10, {title: "Salva", fill: pill, pickedFill: "#ffffff", color: "#121212", radius: 16}),
                node(1, "button", 50, {title: "Annulla", fill: fill, pickedFill: "#80808080", stroke: outline, borderWidth: 1, radius: 16}),
                node(2, "menu", 90, {fill: fill, stroke: outline, borderWidth: 1, radius: 10})])
            for (let index = 0; index < 3; ++index) {
                page.selected = index
                waitForRendering(page)
                const surface = every(page, "projectedGround")[index]
                compare(surface.border.width, 2)
                verify(surface.border.color.a > 0.9 && surface.border.color.hslLightness > 0.9)
            }
            page.selected = 0
            waitForRendering(page)
            // White on white could not be seen: a dark line parts the ring and the pill.
            const image = grabImage(root)
            verify(image.red(120, 11) > 230)
            verify(image.red(120, 12) < 140, "the ring stands off, " + image.red(120, 12))
            verify(image.red(120, 17) > 230)
        }
        function test_destructiveIsRedOnlyWhilePicked() {
            show([node(0, "button", 10, {title: "Elimina", fill: fill, pickedFill: "#c8463c", stroke: outline, borderWidth: 1, radius: 16})])
            const at = () => { const image = grabImage(root); return image.red(40, 26) - image.blue(40, 26) }
            verify(at() < 12)
            page.selected = 0
            waitForRendering(page)
            verify(at() > 90)
        }
        function test_openMenuIsOnePanel() {
            const options = ["Automatica", "PyroWave", "Nessuna"].map(title => ({title: title, enabled: true}))
            show([node(0, "menu", 10, {title: "Automatica", options: options, fill: fill, stroke: outline, borderWidth: 1, radius: 10})])
            page.selected = 0
            page.activate()
            const menu = findChild(page, "readyOptionsMenu"), panel = findChild(page, "readyOptionsPanel")
            tryCompare(panel, "visible", true)
            compare(panel.radius, 12)
            verify(panel.y > 42 && panel.y < menu.y)
            verify(panel.y + panel.height > menu.y + menu.height)
            page.closeFloatingMenu()
            tryCompare(panel, "visible", false)
        }
        function test_aFieldShowsOnlyItsText() {
            const words = y => {
                const image = grabImage(root)
                let last = 0
                for (let x = 24; x < 216; ++x) for (let dy = 6; dy < 26; ++dy) if (image.red(x, y + dy) > 200) last = x
                return last
            }
            const field = {title: "Un nome molto lungo", fill: fill, stroke: outline, borderWidth: 1, radius: 10}
            show([node(0, "input", 10, Object.assign({text: "Uno"}, field)), node(1, "button", 60, {title: "Altro"})])
            page.selected = 1
            waitForRendering(page)
            verify(words(10) > 30 && words(10) < 90, "the name is drawn over the text, " + words(10))
            show([node(0, "input", 10, Object.assign({placeholder: "Un nome"}, field)), node(1, "button", 60, {title: "Altro"})])
            page.selected = 1
            waitForRendering(page)
            // The placeholder stands in the middle of the field, as the text.
            const image = grabImage(root)
            let top = 99, bottom = 0
            for (let y = 14; y < 38; ++y) for (let x = 30; x < 100; ++x) if (image.red(x, y) > 150) { top = Math.min(top, y); bottom = Math.max(bottom, y) }
            verify(Math.abs((top + bottom) / 2 - 26) < 3, top + " " + bottom)
        }
        function test_notesStayReadable() {
            // White at 84 % over the brightest band: at least 4.5 to 1.
            const over = (top, below) => Qt.rgba(top.r * top.a + below.r * (1 - top.a), top.g * top.a + below.g * (1 - top.a),
                                                 top.b * top.a + below.b * (1 - top.a), 1)
            const band = Qt.color("#666666")
            verify(contrast(over(page.note, band), band) >= 4.5, contrast(over(page.note, band), band))
            const surface = over(page.surface, band)
            verify(contrast(Qt.color("#ffffff"), surface) >= 4.5)
        }
        function test_buttonWithoutSurfaceIsALine() {
            show([node(0, "button", 10, {title: "▾  Filtri", alignment: "left", width: 400}), node(1, "button", 50, {title: "Centro", width: 400})])
            const image = grabImage(root)
            const words = (y, from, to) => {
                for (let x = from; x < to; ++x) for (let dy = 8; dy < 24; ++dy) if (image.red(x, y + dy) > 200) return true
                return false
            }
            verify(words(10, 20, 80))
            verify(!words(10, 180, 260))
            verify(words(50, 190, 250))
        }
    }
}

// SPDX-License-Identifier: GPL-3.0-only
import QtQuick
import QtTest
import ".."

Item {
    width: 900
    height: 300
    ReadyProjectedPage {
        id: page
        width: parent.width
        height: implicitHeight
    }
    TestCase {
        id: suite
        name: "GPUProfileRename"
        when: windowShown
        property var sent: []
        Connections {
            target: page
            function onInput(payload) { suite.sent.push(JSON.parse(payload)) }
        }

        function node(id, role, title, x, y, width, context, focusKey) {
            return {id: id, role: role, title: title, text: role === "input" ? "Predefinito" : "",
                context: context || "", focusKey: focusKey || "", color: "#ffffff",
                stroke: "#40564a", fill: "#242e29", borderWidth: 1, radius: 7, enabled: true,
                alignment: "left", fontSize: 14, value: 0,
                x: x, y: y, width: width, height: 34}
        }
        function showEditor(token) {
            sent = []
            page.fields = {width: 900, height: 300, version: token, elements: [
                node(0, "button", "Rinomina", 0, 0, 96, "", "gpu.profile.rename"),
                node(1, "input", "Nome del profilo", 0, 46, 580, "gpuProfileName", "gpu.profile.name." + token),
                node(2, "button", "Conferma", 590, 46, 96),
                node(3, "button", "Annulla", 696, 46, 96, "gpuProfileRenameCancel")
            ]}
            tryCompare(page, "renameEditorKey", "gpu.profile.name." + token)
            tryCompare(page, "selected", 1)
        }
        function test_returnCommitsTypedName() {
            showEditor("return")
            keyClick(Qt.Key_X)
            tryVerify(() => sent.some(entry => entry.id === 1 && entry.text === "x" && !entry.activate))
            keyClick(Qt.Key_Return)
            tryVerify(() => sent.some(entry => entry.id === 1 && entry.text === "x" && entry.activate))
        }
        function test_escapeCancelsWithoutCommit() {
            showEditor("escape")
            keyClick(Qt.Key_Y)
            tryVerify(() => sent.some(entry => entry.id === 1 && entry.text === "y"))
            keyClick(Qt.Key_Escape)
            tryVerify(() => sent.some(entry => entry.id === 3))
            verify(!sent.some(entry => entry.id === 1 && entry.activate))
        }
    }
}

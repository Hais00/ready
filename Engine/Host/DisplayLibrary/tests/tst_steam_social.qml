// SPDX-License-Identifier: GPL-3.0-only
// QT_QPA_PLATFORM=offscreen QT_QUICK_BACKEND=software qmltestrunner -input tests/tst_steam_social.qml
import QtQuick
import QtTest
import ".."

Item {
    width: 720
    height: 480
    ReadyProjectedPage { id: social; width: parent.width; height: parent.height }
    SignalSpy { id: events; target: social; signalName: "input" }

    TestCase {
        name: "SteamSocialProjection"
        when: windowShown

        function controls(selection) {
            return [{id: 0, role: "list", x: 0, y: 0, width: 720, height: 390, enabled: true,
                title: "", color: "white", fill: "transparent", stroke: "transparent", context: "chat-view", value: selection,
                rows: [{kind: "message", title: "Tu · 10:00", detail: "Primo messaggio", tint: "#828282", badge: ""},
                       {kind: "message", title: "Tu · 10:01", detail: "Secondo messaggio", tint: "#828282", badge: "Invio non confermato"}]},
                {id: 1, role: "input", x: 10, y: 408, width: 680, height: 32, enabled: true,
                    value: 0, title: "", text: "", color: "white", fill: "transparent", stroke: "transparent", fontSize: 14, maxUTF8Bytes: 4096}]
        }

        function init() {
            social.fields = {width: 720, height: 480, version: "fixture-page", elements: controls(0)}
            social.selected = -1
            events.clear()
        }

        function test_utf8DraftBudgetAndKeyboardCommit() {
            const ascii = "a".repeat(4093)
            const input = ascii + "è😀"
            const expected = ascii + "è"
            compare(social.utf8Prefix(input, 4096), expected)
            compare(social.utf8Prefix("😀".repeat(1025), 4096), "😀".repeat(1024))
            compare(social.submitEditor(social.fields.elements[1], input, true), expected)
            const bounded = JSON.parse(events.signalArguments[events.count - 1][0])
            compare(bounded.id, 1)
            compare(bounded.text, expected)
            verify(bounded.activate)

            const editor = findChild(social, "readyChatDraft")
            verify(editor !== null)
            compare(editor.maximumLength, 4096)
            social.selected = 1
            social.activate()
            tryVerify(() => editor.activeFocus)
            keyClick(Qt.Key_A)
            keyClick(Qt.Key_Return)
            const committed = JSON.parse(events.signalArguments[events.count - 1][0])
            compare(committed.text, "a")
            verify(committed.activate)
        }

        function test_controllerMovesInsideListAndThenToDraft() {
            social.move(1, false)
            compare(social.selected, 0)
            social.move(1, true)
            const selection = JSON.parse(events.signalArguments[events.count - 1][0])
            compare(selection.context, "chat-view")
            compare(selection.value, 1)
            verify(!selection.activate)
            social.fields = {width: 720, height: 480, version: "fixture-page", elements: controls(1)}
            social.activate()
            const activation = JSON.parse(events.signalArguments[events.count - 1][0])
            compare(activation.value, 1)
            verify(activation.activate)
            social.move(1, false)
            compare(social.selected, 1)
        }

        function test_storeListsForwardSelectionWithTheirOwnRevision() {
            const samples = [
                ["cloud", "cloudSave", "fixture.sav", "Sincronizzazione attiva"],
                ["achievements", "contact", "Obiettivo di prova", "Sbloccato"],
                ["requests", "contact", "Amico di prova", "Richiesta ricevuta"],
                ["invites", "contact", "Partita di prova", "Invito Steam"]
            ]
            for (const sample of samples) {
                const node = controls(-1)[0]
                node.context = sample[0] + "-revision"
                node.rows = [{kind: sample[1], title: sample[2], detail: sample[3], tint: "#828282", badge: ""}]
                social.fields = {width: 720, height: 480, version: sample[0] + "-page", elements: [node]}
                social.selected = -1
                events.clear()
                social.move(1, false)
                social.move(1, true)
                const selected = JSON.parse(events.signalArguments[events.count - 1][0])
                compare(selected.id, node.id)
                compare(selected.context, node.context)
                compare(selected.version, social.fields.version)
                compare(selected.value, 0)
                verify(!selected.activate)
            }
        }
    }
}

// SPDX-License-Identifier: GPL-3.0-only
import QtQuick
import QtTest
import ".."

Item {
    width: 1100
    height: 680
    ReadyLibrary { id: library; anchors.fill: parent }
    TestCase {
        name: "SetupQR"
        when: windowShown
        function show(box, reduced, prior) {
            library.libraryModel = {page:"library", cards:[], icons:{}, reduceMotion:reduced,
                setup:{pointWidth:1000, pointHeight:600, qrProgress:box, prior:prior}}
        }
        function test_staticAndRemoval() {
            show([610,170,202,202], true)
            const spinner = findChild(library, "readySetupQRProgress")
            tryVerify(() => !!spinner.item)
            compare(spinner.x + spinner.width / 2, 711)
            compare(spinner.y + spinner.height / 2, 271)
            compare(spinner.item.sweep, 252)
            compare(spinner.item.rotation, 0)
            show(undefined, true)
            tryVerify(() => !spinner.item)
        }
        function test_motionAndSlide() {
            show([550,150,168,168], false, {surface:"prior", direction:1})
            const spinner = findChild(library, "readySetupQRProgress")
            verify(!spinner.active)
            tryVerify(() => !!spinner.item)
            tryVerify(() => spinner.item.rotation > 0 && spinner.item.sweep > 18)
            compare(spinner.x + spinner.width / 2, 634)
            compare(spinner.y + spinner.height / 2, 234)
            show([550,150,168,168], true)
            tryCompare(spinner.item, "sweep", 252)
            compare(spinner.item.rotation, 0)
            library.libraryModel = {page:"library", cards:[], icons:{}}
            tryVerify(() => !spinner.item)
        }
    }
}

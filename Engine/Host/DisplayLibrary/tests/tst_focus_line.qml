// SPDX-License-Identifier: GPL-3.0-only
import QtQuick
import QtTest
import ".."

Item {
    width: 1000
    height: 600
    ReadyFocusLine {
        id: line
        viewport: Qt.size(1000,600)
        resting: Qt.rect(0,0,0,0)
        pointed: Qt.rect(0,0,0,0)
        navigating: false
        animate: true
        withinRow: true
    }
    TestCase {
        name: "FocusLine"
        when: windowShown
        readonly property rect leftButton: Qt.rect(230,424,68,2.5)
        readonly property rect rightButton: Qt.rect(650,424,130,2.5)
        readonly property rect backButton: Qt.rect(380,578,82,2.5)
        property bool crossedWhileVisible: false
        Connections {
            target: line
            function onYChanged() {
                if (line.animate && line.opacity > 0) crossedWhileVisible = true
            }
        }
        function init() {
            line.animate = false
            line.navigating = false
            line.pointed = leftButton
            line.animate = true
            crossedWhileVisible = false
        }
        function test_fastJumpAcrossGap() {
            line.pointed = line.resting
            line.pointed = backButton
            verify(!line.moving)
            compare(line.y, leftButton.y)
            tryCompare(line, "y", backButton.y)
            tryCompare(line, "opacity", 1)
            compare(line.x, backButton.x)
            verify(!crossedWhileVisible)
        }
        function test_interruptedSlideAndReversal() {
            line.navigating = true
            line.pointed = rightButton
            tryVerify(() => line.moving && line.x > leftButton.x && line.x < rightButton.x)
            const x = line.x
            line.pointed = backButton
            verify(!line.moving)
            compare(line.x, x)
            line.pointed = leftButton
            tryCompare(line, "x", leftButton.x)
            tryCompare(line, "opacity", 1)
            wait(100)
            compare(line.y, leftButton.y)
            verify(!crossedWhileVisible)
        }
        function test_slowJumpAndReducedMotion() {
            line.pointed = line.resting
            tryCompare(line, "opacity", 0)
            line.pointed = backButton
            compare(line.y, backButton.y)
            tryCompare(line, "opacity", 1)
            verify(!crossedWhileVisible)
            line.pointed = leftButton
            line.animate = false
            compare(line.x, leftButton.x)
            compare(line.y, leftButton.y)
            compare(line.opacity, 1)
        }
    }
}

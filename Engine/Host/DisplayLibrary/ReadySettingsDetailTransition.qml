// SPDX-License-Identifier: GPL-3.0-only
pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Effects

// Only the departing viewport lives here. The regular controls already point
// to the new document, including during rapid navigation with the bumpers.
Item {
    id: motion
    objectName: "readySettingsDetailMotion"
    required property Flickable summary
    required property Flickable document
    required property Flickable preferences
    required property ReadyProjectedPage firstPage
    required property ReadyProjectedPage secondPage
    property bool second: false
    property ReadyProjectedPage retiringPage
    property var current: null
    property var retiring: null
    property real scrollTop: 0
    property real previousTop: 0
    property real amount: 1
    property real initialOpacity: 1
    readonly property real previousOpacity: initialOpacity * (1 - amount)
    readonly property real incomingBlur: Math.min(1, (1 - amount) * 1.65)
    readonly property bool moving: dissolve.running
    enabled: false
    visible: retiring !== null
    clip: true

    function rememberPosition() {
        scrollTop = summary.visible ? summary.contentY : document.visible ? document.contentY : preferences.contentY
    }

    function releasePrevious() {
        if (retiringPage) {
            retiringPage.fields = ({})
            retiringPage.selected = -1
            retiringPage = null
        }
        retiring = null
    }

    function update(model) {
        const previous = current
        current = model
        if (!model || !previous || model.reduceMotion) {
            dissolve.stop()
            amount = 1
            releasePrevious()
            scrollTop = 0
            return
        }
        // Value changes, sensor updates and volume refreshes are not navigation.
        if (previous.page === model.page && previous.settingsTab === model.settingsTab) return
        // Continue from the stronger of the two visible layers. An interrupted
        // fade must not flash the old document back at full opacity.
        const keepFirst = moving && amount < previousOpacity
        initialOpacity = keepFirst ? previousOpacity : amount
        dissolve.stop()
        if (!keepFirst) {
            releasePrevious()
            previousTop = scrollTop
            retiring = previous
            if (previous.nativePageCoversContent && previous.nativePage) {
                retiringPage = second ? secondPage : firstPage
                second = !second
            }
        }
        scrollTop = 0
        amount = 0
        dissolve.start()
    }

    NumberAnimation {
        id: dissolve
        target: motion
        property: "amount"
        from: 0
        to: 1
        duration: 210
        easing.type: Easing.BezierSpline
        easing.bezierCurve: [0.28, 0.06, 0.22, 1, 1, 1]
        onFinished: motion.releasePrevious()
    }

    layer.enabled: visible
    layer.effect: MultiEffect {
        blurEnabled: true
        autoPaddingEnabled: false
        blurMax: 16
        blur: Math.min(1, (1 - motion.previousOpacity) * 1.65)
    }

    Loader {
        anchors.fill: parent
        active: motion.retiring !== null && !motion.retiring.nativePageCoversContent
        sourceComponent: !active ? null : motion.retiring.page === "settings-list" ? overview : fallback
    }

    Component {
        id: overview
        ReadySystemSummary {
            objectName: "retiringSummary"
            fields: motion.retiring?.settingsSummary || ({})
            contentY: motion.previousTop
            interactive: false
        }
    }
    Component {
        id: fallback
        ReadyPreferences {
            fields: motion.retiring?.preferences || ({})
            accounts: motion.retiring?.accounts || ({})
            nativePage: motion.retiring?.nativePage || ({})
            selectedTab: motion.retiring?.settingsTab || "overview"
            icons: motion.retiring?.icons || ({})
            contentY: motion.previousTop
            interactive: false
            reduceMotion: true
        }
    }
}

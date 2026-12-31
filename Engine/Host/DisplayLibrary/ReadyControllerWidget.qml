// SPDX-License-Identifier: GPL-3.0-only
pragma ComponentBehavior: Bound
import QtQuick

// Sticks, triggers and buttons of the pad in use. Places and words come with the
// page (DisplayControllerContent); `live` follows the pad at the display's pace.
Item {
    id: widget
    property var dataModel: ({})
    property var live: ({})
    property real ratio: 1

    component Words: Text {
        property real size: 11
        color: "#d6ffffff"
        font.pixelSize: Math.max(1, Math.round(size * widget.ratio))
        textFormat: Text.PlainText
        elide: Text.ElideRight
        renderType: Text.NativeRendering
    }
    component Round: Rectangle {
        property point at: Qt.point(0, 0)
        property real size: 0
        width: size
        height: size
        radius: size / 2
        x: at.x - size / 2
        y: at.y - size / 2
    }

    Repeater {
        model: (widget.dataModel.sticks || []).length
        Item {
            id: stick
            required property int index
            readonly property var place: widget.dataModel.sticks?.[index] || ({rect: {}})
            readonly property var state: widget.live.sticks?.[index] || [0, 0, 0, 0]
            readonly property bool pressed: ((widget.live.buttons || 0) >> place.bit & 1) === 1
            readonly property point center: Qt.point(place.centerX * widget.ratio, place.centerY * widget.ratio)
            readonly property real reach: place.radius * widget.ratio
            function signed(value) { return (value < 0 ? "−" : "+") + Math.abs(value).toFixed(2).replace(".", ",") }

            Round {
                at: stick.center
                size: stick.reach * 2
                color: "#40000000"
                border.width: 1.5 * widget.ratio
                border.color: stick.pressed ? "#ffffff" : "#40ffffff"
            }
            Rectangle {
                x: stick.center.x - stick.reach; y: stick.center.y
                width: stick.reach * 2; height: Math.max(1, widget.ratio)
                color: "#14ffffff"
            }
            Rectangle {
                x: stick.center.x; y: stick.center.y - stick.reach
                width: Math.max(1, widget.ratio); height: stick.reach * 2
                color: "#14ffffff"
            }
            Round {
                visible: stick.place.outer > 0
                at: stick.center
                size: stick.reach * 2 * (1 - stick.place.outer)
                color: "transparent"
                border.width: 1.5 * widget.ratio
                border.color: "#80ffffff"
            }
            Round {
                visible: stick.place.zone === "round"
                at: stick.center
                size: stick.reach * 2 * stick.place.deadzone
                color: "#24ffffff"
                border.width: 1.5 * widget.ratio
                border.color: "#99ffffff"
            }
            Repeater {
                model: stick.place.zone === "cross" ? 2 : 0
                Rectangle {
                    required property int index
                    readonly property real thin: stick.reach * 2 * stick.place.deadzone
                    width: index ? stick.reach * 1.9 : thin
                    height: index ? thin : stick.reach * 1.9
                    x: stick.center.x - width / 2
                    y: stick.center.y - height / 2
                    color: "#24ffffff"
                }
            }
            Round {
                at: Qt.point(stick.center.x + stick.state[0] * stick.reach, stick.center.y - stick.state[1] * stick.reach)
                size: 14 * widget.ratio
                color: "#ebffffff"
            }
            Round {
                at: Qt.point(stick.center.x + stick.state[2] * stick.reach, stick.center.y + stick.state[3] * stick.reach)
                size: 8 * widget.ratio
                color: "#121212"
                border.width: 1.5 * widget.ratio
                border.color: "#ffffff"
            }
            Words {
                x: stick.place.rect.x * widget.ratio
                y: stick.place.rect.y * widget.ratio
                width: stick.place.rect.width * widget.ratio
                horizontalAlignment: Text.AlignHCenter
                text: stick.place.title || ""
                size: 12
                color: "#fafafa"
                font.weight: Font.DemiBold
            }
            Words {
                x: stick.place.rect.x * widget.ratio
                y: stick.center.y + stick.reach + 6 * widget.ratio
                width: stick.place.rect.width * widget.ratio
                horizontalAlignment: Text.AlignHCenter
                text: stick.signed(stick.state[0]) + "  " + stick.signed(stick.state[1])
                font.weight: Font.Medium
                font.features: ({ "tnum": 1 })
            }
        }
    }

    Repeater {
        model: (widget.dataModel.triggers || []).length
        Item {
            id: trigger
            required property int index
            readonly property var place: widget.dataModel.triggers?.[index] || ({name: {}, bar: {}})
            readonly property real value: widget.live.triggers?.[index] || 0
            Words {
                x: trigger.place.name.x * widget.ratio
                y: trigger.place.name.y * widget.ratio
                width: trigger.place.name.width * widget.ratio
                text: trigger.place.title + "  " + Math.round(trigger.value * 100) + " %"
                font.features: ({ "tnum": 1 })
            }
            Rectangle {
                x: trigger.place.bar.x * widget.ratio
                y: trigger.place.bar.y * widget.ratio
                width: trigger.place.bar.width * widget.ratio
                height: trigger.place.bar.height * widget.ratio
                radius: height / 2
                color: "#38ffffff"
                Rectangle {
                    visible: trigger.value > 0
                    width: Math.max(height, parent.width * trigger.value)
                    height: parent.height
                    radius: height / 2
                    color: "#e8ffffff"
                }
            }
        }
    }

    Repeater {
        model: (widget.dataModel.buttons || []).length
        Rectangle {
            id: button
            required property int index
            readonly property var place: widget.dataModel.buttons?.[index] || ({rect: {}})
            readonly property bool on: ((widget.live.buttons || 0) >> place.bit & 1) === 1
            x: place.rect.x * widget.ratio
            y: place.rect.y * widget.ratio
            width: place.rect.width * widget.ratio
            height: place.rect.height * widget.ratio
            radius: 7 * widget.ratio
            color: on ? "#ebffffff" : "#665c5c5c"
            Words {
                anchors.fill: parent
                anchors.margins: 3 * widget.ratio
                horizontalAlignment: Text.AlignHCenter
                verticalAlignment: Text.AlignVCenter
                text: button.place.title || ""
                size: 10
                color: button.on ? "#000000" : "#d6ffffff"
                font.weight: Font.DemiBold
            }
        }
    }
}

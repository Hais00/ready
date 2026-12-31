// SPDX-License-Identifier: GPL-3.0-only
pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Shapes

Shape {
    width: 26
    height: 24
    ShapePath {
        strokeColor: "white"
        strokeWidth: 2.5
        fillColor: "transparent"
        capStyle: ShapePath.RoundCap
        joinStyle: ShapePath.RoundJoin
        PathSvg { path: "M12 2 L2 12 L12 22 M2 12 H25" }
    }
}

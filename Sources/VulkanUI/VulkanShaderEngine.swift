// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import CoreGraphics

/// Analytical Signed Distance Field (SDF) mathematics and procedural geometry generator.
/// Complies with strict project constraints: pure first-principles engineering with zero external UI libraries.
public struct VulkanShaderEngine {

    /// Analytical Signed Distance Field for a rounded rectangle.
    /// - Parameters:
    ///   - point: Evaluation point relative to box center.
    ///   - halfSize: Half-width and half-height of the box (width / 2, height / 2).
    ///   - radius: Corner radius in points.
    /// - Returns: Signed distance to the rounded box boundary (negative inside, positive outside).
    public static func boxSDF(point: CGPoint, halfSize: CGSize, radius: CGFloat) -> CGFloat {
        let r = min(radius, min(halfSize.width, halfSize.height))
        let qx = abs(point.x) - (halfSize.width - r)
        let qy = abs(point.y) - (halfSize.height - r)

        let exteriorLen = hypot(max(qx, 0.0), max(qy, 0.0))
        let interiorMax = min(max(qx, qy), 0.0)
        return exteriorLen + interiorMax - r
    }

    /// Evaluates smooth antialiased fill coverage using the analytical SDF distance.
    /// - Parameters:
    ///   - distance: Evaluated signed distance.
    ///   - pixelWidth: Derivative / antialiasing feather range (typically 1.0 pt).
    /// - Returns: Alpha coverage in [0.0, 1.0].
    public static func fillCoverage(distance: CGFloat, pixelWidth: CGFloat = 1.0) -> CGFloat {
        let halfW = pixelWidth * 0.5
        if distance <= -halfW { return 1.0 }
        if distance >= halfW { return 0.0 }
        return (0.5 - (distance / pixelWidth)).clamped(to: 0.0...1.0)
    }

    /// Evaluates smooth antialiased border coverage.
    /// - Parameters:
    ///   - distance: Evaluated signed distance to the box outer boundary.
    ///   - borderWidth: Border thickness in points.
    ///   - pixelWidth: Antialiasing feather width (typically 1.0 pt).
    /// - Returns: Border alpha coverage in [0.0, 1.0].
    public static func borderCoverage(distance: CGFloat, borderWidth: CGFloat, pixelWidth: CGFloat = 1.0) -> CGFloat {
        guard borderWidth > 0 else { return 0.0 }
        // Distance from center of border line (which sits at -borderWidth / 2)
        let borderDist = abs(distance + borderWidth * 0.5) - borderWidth * 0.5
        return fillCoverage(distance: borderDist, pixelWidth: pixelWidth)
    }

    /// Evaluates analytical drop shadow falloff.
    /// - Parameters:
    ///   - distance: Distance to the casting box boundary.
    ///   - blurRadius: Shadow blur standard deviation.
    /// - Returns: Shadow intensity in [0.0, 1.0].
    public static func shadowFalloff(distance: CGFloat, blurRadius: CGFloat) -> CGFloat {
        guard blurRadius > 0 else {
            return distance <= 0 ? 1.0 : 0.0
        }
        if distance <= 0 {
            return 1.0
        }
        let normalized = (distance / blurRadius).clamped(to: 0.0...1.0)
        // Smooth quadratic decay
        return (1.0 - normalized) * (1.0 - normalized)
    }

    /// Generates compact 24-byte vertices for a solid or procedural rounded box quad.
    public static func makeBoxQuad(
        rect: CGRect,
        color: UInt32,
        cornerRadius: CGFloat = 0,
        mode: UInt8 = 1,
        flags: UInt8 = 0,
        shapeID: UInt16 = 0
    ) -> [VulkanUIVertex] {
        let minX = Float(rect.minX)
        let minY = Float(rect.minY)
        let maxX = Float(rect.maxX)
        let maxY = Float(rect.maxY)

        let isRounded: UInt8 = cornerRadius > 0 ? 1 : 0
        let effectiveFlags = flags | isRounded

        return [
            VulkanUIVertex(x: minX, y: minY, u: 0, v: 0, color: color, mode: mode, flags: effectiveFlags, shapeID: shapeID),
            VulkanUIVertex(x: maxX, y: minY, u: 1, v: 0, color: color, mode: mode, flags: effectiveFlags, shapeID: shapeID),
            VulkanUIVertex(x: maxX, y: maxY, u: 1, v: 1, color: color, mode: mode, flags: effectiveFlags, shapeID: shapeID),
            VulkanUIVertex(x: minX, y: maxY, u: 0, v: 1, color: color, mode: mode, flags: effectiveFlags, shapeID: shapeID),
        ]
    }

    /// Generates compact 24-byte vertices for a textured quad (e.g., game artwork cover).
    public static func makeTexturedQuad(
        rect: CGRect,
        uvRect: CGRect = CGRect(x: 0, y: 0, width: 1, height: 1),
        tint: UInt32 = 0xFFFFFFFF,
        flags: UInt8 = 0,
        shapeID: UInt16 = 0
    ) -> [VulkanUIVertex] {
        let minX = Float(rect.minX)
        let minY = Float(rect.minY)
        let maxX = Float(rect.maxX)
        let maxY = Float(rect.maxY)

        let u0 = Float(uvRect.minX)
        let v0 = Float(uvRect.minY)
        let u1 = Float(uvRect.maxX)
        let v1 = Float(uvRect.maxY)

        return [
            VulkanUIVertex(x: minX, y: minY, u: u0, v: v0, color: tint, mode: 0, flags: flags, shapeID: shapeID),
            VulkanUIVertex(x: maxX, y: minY, u: u1, v: v0, color: tint, mode: 0, flags: flags, shapeID: shapeID),
            VulkanUIVertex(x: maxX, y: maxY, u: u1, v: v1, color: tint, mode: 0, flags: flags, shapeID: shapeID),
            VulkanUIVertex(x: minX, y: maxY, u: u0, v: v1, color: tint, mode: 0, flags: flags, shapeID: shapeID),
        ]
    }

    /// Generates 6 indices for two counter-clockwise triangles forming a quad.
    public static func makeQuadIndices(baseVertex: UInt32) -> [UInt32] {
        [
            baseVertex, baseVertex + 1, baseVertex + 2,
            baseVertex, baseVertex + 2, baseVertex + 3
        ]
    }
}

private extension Comparable {
    func clamped(to limits: ClosedRange<Self>) -> Self {
        min(max(self, limits.lowerBound), limits.upperBound)
    }
}

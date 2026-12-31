// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import CoreGraphics
import AppKit
import CoreText

/// Action or event emitted when an interactive scene graph element is triggered.
public enum VulkanUIAction: Equatable, Sendable {
    case navigate(section: String)
    case selectGame(gameID: String)
    case launchGame(gameID: String)
    case openOptions(gameID: String)
    case performSearch(query: String)
    case toggleSetting(key: String, value: Bool)
    case selectTab(index: Int)
    case dismissModal
    case custom(name: String, payload: String?)
}

/// Interactive state of a scene graph element.
public struct VulkanInteractionState: Equatable, Sendable {
    public var isHovered: Bool = false
    public var isPressed: Bool = false
    public var isFocused: Bool = false
    public var isSelected: Bool = false

    public init(
        isHovered: Bool = false,
        isPressed: Bool = false,
        isFocused: Bool = false,
        isSelected: Bool = false
    ) {
        self.isHovered = isHovered
        self.isPressed = isPressed
        self.isFocused = isFocused
        self.isSelected = isSelected
    }
}

/// A node in the retained 2D Vulkan UI Scene Graph.
public final class VulkanNode {
    public let id: String
    public var frame: CGRect
    public var cornerRadius: CGFloat
    public var backgroundColor: UInt32?
    public var borderColor: UInt32?
    public var borderWidth: CGFloat
    public var shadowColor: UInt32?
    public var shadowBlur: CGFloat
    public var shadowOffset: CGSize

    public var text: String?
    public var fontSize: CGFloat
    public var isBoldText: Bool
    public var textColor: UInt32

    public var textureID: UInt32?
    public var textureUV: CGRect

    public var isHidden: Bool = false
    public var clipsToBounds: Bool = false
    public var isInteractive: Bool = false
    public var action: VulkanUIAction?

    public var interactionState: VulkanInteractionState = VulkanInteractionState()

    public private(set) weak var parent: VulkanNode?
    public private(set) var children: [VulkanNode] = []

    public init(
        id: String,
        frame: CGRect = .zero,
        cornerRadius: CGFloat = 0,
        backgroundColor: UInt32? = nil,
        borderColor: UInt32? = nil,
        borderWidth: CGFloat = 0,
        shadowColor: UInt32? = nil,
        shadowBlur: CGFloat = 0,
        shadowOffset: CGSize = .zero,
        text: String? = nil,
        fontSize: CGFloat = 14,
        isBoldText: Bool = false,
        textColor: UInt32 = 0xFFFFFFFF,
        textureID: UInt32? = nil,
        textureUV: CGRect = CGRect(x: 0, y: 0, width: 1, height: 1),
        clipsToBounds: Bool = false,
        isInteractive: Bool = false,
        action: VulkanUIAction? = nil
    ) {
        self.id = id
        self.frame = frame
        self.cornerRadius = cornerRadius
        self.backgroundColor = backgroundColor
        self.borderColor = borderColor
        self.borderWidth = borderWidth
        self.shadowColor = shadowColor
        self.shadowBlur = shadowBlur
        self.shadowOffset = shadowOffset
        self.text = text
        self.fontSize = fontSize
        self.isBoldText = isBoldText
        self.textColor = textColor
        self.textureID = textureID
        self.textureUV = textureUV
        self.clipsToBounds = clipsToBounds
        self.isInteractive = isInteractive
        self.action = action
    }

    public func addChild(_ child: VulkanNode) {
        child.parent = self
        children.append(child)
    }

    public func removeAllChildren() {
        for child in children {
            child.parent = nil
        }
        children.removeAll()
    }

    public func hitTest(point: CGPoint, origin: CGPoint = .zero) -> VulkanNode? {
        guard !isHidden else { return nil }
        let absoluteOrigin = CGPoint(x: origin.x + frame.origin.x, y: origin.y + frame.origin.y)
        let absoluteRect = CGRect(origin: absoluteOrigin, size: frame.size)

        guard absoluteRect.contains(point) else { return nil }

        // Test children in reverse (topmost first)
        for child in children.reversed() {
            if let hit = child.hitTest(point: point, origin: absoluteOrigin) {
                return hit
            }
        }

        return isInteractive ? self : nil
    }
}

/// The Scene Graph compiler producing vertex and index buffers for the Vulkan rendering pipeline.
public final class VulkanSceneGraph {
    public let root: VulkanNode
    public let fontAtlas: VulkanFontAtlas

    public init(rootID: String = "root", fontAtlas: VulkanFontAtlas = VulkanFontAtlas()) {
        self.root = VulkanNode(id: rootID)
        self.fontAtlas = fontAtlas
    }

    /// Emits all vertex and draw batch data for the scene graph bounded by window dimensions.
    public func compile(viewportSize: CGSize) -> (vertices: [VulkanUIVertex], indices: [UInt32], batches: [VulkanUIDrawBatch]) {
        root.frame = CGRect(origin: .zero, size: viewportSize)

        var vertices: [VulkanUIVertex] = []
        var indices: [UInt32] = []
        var batches: [VulkanUIDrawBatch] = []

        var scissorStack: [CGRect] = [CGRect(origin: .zero, size: viewportSize)]

        compileNode(
            node: root,
            origin: .zero,
            scissorStack: &scissorStack,
            vertices: &vertices,
            indices: &indices,
            batches: &batches
        )

        return (vertices, indices, batches)
    }

    private func compileNode(
        node: VulkanNode,
        origin: CGPoint,
        scissorStack: inout [CGRect],
        vertices: inout [VulkanUIVertex],
        indices: inout [UInt32],
        batches: inout [VulkanUIDrawBatch]
    ) {
        guard !node.isHidden else { return }

        let absOrigin = CGPoint(x: origin.x + node.frame.origin.x, y: origin.y + node.frame.origin.y)
        let absRect = CGRect(origin: absOrigin, size: node.frame.size)
        guard let currentScissor = scissorStack.last else { return }

        // Skip completely clipped nodes
        guard absRect.intersects(currentScissor) else { return }

        let startBatchVertexIndex = UInt32(vertices.count)
        let startBatchIndex = UInt32(indices.count)

        // 1. Draw Drop Shadow (if present)
        if let shadowColor = node.shadowColor, node.shadowBlur > 0 {
            let shadowRect = absRect.offsetBy(dx: node.shadowOffset.width, dy: node.shadowOffset.height)
                .insetBy(dx: -node.shadowBlur, dy: -node.shadowBlur)
            let baseV = UInt32(vertices.count)
            vertices.append(contentsOf: VulkanShaderEngine.makeBoxQuad(
                rect: shadowRect,
                color: shadowColor,
                cornerRadius: node.cornerRadius + node.shadowBlur,
                mode: 3 // Mode 3: Drop Shadow
            ))
            indices.append(contentsOf: VulkanShaderEngine.makeQuadIndices(baseVertex: baseV))
        }

        // 2. Draw Background Quad (Procedural Rounded Box)
        if let bgColor = node.backgroundColor {
            let baseV = UInt32(vertices.count)
            vertices.append(contentsOf: VulkanShaderEngine.makeBoxQuad(
                rect: absRect,
                color: bgColor,
                cornerRadius: node.cornerRadius,
                mode: 1 // Mode 1: Procedural SDF Box
            ))
            indices.append(contentsOf: VulkanShaderEngine.makeQuadIndices(baseVertex: baseV))
        }

        // 3. Draw Textured Quad (e.g. Artwork cover)
        if let texID = node.textureID {
            let baseV = UInt32(vertices.count)
            vertices.append(contentsOf: VulkanShaderEngine.makeTexturedQuad(
                rect: absRect,
                uvRect: node.textureUV,
                tint: 0xFFFFFFFF
            ))
            indices.append(contentsOf: VulkanShaderEngine.makeQuadIndices(baseVertex: baseV))
        }

        // 4. Draw Border (if present)
        if let borderColor = node.borderColor, node.borderWidth > 0 {
            let baseV = UInt32(vertices.count)
            vertices.append(contentsOf: VulkanShaderEngine.makeBoxQuad(
                rect: absRect,
                color: borderColor,
                cornerRadius: node.cornerRadius,
                mode: 1, // Mode 1: Procedural SDF Box with border flag
                flags: 2 // Bit 1: Border
            ))
            indices.append(contentsOf: VulkanShaderEngine.makeQuadIndices(baseVertex: baseV))
        }

        // 5. Draw Text Glyphs
        if let text = node.text, !text.isEmpty {
            var cursorX = absRect.minX
            let baselineY = absRect.midY + node.fontSize * 0.35

            for char in text {
                let glyph = fontAtlas.glyph(for: char, fontSize: node.fontSize, bold: node.isBoldText)
                if glyph.size.width > 0 && glyph.size.height > 0 {
                    let glyphRect = CGRect(
                        x: cursorX + glyph.bearing.x,
                        y: baselineY - glyph.bearing.y - glyph.size.height,
                        width: glyph.size.width,
                        height: glyph.size.height
                    )
                    let baseV = UInt32(vertices.count)
                    let quad = VulkanShaderEngine.makeTexturedQuad(
                        rect: glyphRect,
                        uvRect: glyph.uvRect,
                        tint: node.textColor
                    )
                    // Mark mode 2 = Font Glyph
                    var glyphQuad = quad
                    for i in 0..<glyphQuad.count {
                        glyphQuad[i].mode = 2
                    }
                    vertices.append(contentsOf: glyphQuad)
                    indices.append(contentsOf: VulkanShaderEngine.makeQuadIndices(baseVertex: baseV))
                }
                cursorX += glyph.advance
            }
        }

        let quadIndicesCount = UInt32(indices.count) - startBatchIndex
        if quadIndicesCount > 0 {
            batches.append(VulkanUIDrawBatch(
                vertexOffset: startBatchVertexIndex,
                vertexCount: UInt32(vertices.count) - startBatchVertexIndex,
                indexOffset: startBatchIndex,
                indexCount: quadIndicesCount,
                textureID: node.textureID ?? 0,
                scissorRect: currentScissor
            ))
        }

        // Manage Scissor for clipping containers
        var nextScissor = currentScissor
        if node.clipsToBounds {
            nextScissor = currentScissor.intersection(absRect)
            scissorStack.append(nextScissor)
        }

        // Traverse children
        for child in node.children {
            compileNode(
                node: child,
                origin: absOrigin,
                scissorStack: &scissorStack,
                vertices: &vertices,
                indices: &indices,
                batches: &batches
            )
        }

        if node.clipsToBounds {
            scissorStack.removeLast()
        }
    }

    public static func cgColor(from hex: UInt32) -> CGColor {
        let a = CGFloat((hex >> 24) & 0xFF) / 255.0
        let r = CGFloat((hex >> 16) & 0xFF) / 255.0
        let g = CGFloat((hex >> 8) & 0xFF) / 255.0
        let b = CGFloat(hex & 0xFF) / 255.0
        return CGColor(red: r, green: g, blue: b, alpha: a)
    }

    /// Renders the scene graph directly into a 2D graphics context.
    public func render(in cg: CGContext, viewportSize: CGSize) {
        root.frame = CGRect(origin: .zero, size: viewportSize)
        renderNode(node: root, origin: .zero, in: cg)
    }

    private func renderNode(node: VulkanNode, origin: CGPoint, in cg: CGContext) {
        guard !node.isHidden else { return }

        let absOrigin = CGPoint(x: origin.x + node.frame.origin.x, y: origin.y + node.frame.origin.y)
        let absRect = CGRect(origin: absOrigin, size: node.frame.size)

        cg.saveGState()

        if node.clipsToBounds {
            if node.cornerRadius > 0 {
                let clipPath = CGPath(roundedRect: absRect, cornerWidth: node.cornerRadius, cornerHeight: node.cornerRadius, transform: nil)
                cg.addPath(clipPath)
                cg.clip()
            } else {
                cg.clip(to: absRect)
            }
        }

        // 1. Drop Shadow
        if let shadowHex = node.shadowColor, node.shadowBlur > 0 {
            cg.saveGState()
            cg.setShadow(
                offset: node.shadowOffset,
                blur: node.shadowBlur,
                color: Self.cgColor(from: shadowHex)
            )
            if let bgHex = node.backgroundColor {
                cg.setFillColor(Self.cgColor(from: bgHex))
                let path = CGPath(roundedRect: absRect, cornerWidth: node.cornerRadius, cornerHeight: node.cornerRadius, transform: nil)
                cg.addPath(path)
                cg.fillPath()
            }
            cg.restoreGState()
        }

        // 2. Background
        if let bgHex = node.backgroundColor, (node.shadowColor == nil || node.shadowBlur == 0) {
            cg.setFillColor(Self.cgColor(from: bgHex))
            if node.cornerRadius > 0 {
                let path = CGPath(roundedRect: absRect, cornerWidth: node.cornerRadius, cornerHeight: node.cornerRadius, transform: nil)
                cg.addPath(path)
                cg.fillPath()
            } else {
                cg.fill(absRect)
            }
        }

        // 3. Border
        if let borderHex = node.borderColor, node.borderWidth > 0 {
            cg.setStrokeColor(Self.cgColor(from: borderHex))
            cg.setLineWidth(node.borderWidth)
            let insetRect = absRect.insetBy(dx: node.borderWidth / 2, dy: node.borderWidth / 2)
            if node.cornerRadius > 0 {
                let r = max(0, node.cornerRadius - node.borderWidth / 2)
                let path = CGPath(roundedRect: insetRect, cornerWidth: r, cornerHeight: r, transform: nil)
                cg.addPath(path)
                cg.strokePath()
            } else {
                cg.stroke(insetRect)
            }
        }

        // 4. Text
        if let text = node.text, !text.isEmpty {
            cg.saveGState()
            let font = node.isBoldText ? NSFont.boldSystemFont(ofSize: node.fontSize) : NSFont.systemFont(ofSize: node.fontSize)
            let color = NSColor(cgColor: Self.cgColor(from: node.textColor)) ?? NSColor.white
            let attrs: [NSAttributedString.Key: Any] = [
                .font: font,
                .foregroundColor: color
            ]
            let str = NSAttributedString(string: text, attributes: attrs)
            let textSize = str.size()
            let textX = absRect.minX + max(0, (absRect.width - textSize.width) / 2)
            let textY = absRect.minY + max(0, (absRect.height - textSize.height) / 2)

            let alignLeft = (node.frame.width > 200 && !node.isInteractive)
            let drawX = alignLeft ? (absRect.minX + 8) : textX

            let line = CTLineCreateWithAttributedString(str as CFAttributedString)
            cg.textPosition = CGPoint(x: drawX, y: textY + node.fontSize * 0.75)
            CTLineDraw(line, cg)
            cg.restoreGState()
        }

        // 5. Children
        for child in node.children {
            renderNode(node: child, origin: absOrigin, in: cg)
        }

        cg.restoreGState()
    }
}

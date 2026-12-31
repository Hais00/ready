// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import CoreGraphics
import CoreText

/// Metric and UV mapping information for a cached glyph in the atlas.
public struct VulkanGlyphInfo: Equatable, Sendable {
    public let character: Character
    public let fontSize: CGFloat
    public let isBold: Bool
    public let uvRect: CGRect
    public let size: CGSize
    public let bearing: CGPoint
    public let advance: CGFloat

    public init(
        character: Character,
        fontSize: CGFloat,
        isBold: Bool,
        uvRect: CGRect,
        size: CGSize,
        bearing: CGPoint,
        advance: CGFloat
    ) {
        self.character = character
        self.fontSize = fontSize
        self.isBold = isBold
        self.uvRect = uvRect
        self.size = size
        self.bearing = bearing
        self.advance = advance
    }
}

/// Dynamic CoreText shelf-packed glyph texture atlas (`R8_UNORM`, 2048x2048)
/// for rendering native SF Pro crisp typography in Vulkan.
public final class VulkanFontAtlas {
    public let atlasWidth: Int
    public let atlasHeight: Int
    private let padding: Int = 2

    private let lock = NSLock()
    private var pixelBuffer: [UInt8]
    private var glyphCache: [String: VulkanGlyphInfo] = [:]

    // Shelf packing state
    private var currentX: Int = 2
    private var currentY: Int = 2
    private var currentShelfHeight: Int = 0

    public var isDirty: Bool = false

    public init(width: Int = 2048, height: Int = 2048) {
        self.atlasWidth = width
        self.atlasHeight = height
        self.pixelBuffer = [UInt8](repeating: 0, count: width * height)

        prewarmCommonGlyphs()
    }

    /// Access raw R8 pixel data for Vulkan texture upload.
    public func withPixelBuffer<R>(_ body: (UnsafeBufferPointer<UInt8>) throws -> R) rethrows -> R {
        lock.lock()
        defer { lock.unlock() }
        return try pixelBuffer.withUnsafeBufferPointer(body)
    }

    /// Retrieves or dynamically rasterizes a glyph into the atlas.
    public func glyph(for char: Character, fontSize: CGFloat, bold: Bool = false) -> VulkanGlyphInfo {
        lock.lock()
        defer { lock.unlock() }

        let key = "\(char)_\(Int(fontSize))_\(bold ? 1 : 0)"
        if let existing = glyphCache[key] {
            return existing
        }

        let newGlyph = rasterizeAndPack(char: char, fontSize: fontSize, bold: bold)
        glyphCache[key] = newGlyph
        isDirty = true
        return newGlyph
    }

    /// Prewarms the atlas with ASCII and Latin-1 common characters for standard Ready font sizes (14, 16, 18, 23).
    private func prewarmCommonGlyphs() {
        let asciiCharacters = " !\"#$%&'()*+,-./0123456789:;<=>?@ABCDEFGHIJKLMNOPQRSTUVWXYZ[\\]^_`abcdefghijklmnopqrstuvwxyz{|}~"
        let sizes: [(CGFloat, Bool)] = [
            (14.0, false),
            (14.0, true),
            (16.0, true),
            (18.0, true),
            (23.0, true)
        ]

        for (size, bold) in sizes {
            for char in asciiCharacters {
                let key = "\(char)_\(Int(size))_\(bold ? 1 : 0)"
                let info = rasterizeAndPack(char: char, fontSize: size, bold: bold)
                glyphCache[key] = info
            }
        }
    }

    private func rasterizeAndPack(char: Character, fontSize: CGFloat, bold: Bool) -> VulkanGlyphInfo {
        let fontName = bold ? ".SFNS-Bold" : ".SFNS-Regular"
        let font = CTFontCreateWithName(fontName as CFString, fontSize, nil)

        let str = String(char) as CFString
        var glyphs = [CGGlyph](repeating: 0, count: 1)
        var chars = [UniChar](repeating: 0, count: 1)
        CFStringGetCharacters(str, CFRangeMake(0, 1), &chars)
        CTFontGetGlyphsForCharacters(font, &chars, &glyphs, 1)

        var advances = [CGSize](repeating: .zero, count: 1)
        CTFontGetAdvancesForGlyphs(font, .horizontal, &glyphs, &advances, 1)
        let advance = advances[0].width

        var bounds = [CGRect](repeating: .zero, count: 1)
        CTFontGetBoundingRectsForGlyphs(font, .horizontal, &glyphs, &bounds, 1)
        let glyphBounds = bounds[0]

        let glyphW = max(Int(ceil(glyphBounds.width)), 1)
        let glyphH = max(Int(ceil(glyphBounds.height)), 1)

        // Shelf packing allocation
        if currentX + glyphW + padding >= atlasWidth {
            // Move to next shelf
            currentY += currentShelfHeight + padding
            currentX = padding
            currentShelfHeight = 0
        }

        let allocX = currentX
        let allocY = currentY

        currentX += glyphW + padding
        currentShelfHeight = max(currentShelfHeight, glyphH)

        // Render glyph into temporary 8-bit grayscale context
        let colorSpace = CGColorSpaceCreateDeviceGray()
        if let context = CGContext(
            data: nil,
            width: glyphW,
            height: glyphH,
            bitsPerComponent: 8,
            bytesPerRow: glyphW,
            space: colorSpace,
            bitmapInfo: CGImageAlphaInfo.none.rawValue
        ) {
            context.setAllowsAntialiasing(true)
            context.setShouldAntialias(true)
            context.setFillColor(gray: 1.0, alpha: 1.0)

            var position = CGPoint(x: -glyphBounds.origin.x, y: -glyphBounds.origin.y)
            CTFontDrawGlyphs(font, &glyphs, &position, 1, context)

            if let renderedData = context.data {
                let src = renderedData.bindMemory(to: UInt8.self, capacity: glyphW * glyphH)
                for row in 0..<glyphH {
                    let destOffset = (allocY + row) * atlasWidth + allocX
                    let srcOffset = row * glyphW
                    for col in 0..<glyphW {
                        pixelBuffer[destOffset + col] = src[srcOffset + col]
                    }
                }
            }
        }

        let u0 = CGFloat(allocX) / CGFloat(atlasWidth)
        let v0 = CGFloat(allocY) / CGFloat(atlasHeight)
        let u1 = CGFloat(allocX + glyphW) / CGFloat(atlasWidth)
        let v1 = CGFloat(allocY + glyphH) / CGFloat(atlasHeight)

        return VulkanGlyphInfo(
            character: char,
            fontSize: fontSize,
            isBold: bold,
            uvRect: CGRect(x: u0, y: v0, width: u1 - u0, height: v1 - v0),
            size: CGSize(width: glyphW, height: glyphH),
            bearing: CGPoint(x: glyphBounds.origin.x, y: glyphBounds.origin.y),
            advance: advance
        )
    }
}

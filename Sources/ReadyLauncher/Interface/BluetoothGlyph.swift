// SPDX-License-Identifier: GPL-3.0-only
import AppKit

/// SF Symbols has no Bluetooth sign. This one is drawn with the proportions and
/// the medium weight of the symbols beside it.
extension HeaderGlyph {
  static let bluetooth = "bluetooth", bluetoothOff = "bluetooth.slash"

  static func rune(_ size: CGFloat, _ tint: NSColor, slashed: Bool) -> NSImage {
    let side = size * 1.3
    return NSImage(size: NSSize(width: side, height: side), flipped: true) { _ in
      guard let c = NSGraphicsContext.current?.cgContext else { return false }
      let x = side / 2, y = side / 2, high = size * 0.44, wide = size * 0.24
      c.setLineCap(.round)
      c.setLineJoin(.round)
      c.setLineWidth(size * 0.1)
      c.setStrokeColor(tint.cgColor)
      // One layer: the strokes cross, and a translucent tint must not add up.
      c.beginTransparencyLayer(auxiliaryInfo: nil)
      c.addLines(between: [
        CGPoint(x: x - wide, y: y - high / 2), CGPoint(x: x + wide, y: y + high / 2), CGPoint(x: x, y: y + high),
        CGPoint(x: x, y: y - high), CGPoint(x: x + wide, y: y - high / 2), CGPoint(x: x - wide, y: y + high / 2),
      ])
      c.strokePath()
      if slashed {
        let slash = [CGPoint(x: x - size * 0.42, y: y - size * 0.4), CGPoint(x: x + size * 0.42, y: y + size * 0.4)]
        c.setBlendMode(.clear)
        c.setLineWidth(size * 0.27)
        c.addLines(between: slash)
        c.strokePath()
        c.setBlendMode(.normal)
        c.setLineWidth(size * 0.1)
        c.addLines(between: slash)
        c.strokePath()
      }
      c.endTransparencyLayer()
      return true
    }
  }
}

// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import QuartzCore

/// A part of the header with its shadow, on whole pixels of the canvas: as a
/// layer it is what the raster of the header would have there.
struct HeaderPicture {
  let image: CGImage
  /// In the canvas.
  let frame: CGRect

  static func draw(_ area: CGRect, scale: CGFloat, _ body: () -> Void) -> HeaderPicture? {
    let left = (area.minX * scale).rounded(.down), top = (area.minY * scale).rounded(.down)
    let wide = (area.maxX * scale).rounded(.up) - left, high = (area.maxY * scale).rounded(.up) - top
    guard scale > 0, let raster = CanvasRaster(width: Int(wide), height: Int(high)) else { return nil }
    let frame = CGRect(x: left / scale, y: top / scale, width: wide / scale, height: high / scale)
    raster.draw(logicalSize: frame.size, scale: scale) { cg in
      cg.translateBy(x: -frame.minX, y: -frame.minY)
      HeaderTools.shadow(cg)
      body()
    }
    return raster.context.makeImage().map { .init(image: $0, frame: frame) }
  }

  static func glyph(_ symbol: String, at middle: CGPoint, alpha: CGFloat = 1, scale: CGFloat) -> HeaderPicture? {
    draw(CGRect(x: middle.x - 28, y: middle.y - 28, width: 56, height: 56), scale: scale) {
      HeaderGlyph.draw(symbol, at: middle, tint: NSColor(white: 1, alpha: alpha))
    }
  }
}

/// The header's icons and its clock, each a layer that is always there. An open
/// panel takes these same layers over its blur: the pressed icon goes with it,
/// the others give their place away. Nothing is there twice, and nothing waits
/// for a new raster of the page, so that nothing flashes or jumps.
@MainActor final class HeaderToolLayers {
  private struct Look: Equatable {
    let text: String
    let middle: CGPoint
    var alpha: CGFloat = 1
    let scale: CGFloat
  }
  private final class Part: CALayer {
    var look: Look?
  }

  let layer = CALayer()
  private var parts = [String: Part]()
  private static let clock = "clock"
  /// The icon that is in its panel, and whether the others have made room.
  private(set) var taken: HeaderTools.Tool?
  private(set) var away = false

  init() {
    layer.name = "Ready.headerTools"
    // Over the page, below the time of a recording.
    layer.zPosition = 100.5
  }

  /// CONVERT turns the canvas's coordinates into those of PARENT. Without
  /// RECORD the recording button stands in the place of that icon.
  func present(_ header: HeaderTools, bluetoothOff: Bool, record: Bool, recordEnabled: Bool, clock: String, in parent: CALayer,
               scale: CGFloat, slide: CGFloat, opacity: CGFloat, convert: (CGRect) -> CGRect) {
    CATransaction.begin()
    CATransaction.setDisableActions(true)
    defer { CATransaction.commit() }
    if layer.superlayer !== parent { parent.addSublayer(layer) }
    let left = max(0, header.left - 24)
    let place = convert(CGRect(x: left, y: 0, width: header.width - left, height: 104))
    layer.setAffineTransform(.identity)
    layer.frame = place
    layer.setAffineTransform(CGAffineTransform(translationX: 0, y: slide))
    layer.opacity = Float(opacity)
    // A header that leaves dissolves into a blur, as its tabs.
    let clarity = 0.35 + 0.65 * opacity
    layer.setGaussianBlur(opacity > 0 && opacity < 1 ? 8 * (1 - clarity * clarity) : 0)

    var wanted = Set([Self.clock])
    for tool in header.tools where tool != .record || record {
      wanted.insert(tool.id)
      let rect = header.frame(tool), middle = CGPoint(x: rect.midX, y: rect.midY)
      show(tool.id, .init(text: tool.symbol(bluetoothOff: bluetoothOff), middle: middle, alpha: tool != .record || recordEnabled ? 1 : 0.34, scale: scale),
           from: place.origin, convert) { HeaderPicture.glyph($0.text, at: $0.middle, alpha: $0.alpha, scale: $0.scale) }
    }
    let label = HeaderTools.label(clock), size = label.size(), origin = header.clockOrigin(size)
    show(Self.clock, .init(text: clock, middle: CGPoint(x: origin.x + size.width / 2, y: origin.y + size.height / 2), scale: scale), from: place.origin, convert) { _ in
      HeaderPicture.draw(CGRect(origin: origin, size: size).insetBy(dx: -14, dy: -14), scale: scale) { label.draw(at: origin) }
    }
    for (id, part) in parts where !wanted.contains(id) { part.removeFromSuperlayer(); parts[id] = nil }
  }

  private func show(_ id: String, _ look: Look, from origin: CGPoint, _ convert: (CGRect) -> CGRect, _ draw: (Look) -> HeaderPicture?) {
    let part = parts[id] ?? Part()
    if part.superlayer == nil {
      parts[id] = part
      layer.addSublayer(part)
      part.opacity = hides(id) ? 0 : 1
    }
    guard part.look != look, let picture = draw(look) else { return }
    part.look = look
    part.contents = picture.image
    part.contentsScale = look.scale
    part.frame = convert(picture.frame).offsetBy(dx: -origin.x, dy: -origin.y)
  }
  private func hides(_ id: String) -> Bool { away || id == taken?.id }

  func reset() {
    layer.removeFromSuperlayer()
    parts.values.forEach { $0.removeFromSuperlayer() }
    parts = [:]
  }

  /// The panel of TOOL opens: it shows that icon itself, from now on.
  func leave(with tool: HeaderTools.Tool, animate: Bool, still: Bool) {
    taken = tool
    parts[tool.id].map { $0.removeAllAnimations(); $0.opacity = 0 }
    turn(away: true, after: 0, duration: animate ? still ? 0.15 : ControlStage.yield : 0)
  }
  /// The panel leaves. Its icon is still on its way.
  func comeBack(animate: Bool, still: Bool) {
    turn(away: false, after: still ? 0 : ControlStage.gather - ControlStage.resume - 0.05, duration: animate ? still ? 0.15 : ControlStage.resume : 0)
  }
  /// That icon is where it was.
  func complete() {
    guard let tool = taken else { return }
    taken = nil
    parts[tool.id]?.opacity = away ? 0 : 1
  }

  private func turn(away: Bool, after delay: Double, duration: Double) {
    self.away = away
    for (id, part) in parts where id != taken?.id {
      let from = part.presentation()?.opacity ?? part.opacity
      part.opacity = away ? 0 : 1
      if duration > 0 { ControlStage.animate(part, "opacity", from: CGFloat(from), to: away ? 0 : 1, after: delay, duration: duration, timing: ControlStage.out) }
      else { part.removeAllAnimations() }
    }
  }
}

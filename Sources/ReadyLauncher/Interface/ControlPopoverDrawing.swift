// SPDX-License-Identifier: GPL-3.0-only
import CoreGraphics
import CoreText
import Foundation
import LauncherCore

/// Logical points measured from the top right of either library. The same
/// raster and hit rectangles drive the canvas and the external Qt scene.
enum ControlPanel: String, CaseIterable {
  case audio, bluetooth, wifi
  var tool: HeaderTools.Tool {
    switch self {
    case .audio: return .audio
    case .bluetooth: return .bluetooth
    case .wifi: return .wifi
    }
  }
  /// Its icon in the header. WIDTH is that of the interface, on the Mac or on the monitor.
  func headerRect(width: CGFloat) -> CGRect { HeaderTools(width: width, playback: false).frame(tool) }
  var toolbarID: String { "toolbar." + rawValue }
}

enum ControlItem: Equatable {
  case device(Bool)
  case volume(Bool)
  case mute(Bool)
  case choice(Int)
  case back
  case power, otherNetworks, authorize, password, join, previous, next
  case bluetooth(BluetoothItem)
}

struct ControlHit {
  let item: ControlItem
  let rect: CGRect
}

/// What comes out of an icon: no card, only its elements. They have the place of
/// the header's tools, from the clock to the last icon, and what is below it.
struct ControlFrame {
  /// At either side of the elements, for the ring of the focused one.
  static let margin: CGFloat = 36
  /// The line of the pressed icon, in the raster.
  static let row: CGFloat = 47
  /// The top of the raster, for an icon in the middle of the usual header.
  static let top: CGFloat = HeaderTools.center - row
  /// In an interface as wide as WIDTH.
  func origin(width: CGFloat) -> CGPoint {
    CGPoint(x: width - right, y: Self.top + ControlPanel.wifi.headerRect(width: width).midY - HeaderTools.center)
  }

  /// The page is out of focus, and a little darker, behind all of the elements
  /// alike, up to the top and the right edge. Only outside of them it is sharp
  /// again little by little, over BESIDE and UNDER. In the canvas:
  static let beside: CGFloat = 104, under: CGFloat = 104
  func zone(width: CGFloat) -> CGRect {
    let origin = origin(width: width), left = origin.x + Self.margin - Self.beside
    return CGRect(x: left, y: 0, width: width - left, height: origin.y + body.maxY + Self.under)
  }

  /// A strip of the raster that arrives on its own. A name that was not there
  /// before is something new.
  struct Element: Equatable, Encodable {
    /// The way it arrives: out of the icon to either side, or from above.
    enum Side: Int, Encodable { case left = -1, below, right }
    let id: String
    let side: Side
    let left, top, width, height: Double
    var rect: CGRect { CGRect(x: left, y: top, width: width, height: height) }
  }

  let image: CGImage
  let body: CGRect
  let hits: [ControlHit]
  let elements: [Element]
  /// Where the pressed icon goes: between its name and its switch.
  let icon: CGFloat
  var iconRect: CGRect { CGRect(x: icon - 14, y: Self.row - 22, width: 28, height: 44) }
  let size: CGSize
  /// From the raster's left edge to the right edge of the interface.
  var right: CGFloat { size.width - Self.margin + HeaderTools.clockEnd }
  func hit(_ p: CGPoint) -> ControlItem? { hits.first { $0.rect.contains(p) }?.item }
}

final class ControlPopoverDrawing {
  let c: CGContext
  private let body: CGRect
  private let size: CGSize
  private var cuts = [(id: String, top: CGFloat)]()
  /// What stands beside the icon.
  private var beside = [ControlFrame.Element]()
  private var icon: CGFloat
  /// The width of the elements, and where they end.
  let span: CGFloat
  private var end: CGFloat { ControlFrame.margin + span }
  /// What is below the heading of an inner page is that much lower.
  private let shift: CGFloat
  private static let headingHeight: CGFloat = 26
  private(set) var hits = [ControlHit]()
  let highlight: ControlItem?
  let ink = ReadyControlStyle.text.cgColor
  let muted = ReadyControlStyle.note.cgColor
  let accent = ReadySettingsDrawing.accent
  let dark = ReadyControlStyle.dark.cgColor
  /// Where something is typed or read.
  let well = CGColor(gray: 0, alpha: 0.34)
  static let rowHeight: CGFloat = 44, rowPitch: CGFloat = 50, rowRadius: CGFloat = 13

  /// `scale` is in pixels per point of the screen that shows the panel. HEADING
  /// is the title of an inner page, above what HEIGHT has room for.
  init?(height: CGFloat, heading: String? = nil, highlight: ControlItem?, span: CGFloat = 266, scale: CGFloat = 2) {
    self.highlight = highlight
    self.span = span
    let width = span + 2 * ControlFrame.margin
    icon = width / 2
    shift = heading == nil ? 0 : Self.headingHeight
    let height = height + shift
    body = CGRect(x: 18, y: 22, width: span + 36, height: height)
    let w = Int((width * scale).rounded(.up))
    let h = Int((CGFloat(Int((height + 44) * 2)) / 2 * scale).rounded(.up))
    size = CGSize(width: width, height: CGFloat(Int((height + 44) * 2)) / 2)
    guard let space = CGColorSpace(name: CGColorSpace.sRGB),
      let ctx = CGContext(
        data: nil, width: w, height: h, bitsPerComponent: 8, bytesPerRow: w * 4,
        space: space, bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue)
    else { return nil }
    c = ctx
    c.translateBy(x: 0, y: CGFloat(h))
    c.scaleBy(x: CGFloat(w) / size.width, y: -CGFloat(h) / size.height)
    c.setLineCap(.round)
    c.setLineJoin(.round)
    if let heading {
      cuts.append(("heading." + heading, 77))
      text(heading, x: 40, y: 90, width: span - 8, size: 15, bold: true)
      c.translateBy(x: 0, y: shift)
    }
  }

  func hit(_ item: ControlItem, _ rect: CGRect) {
    hits.append(ControlHit(item: item, rect: rect.offsetBy(dx: 0, dy: shift)))
  }

  /// From here down it is another element, until the next.
  func element(_ id: String, at top: CGFloat) {
    let top = top + shift
    guard !cuts.contains(where: { abs($0.top - top) < 1 }) else { return }
    let same = cuts.filter { $0.id == id || $0.id.hasPrefix(id + "#") }.count
    cuts.append((same == 0 ? id : "\(id)#\(same)", top))
  }

  private var elements: [ControlFrame.Element] {
    let sorted = cuts.filter { $0.top < size.height }.sorted { $0.top < $1.top }
    return beside + sorted.indices.map { index in
      let end = index + 1 < sorted.count ? sorted[index + 1].top : size.height
      return .init(id: sorted[index].id, side: .below, left: 0, top: sorted[index].top, width: size.width, height: end - sorted[index].top)
    }
  }

  func finish() -> ControlFrame? {
    c.makeImage().map { ControlFrame(image: $0, body: body, hits: hits, elements: elements, icon: icon, size: size) }
  }

  func text(
    _ string: String, x: CGFloat, y: CGFloat, width: CGFloat,
    size: CGFloat = 14, bold: Bool = false, color: CGColor? = nil, align: CGFloat = 0
  ) {
    guard !string.isEmpty else { return }
    let font = CTFontCreateUIFontForLanguage(bold ? .emphasizedSystem : .system, size, nil)
    guard let font else { return }
    let attrs: [NSAttributedString.Key: Any] = [
      .init(kCTFontAttributeName as String): font,
      .init(kCTForegroundColorAttributeName as String): color ?? ink,
    ]
    func line(_ value: String) -> CTLine {
      CTLineCreateWithAttributedString(NSAttributedString(string: value, attributes: attrs))
    }
    let full = line(string)
    let clipped = CTLineCreateTruncatedLine(full, width, .end, line("…")) ?? full
    c.saveGState()
    c.translateBy(
      x: x + CTLineGetPenOffsetForFlush(clipped, align, width),
      y: y + (CTFontGetAscent(font) - CTFontGetDescent(font)) / 2)
    c.scaleBy(x: 1, y: -1)
    c.textMatrix = .identity
    c.textPosition = .zero
    CTLineDraw(clipped, c)
    c.restoreGState()
  }

  static func width(_ string: String, size: CGFloat, bold: Bool = false) -> CGFloat {
    let font = CTFontCreateUIFontForLanguage(bold ? .emphasizedSystem : .system, size, nil)
    let label = NSAttributedString(string: string, attributes: font.map { [.init(kCTFontAttributeName as String): $0] } ?? [:])
    return CTLineGetTypographicBounds(CTLineCreateWithAttributedString(label), nil, nil, nil).rounded(.up) + 1
  }

  func fill(_ rect: CGRect, _ color: CGColor, radius: CGFloat = 10) {
    c.setFillColor(color)
    c.addPath(CGPath(roundedRect: rect, cornerWidth: radius, cornerHeight: radius, transform: nil))
    c.fillPath()
  }

  func stroke(_ points: [CGPoint], _ color: CGColor, width: CGFloat = 1.8) {
    c.setStrokeColor(color)
    c.setLineWidth(width)
    c.addLines(between: points)
    c.strokePath()
  }

  /// The surface of ReadyControlStyle. Returns the color of its words.
  @discardableResult
  func button(
    _ item: ControlItem, _ rect: CGRect, enabled: Bool = true, primary: Bool = false, radius: CGFloat? = nil
  ) -> CGColor {
    if enabled { hit(item, rect) }
    let focused = enabled && item == highlight
    let look = ReadyControlStyle.look(primary ? .primary : .normal, enabled: enabled, picked: focused)
    c.saveGState()
    c.translateBy(x: rect.minX, y: rect.minY)
    ReadyControlStyle.surface(look, in: CGRect(origin: .zero, size: rect.size), radius: radius ?? rect.height / 2, focused: focused, context: c)
    c.restoreGState()
    return look.text.cgColor
  }

  /// A row of a list. The one with the focus also has the bar of every list.
  func row(_ rect: CGRect, chosen: Bool = false) {
    fill(rect, CGColor(gray: 1, alpha: chosen ? 0.17 : 0.09), radius: Self.rowRadius)
    c.setStrokeColor(CGColor(gray: 1, alpha: chosen ? 0.2 : 0.1))
    c.setLineWidth(1)
    c.addPath(CGPath(roundedRect: rect.insetBy(dx: 0.5, dy: 0.5), cornerWidth: Self.rowRadius - 0.5, cornerHeight: Self.rowRadius - 0.5, transform: nil))
    c.strokePath()
  }

  /// One group in the middle of the panel: the name, its icon, which comes from
  /// the header, and the switch behind a thin line, where there is one. On an
  /// inner page an arrow before the name leads back.
  func bar(_ name: String, back: Bool = false, power: Bool? = nil, enabled: Bool = true) {
    let y = ControlFrame.row, glyph: CGFloat = 11, near: CGFloat = 11, apart: CGFloat = 18
    let track = CGSize(width: 54, height: 30), rest = near + 2 * glyph + (power == nil ? 0 : 2 * apart + 1 + track.width)
    let width = min(span - rest, Self.width(name, size: 20, bold: true))
    let left = ((size.width - width - rest) / 2).rounded()
    icon = left + width + near + glyph
    func strip(_ id: String, _ side: ControlFrame.Element.Side, _ from: CGFloat, _ to: CGFloat) {
      beside.append(.init(id: id, side: side, left: from, top: y - 24, width: to - from, height: 48))
    }
    // Here nothing is shifted, whatever the page has below.
    c.saveGState()
    c.translateBy(x: 0, y: -shift)
    defer { c.restoreGState() }
    strip("name." + name, .left, left - 5, icon - glyph - 1)
    text(name, x: left, y: y, width: width, size: 20, bold: true)
    if back {
      let target = CGRect(x: left - 29, y: y - 19, width: width + 38, height: 38)
      strip("back", .left, target.minX - 3, left - 5)
      hits.append(ControlHit(item: .back, rect: target))
      stroke([CGPoint(x: left - 13, y: y - 6), CGPoint(x: left - 19, y: y), CGPoint(x: left - 13, y: y + 6)], ink, width: 2.2)
      if highlight == .back {
        c.addPath(CGPath(roundedRect: target.insetBy(dx: 1, dy: 1), cornerWidth: 18, cornerHeight: 18, transform: nil))
        c.setStrokeColor(ReadyControlStyle.focus.cgColor)
        c.setLineWidth(2)
        c.strokePath()
      }
    }
    guard let power else { return }
    let line = icon + glyph + apart
    c.setFillColor(CGColor(gray: 1, alpha: 0.24))
    c.fill(CGRect(x: line, y: y - 11, width: 1, height: 22))
    let rect = CGRect(origin: CGPoint(x: line + 1 + apart, y: y - track.height / 2), size: track)
    strip("power", .right, icon + glyph + 2, rect.maxX + 7)
    if enabled { hits.append(ControlHit(item: .power, rect: rect.insetBy(dx: -6, dy: -7))) } else { c.setAlpha(0.5) }
    if enabled && highlight == .power {
      c.addPath(CGPath(roundedRect: rect.insetBy(dx: -4, dy: -4), cornerWidth: 19, cornerHeight: 19, transform: nil))
      c.setStrokeColor(ink)
      c.setLineWidth(1.5)
      c.strokePath()
    }
    fill(rect, CGColor(gray: 1, alpha: power ? 0.5 : 0.18), radius: 15)
    c.setShadow(offset: CGSize(width: 0, height: -1), blur: 3, color: CGColor(gray: 0, alpha: 0.3))
    c.setFillColor(ink)
    c.fillEllipse(in: CGRect(x: power ? rect.maxX - 27 : rect.minX + 3, y: rect.minY + 3, width: 24, height: 24))
  }

  func association(_ status: WiFiStatus) {
    let connected = status.connected
    let name = connected ? (status.name ?? loc("Rete Wi-Fi")) : loc("Nessuna rete connessa")
    let signal = status.signal >= -60 ? loc("ottimo") : status.signal >= -75 ? loc("buono") : loc("debole")
    let detail =
      connected
      ? (status.signal < 0 ? loc("Connesso · Segnale %1$@", signal) : loc("Connesso"))
      : loc("Wi-Fi attivo")
    element("network", at: 82)
    row(CGRect(x: 36, y: 85, width: span, height: 69), chosen: connected)
    text(name, x: 52, y: 107, width: span - 64, size: 15, bold: true)
    text(detail, x: 52, y: 132, width: span - 28, size: 13, color: muted)
    if connected {
      stroke(
        [CGPoint(x: end - 38, y: 119), CGPoint(x: end - 32, y: 125), CGPoint(x: end - 21, y: 112)], accent,
        width: 2.5)
    }
  }

  func subtitle(_ value: String, y: CGFloat) {
    element("heading", at: y - 12)
    text(value, x: 40, y: y, width: span - 8, size: 13, bold: true, color: muted)
  }

  func note(_ value: String, y: CGFloat) {
    guard !value.isEmpty else { return }
    element("note", at: y - 12)
    for (i, line) in Self.lines(value, width: span - 8).enumerated() {
      text(line, x: 40, y: y + CGFloat(i * 18), width: span - 6, size: 13, color: muted)
    }
  }

  func action(
    _ id: ControlItem, _ label: String, x: CGFloat, y: CGFloat, w: CGFloat,
    primary: Bool = false, enabled: Bool = true
  ) {
    let rect = CGRect(x: x, y: y, width: w, height: 36)
    element("action", at: y - 3)
    let color = button(id, rect, enabled: enabled, primary: primary)
    text(label, x: x + 8, y: rect.midY, width: w - 16, size: 13, bold: true, color: color, align: 0.5)
  }

  /// One below the elements, or two beside each other.
  func action(_ id: ControlItem, _ label: String, y: CGFloat, primary: Bool = false) {
    action(id, label, x: 38, y: y, w: span - 4, primary: primary)
  }
  func actions(_ first: (ControlItem, String), _ second: (ControlItem, String), y: CGFloat, enabled: Bool = true) {
    let half = (span - 16) / 2
    action(first.0, first.1, x: 38, y: y, w: half)
    action(second.0, second.1, x: end - 2 - half, y: y, w: half, primary: true, enabled: enabled)
  }
  func pages(back: Bool, next: Bool, y: CGFloat) {
    action(.previous, loc("Indietro"), x: 38, y: y, w: 96, enabled: back)
    action(.next, loc("Avanti"), x: end - 98, y: y, w: 96, enabled: next)
  }

  func channel(
    input: Bool, name: String, level: Float?, silenced: Bool?, available: Bool, y: CGFloat
  ) {
    subtitle(input ? loc("Microfono") : loc("Uscita audio"), y: y)
    let device = CGRect(x: 36, y: y + 16, width: span, height: 44)
    button(.device(input), device, enabled: available, radius: Self.rowRadius)
    text(name, x: 52, y: device.midY, width: span - 56, bold: true, color: available ? ink : muted)
    stroke([CGPoint(x: end - 28, y: y + 36), CGPoint(x: end - 23, y: y + 41), CGPoint(x: end - 18, y: y + 36)], muted)
    let cy = y + 87
    element("volume", at: cy - 20)
    let mute = CGRect(x: 36, y: cy - 18, width: 36, height: 36)
    button(.mute(input), mute, enabled: silenced != nil)
    let icon = silenced == nil ? ReadyControlStyle.disabled.cgColor : ink
    c.saveGState()
    c.translateBy(x: 54, y: cy)
    c.setStrokeColor(icon)
    c.setLineWidth(1.7)
    if input {
      fill(CGRect(x: -3.5, y: -10, width: 7, height: 12), icon, radius: 3.5)
      c.move(to: CGPoint(x: -7, y: -2))
      c.addCurve(
        to: CGPoint(x: 7, y: -2), control1: CGPoint(x: -7, y: 8), control2: CGPoint(x: 7, y: 8))
      c.strokePath()
      stroke([CGPoint(x: 0, y: 6), CGPoint(x: 0, y: 10)], icon)
    } else {
      c.setFillColor(icon)
      c.addLines(between: [
        CGPoint(x: -10, y: -3), CGPoint(x: -6, y: -3), CGPoint(x: 0, y: -8),
        CGPoint(x: 0, y: 8), CGPoint(x: -6, y: 3), CGPoint(x: -10, y: 3),
      ])
      c.fillPath()
      if silenced != true {
        for r in [5.0, 9.0] {
          c.addArc(center: .zero, radius: r, startAngle: -0.8, endAngle: 0.8, clockwise: false)
          c.strokePath()
        }
      }
    }
    if silenced == true {
      let slash = [CGPoint(x: -9, y: -9), CGPoint(x: 9, y: 9)]
      c.setBlendMode(.clear)
      stroke(slash, dark, width: 4.5)
      c.setBlendMode(.normal)
      stroke(slash, ink)
    }
    c.restoreGState()
    let track = CGRect(x: 87, y: cy - 17, width: span - 109, height: 34)
    let progress = min(1, max(0, CGFloat(level ?? 0)))
    if level != nil { hit(.volume(input), track) }
    fill(CGRect(x: track.minX, y: cy - 3, width: track.width, height: 6), ReadyControlStyle.track.cgColor, radius: 3)
    if level != nil {
      let amount = progress * track.width
      fill(
        CGRect(x: track.minX, y: cy - 3, width: amount, height: 6),
        silenced == true ? ReadyControlStyle.disabled.cgColor : accent, radius: 3)
      let focused = highlight == .volume(input), radius: CGFloat = focused ? 9 : 7
      if focused {
        c.setFillColor(CGColor(gray: 1, alpha: 0.26))
        c.fillEllipse(in: CGRect(x: track.minX + amount - 15, y: cy - 15, width: 30, height: 30))
      }
      fill(
        CGRect(
          x: track.minX + amount - radius, y: cy - radius, width: radius * 2, height: radius * 2),
        ink, radius: radius)
    }
    text(
      level == nil ? "—" : "\(Int((progress*100).rounded()))%", x: end - 50, y: cy, width: 48, size: 13,
      bold: true, align: 1)
  }

  func option(_ title: String, index: Int, y: CGFloat, checked: Bool, network: WiFiEntry? = nil) {
    let rect = CGRect(x: 36, y: y, width: span, height: Self.rowHeight)
    // The name has what the strength of the signal leaves.
    let detail = network.map { min(82, Self.width($0.detail, size: 12)) } ?? 0, lock = end - 14 - detail - 18
    element("row." + title, at: y - 3)
    hit(.choice(index), rect)
    row(rect, chosen: checked)
    text(title, x: 52, y: rect.midY, width: network == nil ? span - 62 : lock - 8 - 52, bold: checked)
    if let network {
      if network.security == .personal {
        let cy = rect.midY
        c.setLineWidth(1.5)
        c.setStrokeColor(muted)
        c.addArc(
          center: CGPoint(x: lock + 5, y: cy - 1), radius: 3.5, startAngle: .pi, endAngle: 2 * .pi,
          clockwise: false)
        c.strokePath()
        fill(CGRect(x: lock, y: cy - 1, width: 10, height: 8), muted, radius: 2)
      }
      text(
        network.detail,
        x: end - 14 - detail, y: rect.midY, width: detail, size: 12, color: muted, align: 1)
    }
    if checked {
      stroke(
        [CGPoint(x: end - 32, y: rect.midY), CGPoint(x: end - 27, y: rect.midY + 5), CGPoint(x: end - 18, y: rect.midY - 5)],
        accent, width: 2.3)
    }
  }

  func password(count: Int, editing: Bool) {
    let rect = CGRect(x: 36, y: 114, width: span, height: 44)
    element("field", at: rect.minY - 3)
    field(.password, rect, editing: editing)
    text(
      count == 0 ? loc("Password della rete") : String(repeating: "•", count: min(32, count)),
      x: 52, y: rect.midY, width: span - 36, color: count == 0 ? muted : ink)
  }

  func field(_ item: ControlItem, _ rect: CGRect, editing: Bool) {
    hit(item, rect)
    let focused = editing || item == highlight, inset: CGFloat = focused ? 1 : 0.5
    fill(rect, well, radius: Self.rowRadius)
    c.setLineWidth(focused ? 2 : 1)
    c.setStrokeColor((focused ? ReadyControlStyle.focus : ReadyControlStyle.border).cgColor)
    c.addPath(CGPath(roundedRect: rect.insetBy(dx: inset, dy: inset), cornerWidth: Self.rowRadius - inset, cornerHeight: Self.rowRadius - inset, transform: nil))
    c.strokePath()
  }
}

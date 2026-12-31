// SPDX-License-Identifier: GPL-3.0-only
import AppKit

/// The controls at the right of the header: one row, one distance between
/// centers, one size of glyph. Counted from the clock towards the tabs.
/// ReadyHeader.qml repeats these numbers.
struct HeaderTools: Equatable {
  enum Tool: Int, CaseIterable {
    case wifi, bluetooth, audio, settings, record

    var id: String {
      switch self {
      case .wifi: return ControlPanel.wifi.toolbarID
      case .bluetooth: return ControlPanel.bluetooth.toolbarID
      case .audio: return ControlPanel.audio.toolbarID
      case .settings: return "nav.settings"
      case .record: return "toolbar.record"
      }
    }
    var action: CanvasAction {
      switch self {
      case .wifi: return .wifiControls
      case .bluetooth: return .bluetoothControls
      case .audio: return .audioControls
      case .settings: return .settings
      case .record: return .record
      }
    }
    func symbol(bluetoothOff: Bool = false) -> String {
      switch self {
      case .wifi: return "wifi"
      case .bluetooth: return bluetoothOff ? HeaderGlyph.bluetoothOff : HeaderGlyph.bluetooth
      case .audio: return "speaker.wave.2.fill"
      case .settings: return "gearshape"
      case .record: return "record.circle"
      }
    }
    /// Distance of the center from the right edge of a window of this WIDTH.
    func offset(width: CGFloat) -> CGFloat { 129 + HeaderTools.pitch(width: width) * CGFloat(rawValue) }
  }

  /// Between two centers. A narrow window keeps its room for the tabs and the
  /// media widget: there the tools stand closer.
  static func pitch(width: CGFloat) -> CGFloat { width < 946 ? 36 : 46 }

  /// The middle of the clock, every tool and the media widget.
  static let center: CGFloat = 40
  static let recordingTint = NSColor(srgbRed: 1, green: 0.27, blue: 0.23, alpha: 1)

  let width: CGFloat
  let tools: [Tool]
  /// Whether this width has room for the media widget.
  let player: Bool

  init(width: CGFloat, playback: Bool) {
    self.width = width
    player = playback && width >= 900
    tools = Tool.allCases.filter { $0 != .record || (width < 590 ? width >= 330 : width >= 640) }
  }

  /// Between the end of the clock and the last icon, the recording button: a
  /// panel has this much and leaves the media widget and the tabs alone.
  static let clockEnd: CGFloat = 57
  static func span(width: CGFloat) -> CGFloat { Tool.record.offset(width: width) + 10 - clockEnd }

  var stacked: Bool { width < 590 }

  static func label(_ clock: String) -> NSAttributedString {
    NSAttributedString(string: clock, attributes: [.font: NSFont.systemFont(ofSize: 16, weight: .semibold), .foregroundColor: NSColor.white])
  }
  func clockOrigin(_ size: CGSize) -> CGPoint { CGPoint(x: width - 98, y: ((stacked ? 61 : Self.center) - size.height / 2).rounded(.up)) }
  /// Of everything at the right of the header.
  static func shadow(_ cg: CGContext) {
    cg.setShadow(offset: CGSize(width: 0, height: 2), blur: 9, color: NSColor(white: 0, alpha: 0.45).cgColor)
  }
  var side: CGFloat { Self.pitch(width: width) < 38 ? 34 : 38 }
  func frame(_ tool: Tool) -> CGRect {
    CGRect(x: width - tool.offset(width: width) - side / 2, y: (stacked ? 61 : Self.center) - side / 2, width: side, height: side)
  }
  /// What answers to the pointer: the usual size, or up to the next tool.
  func target(_ tool: Tool) -> CGRect { Self.target(frame(tool), width: width) }
  static func target(_ frame: CGRect, width: CGFloat) -> CGRect {
    let target = CanvasGeometry.minimumTarget(frame)
    return target.insetBy(dx: max(0, target.width - pitch(width: width)) / 2, dy: 0)
  }
  /// Left edge of the leftmost tool.
  var left: CGFloat { width - (tools.last?.offset(width: width) ?? 0) - 19 }
  /// Right edge of the media widget.
  var playerRight: CGFloat { left - 18 }

  /// Whether the recording button can reach to the left for its time, without
  /// covering the tabs or taking the room of the media widget.
  var holdsTimer: Bool {
    let taken = stacked ? 8 : (width * 0.048).rounded() + LibraryTabs.room + (player ? 18 + MediaWidgetLayout.minimumWidth : 0)
    return tools.contains(.record) && left - taken >= RecordingTimerLayout.room
  }
}

/// SF Symbols at one point size, so that each keeps its native proportions:
/// fitted to one box, a wide symbol such as wifi would look smaller than its
/// neighbors. The visible strokes, not the symbol's own margins, are
/// centered on the row.
enum HeaderGlyph {
  static let size: CGFloat = 18
  static let export: CGFloat = 32
  private static let cache = NSCache<NSString, NSValue>()

  static func size(of action: WebMediaAction) -> CGFloat { action == .toggle ? 18 : 15 }

  private static func image(_ name: String, _ size: CGFloat, _ tint: NSColor) -> NSImage? {
    if name == bluetooth || name == bluetoothOff { return rune(size, tint, slashed: name == bluetoothOff) }
    return NSImage(systemSymbolName: name, accessibilityDescription: nil)?.withSymbolConfiguration(
      NSImage.SymbolConfiguration(pointSize: size, weight: .medium)
        .applying(.init(paletteColors: [tint])))
  }

  /// Bounds of the strokes, from the middle of the symbol.
  static func ink(_ name: String, size: CGFloat = size) -> CGRect {
    let key = "\(name) \(size)" as NSString
    if let saved = cache.object(forKey: key) { return saved.rectValue }
    let scale = 8, side = Int(size * 2.5) * scale
    guard let symbol = image(name, size, .white), let raster = CanvasRaster(width: side, height: side) else { return .zero }
    let half = CGFloat(side) / CGFloat(2 * scale)
    raster.draw(logicalSize: CGSize(width: 2 * half, height: 2 * half), scale: CGFloat(scale)) { _ in
      symbol.draw(in: CGRect(x: half - symbol.size.width / 2, y: half - symbol.size.height / 2,
                             width: symbol.size.width, height: symbol.size.height),
                  from: .zero, operation: .sourceOver, fraction: 1, respectFlipped: true, hints: nil)
    }
    var left = side, right = -1, top = side, bottom = -1
    for y in 0..<side {
      for x in 0..<side where raster.data.load(fromByteOffset: y * raster.bytesPerRow + x * 4 + 3, as: UInt8.self) > 64 {
        left = min(left, x); right = max(right, x); top = min(top, y); bottom = max(bottom, y)
      }
    }
    guard right >= left else { return .zero }
    let unit = CGFloat(scale)
    let ink = CGRect(x: CGFloat(left) / unit - half, y: CGFloat(top) / unit - half,
                     width: CGFloat(right - left + 1) / unit, height: CGFloat(bottom - top + 1) / unit)
    cache.setObject(NSValue(rect: ink), forKey: key)
    return ink
  }

  static func draw(_ name: String, at center: CGPoint, size: CGFloat = size, tint: NSColor = .white) {
    guard let symbol = image(name, size, tint) else { return }
    let ink = ink(name, size: size)
    // A triangle balances slightly to the right of its bounds.
    let nudge: CGFloat = name == "play.fill" ? size / 24 : 0
    symbol.draw(in: CGRect(x: center.x - symbol.size.width / 2 - ink.midX + nudge,
                           y: center.y - symbol.size.height / 2 - ink.midY,
                           width: symbol.size.width, height: symbol.size.height),
                from: .zero, operation: .sourceOver, fraction: 1, respectFlipped: true, hints: nil)
  }

  /// The same glyph, centered in a square of `export` points, for Qt.
  static func png(_ name: String, size: CGFloat = size, tint: NSColor = .white) -> Data? {
    picture(name, size: size, tint: tint, scale: 4).flatMap { NSBitmapImageRep(cgImage: $0).representation(using: .png, properties: [:]) }
  }

  static func picture(_ name: String, size: CGFloat = size, tint: NSColor = .white, scale: CGFloat) -> CGImage? {
    let side = Int((export * scale).rounded())
    guard side > 0, let raster = CanvasRaster(width: side, height: side) else { return nil }
    raster.draw(logicalSize: CGSize(width: export, height: export), scale: CGFloat(side) / export) { _ in
      draw(name, at: CGPoint(x: export / 2, y: export / 2), size: size, tint: tint)
    }
    return raster.context.makeImage()
  }

  /// Everything the Qt header shows, by the name it asks for.
  static var exports: [(name: String, symbol: String, size: CGFloat, tint: NSColor)] {
    let tools = HeaderTools.Tool.allCases.map { $0.symbol() } + [bluetoothOff]
    return tools.map { ($0, $0, size, .white) }
      + [true, false].flatMap { playing in
        MediaWidgetLayout.buttons.map { ($0.0.symbol(playing: playing), $0.0.symbol(playing: playing), size(of: $0.0), .white) }
      } + [("chevron.down", "chevron.down", 11, .white)]
  }
}

/// The unread count at the upper right of the Social tab.
enum ReadySocialBadge {
  /// Width of the widest count and its distance from the word.
  static let room: CGFloat = 26

  /// `edge` is the end of the word, `middle` its center line.
  static func frame(count: Int, edge: CGFloat, middle: CGFloat, fontSize: CGFloat) -> CGRect {
    let width: CGFloat = count > 99 ? 23 : count > 9 ? 18 : 14
    return CGRect(x: edge + 3, y: middle - (fontSize * 0.4).rounded() - 7, width: width, height: 14)
  }

  static func draw(count: Int, in badge: CGRect, context: CGContext) {
    guard count > 0 else { return }
    let line = CTLineCreateWithAttributedString(NSAttributedString(string: count > 99 ? "99+" : String(count), attributes: [
      .font: NSFont.monospacedDigitSystemFont(ofSize: 9, weight: .bold),
      .foregroundColor: NSColor.black,
    ]))
    let ink = CTLineGetBoundsWithOptions(line, .useGlyphPathBounds)
    context.saveGState()
    context.setFillColor(NSColor(white: 0.88, alpha: 1).cgColor)
    context.addPath(CGPath(roundedRect: badge, cornerWidth: 7, cornerHeight: 7, transform: nil))
    context.fillPath()
    context.setShadow(offset: .zero, blur: 0, color: nil)
    context.translateBy(x: badge.midX, y: badge.midY)
    context.scaleBy(x: 1, y: -1)
    context.textMatrix = .identity
    context.textPosition = CGPoint(x: -ink.midX, y: -ink.midY)
    CTLineDraw(line, context)
    context.restoreGState()
  }
}

// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import CoreText
import LauncherCore

enum PerformancePickerStyle {
  static let accent = ReadySettingsDrawing.accent
  static let label = ReadySettingsDrawing.text
  static let subdued = ReadyControlStyle.note.cgColor
  static let fill = ReadyControlStyle.fill.cgColor
  static let activeFill = ReadyControlStyle.raised.cgColor
  static let stroke = ReadyControlStyle.border.cgColor
  /// Behind the preview and an open list: the backdrop shows through.
  static let background = CGColor(gray: 0, alpha: 0.34)

  static func border(_ rect: CGRect, color: CGColor, radius: CGFloat, width: CGFloat, context: CGContext) {
    let path = CGPath(roundedRect: rect.insetBy(dx: width / 2, dy: width / 2),
                      cornerWidth: radius, cornerHeight: radius, transform: nil)
    context.addPath(path)
    context.setStrokeColor(color)
    context.setLineWidth(width)
    context.strokePath()
  }
}

/// Core Graphics and Core Text draw every control. The view supplies only
/// the window coordinates, responder, pointer events and accessibility node.
final class PerformancePickerButton: NSView, ReadyPageActionControl, ReadyListItem {
  var isVerticalRow = false
  var invoke: (() -> Void)?
  var onKey: ((NSEvent) -> Bool)?
  var title: String {
    didSet { setAccessibilityLabel(title); needsDisplay = true }
  }
  var isEnabled = true {
    didSet { setAccessibilityEnabled(isEnabled); needsDisplay = true }
  }
  var tint = PerformancePickerStyle.label { didSet { needsDisplay = true } }
  var accessory = "" { didSet { needsDisplay = true } }
  var menuExpanded = false
  var emphasized = false { didSet { needsDisplay = true } }
  var centered = false { didSet { needsDisplay = true } }
  private var hovered = false
  private var pressed = false

  /// A row of a list is only a line below it, as in the list of Settings.
  var fillColor: CGColor {
    isVerticalRow ? .clear : emphasized ? PerformancePickerStyle.activeFill : PerformancePickerStyle.fill
  }
  var strokeColor: CGColor { isVerticalRow ? .clear : PerformancePickerStyle.stroke }
  let fontSize: CGFloat = 13
  var radius: CGFloat { isVerticalRow ? 0 : ReadyControlStyle.radius }

  init(_ title: String, id: String) {
    self.title = title
    super.init(frame: .zero)
    identifier = NSUserInterfaceItemIdentifier("performance.picker." + id)
    setAccessibilityIdentifier(identifier?.rawValue)
    setAccessibilityElement(true)
    setAccessibilityRole(.button)
    setAccessibilityLabel(title)
  }

  required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }
  override var isFlipped: Bool { true }
  override var acceptsFirstResponder: Bool { isEnabled }
  override func becomeFirstResponder() -> Bool { needsDisplay = true; return true }
  override func resignFirstResponder() -> Bool { needsDisplay = true; return true }

  func activate() { if isEnabled { invoke?() } }

  override func accessibilityPerformPress() -> Bool {
    guard isEnabled else { return false }
    activate()
    return true
  }

  override func keyDown(with event: NSEvent) {
    if onKey?(event) == true { return }
    switch event.keyCode {
    case 36, 49, 76: activate()
    default: super.keyDown(with: event)
    }
  }

  override func mouseDown(with event: NSEvent) {
    guard isEnabled else { return }
    window?.makeFirstResponder(self)
    pressed = true
    needsDisplay = true
  }

  override func mouseUp(with event: NSEvent) {
    guard pressed else { return }
    pressed = false
    needsDisplay = true
    if bounds.contains(convert(event.locationInWindow, from: nil)) { activate() }
  }

  override func updateTrackingAreas() {
    trackingAreas.forEach(removeTrackingArea)
    addTrackingArea(NSTrackingArea(rect: bounds, options: [.mouseEnteredAndExited, .activeInKeyWindow, .inVisibleRect],
                                   owner: self, userInfo: nil))
    super.updateTrackingAreas()
  }

  override func mouseEntered(with event: NSEvent) { hovered = true; needsDisplay = true }
  override func mouseExited(with event: NSEvent) { hovered = false; needsDisplay = true }
  override func resetCursorRects() {
    super.resetCursorRects()
    if isEnabled { addCursorRect(bounds, cursor: .pointingHand) }
  }

  override func draw(_ dirtyRect: NSRect) {
    guard let context = NSGraphicsContext.current?.cgContext else { return }
    let focus = !isVerticalRow && window?.firstResponder === self
    fillPerformanceRect(bounds, color: fillColor, radius: radius, context: context)
    if isEnabled && ((!isVerticalRow && hovered) || pressed) {
      fillPerformanceRect(bounds, color: CGColor(gray: 1, alpha: pressed ? 0.12 : 0.06),
                          radius: radius, context: context)
    }
    if isVerticalRow {
      context.setFillColor(ReadyControlStyle.line.cgColor)
      context.fill(CGRect(x: 0, y: bounds.maxY - 1, width: bounds.width, height: 1))
    } else {
      PerformancePickerStyle.border(bounds, color: focus ? ReadyControlStyle.focus.cgColor : strokeColor,
                                    radius: radius, width: focus ? 2 : 1, context: context)
    }

    let trailing = PerformanceText(accessory, style: .init(fontSize - 1, weight: .semibold),
      color: emphasized ? PerformancePickerStyle.label : PerformancePickerStyle.subdued)
    let inset: CGFloat = centered ? 4 : 11
    let reserved = accessory.isEmpty ? 0 : trailing.size.width + 10
    let textSpace = max(0, bounds.width - inset * 2 - reserved)
    let text = PerformanceText(title, style: .init(fontSize, weight: .semibold),
      color: isEnabled ? tint : tint.copy(alpha: 0.45) ?? tint)
    let x = centered ? max(inset, (bounds.width - text.size.width) / 2) : inset
    text.draw(in: CGRect(x: x, y: 0, width: textSpace, height: bounds.height), context: context)
    if !accessory.isEmpty {
      trailing.draw(in: CGRect(x: bounds.width - inset - trailing.size.width, y: 0,
                               width: trailing.size.width, height: bounds.height), context: context)
    }
  }
}

final class PerformancePickerLabel: NSView {
  var stringValue: String {
    didSet { setAccessibilityValue(stringValue); needsDisplay = true }
  }
  let textColor: CGColor
  let style: PerformanceText.Style
  let wraps: Bool

  init(_ title: String, size: CGFloat = 12, weight: PerformanceText.Style.Weight = .normal,
       color: CGColor = PerformancePickerStyle.subdued, wraps: Bool = false) {
    stringValue = title
    style = PerformanceText.Style(size, weight: weight)
    textColor = color
    self.wraps = wraps
    super.init(frame: .zero)
    setAccessibilityElement(true)
    setAccessibilityRole(.staticText)
    setAccessibilityValue(title)
  }

  required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }
  override var isFlipped: Bool { true }
  override func hitTest(_ point: NSPoint) -> NSView? { nil }

  private var framesetter: CTFramesetter {
    CTFramesetterCreateWithAttributedString(NSAttributedString(string: stringValue, attributes: [
      .init(kCTFontAttributeName as String): style.font,
      .init(kCTForegroundColorAttributeName as String): textColor
    ]))
  }

  func preferredHeight(for width: CGFloat) -> CGFloat {
    let text = CTFramesetterSuggestFrameSizeWithConstraints(framesetter, CFRange(), nil,
      CGSize(width: max(30, width), height: 200), nil)
    return ceil(text.height) + 3
  }

  override func draw(_ dirtyRect: NSRect) {
    guard let context = NSGraphicsContext.current?.cgContext else { return }
    if wraps {
      context.saveGState()
      context.translateBy(x: 0, y: bounds.height)
      context.scaleBy(x: 1, y: -1)
      context.textMatrix = .identity
      let path = CGPath(rect: bounds, transform: nil)
      CTFrameDraw(CTFramesetterCreateFrame(framesetter, CFRange(), path, nil), context)
      context.restoreGState()
    } else {
      PerformanceText(stringValue, style: style, color: textColor).draw(in: bounds, context: context)
    }
  }
}

final class PerformancePickerSlider: NSView, ReadyPageSliderControl {
  let minValue: Double
  let maxValue: Double
  let step: Double
  var doubleValue: Double {
    didSet { setAccessibilityValue(doubleValue); needsDisplay = true }
  }
  var isEnabled = true {
    didSet { setAccessibilityEnabled(isEnabled); needsDisplay = true }
  }
  var changed: (() -> Void)?
  var onKey: ((NSEvent) -> Bool)?

  init(value: Double, minValue: Double, maxValue: Double, step: Double) {
    self.minValue = minValue
    self.maxValue = maxValue
    self.step = step
    doubleValue = value
    super.init(frame: .zero)
    setAccessibilityElement(true)
    setAccessibilityRole(.slider)
    setAccessibilityMinValue(minValue)
    setAccessibilityMaxValue(maxValue)
    setAccessibilityValue(value)
  }

  required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }
  override var isFlipped: Bool { true }
  override var acceptsFirstResponder: Bool { isEnabled }
  override func becomeFirstResponder() -> Bool { needsDisplay = true; return true }
  override func resignFirstResponder() -> Bool { needsDisplay = true; return true }

  override func draw(_ dirtyRect: NSRect) {
    guard let context = NSGraphicsContext.current?.cgContext else { return }
    let track = CGRect(x: 8, y: bounds.midY - 2, width: max(0, bounds.width - 16), height: 4)
    fillPerformanceRect(track, color: ReadyControlStyle.track.cgColor, radius: 2, context: context)
    let fraction = min(1, max(0, (doubleValue - minValue) / (maxValue - minValue)))
    let active = CGRect(x: track.minX, y: track.minY, width: track.width * fraction, height: track.height)
    let tint = isEnabled ? PerformancePickerStyle.accent : PerformancePickerStyle.subdued
    fillPerformanceRect(active, color: tint, radius: 2, context: context)
    context.setFillColor(tint)
    context.fillEllipse(in: CGRect(x: active.maxX - 7, y: bounds.midY - 7, width: 14, height: 14))
    if window?.firstResponder === self {
      context.setStrokeColor(ReadyControlStyle.focus.cgColor)
      context.setLineWidth(1.5)
      context.strokeEllipse(in: CGRect(x: active.maxX - 9.25, y: bounds.midY - 9.25, width: 18.5, height: 18.5))
    }
  }

  override func mouseDown(with event: NSEvent) {
    if isEnabled { window?.makeFirstResponder(self) }
    position(event)
  }
  override func mouseDragged(with event: NSEvent) { position(event) }

  private func position(_ event: NSEvent) {
    guard isEnabled, bounds.width > 16 else { return }
    let x = convert(event.locationInWindow, from: nil).x - 8
    let fraction = min(1, max(0, x / (bounds.width - 16)))
    setValue(minValue + fraction * (maxValue - minValue))
  }

  override func keyDown(with event: NSEvent) {
    if onKey?(event) == true { return }
    switch event.keyCode {
    case 123: adjust(-1)
    case 124: adjust(1)
    default: super.keyDown(with: event)
    }
  }

  func adjust(_ step: Int) { setValue(doubleValue + Double(step) * self.step) }

  func setValue(_ value: Double) {
    guard isEnabled, value.isFinite else { return }
    let snapped = minValue + ((value - minValue) / step).rounded() * step
    doubleValue = min(maxValue, max(minValue, snapped))
    changed?()
  }
}

/// This one numeric field needs only ASCII digits, selection, deletion and
/// commit. Keeping draft text local also prevents live telemetry replacing it.
final class PerformancePickerNumberField: NSView {
  var onCommit: ((Int) -> Void)?
  var onKey: ((NSEvent) -> Bool)?
  var stringValue = "" {
    didSet { setAccessibilityValue(stringValue); needsDisplay = true }
  }
  var isEnabled = true {
    didSet {
      if !isEnabled { draft = nil }
      setAccessibilityEnabled(isEnabled)
      needsDisplay = true
    }
  }
  private var draft: String?
  private var replaceAll = false
  private let style = PerformanceText.Style(12, weight: .semibold, digits: true)
  var displayedValue: String { draft ?? stringValue }

  override init(frame: CGRect) {
    super.init(frame: frame)
    setAccessibilityElement(true)
    setAccessibilityRole(.textField)
  }

  required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }
  override var isFlipped: Bool { true }
  override var acceptsFirstResponder: Bool { isEnabled }
  override func mouseDown(with event: NSEvent) { if isEnabled { window?.makeFirstResponder(self) } }

  override func becomeFirstResponder() -> Bool {
    replaceAll = true
    needsDisplay = true
    return true
  }

  override func resignFirstResponder() -> Bool {
    if draft != nil { commit() }
    needsDisplay = true
    return true
  }

  private func delete() {
    draft = replaceAll ? "" : String((draft ?? stringValue).dropLast())
    replaceAll = false
  }
  private func type(_ digits: String) {
    let next = (replaceAll ? "" : draft ?? stringValue) + digits
    if next.count <= 5 { draft = next }
    replaceAll = false
  }

  override func keyDown(with event: NSEvent) {
    guard isEnabled else { return }
    if event.modifierFlags.contains(.command), event.charactersIgnoringModifiers == "a" {
      replaceAll = true
      needsDisplay = true
      return
    }
    switch event.keyCode {
    case 36, 76: commit()
    case 53:
      if draft == nil && onKey?(event) == true { return }
      draft = nil
      replaceAll = true
    case 51, 117: delete()
    default:
      if let digits = event.characters, !digits.isEmpty, digits.utf8.allSatisfy({ (48...57).contains($0) }) {
        type(digits)
      } else if onKey?(event) != true {
        super.keyDown(with: event)
      }
    }
    needsDisplay = true
  }

  func updateFromProjection(_ text: String, commit: Bool) {
    guard isEnabled, text.count <= 5, text.utf8.allSatisfy({ (48...57).contains($0) }) else { return }
    draft = text
    if commit { self.commit() }
    needsDisplay = true
  }

  private func commit() {
    let number = Int(draft ?? stringValue)
    draft = nil
    replaceAll = true
    if let number { onCommit?(number) }
  }

  override func draw(_ dirtyRect: NSRect) {
    guard let context = NSGraphicsContext.current?.cgContext else { return }
    let focus = window?.firstResponder === self
    fillPerformanceRect(bounds, color: focus && replaceAll ? PerformancePickerStyle.activeFill : PerformancePickerStyle.fill,
                        radius: ReadyControlStyle.radius, context: context)
    PerformancePickerStyle.border(bounds, color: focus ? ReadyControlStyle.focus.cgColor : PerformancePickerStyle.stroke,
                                  radius: ReadyControlStyle.radius, width: focus ? 2 : 1, context: context)
    let color = isEnabled ? PerformancePickerStyle.label : PerformancePickerStyle.subdued
    let text = PerformanceText(draft ?? stringValue, style: style, color: color)
    let x = max(7, bounds.width - 8 - text.size.width)
    text.draw(in: CGRect(x: x, y: 0, width: max(0, bounds.width - x - 6), height: bounds.height), context: context)
  }
}

extension PerformancePickerNumberField: KeyboardTextField {
  var keyboardField: OnScreenKeyboard.Field { .number }
  func keyboard(_ command: OnScreenKeyboard.Command) {
    guard isEnabled else { return }
    switch command {
    case .insert(let text) where text.utf8.allSatisfy({ (48...57).contains($0) }): type(text)
    case .deleteBackward: delete()
    case .enter: commit()
    default: return
    }
    needsDisplay = true
  }
}

final class PerformancePickerPreviewView: NSView {
  private var settings = PerformanceOverlaySettings()
  private var snapshot = PerformanceSnapshot()
  private var cachedLayout: PerformanceOSDLayout?
  private var viewportSize = CGSize.zero
  override var isFlipped: Bool { true }
  override func hitTest(_ point: NSPoint) -> NSView? { nil }

  override init(frame: NSRect) {
    super.init(frame: frame)
    wantsLayer = true
    layer?.backgroundColor = PerformancePickerStyle.background
    layer?.borderColor = PerformancePickerStyle.stroke
    layer?.borderWidth = 1
    layer?.cornerRadius = ReadyControlStyle.menuRadius
    setAccessibilityElement(true)
    setAccessibilityRole(.image)
    setAccessibilityLabel(loc("Anteprima dell’overlay"))
  }

  required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }

  func show(_ snapshot: PerformanceSnapshot, settings: PerformanceOverlaySettings) {
    self.snapshot = snapshot
    self.settings = settings
    rebuild()
  }

  override func layout() {
    super.layout()
    rebuild()
  }

  private func rebuild() {
    viewportSize = bounds.size
    let padding = 2 * PerformanceOSDLayout.margin
    let space = CGSize(width: max(0, bounds.width - padding), height: max(0, bounds.height - padding))
    cachedLayout = space.width > 0 && space.height > 0
      ? PerformanceOSDLayout(snapshot, settings: settings, limits: .init(size: space))
      : nil
    needsDisplay = true
  }

  var projectedOverlay: DisplayPerformanceContent.OSD? {
    if viewportSize != bounds.size { rebuild() }
    guard let layout = cachedLayout, !layout.labels.isEmpty else { return nil }
    let labels = layout.labels.map {
      DisplayPerformanceContent.Text($0.text.string, $0.rect, size: $0.fontSize, color: $0.text.color,
        weight: $0.text.style.weight.rawValue, digits: $0.text.style.digits)
    }
    let series = FrameTimeGraph.series(snapshot, source: layout.settings.graphSource)
    let graph = layout.graphRect.map { DisplayPerformanceContent.Graph(series, rect: $0, lineWidth: 1.2, showEmpty: false) }
    return DisplayPerformanceContent.OSD(width: layout.size.width, height: layout.size.height, margin: PerformanceOSDLayout.margin,
      left: layout.left, top: layout.top, opacity: settings.backgroundOpacity, labels: labels, graph: graph)
  }

  override func draw(_ dirtyRect: NSRect) {
    guard let context = NSGraphicsContext.current?.cgContext else { return }
    if viewportSize != bounds.size { rebuild() }
    guard let layout = cachedLayout, layout.size.width > 0 else {
      let text = PerformanceText(loc("Nessun sensore selezionato"), style: .init(13), color: PerformancePickerStyle.subdued)
      let x = max(11, (bounds.width - text.size.width) / 2)
      text.draw(in: CGRect(x: x, y: 0, width: max(0, bounds.width - 2 * x), height: bounds.height), context: context)
      return
    }
    let border: CGFloat = PerformanceOSDLayout.margin
    let size = layout.size
    let x = layout.left ? border : bounds.width - border - size.width
    let y = layout.top ? border : bounds.height - border - size.height
    context.saveGState()
    context.translateBy(x: x, y: y)
    layout.draw(snapshot, in: CGRect(origin: .zero, size: size), context: context)
    context.restoreGState()
  }
}

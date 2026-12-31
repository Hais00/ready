// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import CoreText

@MainActor
protocol ReadyPageActionControl: AnyObject {
  var isEnabled: Bool { get }
  func activate()
}

@MainActor
protocol ReadyPageSliderControl: AnyObject {
  var isEnabled: Bool { get }
  var minValue: Double { get }
  var maxValue: Double { get }
  var doubleValue: Double { get }
  func adjust(_ step: Int)
}

enum ReadySettingsDrawing {
  static let accent = CGColor(srgbRed: 0.92, green: 0.92, blue: 0.92, alpha: 1)
  static let text = CGColor(gray: 0.98, alpha: 1)
  static let muted = ReadyControlStyle.note.cgColor
  static let disabled = ReadyControlStyle.disabled.cgColor
  static let font =
    CTFontCreateUIFontForLanguage(.emphasizedSystem, 14, nil)
    ?? CTFontCreateWithName("HelveticaNeue-Medium" as CFString, 14, nil)

  static func label(_ text: String, color: CGColor = ReadySettingsDrawing.text) -> CTLine {
    let attributes: [NSAttributedString.Key: Any] = [
      NSAttributedString.Key(kCTFontAttributeName as String): font,
      NSAttributedString.Key(kCTForegroundColorAttributeName as String): color,
    ]
    return CTLineCreateWithAttributedString(
      NSAttributedString(string: text, attributes: attributes))
  }

  static func textWidth(_ text: String) -> CGFloat {
    ceil(CTLineGetTypographicBounds(label(text), nil, nil, nil))
  }

  static func drawLabel(
    _ title: String, in rect: CGRect, context: CGContext,
    color: CGColor = ReadySettingsDrawing.text, center: Bool = false
  ) {
    guard !title.isEmpty, rect.width > 0 else { return }
    let full = label(title, color: color)
    let line: CTLine
    if CTLineGetTypographicBounds(full, nil, nil, nil) > rect.width {
      guard
        let clipped = CTLineCreateTruncatedLine(full, rect.width, .end, label("…", color: color))
      else { return }
      line = clipped
    } else {
      line = full
    }
    var ascent: CGFloat = 0
    var descent: CGFloat = 0
    let width = CTLineGetTypographicBounds(line, &ascent, &descent, nil)
    context.saveGState()
    context.clip(to: rect)
    context.textMatrix = CGAffineTransform(scaleX: 1, y: -1)
    context.textPosition = CGPoint(
      x: rect.minX + (center ? (rect.width - width) / 2 : 0), y: rect.midY + (ascent - descent) / 2)
    CTLineDraw(line, context)
    context.restoreGState()
  }
}

/// macOS supplies a responder and accessibility surface. Ready paints the control in Quartz.
@MainActor
class ReadyActionView: NSView, ReadyPageActionControl {
  var title: String {
    didSet {
      invalidateIntrinsicContentSize()
      needsDisplay = true
    }
  }
  var isEnabled = true {
    didSet {
      setAccessibilityEnabled(isEnabled)
      needsDisplay = true
    }
  }
  var onActivate: (() -> Void)?
  var onFocus: (() -> Void)?
  private(set) var hovered = false
  private(set) var pressed = false
  var focused: Bool { window?.firstResponder === self }

  init(title: String) {
    self.title = title
    super.init(frame: .zero)
    setAccessibilityElement(true)
    setAccessibilityRole(.button)
  }

  required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }
  override var isFlipped: Bool { true }
  override var acceptsFirstResponder: Bool { isEnabled }
  override var intrinsicContentSize: NSSize {
    NSSize(width: ReadySettingsDrawing.textWidth(title) + 20, height: 34)
  }

  override func accessibilityLabel() -> String? { super.accessibilityLabel() ?? title }
  override func accessibilityPerformPress() -> Bool {
    guard isEnabled else { return false }
    activate()
    return true
  }

  override func becomeFirstResponder() -> Bool {
    needsDisplay = true
    onFocus?()
    return true
  }
  override func resignFirstResponder() -> Bool {
    needsDisplay = true
    return true
  }

  func activate() { if isEnabled { onActivate?() } }

  override func updateTrackingAreas() {
    trackingAreas.forEach(removeTrackingArea)
    addTrackingArea(
      NSTrackingArea(
        rect: bounds, options: [.activeInKeyWindow, .mouseEnteredAndExited, .inVisibleRect],
        owner: self, userInfo: nil))
    super.updateTrackingAreas()
  }
  override func mouseEntered(with event: NSEvent) {
    hovered = true
    needsDisplay = true
  }
  override func mouseExited(with event: NSEvent) {
    hovered = false
    needsDisplay = true
  }
  override func resetCursorRects() { if isEnabled { addCursorRect(bounds, cursor: .pointingHand) } }
  override func mouseDown(with event: NSEvent) {
    guard isEnabled else { return }
    window?.makeFirstResponder(self)
    pressed = true
    needsDisplay = true
  }
  override func mouseUp(with event: NSEvent) {
    defer {
      pressed = false
      needsDisplay = true
    }
    if pressed && bounds.contains(convert(event.locationInWindow, from: nil)) { activate() }
  }
  override func keyDown(with event: NSEvent) {
    if [36, 49, 76].contains(event.keyCode) {
      if !event.isARepeat { activate() }
    } else {
      super.keyDown(with: event)
    }
  }

  /// The chosen or main one is a white pill.
  var role: ReadyDialogRole { .normal }
  /// A colour that is the value itself, drawn on both displays.
  var swatch: NSColor? { nil }
  /// An action is a pill. A control that holds a value overrides it.
  var cornerRadius: CGFloat { bounds.height / 2 }
  var look: ReadyControlStyle.Look {
    ReadyControlStyle.look(role, enabled: isEnabled, picked: isEnabled && (hovered || focused), down: pressed)
  }

  override func draw(_ dirtyRect: NSRect) {
    guard let context = NSGraphicsContext.current?.cgContext else { return }
    ReadyControlStyle.surface(look, in: bounds, radius: cornerRadius, focused: focused, context: context)
    drawContent(context)
  }

  func drawContent(_ context: CGContext) {
    ReadySettingsDrawing.drawLabel(
      title, in: bounds.insetBy(dx: min(10, bounds.width * 0.12), dy: 0), context: context,
      color: look.text.cgColor, center: true)
  }
}

@MainActor
final class ReadySettingsTabButton: ReadyActionView, ReadyListItem {
  var selected = false {
    didSet {
      setAccessibilitySelected(selected)
      needsDisplay = true
    }
  }

  private let isBack: Bool
  private let categorySymbol: NSImage?

  init(title: String, isBack: Bool = false, categorySymbol: String? = nil) {
    self.isBack = isBack
    self.categorySymbol = categorySymbol.flatMap {
      NSImage(systemSymbolName:$0,accessibilityDescription:nil)?.withSymbolConfiguration(.init(paletteColors:[.white]))
    }
    super.init(title: title)
  }

  required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }

  override func draw(_ dirtyRect: NSRect) {
    guard let context = NSGraphicsContext.current?.cgContext else { return }
    // The header draws the line below the arrow, as for its other controls.
    if isBack {
      SectionHeaderLayout.drawBack(in:bounds,context:context)
      return
    }
    if let categorySymbol {
      drawCategory(categorySymbol, in:context)
      return
    }
    ReadySettingsDrawing.drawLabel(
      title, in: bounds.insetBy(dx: 15, dy: 0), context: context,
      color: selected || focused || hovered ? ReadySettingsDrawing.text : ReadySettingsDrawing.muted)
  }

  private var header: MetalCanvas? { isBack ? window?.contentView as? MetalCanvas : nil }
  override func becomeFirstResponder() -> Bool {
    header?.redraw()
    return super.becomeFirstResponder()
  }
  override func resignFirstResponder() -> Bool {
    header?.redraw()
    return super.resignFirstResponder()
  }
  override func mouseExited(with event:NSEvent) {
    super.mouseExited(with:event)
    header?.redraw()
  }

  override func mouseEntered(with event:NSEvent) {
    super.mouseEntered(with:event)
    if let header {
      header.redraw()
      if !header.externalLibraryActive { ReadyInterfaceSounds.play(.movement) }
    }
    // AppKit can coalesce a crossing into a tracking-area event without
    // delivering a separate mouseMoved to the window.
    guard !isBack, let ready = window as? ReadyWindow else { return }
    ready.listFocus.point(event.locationInWindow,in:ready)
  }

  private func drawCategory(_ image:NSImage, in context:CGContext) {
    let bright = selected || focused || hovered || pressed
    let compact = bounds.width < 265
    let iconSize:CGFloat = compact ? 19 : 22
    if bounds.width >= 185 {
      let box = CGRect(x:compact ? 11 : 16,y:bounds.midY-iconSize/2,width:iconSize,height:iconSize)
      image.draw(in:CanvasGeometry.aspectFit(image.size,in:box),from:.zero,operation:.sourceOver,
                 fraction:bright ? 1 : 0.78,respectFlipped:true,hints:nil)
    }
    let left:CGFloat = bounds.width < 185 ? 10 : compact ? 40 : 52
    let textWidth = max(0,bounds.width-left-(compact ? 8 : 37))
    let fontSize:CGFloat = bounds.width < 185 ? 13 : compact ? 15 : 17
    let style = NSMutableParagraphStyle()
    style.lineBreakMode = .byWordWrapping
    let name = NSAttributedString(string:title,attributes:[
      .font:NSFont.systemFont(ofSize:fontSize,weight:selected ? .semibold : .medium),
      .foregroundColor:NSColor(white:1,alpha:bright ? 1 : 0.86),.paragraphStyle:style])
    let options: NSString.DrawingOptions = [.usesLineFragmentOrigin,.truncatesLastVisibleLine]
    let h = min(bounds.height-2,ceil(name.boundingRect(with:CGSize(width:textWidth,height:bounds.height-2),
                                                      options:options).height))
    name.draw(with:CGRect(x:left,y:floor(bounds.midY-h/2),width:textWidth,height:h+1),options:options)
    context.setFillColor(CGColor(gray:1,alpha:0.1))
    context.fill(CGRect(x:10,y:bounds.maxY-1,width:max(0,bounds.width-20),height:1))
    guard !compact else { return }
    let x=bounds.maxX-20, y=bounds.midY
    context.setStrokeColor(CGColor(gray:1,alpha:bright ? 1 : 0.64))
    context.setLineWidth(1.7)
    context.setLineCap(.round)
    context.setLineJoin(.round)
    context.move(to:CGPoint(x:x-2.5,y:y-5))
    context.addLine(to:CGPoint(x:x+2.5,y:y))
    context.addLine(to:CGPoint(x:x-2.5,y:y+5))
    context.strokePath()
  }
}

@MainActor
final class SettingsSlider: NSView, ReadyPageSliderControl {
  var step: Double = 0.05
  var minValue: Double = 0
  var maxValue: Double = 1
  var doubleValue: Double = 0 { didSet { needsDisplay = true } }
  var isEnabled = true {
    didSet {
      setAccessibilityEnabled(isEnabled)
      needsDisplay = true
    }
  }
  var onChange: ((Double) -> Void)?
  var onCommit: ((Double) -> Void)?
  private var trackingPointer = false

  override init(frame: NSRect = .zero) {
    super.init(frame: frame)
    setAccessibilityElement(true)
    setAccessibilityRole(.slider)
  }
  required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }

  override var isFlipped: Bool { true }
  override var acceptsFirstResponder: Bool { isEnabled }
  override func becomeFirstResponder() -> Bool {
    needsDisplay = true
    return true
  }
  override func resignFirstResponder() -> Bool {
    needsDisplay = true
    return true
  }
  override func accessibilityValue() -> Any? { doubleValue }
  override func accessibilityMinValue() -> Any? { minValue }
  override func accessibilityMaxValue() -> Any? { maxValue }
  override func accessibilityPerformIncrement() -> Bool {
    adjust(1)
    return isEnabled
  }
  override func accessibilityPerformDecrement() -> Bool {
    adjust(-1)
    return isEnabled
  }

  override func draw(_ dirtyRect: NSRect) {
    guard let context = NSGraphicsContext.current?.cgContext else { return }
    let track = CGRect(x: 8, y: bounds.midY - 2, width: max(0, bounds.width - 16), height: 4)
    context.setFillColor(ReadyControlStyle.track.cgColor)
    context.addPath(CGPath(roundedRect: track, cornerWidth: 2, cornerHeight: 2, transform: nil))
    context.fillPath()
    let fraction =
      maxValue > minValue ? max(0, min(1, (doubleValue - minValue) / (maxValue - minValue))) : 0
    let x = track.minX + track.width * fraction
    context.setFillColor(isEnabled ? ReadySettingsDrawing.accent : ReadySettingsDrawing.disabled)
    let fill = CGRect(x: track.minX, y: track.minY, width: x - track.minX, height: track.height)
    context.addPath(CGPath(roundedRect: fill, cornerWidth: 2, cornerHeight: 2, transform: nil))
    context.fillPath()
    context.fillEllipse(in: CGRect(x: x - 7, y: bounds.midY - 7, width: 14, height: 14))
    if window?.firstResponder === self {
      context.setStrokeColor(ReadyControlStyle.focus.cgColor)
      context.setLineWidth(1.5)
      context.strokeEllipse(in: CGRect(x: x - 9.25, y: bounds.midY - 9.25, width: 18.5, height: 18.5))
    }
  }

  override func mouseDown(with event: NSEvent) {
    guard isEnabled else { return }
    window?.makeFirstResponder(self)
    trackingPointer = true
    position(event)
  }
  override func mouseDragged(with event: NSEvent) {
    if trackingPointer { position(event) }
  }
  override func mouseUp(with event: NSEvent) {
    guard trackingPointer else { return }
    trackingPointer = false
    guard isEnabled else { return }
    position(event)
    onCommit?(doubleValue)
  }

  override func keyDown(with event: NSEvent) {
    switch event.keyCode {
    case 123, 125: adjust(-1)
    case 124, 126: adjust(1)
    default: super.keyDown(with: event)
    }
  }

  func adjust(_ direction: Int) { setValue(doubleValue + Double(direction) * step) }

  private func position(_ event: NSEvent) {
    guard bounds.width > 16 else { return }
    let fraction = (convert(event.locationInWindow, from: nil).x - 8) / (bounds.width - 16)
    _ = updateValue(minValue + fraction * (maxValue - minValue))
  }

  func setValue(_ value: Double) {
    if updateValue(value) { onCommit?(doubleValue) }
  }

  private func updateValue(_ value: Double) -> Bool {
    guard isEnabled, value.isFinite else { return false }
    doubleValue = min(maxValue, max(minValue, value))
    onChange?(doubleValue)
    return true
  }
}

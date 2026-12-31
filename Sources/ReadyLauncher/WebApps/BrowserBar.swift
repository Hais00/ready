// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore
import ReadyHostedView

/// Trusted UI, outside the document. The display client sees its pixels,
/// never a persisted copy of the address or the text being edited.
@MainActor final class BrowserBar: NSView, NSTextFieldDelegate {
  static let height: CGFloat = 60
  let address = NSTextField()
  var submit: ((String) -> Void)?
  var command: ((WebAppAction) -> Void)?
  var share: (() -> Void)?
  var changed: (() -> Void)?
  var editing: Bool { address.currentEditor() != nil }
  private let names = ["house", "chevron.left", "chevron.right", "arrow.clockwise", "square.and.arrow.up", "xmark"]
  private var controls = [NSButton]()
  private(set) var focused: Int?
  private var url: URL?
  /// Pixels per point of the monitor that shows the mirror.
  var density: CGFloat = 1
  private var loading = false
  private var secure = false
  private var bitmap: CanvasRaster?
  private var writer: OpaquePointer?
  private var bitmapName = ""
  var external = false
  override var isFlipped: Bool { true }

  init() {
    super.init(frame: NSRect(x: 0, y: 0, width: 900, height: Self.height))
    appearance = NSAppearance(named: .darkAqua)
    identifier = .init("web.browser.bar")
    address.identifier = .init("web.browser.address")
    address.delegate = self
    address.placeholderString = loc("Cerca o inserisci un indirizzo")
    address.setAccessibilityLabel(loc("Indirizzo web"))
    address.isBordered = false
    address.drawsBackground = false
    address.usesSingleLineMode = true
    address.lineBreakMode = .byTruncatingTail
    address.font = .systemFont(ofSize: 14)
    address.textColor = .white
    address.focusRingType = .none
    addSubview(address)
    let labels = [loc("Home"), loc("Indietro"), loc("Avanti"), loc("Ricarica"), loc("Condividi"), loc("Chiudi")]
    for (i, name) in names.enumerated() {
      let button = NSButton()
      button.image = icon(name)
      button.imagePosition = .imageOnly
      button.bezelStyle = .texturedRounded
      button.isBordered = false
      button.toolTip = labels[i]
      button.setAccessibilityLabel(labels[i])
      button.identifier = .init("web.browser." + (i == 4 ? "share" : name))
      button.target = self
      button.action = #selector(press(_:))
      button.tag = i
      controls.append(button)
      addSubview(button)
    }
  }

  required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }
  deinit { if let writer { ReadyWebFrameClose(writer) } }

  private func icon(_ name: String) -> NSImage? {
    let config = NSImage.SymbolConfiguration(pointSize: 16, weight: .medium)
      .applying(.init(paletteColors: [.white]))
    return NSImage(systemSymbolName: name, accessibilityDescription: nil)?.withSymbolConfiguration(config)
  }

  private var side: CGFloat { min(40, max(25, floor((bounds.width - 132) / 6))) }
  private var fieldRect: CGRect {
    let start = 16 + 4 * side
    return CGRect(x: start, y: 10, width: max(66, bounds.width - start - 16 - side * 2), height: 39)
  }

  override func layout() {
    super.layout()
    for (i, button) in controls.enumerated() {
      let x = i < 4 ? 8 + CGFloat(i) * side : bounds.width - 8 - CGFloat(6-i) * side
      button.frame = CGRect(x: x, y: 10, width: side, height: 40)
    }
    let field = fieldRect
    address.frame = CGRect(x: field.minX + 32, y: 20, width: max(30, field.width - 44), height: 21)
  }

  func update(url: URL?, back: Bool, forward: Bool, loading: Bool, canShare: Bool) {
    self.url = url
    self.loading = loading
    secure = canShare && url?.scheme == "https"
    controls[1].isEnabled = back
    controls[2].isEnabled = forward
    controls[3].isEnabled = url != nil
    controls[4].isEnabled = canShare
    if !editing { address.stringValue = url?.absoluteString ?? "" }
    needsDisplay = true
  }

  @objc private func press(_ sender: NSButton) {
    guard sender.isEnabled else { return }
    switch sender.tag {
    case 0: command?(.home)
    case 1: command?(.back)
    case 2: command?(.forward)
    case 3: command?(.reload)
    case 4: share?()
    case 5: command?(.close)
    default: break
    }
  }

  func selectAddress() {
    focused = nil
    window?.makeFirstResponder(address)
    address.selectText(nil)
    refresh()
  }

  func cancelEdit() {
    focused = nil
    window?.makeFirstResponder(nil)
    address.stringValue = url?.absoluteString ?? ""
    refresh()
  }

  func controlTextDidBeginEditing(_ obj: Notification) { refresh() }
  func controlTextDidChange(_ obj: Notification) { refresh() }
  func controlTextDidEndEditing(_ obj: Notification) {
    address.stringValue = url?.absoluteString ?? ""
    refresh()
  }

  func control(_ control: NSControl, textView: NSTextView, doCommandBy selector: Selector) -> Bool {
    if selector == #selector(NSResponder.insertNewline(_:)) {
      let value = textView.string
      submit?(value)
      return true
    }
    if selector == #selector(NSResponder.cancelOperation(_:)) { cancelEdit(); return true }
    return false
  }

  func handleEditShortcut(_ event: NSEvent) -> Bool {
    guard let editor = address.currentEditor(), event.modifierFlags.contains(.command) else { return false }
    switch event.charactersIgnoringModifiers?.lowercased() {
    case "a": editor.selectAll(nil)
    case "v": editor.paste(nil)
    case "c": editor.copy(nil)
    case "x": editor.cut(nil)
    default: return false
    }
    refresh()
    return true
  }

  func pointer(x: Double, y: Double) {
    clearFocus()
    let point = CGPoint(x: x * bounds.width, y: y * bounds.height)
    if fieldRect.contains(point) { selectAddress(); return }
    if let button = controls.first(where: { $0.frame.contains(point) }) { press(button) }
  }

  /// The controller arrives on the address without editing it.
  func focusAddress() {
    focused = -1
    refresh()
  }

  func clearFocus() {
    if focused != nil { focused = nil; refresh() }
  }

  // The same toolbar is drawn on both displays. The address field sits
  // between reload and share. Skip unavailable history and share controls.
  func controller(_ action: ControllerNavigation.Action) -> Bool {
    let order = [0,1,2,3,-1,4,5].filter { $0 == -1 || controls[$0].isEnabled }
    let index = order.firstIndex(of: focused ?? -1) ?? order.firstIndex(of: -1)!
    switch action {
    case .move(.up): focused = -1
    case .move(.left): focused = order[max(0,index-1)]
    case .move(.right): focused = order[min(order.count-1,index+1)]
    case .activate:
      if let focused, focused >= 0 { press(controls[focused]) }
      else if let editor = address.currentEditor(), !editor.string.isEmpty { submit?(editor.string) }
      else { selectAddress() }
      return true
    default: return false
    }
    if editing && focused != -1 { window?.makeFirstResponder(nil) }
    refresh()
    return true
  }

  private func refresh() {
    needsDisplay = true
    changed?()
  }

  override func draw(_ dirtyRect: NSRect) { drawBase() }

  private func drawBase() {
    NSColor(white: 0.095, alpha: 1).setFill()
    bounds.fill()
    NSColor(white: 0.20, alpha: 1).setFill()
    CGRect(x: 0, y: bounds.maxY-1, width: bounds.width, height: 1).fill()
    let pill = NSBezierPath(roundedRect: fieldRect, xRadius: 12, yRadius: 12)
    NSColor(white: 0.16, alpha: 1).setFill()
    pill.fill()
    let highlighted = editing || focused == -1
    NSColor(white: 1, alpha: highlighted ? 0.62 : 0.10).setStroke()
    pill.lineWidth = highlighted ? 1.5 : 1
    pill.stroke()
    if let focused, focused >= 0 {
      let rect = controls[focused].frame.insetBy(dx: 2, dy: 2)
      NSColor(white: 1, alpha: 0.17).setFill()
      NSBezierPath(roundedRect: rect, xRadius: 10, yRadius: 10).fill()
    }
    let iconName = url == nil || editing ? "magnifyingglass" : secure ? "lock.fill" : "globe"
    drawIcon(icon(iconName), center: CGPoint(x: fieldRect.minX + 18, y: fieldRect.midY), size: 13, alpha: 0.7)
    if loading {
      NSColor(white: 1, alpha: 0.75).setFill()
      CGRect(x: fieldRect.midX - fieldRect.width * 0.2, y: fieldRect.maxY-1, width: fieldRect.width * 0.4, height: 2).fill()
    }
  }

  private func drawIcon(_ image: NSImage?, center: CGPoint, size: CGFloat, alpha: CGFloat) {
    guard let image else { return }
    let factor = size / max(image.size.width, image.size.height, 1)
    let w = image.size.width * factor, h = image.size.height * factor
    image.draw(in: CGRect(x: center.x-w/2, y: center.y-h/2, width: w, height: h), from: .zero,
               operation: .sourceOver, fraction: alpha, respectFlipped: true, hints: nil)
  }

  private func drawField() {
    let editor = address.currentEditor()
    let input = editor?.string ?? address.stringValue
    let font = address.font ?? .systemFont(ofSize: 14)
    let string = input.isEmpty ? address.placeholderString ?? "" : input
    let attrs: [NSAttributedString.Key: Any] = [.font: font, .foregroundColor: NSColor(white: 1, alpha: input.isEmpty ? 0.5 : 1)]
    let box = address.frame
    NSGraphicsContext.saveGraphicsState()
    NSBezierPath(rect: box).addClip()
    var x = box.minX
    if let selection = editor?.selectedRange {
      let value = input as NSString
      if NSMaxRange(selection) <= value.length {
        let start = (value.substring(to: selection.location) as NSString).size(withAttributes: attrs).width
        let width = (value.substring(with: selection) as NSString).size(withAttributes: attrs).width
        x -= max(0, start + width + 2 - box.width)
        NSColor(white: 1, alpha: selection.length > 0 ? 0.26 : 1).setFill()
        CGRect(x: x+start, y: box.minY, width: max(1.5,width), height: box.height).fill()
      }
    }
    (string as NSString).draw(at: CGPoint(x: x, y: box.minY + 1), withAttributes: attrs)
    NSGraphicsContext.restoreGraphicsState()
  }

  func releaseMirror() {
    if let writer { ReadyWebFrameClose(writer) }
    writer = nil
    bitmap = nil
    bitmapName = ""
  }

  func mirror(send: (String) -> Void) -> WebAppBarModel? {
    guard external, window != nil, bounds.width >= 300 else { return nil }
    let w = min(Int((bounds.width * density).rounded()), Int(ReadyWebMaxWidth))
    let scale = CGFloat(w)/bounds.width
    let h = Int((bounds.height*scale).rounded())
    if bitmap?.width != w || bitmap?.height != h {
      releaseMirror()
      bitmapName = "/rw-" + UUID().uuidString.replacingOccurrences(of: "-", with: "").prefix(24).lowercased()
      bitmap = CanvasRaster(width: w, height: h)
      writer = ReadyWebFrameCreate(bitmapName, UInt32(w), UInt32(h))
    }
    guard let bitmap, let writer else { return nil }
    bitmap.draw(logicalSize: bounds.size, scale: scale) { _ in
      drawBase()
      for button in controls {
        drawIcon(button.image, center: CGPoint(x: button.frame.midX, y: button.frame.midY),
                 size: 20, alpha: button.isEnabled ? 1 : 0.3)
      }
      drawField()
    }
    if ReadyWebFramePublish(writer, bitmap.data, bitmap.bytesPerRow, bitmap.bytesPerRow * h) > 0 { send(bitmapName) }
    return WebAppBarModel(surface: bitmapName, width: w, height: h)
  }
}

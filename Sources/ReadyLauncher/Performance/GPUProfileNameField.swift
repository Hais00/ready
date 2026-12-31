// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import CoreText
import LauncherCore

/// Single-line input drawn by Ready. The responder supplies IME and keyboard events.
@MainActor
final class GPUProfileNameField: ReadyActionView, @preconcurrency NSTextInputClient, KeyboardTextField {
  static let maximumLength = 256
  private(set) var value: String
  private var selection: NSRange
  private var marked = NSRange(location: NSNotFound, length: 0)
  var onCancel: (() -> Void)?
  var onChange: (() -> Void)?
  var onKey: ((NSEvent) -> Bool)?

  init(name: String) {
    value = name
    selection = NSRange(location: 0, length: name.utf16.count)
    super.init(title: loc("Nome del profilo"))
    setAccessibilityRole(.textField)
    setAccessibilityLabel(title)
    setAccessibilityValue(name)
  }

  required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }
  override var cornerRadius: CGFloat { ReadyControlStyle.radius }

  static func canEdit(_ text: String) -> Bool {
    text.utf16.count <= maximumLength
      && text.unicodeScalars.allSatisfy {
        $0.properties.generalCategory != .control && !CharacterSet.newlines.contains($0)
          && !(0x202a...0x202e).contains($0.value) && !(0x2066...0x2069).contains($0.value)
      }
  }

  var normalizedName: String? {
    guard !hasMarkedText(), Self.canEdit(value) else { return nil }
    let name = value.trimmingCharacters(in: .whitespacesAndNewlines)
    return name.isEmpty ? nil : name
  }

  func updateFromProjection(_ text: String, commit: Bool) {
    guard isEnabled, Self.canEdit(text) else { return }
    marked = NSRange(location: NSNotFound, length: 0)
    selection = NSRange(location: text.utf16.count, length: 0)
    changeValue(text)
    if commit { activate() }
  }

  override func activate() {
    guard isEnabled else { return }
    if hasMarkedText() { unmarkText() }
    super.activate()
  }

  override func resetCursorRects() { if isEnabled { addCursorRect(bounds, cursor: .iBeam) } }
  override func mouseDown(with event: NSEvent) {
    guard isEnabled else { return }
    window?.makeFirstResponder(self)
    let index = index(at: convert(event.locationInWindow, from: nil))
    selection =
      event.clickCount > 1
      ? NSRange(location: 0, length: value.utf16.count) : NSRange(location: index, length: 0)
    needsDisplay = true
  }
  override func mouseUp(with event: NSEvent) {}

  override func keyDown(with event: NSEvent) {
    guard isEnabled else { return }
    if event.keyCode == 48, onKey?(event) == true { return }
    if event.modifierFlags.contains(.command), handleClipboard(event) { return }
    interpretKeyEvents([event])
  }

  override func performKeyEquivalent(with event: NSEvent) -> Bool {
    guard focused, event.modifierFlags.contains(.command) else {
      return super.performKeyEquivalent(with: event)
    }
    return handleClipboard(event) || super.performKeyEquivalent(with: event)
  }

  private func handleClipboard(_ event: NSEvent) -> Bool {
    switch event.charactersIgnoringModifiers?.lowercased() {
    case "a": selection = NSRange(location: 0, length: value.utf16.count)
    case "v":
      if let text = NSPasteboard.general.string(forType: .string) {
        insertText(text, replacementRange: NSRange(location: NSNotFound, length: 0))
      }
    case "c", "x":
      if selection.length > 0, let range = Range(selection, in: value) {
        NSPasteboard.general.clearContents()
        NSPasteboard.general.setString(String(value[range]), forType: .string)
        if event.charactersIgnoringModifiers?.lowercased() == "x" { replace("", in: selection) }
      }
    default: return false
    }
    needsDisplay = true
    return true
  }

  override func doCommand(by selector: Selector) {
    switch NSStringFromSelector(selector) {
    case "insertNewline:", "insertNewlineIgnoringFieldEditor:": activate()
    case "cancelOperation:": onCancel?()
    case "moveLeft:", "moveBackward:": move(backward: true)
    case "moveRight:", "moveForward:": move(backward: false)
    case "moveToBeginningOfLine:": selection = NSRange(location: 0, length: 0)
    case "moveToEndOfLine:": selection = NSRange(location: value.utf16.count, length: 0)
    case "deleteBackward:": delete(backward: true)
    case "deleteForward:": delete(backward: false)
    default: return
    }
    needsDisplay = true
  }

  var keyboardField: OnScreenKeyboard.Field { .text }
  func keyboard(_ command: OnScreenKeyboard.Command) {
    guard isEnabled else { return }
    switch command {
    case .insert(let text): insertText(text, replacementRange: NSRange(location: NSNotFound, length: 0))
    case .deleteBackward: doCommand(by: #selector(deleteBackward(_:)))
    case .left: doCommand(by: #selector(moveLeft(_:)))
    case .right: doCommand(by: #selector(moveRight(_:)))
    case .enter: activate()
    case .close: break
    }
  }

  private func adjacent(to location: Int, backward: Bool) -> NSRange? {
    let count = value.utf16.count
    let index = backward ? location - 1 : location
    guard (0..<count).contains(index) else { return nil }
    return (value as NSString).rangeOfComposedCharacterSequence(at: index)
  }

  private func move(backward: Bool) {
    let edge = backward ? selection.location : NSMaxRange(selection)
    let step = selection.length == 0 ? adjacent(to: edge, backward: backward) : nil
    let location = step.map { backward ? $0.location : NSMaxRange($0) } ?? edge
    selection = NSRange(location: location, length: 0)
  }

  private func delete(backward: Bool) {
    if selection.length > 0 {
      replace("", in: selection)
    } else if let range = adjacent(to: selection.location, backward: backward) {
      replace("", in: range)
    }
  }

  func insertText(_ string: Any, replacementRange: NSRange) {
    guard let text = plainText(string) else { return }
    replace(text, in: replacement(for: replacementRange))
  }

  func setMarkedText(_ string: Any, selectedRange: NSRange, replacementRange: NSRange) {
    guard let text = plainText(string) else { return }
    let replaced = replacement(for: replacementRange)
    let length = text.utf16.count
    guard let next = replacing(text, in: replaced), selectedRange.location <= length,
      selectedRange.length <= length - selectedRange.location
    else { return }
    marked = NSRange(location: replaced.location, length: length)
    selection = NSRange(
      location: replaced.location + selectedRange.location, length: selectedRange.length)
    changeValue(next)
  }

  func unmarkText() {
    marked = NSRange(location: NSNotFound, length: 0)
    onChange?()
    needsDisplay = true
  }
  func selectedRange() -> NSRange { selection }
  func markedRange() -> NSRange { marked }
  func hasMarkedText() -> Bool { marked.location != NSNotFound && marked.length > 0 }
  func validAttributesForMarkedText() -> [NSAttributedString.Key] { [.underlineStyle] }

  func attributedSubstring(forProposedRange range: NSRange, actualRange: NSRangePointer?)
    -> NSAttributedString?
  {
    guard let substring = Range(range, in: value) else { return nil }
    actualRange?.pointee = range
    return NSAttributedString(string: String(value[substring]))
  }

  func firstRect(forCharacterRange range: NSRange, actualRange: NSRangePointer?) -> NSRect {
    guard let window else { return .zero }
    actualRange?.pointee = range
    let line = ReadySettingsDrawing.label(value)
    let start = min(range.location, value.utf16.count)
    let x = lineOrigin(line) + offset(line, at: start)
    let end = offset(line, at: start + min(range.length, value.utf16.count - start))
    return window.convertToScreen(
      convert(
        CGRect(
          x: x, y: 0,
          width: max(1, end - offset(line, at: start)), height: bounds.height), to: nil))
  }

  func characterIndex(for point: NSPoint) -> Int {
    guard let window else { return 0 }
    let windowPoint = window.convertPoint(fromScreen: point)
    return index(at: convert(windowPoint, from: nil))
  }

  private func index(at point: NSPoint) -> Int {
    let line = ReadySettingsDrawing.label(value)
    let start = lineOrigin(line)
    let index = CTLineGetStringIndexForPosition(line, CGPoint(x: point.x - start, y: 0))
    let count = value.utf16.count
    guard index != kCFNotFound else { return point.x < start ? 0 : count }
    if index < count {
      return (value as NSString).rangeOfComposedCharacterSequence(at: index).location
    }
    return count
  }

  private func offset(_ line: CTLine, at index: Int) -> CGFloat {
    CTLineGetOffsetForStringIndex(line, min(value.utf16.count, index), nil)
  }

  private func lineOrigin(_ line: CTLine) -> CGFloat {
    let caret = offset(line, at: NSMaxRange(selection))
    return 9 - max(0, caret - max(0, bounds.width - 18))
  }

  override func drawContent(_ context: CGContext) {
    let line = ReadySettingsDrawing.label(value)
    let x = lineOrigin(line)
    let caret = x + offset(line, at: NSMaxRange(selection))
    let start = x + offset(line, at: selection.location)
    let y = bounds.midY
    context.saveGState()
    context.clip(to: bounds.insetBy(dx: 8, dy: 2))
    if focused {
      context.setFillColor(
        ReadySettingsDrawing.accent.copy(alpha: selection.length > 0 ? 0.25 : 1)
          ?? ReadySettingsDrawing.accent)
      context.fill(
        CGRect(x: min(start, caret), y: y - 10, width: max(1, abs(caret - start)), height: 20))
    }
    if hasMarkedText() {
      let start = x + offset(line, at: marked.location)
      let end = x + offset(line, at: NSMaxRange(marked))
      context.setFillColor(ReadySettingsDrawing.accent)
      context.fill(CGRect(x: min(start, end), y: y + 9, width: abs(end - start), height: 1))
    }
    var ascent: CGFloat = 0
    var descent: CGFloat = 0
    CTLineGetTypographicBounds(line, &ascent, &descent, nil)
    context.textMatrix = CGAffineTransform(scaleX: 1, y: -1)
    context.textPosition = CGPoint(x: x, y: y + (ascent - descent) / 2)
    CTLineDraw(line, context)
    context.restoreGState()
  }

  private func plainText(_ string: Any) -> String? {
    (string as? NSAttributedString)?.string ?? (string as? String)
  }
  private func replacement(for range: NSRange) -> NSRange {
    range.location != NSNotFound ? range : hasMarkedText() ? marked : selection
  }
  private func replacing(_ text: String, in range: NSRange) -> String? {
    guard isEnabled, Self.canEdit(text), let part = Range(range, in: value) else { return nil }
    let next = value.replacingCharacters(in: part, with: text)
    return Self.canEdit(next) ? next : nil
  }
  private func replace(_ text: String, in range: NSRange) {
    guard let next = replacing(text, in: range) else { return }
    marked = NSRange(location: NSNotFound, length: 0)
    selection = NSRange(location: range.location + text.utf16.count, length: 0)
    changeValue(next)
  }
  private func changeValue(_ text: String) {
    value = text
    setAccessibilityValue(text)
    needsDisplay = true
    onChange?()
  }
}

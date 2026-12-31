// SPDX-License-Identifier: GPL-3.0-only
import AppKit

/// For labels: a value from a file can be anything, and Int() stops the program on a huge one.
func wholeNumber(_ value: Double) -> Int { value.isFinite ? Int(min(1e9, max(-1e9, value)).rounded()) : 0 }

enum ControllerStyle {
  /// What is on, or what the game receives.
  static let accent = NSColor(white: 1, alpha: 0.92)
  static let text = NSColor(white: 0.98, alpha: 1)
  static let dim = ReadyControlStyle.note

  static func label(_ text: String = "", size: CGFloat = 12, weight: NSFont.Weight = .regular, color: NSColor = text) -> NSTextField {
    let label = NSTextField(wrappingLabelWithString: text)
    label.font = .systemFont(ofSize: size, weight: weight)
    label.textColor = color
    label.isSelectable = false
    return label
  }
  static func height(_ label: NSTextField, width: CGFloat) -> CGFloat {
    guard !label.stringValue.isEmpty, let cell = label.cell else { return 0 }
    return ceil(cell.cellSize(forBounds: NSRect(x: 0, y: 0, width: max(1, width), height: 4000)).height)
  }
}

/// One line of the controller pages. The controller moves between rows with up
/// and down and changes the focused one with left and right; the mouse uses the
/// real controls, which the external display projects as well.
@MainActor class ControllerRow: NSView {
  var visible: () -> Bool = { true }
  var onRefresh: (() -> Void)?
  var focusable: Bool { true }
  var focused = false { didSet { if focused != oldValue { showFocus() } } }

  init() {
    super.init(frame: .zero)
    wantsLayer = true
    layer?.cornerRadius = ReadyControlStyle.radius
  }
  required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }
  override var isFlipped: Bool { true }

  func refresh() { onRefresh?() }
  func height(_ width: CGFloat) -> CGFloat { 0 }
  /// Left and right. False lets the page decide.
  func adjust(_ delta: Int) -> Bool { false }
  func activate() {}

  func showFocus() {
    layer?.backgroundColor = focused ? NSColor(white: 1, alpha: 0.08).cgColor : nil
    layer?.borderWidth = focused ? 1.5 : 0
    layer?.borderColor = NSColor(white: 1, alpha: 0.6).cgColor
  }
}

/// Title and explanation on the left, a control on the right.
@MainActor class ControllerSettingRow: ControllerRow {
  let title: NSTextField
  let detail: NSTextField
  var detailText: (() -> String)?
  let control: NSView
  private let controlSize: NSSize

  init(_ title: String, detail: String, help: String?, control: NSView, size: NSSize) {
    self.title = ControllerStyle.label(title, size: 13, weight: .semibold)
    self.detail = ControllerStyle.label(detail, size: 11, color: ControllerStyle.dim)
    self.control = control
    controlSize = size
    super.init()
    [self.title, self.detail, control].forEach(addSubview)
    if let help { toolTip = help; self.title.toolTip = help; self.detail.toolTip = help }
    setAccessibilityLabel(title)
  }

  required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }
  override func refresh() {
    super.refresh()
    if let detailText { detail.stringValue = detailText() }
  }
  private func columns(_ width: CGFloat) -> (text: CGFloat, control: CGFloat, stacked: Bool) {
    let control = min(controlSize.width, width - 20)
    let text = width - control - 36
    return text < 210 && controlSize.width > 60 ? (width - 20, control, true) : (text, control, false)
  }
  override func height(_ width: CGFloat) -> CGFloat {
    let c = columns(width)
    let text = ControllerStyle.height(title, width: c.text) + ControllerStyle.height(detail, width: c.text) + 14
    return c.stacked ? text + controlSize.height + 6 : max(text, controlSize.height + 14)
  }
  override func layout() {
    super.layout()
    let c = columns(bounds.width)
    let titleHeight = ControllerStyle.height(title, width: c.text), detailHeight = ControllerStyle.height(detail, width: c.text)
    let top = c.stacked ? 7 : max(7, (bounds.height - titleHeight - detailHeight) / 2)
    title.frame = NSRect(x: 10, y: top, width: c.text, height: titleHeight)
    detail.frame = NSRect(x: 10, y: top + titleHeight, width: c.text, height: detailHeight)
    control.frame = c.stacked
      ? NSRect(x: 10, y: 10 + titleHeight + detailHeight, width: c.control, height: controlSize.height)
      : NSRect(x: bounds.width - c.control - 10, y: (bounds.height - controlSize.height) / 2, width: c.control, height: controlSize.height)
  }
}

@MainActor final class ControllerToggleRow: ControllerSettingRow {
  private let toggle = MetalToggleSwitch()
  private let get: () -> Bool
  private let set: (Bool) -> Void
  init(_ title: String, detail: String, help: String? = nil, get: @escaping () -> Bool, set: @escaping (Bool) -> Void) {
    self.get = get
    self.set = set
    super.init(title, detail: detail, help: help, control: toggle, size: NSSize(width: 46, height: 26))
    toggle.setAccessibilityLabel(title)
    refresh()
  }
  required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }
  override func refresh() {
    super.refresh()
    toggle.onToggle = nil
    if toggle.isOn != get() { toggle.isOn = get() }
    toggle.onToggle = { [weak self] value in self?.set(value) }
  }
  override func adjust(_ delta: Int) -> Bool {
    if toggle.isOn != (delta > 0) { toggle.isOn = delta > 0 }
    return true
  }
  override func activate() { toggle.isOn.toggle() }
  var value: Bool { toggle.isOn }
}

@MainActor final class ControllerSliderRow: ControllerSettingRow {
  private final class Box: NSView {
    let slider = SettingsSlider()
    let value = NSTextField(labelWithString: "")
    override var isFlipped: Bool { true }
    override func layout() {
      super.layout()
      slider.frame = NSRect(x: 0, y: 3, width: bounds.width - 70, height: 20)
      value.frame = NSRect(x: bounds.width - 64, y: 5, width: 64, height: 17)
    }
  }
  private let box = Box()
  private let step: Double
  private let format: (Double) -> String
  private let get: () -> Double
  private let set: (Double) -> Void

  init(
    _ title: String, detail: String, help: String? = nil, range: ClosedRange<Double>, step: Double,
    format: @escaping (Double) -> String = ControllerSliderRow.decimal,
    get: @escaping () -> Double, set: @escaping (Double) -> Void
  ) {
    self.step = step
    self.format = format
    self.get = get
    self.set = set
    super.init(title, detail: detail, help: help, control: box, size: NSSize(width: 300, height: 26))
    box.slider.step = step
    box.slider.minValue = range.lowerBound
    box.slider.maxValue = range.upperBound
    box.slider.onChange = { [weak self] _ in self?.moved() }
    box.slider.setAccessibilityLabel(title)
    box.value.font = .monospacedDigitSystemFont(ofSize: 12, weight: .semibold)
    box.value.textColor = ControllerStyle.text
    box.value.alignment = .right
    box.addSubview(box.slider)
    box.addSubview(box.value)
    refresh()
  }
  nonisolated static func decimal(_ value: Double) -> String { String(format: "%.2f", value).replacingOccurrences(of: ".", with: ",") }
  nonisolated static func percent(_ value: Double) -> String { "\(wholeNumber(value * 100)) %" }

  required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }
  override func refresh() {
    super.refresh()
    box.slider.doubleValue = get()
    box.value.stringValue = format(get())
  }
  private func apply(_ wanted: Double) {
    let value = min(box.slider.maxValue, max(box.slider.minValue, (wanted / step).rounded() * step))
    box.slider.doubleValue = value
    box.value.stringValue = format(value)
    set(value)
  }
  private func moved() { apply(box.slider.doubleValue) }
  override func adjust(_ delta: Int) -> Bool { apply(get() + Double(delta) * step); return true }
}

@MainActor final class ControllerChoiceRow: ControllerSettingRow {
  private let popup = MetalDropdownButton()
  private let items: () -> [String]
  private let get: () -> Int
  private let set: (Int) -> Void
  init(
    _ title: String, detail: String = "", help: String? = nil, width: CGFloat = 240,
    items: @escaping () -> [String], get: @escaping () -> Int, set: @escaping (Int) -> Void
  ) {
    self.items = items
    self.get = get
    self.set = set
    super.init(title, detail: detail, help: help, control: popup, size: NSSize(width: width, height: 30))
    popup.onSelect = { [weak self] index in self?.set(index) }
    refresh()
  }
  required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }
  override func refresh() {
    super.refresh()
    let titles = items()
    if popup.items != titles {
      popup.removeAllItems()
      popup.addItems(withTitles: titles)
    }
    popup.selectItem(at: max(0, get()))
  }
  override func adjust(_ delta: Int) -> Bool {
    let count = popup.items.count
    guard count > 0 else { return true }
    popup.activateItem(at: max(0, min(count - 1, popup.selectedIndex + delta)))
    return true
  }
  /// Confirm steps to the next choice and wraps, so no menu has to open.
  override func activate() {
    guard popup.items.count > 0 else { return }
    popup.activateItem(at: (popup.selectedIndex + 1) % popup.items.count)
  }
}

@MainActor final class ControllerButton: PopupButton {
  var ringVisible = false { didSet { if ringVisible != oldValue { needsDisplay = true } } }
  override var showsFocus: Bool { ringVisible || super.showsFocus }
  init(_ title: String, style: PopupButton.Style, target: AnyObject, action: Selector) {
    super.init(title: title, style: style, target: target, action: action)
    font = .systemFont(ofSize: 12, weight: .semibold)
  }
  required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }
  func rename(_ text: String) { title = text; needsDisplay = true }
  var preferredWidth: CGFloat { titleWidth }
}

/// A line of buttons; left and right move between them.
@MainActor final class ControllerButtonsRow: ControllerRow {
  struct Item {
    var title: () -> String
    var style: () -> PopupButton.Style = { .normal }
    var enabled: () -> Bool = { true }
    var visible: () -> Bool = { true }
    let action: () -> Void
    init(_ title: String, style: PopupButton.Style = .normal, enabled: @escaping () -> Bool = { true },
         visible: @escaping () -> Bool = { true }, action: @escaping () -> Void) {
      self.title = { title }
      self.style = { style }
      self.enabled = enabled
      self.visible = visible
      self.action = action
    }
  }
  private let items: [Item]
  private var buttons = [ControllerButton]()
  private var cell = 0
  /// In line with the text of the other rows.
  var inset: CGFloat = 10
  init(_ items: [Item]) {
    self.items = items
    super.init()
    for (index, item) in items.enumerated() {
      let button = ControllerButton(item.title(), style: item.style(), target: self, action: #selector(clicked(_:)))
      button.tag = index
      buttons.append(button)
      addSubview(button)
    }
    refresh()
  }
  required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }
  override func refresh() {
    super.refresh()
    for (item, button) in zip(items, buttons) {
      if button.title != item.title() { button.rename(item.title()) }
      if button.buttonStyle != item.style() { button.buttonStyle = item.style() }
      if button.isEnabled != item.enabled() { button.isEnabled = item.enabled() }
      button.isHidden = !item.visible()
    }
    showFocus()
    needsLayout = true
  }
  private var usable: [Int] { buttons.indices.filter { !buttons[$0].isHidden && buttons[$0].isEnabled } }
  override var focusable: Bool { !usable.isEmpty }
  @objc private func clicked(_ sender: NSButton) { items[sender.tag].action() }
  override func adjust(_ delta: Int) -> Bool {
    let usable = usable
    guard !usable.isEmpty else { return false }
    let position = usable.firstIndex(of: cell) ?? 0
    cell = usable[max(0, min(usable.count - 1, position + delta))]
    showFocus()
    return true
  }
  override func activate() {
    guard let index = usable.contains(cell) ? cell : usable.first else { return }
    items[index].action()
  }
  override func showFocus() {
    let current = usable.contains(cell) ? cell : usable.first
    for (index, button) in buttons.enumerated() { button.ringVisible = focused && index == current }
  }
  func select(_ index: Int) { cell = index; showFocus() }
  var mainButton: NSButton? { buttons.first { !$0.isHidden && $0.isEnabled && $0.buttonStyle == .primary } }

  private func place(_ whole: CGFloat, apply: Bool) -> CGFloat {
    let width = whole - inset * 2
    var x: CGFloat = 0, y: CGFloat = 4
    for button in buttons where !button.isHidden {
      let w = min(width, max(72, button.preferredWidth))
      if x > 0, x + w > width { x = 0; y += 40 }
      if apply { button.frame = NSRect(x: inset + x, y: y, width: w, height: 32) }
      x += w + 8
    }
    return y + 36
  }
  override func height(_ width: CGFloat) -> CGFloat { buttons.contains { !$0.isHidden } ? place(width, apply: false) : 0 }
  override func layout() { super.layout(); _ = place(bounds.width, apply: true) }
}

@MainActor final class ControllerTextRow: ControllerRow {
  let label: NSTextField
  private let text: () -> String
  override var focusable: Bool { false }
  init(size: CGFloat = 12, weight: NSFont.Weight = .regular, color: NSColor = ControllerStyle.dim, _ text: @escaping () -> String) {
    self.text = text
    label = ControllerStyle.label(size: size, weight: weight, color: color)
    super.init()
    addSubview(label)
    refresh()
  }
  required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }
  override func refresh() {
    super.refresh()
    if label.stringValue != text() { label.stringValue = text() }
  }
  override func height(_ width: CGFloat) -> CGFloat {
    let height = ControllerStyle.height(label, width: width - 20)
    return height == 0 ? 0 : height + 10
  }
  override func layout() { super.layout(); label.frame = NSRect(x: 10, y: 5, width: bounds.width - 20, height: bounds.height - 8) }
}

/// A drawing or any other view between the rows.
@MainActor final class ControllerViewRow: ControllerRow {
  private let content: NSView
  private let measure: (CGFloat) -> CGFloat
  override var focusable: Bool { false }
  init(_ content: NSView, height: @escaping (CGFloat) -> CGFloat) {
    self.content = content
    measure = height
    super.init()
    addSubview(content)
  }
  required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }
  override func height(_ width: CGFloat) -> CGFloat { measure(width - 20) + 8 }
  override func layout() { super.layout(); content.frame = NSRect(x: 10, y: 4, width: bounds.width - 20, height: bounds.height - 8) }
}

/// The line that opens and closes a group of advanced settings.
@MainActor final class ControllerFoldRow: ControllerRow {
  private let button: ControllerFoldButton
  private let name: String
  private let get: () -> Bool
  private let set: (Bool) -> Void
  private let note: NSTextField
  init(_ title: String, detail: String, get: @escaping () -> Bool, set: @escaping (Bool) -> Void) {
    name = title
    self.get = get
    self.set = set
    button = ControllerFoldButton(title: title, target: nil, action: nil)
    note = ControllerStyle.label(detail, size: 11, color: ControllerStyle.dim)
    super.init()
    button.isBordered = false
    button.alignment = .left
    button.focusRingType = .none
    button.target = self
    button.action = #selector(clicked)
    addSubview(button)
    addSubview(note)
    refresh()
  }
  required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }
  override func refresh() {
    super.refresh()
    button.attributedTitle = NSAttributedString(string: (get() ? "▾  " : "▸  ") + name, attributes: [
      .font: NSFont.systemFont(ofSize: 14, weight: .bold), .foregroundColor: ControllerStyle.text,
    ])
  }
  @objc private func clicked() { set(!get()) }
  override func activate() { clicked() }
  override func adjust(_ delta: Int) -> Bool { if get() != (delta > 0) { set(delta > 0) }; return true }
  override func height(_ width: CGFloat) -> CGFloat { 30 + ControllerStyle.height(note, width: width - 38) }
  override func layout() {
    super.layout()
    button.frame = NSRect(x: 10, y: 4, width: bounds.width - 20, height: 22)
    note.frame = NSRect(x: 28, y: 26, width: bounds.width - 38, height: max(0, bounds.height - 28))
  }
}
/// Projected as a plain line of text, not as a filled button.
final class ControllerFoldButton: NSButton, DisplayButtonAppearance {
  var displayButtonColors: (fill: NSColor, text: NSColor, radius: Double) { (.clear, .white, 6) }
}

/// A name that can be typed. Confirm puts the cursor in the field.
@MainActor final class ControllerFieldRow: ControllerSettingRow, NSTextFieldDelegate {
  private let field = MetalTextField(frame: .zero)
  private let get: () -> String
  private let set: (String) -> Void
  init(_ title: String, detail: String, get: @escaping () -> String, set: @escaping (String) -> Void) {
    self.get = get
    self.set = set
    super.init(title, detail: detail, help: nil, control: field, size: NSSize(width: 240, height: 32))
    field.target = self
    field.action = #selector(commit)
    field.delegate = self
    refresh()
  }
  required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }
  override func refresh() {
    super.refresh()
    if field.currentEditor() == nil { field.stringValue = get() }
  }
  @objc private func commit() { if field.stringValue != get() { set(field.stringValue) } }
  func controlTextDidEndEditing(_ notification: Notification) { commit() }
  override func activate() { window?.makeFirstResponder(field) }
}

/// A titled card with rows. Hidden rows take no space.
@MainActor final class ControllerCard: MetalCard {
  private let heading: NSTextField
  let rows: [ControllerRow]
  var visible: () -> Bool = { true }
  init(_ title: String, _ rows: [ControllerRow]) {
    heading = ControllerStyle.label(title, size: 14, weight: .bold)
    self.rows = rows
    super.init(frame: .zero)
    heading.isHidden = title.isEmpty
    addSubview(heading)
    rows.forEach(addSubview)
  }
  required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }

  func refresh() {
    isHidden = !visible()
    for row in rows {
      row.isHidden = !row.visible()
      if !row.isHidden { row.refresh() }
    }
  }
  @discardableResult func arrange(_ width: CGFloat) -> CGFloat {
    var y: CGFloat = 12
    if !heading.isHidden { heading.frame = NSRect(x: 18, y: y, width: width - 36, height: 20); y += 28 }
    for row in rows where !row.isHidden {
      let height = row.height(width - 16)
      row.frame = NSRect(x: 8, y: y, width: width - 16, height: height)
      row.needsLayout = true
      y += height + (height > 0 ? 2 : 0)
    }
    return y + 10
  }
}

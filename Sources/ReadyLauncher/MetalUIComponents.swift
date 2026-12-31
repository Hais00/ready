// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore

// MARK: - Metal-Themed Custom Button (No Aqua Bezels)
@MainActor
class PopupButton: NSButton, DisplayButtonAppearance {
  enum Style {
    case normal
    case primary
    case destructive

    var role: ReadyDialogRole {
      switch self {
      case .normal: .normal
      case .primary: .primary
      case .destructive: .destructive
      }
    }
  }

  var buttonStyle: Style = .normal {
    didSet { needsDisplay = true }
  }

  private var isHovered = false
  private var trackingArea: NSTrackingArea?

  init(title: String, style: Style = .normal, target: AnyObject? = nil, action: Selector? = nil) {
    super.init(frame: .zero)
    self.title = title
    self.buttonStyle = style
    self.target = target
    self.action = action

    wantsLayer = true
    isBordered = false
    focusRingType = .none
    setButtonType(.momentaryPushIn)
    font = .systemFont(ofSize: 13, weight: .semibold)
  }

  required init?(coder: NSCoder) { fatalError("init(coder:) not implemented") }

  override func updateTrackingAreas() {
    super.updateTrackingAreas()
    if let trackingArea { removeTrackingArea(trackingArea) }
    let area = NSTrackingArea(rect: bounds, options: [.mouseEnteredAndExited, .activeInActiveApp, .inVisibleRect], owner: self, userInfo: nil)
    addTrackingArea(area)
    self.trackingArea = area
  }

  override func mouseEntered(with event: NSEvent) {
    isHovered = true
    needsDisplay = true
  }

  override func mouseExited(with event: NSEvent) {
    isHovered = false
    needsDisplay = true
  }

  override func becomeFirstResponder() -> Bool {
    needsDisplay = true
    return super.becomeFirstResponder()
  }

  override func resignFirstResponder() -> Bool {
    needsDisplay = true
    return super.resignFirstResponder()
  }

  override func resetCursorRects() {
    super.resetCursorRects()
    if isEnabled { addCursorRect(bounds, cursor: .pointingHand) }
  }

  override var isEnabled: Bool {
    didSet { needsDisplay = true }
  }

  var showsFocus: Bool { window?.firstResponder === self }
  private var labelFont: NSFont { font ?? .systemFont(ofSize: 13, weight: .semibold) }
  /// What the title needs, with the ends of the pill.
  var titleWidth: CGFloat { ceil((title as NSString).size(withAttributes: [.font: labelFont]).width) + 26 }

  /// The monitor fades a control that is off by itself.
  var displayButtonColors: (fill: NSColor, text: NSColor, radius: Double) {
    let look = ReadyControlStyle.look(buttonStyle.role)
    return (look.fill, look.text, Double(bounds.height / 2))
  }
  var displayButtonBorder: NSColor? { ReadyControlStyle.look(buttonStyle.role).border }
  var displayButtonPicked: NSColor? { ReadyControlStyle.look(buttonStyle.role, picked: true).fill }

  override func draw(_ dirtyRect: NSRect) {
    guard let context = NSGraphicsContext.current?.cgContext else { return }
    ReadyControlStyle.button(title, role: buttonStyle.role, font: labelFont, in: bounds, enabled: isEnabled,
                             hovered: isHovered, down: isHighlighted, focused: showsFocus, context: context)
  }
}

// MARK: - Metal-Themed Toggle Switch (Replaces Aqua Checkbox)
@MainActor
final class MetalToggleSwitch: NSView {
  var isOn: Bool = false {
    didSet {
      updateAppearance(animated: true)
      onToggle?(isOn)
    }
  }

  var onToggle: ((Bool) -> Void)?
  var isEnabled=true {
    didSet { alphaValue=isEnabled ? 1:0.45;updateAppearance(animated:false) }
  }
  override var acceptsFirstResponder: Bool { isEnabled }
  override func becomeFirstResponder() -> Bool { ring.isHidden = false; return super.becomeFirstResponder() }
  override func resignFirstResponder() -> Bool { ring.isHidden = true; return super.resignFirstResponder() }
  override func keyDown(with event: NSEvent) {
    if isEnabled && [36,49,76].contains(event.keyCode) { isOn.toggle() }
    else { super.keyDown(with:event) }
  }

  override func accessibilityValue() -> Any? { isOn ? 1 : 0 }
  override func isAccessibilityEnabled() -> Bool { isEnabled }
  override func accessibilityPerformPress() -> Bool {
    if isEnabled { isOn.toggle() }
    return isEnabled
  }

  var displayTrack: (fill: NSColor?, border: NSColor?) {
    (track.layer?.backgroundColor.flatMap(NSColor.init(cgColor:)),
      track.layer?.borderColor.flatMap(NSColor.init(cgColor:)))
  }

  private let track = NSView()
  private let thumb = NSView()
  // Around the switch: a border on a white track could not be seen.
  private let ring = CALayer()
  private var isHovered = false
  private var trackingArea: NSTrackingArea?

  init(isOn: Bool = false, onToggle: ((Bool) -> Void)? = nil) {
    self.isOn = isOn
    self.onToggle = onToggle
    super.init(frame: NSRect(x: 0, y: 0, width: 46, height: 26))

    wantsLayer = true

    track.wantsLayer = true
    track.layer?.cornerRadius = 13
    track.layer?.borderWidth = 1.0
    addSubview(track)

    thumb.wantsLayer = true
    thumb.layer?.cornerRadius = 10
    addSubview(thumb)

    ring.frame = CGRect(x: -4, y: -4, width: 54, height: 34)
    ring.cornerRadius = 17
    ring.borderWidth = 2
    ring.borderColor = ReadyControlStyle.focus.cgColor
    ring.isHidden = true
    layer?.masksToBounds = false
    layer?.addSublayer(ring)
    setAccessibilityElement(true)
    setAccessibilityRole(.checkBox)
    setAccessibilitySubrole(.switch)

    updateAppearance(animated: false)
  }

  required init?(coder: NSCoder) { fatalError("init(coder:) not implemented") }
  override var isFlipped: Bool { true }

  override func updateTrackingAreas() {
    super.updateTrackingAreas()
    if let trackingArea { removeTrackingArea(trackingArea) }
    let area = NSTrackingArea(rect: bounds, options: [.mouseEnteredAndExited, .activeInActiveApp, .inVisibleRect], owner: self, userInfo: nil)
    addTrackingArea(area)
    self.trackingArea = area
  }

  override func mouseEntered(with event: NSEvent) {
    isHovered = true
    updateAppearance(animated: false)
  }

  override func mouseExited(with event: NSEvent) {
    isHovered = false
    updateAppearance(animated: false)
  }

  override func resetCursorRects() {
    super.resetCursorRects()
    addCursorRect(bounds, cursor: .pointingHand)
  }

  override func mouseUp(with event: NSEvent) {
    guard isEnabled, bounds.contains(convert(event.locationInWindow, from:nil)) else { return }
    window?.makeFirstResponder(self)
    isOn.toggle()
  }

  func setOn(_ on: Bool, animated: Bool = true) {
    if self.isOn != on {
      self.isOn = on
    } else {
      updateAppearance(animated: animated)
    }
  }

  override func layout() {
    super.layout()
    track.frame = NSRect(x: 0, y: 0, width: 46, height: 26)
    let thumbX: CGFloat = isOn ? 23 : 3
    thumb.frame = NSRect(x: thumbX, y: 3, width: 20, height: 20)
  }

  private func updateAppearance(animated: Bool) {
    track.frame = NSRect(x: 0, y: 0, width: 46, height: 26)

    let targetBg = (isOn ? (isHovered ? NSColor.white : ReadyControlStyle.pill)
      : (isHovered ? ReadyControlStyle.raised : ReadyControlStyle.fill)).cgColor
    let targetBorder = (isOn ? NSColor.clear : NSColor(white: 1, alpha: 0.34)).cgColor
    thumb.layer?.backgroundColor = (isOn ? ReadyControlStyle.dark : NSColor(white: 1, alpha: 0.92)).cgColor

    let targetThumbX: CGFloat = isOn ? 23 : 3
    let targetThumbFrame = NSRect(x: targetThumbX, y: 3, width: 20, height: 20)

    if animated {
      NSAnimationContext.runAnimationGroup { ctx in
        ctx.duration = 0.18
        track.layer?.backgroundColor = targetBg
        track.layer?.borderColor = targetBorder
        thumb.animator().frame = targetThumbFrame
      }
    } else {
      track.layer?.backgroundColor = targetBg
      track.layer?.borderColor = targetBorder
      thumb.frame = targetThumbFrame
    }
  }
}

// MARK: - Metal-Themed Progress Bar (Replaces NSProgressIndicator)
@MainActor
final class MetalProgressBar: NSView {
  var progress: Double = 0.0 {
    didSet {
      progress = max(0.0, min(1.0, progress))
      needsLayout = true
    }
  }

  private let track = NSView()
  private let fill = NSView()

  override init(frame: NSRect) {
    super.init(frame: frame)
    wantsLayer = true

    track.wantsLayer = true
    track.layer?.cornerRadius = 4
    track.layer?.backgroundColor = ReadyControlStyle.track.cgColor
    addSubview(track)

    fill.wantsLayer = true
    fill.layer?.cornerRadius = 4
    fill.layer?.backgroundColor = ReadyControlStyle.pill.cgColor
    addSubview(fill)
  }

  required init?(coder: NSCoder) { fatalError("init(coder:) not implemented") }
  override var isFlipped: Bool { true }

  override func layout() {
    super.layout()
    let w = bounds.width, h = bounds.height
    track.frame = NSRect(x: 0, y: 0, width: w, height: h)
    track.layer?.cornerRadius = h / 2
    fill.layer?.cornerRadius = h / 2
    let fillW = progress > 0 ? max(h, w * CGFloat(progress)) : 0
    fill.frame = NSRect(x: 0, y: 0, width: fillW, height: h)
    fill.isHidden = fillW <= 0
  }
}

// MARK: - Metal-Themed Container Card
@MainActor
class MetalCard: NSView {
  var isHighlighted: Bool = false {
    didSet { updateColors() }
  }

  // Full-screen settings lay out their controls directly over the backdrop.
  // Interactive highlights remain visible in grayscale.
  private var previousColors: (fill: CGColor?, border: CGColor?)?
  var settingsFlat = false {
    didSet {
      guard settingsFlat != oldValue else { return }
      if settingsFlat {
        previousColors = (layer?.backgroundColor, layer?.borderColor)
        updateColors()
      } else if let previousColors {
        layer?.backgroundColor = previousColors.fill
        layer?.borderColor = previousColors.border
        self.previousColors = nil
      }
    }
  }

  init(frame: NSRect = .zero, cornerRadius: CGFloat = 14) {
    super.init(frame: frame)
    wantsLayer = true
    layer?.cornerRadius = cornerRadius
    layer?.borderWidth = 1.0
    updateColors()
  }

  required init?(coder: NSCoder) { fatalError("init(coder:) not implemented") }
  override var isFlipped: Bool { true }

  private func updateColors() {
    if settingsFlat {
      layer?.backgroundColor = NSColor(white: 1, alpha: isHighlighted ? 0.08 : 0).cgColor
      layer?.borderColor = NSColor.clear.cgColor
      return
    }
    layer?.backgroundColor = NSColor(white: 1, alpha: isHighlighted ? 0.09 : 0.04).cgColor
    layer?.borderColor = NSColor(white: 1, alpha: isHighlighted ? 0.45 : 0.12).cgColor
  }
}

// MARK: - Metal-Themed Status Badge
/// Its words tell the state. There is no colour for it.
@MainActor
final class MetalStatusBadge: NSView {
  private let label = NSTextField(labelWithString: "")
  var text: String { label.stringValue }

  init(text: String = "") {
    super.init(frame: .zero)
    wantsLayer = true
    layer?.borderWidth = 1
    layer?.backgroundColor = ReadyControlStyle.fill.cgColor
    layer?.borderColor = ReadyControlStyle.border.cgColor

    label.font = .systemFont(ofSize: 11, weight: .semibold)
    label.textColor = NSColor(white: 1, alpha: 0.94)
    label.alignment = .center
    label.isSelectable = false
    label.lineBreakMode = .byTruncatingTail
    addSubview(label)
    update(text: text)
  }

  required init?(coder: NSCoder) { fatalError("init(coder:) not implemented") }
  override var isFlipped: Bool { true }

  func update(text: String) {
    label.stringValue = text
    needsLayout = true
  }

  /// As wide as its words, with the ends of the capsule.
  var fittingWidth: CGFloat { ceil(label.intrinsicContentSize.width) + 20 }

  override func layout() {
    super.layout()
    layer?.cornerRadius = bounds.height / 2
    let height = min(bounds.height, ceil(label.intrinsicContentSize.height))
    label.frame = NSRect(x: 6, y: ((bounds.height - height) / 2).rounded(), width: bounds.width - 12, height: height)
  }
}

// MARK: - Metal Setting Row (Icon/Badge + Title + Description + Toggle/Button)
@MainActor
final class MetalSettingRow: NSView {
  let titleLabel = NSTextField(labelWithString: "")
  let descLabel = NSTextField(wrappingLabelWithString: "")
  let toggle = MetalToggleSwitch()
  var onToggle: ((Bool) -> Void)? {
    get { toggle.onToggle }
    set { toggle.onToggle = newValue }
  }

  init(title: String, description: String, isOn: Bool = false) {
    super.init(frame: .zero)
    wantsLayer = true

    titleLabel.stringValue = title
    titleLabel.font = .systemFont(ofSize: 14, weight: .semibold)
    titleLabel.textColor = .white
    titleLabel.isSelectable = false
    addSubview(titleLabel)

    descLabel.stringValue = description
    descLabel.font = .systemFont(ofSize: 12, weight: .regular)
    descLabel.textColor = ReadyControlStyle.note
    descLabel.isSelectable = false
    addSubview(descLabel)

    toggle.isOn = isOn
    toggle.setAccessibilityLabel(title)
    addSubview(toggle)
  }

  required init?(coder: NSCoder) { fatalError("init(coder:) not implemented") }
  override var isFlipped: Bool { true }

  override func mouseUp(with event: NSEvent) {
    let loc = convert(event.locationInWindow, from: nil)
    if bounds.contains(loc) && !toggle.frame.contains(loc) {
      toggle.isOn.toggle()
    }
  }

  override func resetCursorRects() {
    super.resetCursorRects()
    addCursorRect(bounds, cursor: .pointingHand)
  }

  override func layout() {
    super.layout()
    let w = bounds.width, h = bounds.height
    let toggleW: CGFloat = 46
    let toggleH: CGFloat = 26
    let toggleX = max(10, w - toggleW - 12)
    toggle.frame = NSRect(x: toggleX, y: max(4, (h - toggleH) / 2), width: toggleW, height: toggleH)

    let textW = max(50, toggleX - 16)
    titleLabel.frame = NSRect(x: 12, y: 8, width: textW, height: 18)
    descLabel.frame = NSRect(x: 12, y: 28, width: textW, height: max(18, h - 34))
  }
}

// MARK: - Metal-Themed Text Input Modal Popup (Replaces AppKit Alert/Prompt)
@MainActor
final class MetalInputPopup: NSView {
  var onSave: ((String) -> Void)?
  var onCancel: (() -> Void)?

  /// The one on screen, for the monitor.
  private(set) static weak var presented: MetalInputPopup?
  var displayPanelFrame: CGRect { panel.frame }

  private let backdrop = NSView()
  private let panel = ReadyPanelView()
  private let titleLabel = NSTextField(labelWithString: "")
  private let messageLabel = NSTextField(wrappingLabelWithString: "")
  private let textField = MetalTextField(frame: .zero)
  private var saveButton: PopupButton!
  private var cancelButton: PopupButton!
  private var isDismissing = false

  init(title: String, message: String, initialValue: String = "", placeholder: String = "") {
    super.init(frame: .zero)
    wantsLayer = true
    autoresizingMask = [.width, .height]
    layer?.zPosition = 1000
    appearance = NSAppearance(named: .darkAqua)

    backdrop.wantsLayer = true
    backdrop.layer?.backgroundColor = ReadyControlStyle.shade.cgColor
    backdrop.autoresizingMask = [.width, .height]
    addSubview(backdrop)
    addSubview(panel)

    titleLabel.stringValue = title
    titleLabel.font = .systemFont(ofSize: 17, weight: .bold)
    titleLabel.textColor = .white
    titleLabel.isSelectable = false
    panel.addSubview(titleLabel)

    messageLabel.stringValue = message
    messageLabel.font = .systemFont(ofSize: 12, weight: .regular)
    messageLabel.textColor = ReadyControlStyle.note
    messageLabel.isSelectable = false
    panel.addSubview(messageLabel)

    textField.stringValue = initialValue
    textField.placeholderString = placeholder
    textField.font = .systemFont(ofSize: 14, weight: .medium)
    panel.addSubview(textField)

    saveButton = PopupButton(title: loc("Salva"), style: .primary, target: self, action: #selector(saveClicked))
    panel.addSubview(saveButton)

    cancelButton = PopupButton(title: loc("Annulla"), style: .normal, target: self, action: #selector(cancelClicked))
    panel.addSubview(cancelButton)
  }

  required init?(coder: NSCoder) { fatalError("init(coder:) not implemented") }
  override var isFlipped: Bool { true }

  func present(in window: NSWindow) {
    guard let host = window.contentView?.interfaceStage() else { return }
    frame = host.bounds
    autoresizingMask = [.width, .height]
    alphaValue = 0
    host.addSubview(self)
    Self.presented = self
    window.makeFirstResponder(textField)

    NSAnimationContext.runAnimationGroup { ctx in
      ctx.duration = 0.18
      self.animator().alphaValue = 1.0
    }
  }

  func dismiss(completion: (() -> Void)? = nil) {
    guard !isDismissing else { return }
    isDismissing = true
    if Self.presented === self { Self.presented = nil }
    NSAnimationContext.runAnimationGroup({ ctx in
      ctx.duration = 0.15
      self.animator().alphaValue = 0
    }, completionHandler: { [weak self] in
      MainActor.assumeIsolated {
        self?.removeFromSuperview()
        completion?()
      }
    })
  }

  override func keyDown(with event: NSEvent) {
    if event.keyCode == 53 { // ESC
      cancelClicked()
    } else if event.keyCode == 36 { // Enter
      saveClicked()
    } else {
      super.keyDown(with: event)
    }
  }

  override func mouseDown(with event: NSEvent) {
    let loc = convert(event.locationInWindow, from: nil)
    if !panel.frame.contains(loc) {
      cancelClicked()
    }
  }

  @objc private func saveClicked() {
    let value = textField.stringValue
    dismiss { [weak self] in
      self?.onSave?(value)
    }
  }

  @objc func cancelClicked() {
    dismiss { [weak self] in
      self?.onCancel?()
    }
  }

  override func layout() {
    super.layout()
    backdrop.frame = bounds

    let panelW: CGFloat = 420
    let panelH: CGFloat = 195
    let px = max(10, (bounds.width - panelW) / 2)
    let py = max(10, (bounds.height - panelH) / 2)
    panel.frame = NSRect(x: px, y: py, width: panelW, height: panelH)

    titleLabel.frame = NSRect(x: 20, y: 16, width: panelW - 40, height: 22)
    messageLabel.frame = NSRect(x: 20, y: 40, width: panelW - 40, height: 32)
    textField.frame = NSRect(x: 20, y: 78, width: panelW - 40, height: 34)

    let btnY: CGFloat = 132
    let btnW: CGFloat = 95
    let btnH: CGFloat = 32
    saveButton.frame = NSRect(x: panelW - btnW - 20, y: btnY, width: btnW, height: btnH)
    cancelButton.frame = NSRect(x: panelW - (btnW * 2) - 30, y: btnY, width: btnW, height: btnH)
  }
}

@MainActor
private final class MetalDropdownFace: ReadyActionView {
  override var intrinsicContentSize: NSSize {
    NSSize(width:ReadySettingsDrawing.textWidth(title)+42,height:30)
  }
  override var cornerRadius: CGFloat { ReadyControlStyle.radius }

  override func drawContent(_ context: CGContext) {
    ReadySettingsDrawing.drawLabel(title,
      in:CGRect(x:12,y:0,width:max(0,bounds.width-40),height:bounds.height),context:context,color:look.text.cgColor)
    // The same light corner as the rows of the settings list.
    context.setStrokeColor(look.text.withAlphaComponent(isEnabled ? 0.8 : 0.4).cgColor)
    context.setLineWidth(1.6)
    context.setLineCap(.round)
    context.setLineJoin(.round)
    let x = bounds.maxX - 17, y = bounds.midY
    context.addLines(between: [CGPoint(x: x - 4, y: y - 2), CGPoint(x: x, y: y + 2), CGPoint(x: x + 4, y: y - 2)])
    context.strokePath()
  }
}

// MARK: - Metal-Themed Dropdown Menu Button (Replaces NSPopUpButton)
@MainActor
open class MetalDropdownButton: NSView, ReadyPageMenuCancellation {
  public private(set) var items: [String] = []
  public var selectedIndex: Int = 0 {
    didSet {
      if selectedIndex != oldValue { activeOverlay?.dismiss() }
      updateTitle()
    }
  }

  public var indexOfSelectedItem: Int {
    get { selectedIndex }
    set { selectedIndex = newValue }
  }

  // An action menu keeps its caption after dispatching a command.
  var menuCaption: String? { didSet { if menuCaption != oldValue { updateTitle() } } }
  public var titleOfSelectedItem: String? {
    menuCaption ?? (items.indices.contains(selectedIndex) ? items[selectedIndex] : nil)
  }

  public weak var target: AnyObject?
  public var action: Selector?
  public var onSelect: ((Int) -> Void)?

  public var isEnabled: Bool = true {
    didSet {
      button.isEnabled = isEnabled
      if !isEnabled { activeOverlay?.dismiss() }
      updateTitle()
    }
  }

  private let button = MetalDropdownFace(title:"")
  var focusableControl: NSView { button }
  private var accessibilityTitle = ""

  override open func setAccessibilityLabel(_ accessibilityLabel: String?) {
    super.setAccessibilityLabel(accessibilityLabel)
    accessibilityTitle=accessibilityLabel ?? ""
    updateTitle()
  }
  private var activeOverlay: MetalDropdownOverlay?
  var displayAppearance: (fill: NSColor?, border: NSColor?) {
    (ReadyControlStyle.fill, ReadyControlStyle.border)
  }

  override public init(frame: NSRect = .zero) {
    super.init(frame: frame)
    setup()
  }

  required public init?(coder: NSCoder) {
    super.init(coder: coder)
    setup()
  }

  private func setup() {
    wantsLayer = true
    button.onActivate = { [weak self] in self?.toggleDropdown() }
    addSubview(button)
  }

  open func addItems(withTitles titles: [String]) {
    activeOverlay?.dismiss()
    items.append(contentsOf: titles)
    updateTitle()
  }

  open func addItem(withTitle title: String) {
    activeOverlay?.dismiss()
    items.append(title)
    updateTitle()
  }

  open func removeAllItems() {
    activeOverlay?.dismiss()
    items.removeAll()
    selectedIndex = 0
    updateTitle()
  }

  open func selectItem(at index: Int) {
    if items.indices.contains(index) {
      selectedIndex = index
    }
  }

  open func selectItem(withTitle title: String) {
    if let idx = items.firstIndex(of: title) {
      selectedIndex = idx
    }
  }

  func activateItem(at index: Int) {
    guard isEnabled, items.indices.contains(index) else { return }
    selectedIndex = index
    if let target, let action { NSApp.sendAction(action, to: target, from: self) }
    onSelect?(index)
  }

  private func updateTitle() {
    let current = titleOfSelectedItem ?? "—"
    button.title = current;button.needsDisplay=true
    button.setAccessibilityLabel(accessibilityTitle.isEmpty ? current : "\(accessibilityTitle), \(current)")
  }

  func dismissOpenMenu(focused: NSView) -> Bool {
    guard let activeOverlay else { return false }
    activeOverlay.dismiss()
    return true
  }

  override open func viewWillMove(toWindow newWindow: NSWindow?) {
    if newWindow == nil { activeOverlay?.dismiss() }
    super.viewWillMove(toWindow:newWindow)
  }

  private func toggleDropdown() {
    guard isEnabled, !items.isEmpty, let window = self.window, let host: NSView = interfaceRoot ?? window.contentView else { return }
    if let activeOverlay {
      activeOverlay.dismiss()
      self.activeOverlay = nil
      return
    }

    window.makeFirstResponder(button)
    let rectInHost = host.convert(bounds, from: self)
    let overlay = MetalDropdownOverlay(items: items, selectedIndex: selectedIndex, anchorRect: rectInHost, hostView: host)
    overlay.onSelect = { [weak self] index in
      guard let self else { return }
      self.activeOverlay = nil
      self.activateItem(at: index)
    }
    overlay.onDismiss = { [weak self] in
      self?.activeOverlay = nil
    }
    self.activeOverlay = overlay
    overlay.present(in: host)
  }

  override open func layout() {
    super.layout()
    button.frame = bounds
  }
}

/// Adds values to Ready's rendered dropdown without introducing platform menu items.
@MainActor
final class SettingsDropdown: MetalDropdownButton {
  private var values: [Any] = []
  var selectedValue: Any? { values.indices.contains(selectedIndex) ? values[selectedIndex] : nil }

  func addOption<T>(_ title: String, value: T) {
    values.append(value)
    addItem(withTitle:title)
  }

  func selectValue<T: Equatable>(_ value: T) {
    if let index=values.firstIndex(where:{ ($0 as? T)==value }) { selectItem(at:index) }
  }

  override func removeAllItems() {
    values.removeAll()
    super.removeAllItems()
  }
}

// MARK: - Metal Dropdown Overlay & Row
@MainActor
final class MetalDropdownOverlay: NSView {
  var onSelect: ((Int) -> Void)?
  var onDismiss: (() -> Void)?

  private let items: [String]
  private var selectedIndex: Int
  private let anchorRect: NSRect
  private weak var hostView: NSView?

  private let card = MetalCard()
  private let scroll = NSScrollView()
  private let rows = ReadyListDocument()
  private let indicator = NSView(frame: .zero)
  private var rowViews: [MetalDropdownRowView] = []

  init(items: [String], selectedIndex: Int, anchorRect: NSRect, hostView: NSView) {
    self.items = items
    self.selectedIndex = items.indices.contains(selectedIndex) ? selectedIndex : 0
    self.anchorRect = anchorRect
    self.hostView = hostView
    super.init(frame: hostView.bounds)

    wantsLayer = true
    layer?.zPosition=200
    autoresizingMask = [.width, .height]
    addSubview(card)
    card.layer?.cornerRadius = ReadyControlStyle.menuRadius
    card.layer?.backgroundColor = ReadyControlStyle.panel.cgColor
    card.layer?.borderColor = ReadyControlStyle.panelBorder.cgColor
    scroll.drawsBackground = false
    scroll.hasVerticalScroller = false
    scroll.verticalScrollElasticity = .none
    scroll.documentView = rows
    card.addSubview(scroll)
    indicator.wantsLayer = true
    indicator.layer?.backgroundColor = ReadySettingsDrawing.accent
    indicator.layer?.cornerRadius = 1.5
    card.addSubview(indicator)
    scroll.contentView.postsBoundsChangedNotifications = true
    NotificationCenter.default.addObserver(self, selector: #selector(updateIndicator),
      name: NSView.boundsDidChangeNotification, object: scroll.contentView)

    for (index, title) in items.enumerated() {
      let row = MetalDropdownRowView(index: index, title: title, isSelected: index == self.selectedIndex)
      row.onHoverOrClick = { [weak self] clickedIndex in
        self?.selectItem(at: clickedIndex)
      }
      rows.addSubview(row)
      rowViews.append(row)
    }
  }

  required init?(coder: NSCoder) { fatalError("init(coder:) not implemented") }
  override var isFlipped: Bool { true }

  func present(in host: NSView) {
    frame = host.bounds
    previousResponder=host.window?.firstResponder
    host.addSubview(self,positioned:.above,relativeTo:nil)
    layoutCard()
    window?.makeFirstResponder(self)
    revealSelected()
  }

  func dismiss() {
    if let window, window.firstResponder === self { window.makeFirstResponder(previousResponder) }
    removeFromSuperview()
    onDismiss?()
    onDismiss = nil
    onSelect = nil
  }
  private weak var previousResponder: NSResponder?
  override var acceptsFirstResponder: Bool { true }

  func handleController(_ action: ControllerNavigation.Action) -> Bool {
    guard rowViews.indices.contains(selectedIndex) else { dismiss(); return true }
    switch action {
    case .activate: selectItem(at:selectedIndex)
    case .cancel: dismiss()
    case .move(let direction):
      let previous=selectedIndex
      let delta = direction == .up || direction == .left ? -1 : 1
      selectedIndex=ControllerNavigation.wrappedIndex(previous,count:items.count,delta:delta)
      revealSelected()
    default: return false
    }
    return true
  }

  private func revealSelected() {
    guard rowViews.indices.contains(selectedIndex) else { return }
    let target = rowViews[selectedIndex]
    _ = target.scrollToVisible(target.bounds)
    (window as? ReadyWindow)?.listFocus.focus(target)
  }

  private func selectItem(at index: Int) {
    guard superview != nil, items.indices.contains(index) else { return }
    let choose = onSelect
    dismiss()
    choose?(index)
  }

  @objc private func updateIndicator() {
    let area = scroll.contentView.bounds
    let range = rows.frame.height - area.height
    indicator.isHidden = range <= 0 || area.height < 20
    guard !indicator.isHidden else { return }
    let height = max(16, area.height * area.height / rows.frame.height)
    let fraction = max(0, min(1, area.minY / range))
    indicator.frame = CGRect(x: scroll.frame.maxX - 1, y: scroll.frame.minY + (area.height - height) * fraction,
                             width: 3, height: height)
  }

  override func mouseDown(with event: NSEvent) {
    let loc = convert(event.locationInWindow, from: nil)
    if !card.frame.contains(loc) {
      dismiss()
    }
  }

  override func keyDown(with event: NSEvent) {
    switch event.keyCode {
    case 53: _=handleController(.cancel)
    case 36,49,76: _=handleController(.activate)
    case 125,124: _=handleController(.move(.down))
    case 126,123: _=handleController(.move(.up))
    default: super.keyDown(with:event)
    }
  }

  private func layoutCard() {
    let rowH: CGFloat = 32
    let menuW = min(max(anchorRect.width, 150), max(1,bounds.width-16))
    let anchor = convert(anchorRect,from:hostView)
    let maxBelow = bounds.maxY-anchor.maxY-12
    let maxAbove = anchor.minY-bounds.minY-12
    let menuH = min(CGFloat(items.count)*rowH+8, max(1,max(maxBelow,maxAbove)))
    let targetX = min(max(8,anchor.minX),bounds.maxX-menuW-8)
    let targetY = maxBelow >= menuH ? anchor.maxY+4 : anchor.minY-menuH-4
    card.frame = NSRect(x:targetX,y:targetY,width:menuW,height:menuH)
    scroll.frame=card.bounds.insetBy(dx:4,dy:4)
    rows.frame=NSRect(x:0,y:0,width:scroll.bounds.width,height:CGFloat(items.count)*rowH)
    for (index,row) in rowViews.enumerated() {
      row.frame=NSRect(x:0,y:CGFloat(index)*rowH,width:rows.bounds.width,height:rowH)
    }
    updateIndicator()
  }

  override func layout() {
    super.layout()
    layoutCard()
  }
}

@MainActor
final class MetalDropdownRowView: NSView, ReadyListItem {
  var onHoverOrClick: ((Int) -> Void)?
  let index: Int
  let isEnabled = true
  let isItemSelected: Bool
  private let title: String

  init(index: Int, title: String, isSelected: Bool) {
    self.index = index
    self.title = title
    self.isItemSelected = isSelected
    super.init(frame: .zero)
    setAccessibilityElement(true)
    setAccessibilityRole(.menuItem)
    setAccessibilityLabel(title)
    setAccessibilitySelected(isItemSelected)
  }

  override func accessibilityPerformPress() -> Bool {
    guard let onHoverOrClick else { return false }
    onHoverOrClick(index)
    return true
  }

  required init?(coder: NSCoder) { fatalError("init(coder:) not implemented") }
  override var isFlipped: Bool { true }

  override func resetCursorRects() {
    super.resetCursorRects()
    addCursorRect(bounds, cursor: .pointingHand)
  }

  override func mouseUp(with event: NSEvent) {
    let loc = convert(event.locationInWindow, from: nil)
    if bounds.contains(loc) {
      onHoverOrClick?(index)
    }
  }

  override func draw(_ dirtyRect: NSRect) {
    guard let context = NSGraphicsContext.current?.cgContext else { return }
    ReadySettingsDrawing.drawLabel(isItemSelected ? "✓  " + title : title,
      in: bounds.insetBy(dx: 9, dy: 0), context: context,
      color: isItemSelected ? ReadySettingsDrawing.accent : ReadySettingsDrawing.text)
  }
}

// MARK: - Metal-Themed Text Input Field (No Aqua Chrome)
/// Keeps the words off the round ends, and in the middle of the field.
@MainActor private func inputFrame(_ rect: NSRect, in cell: NSTextFieldCell) -> NSRect {
  if let view = cell.controlView, rect.width < view.bounds.width - 1 { return rect }
  let h = min(rect.height, ceil((cell.font?.boundingRectForFont.height ?? 17) + 2))
  return CGRect(x: rect.minX + 12, y: rect.midY - h / 2, width: max(0, rect.width - 24), height: h)
}

private final class MetalInputCell: NSTextFieldCell {
  override func drawingRect(forBounds rect: NSRect) -> NSRect { inputFrame(rect, in: self) }
  override func select(withFrame frame: NSRect, in view: NSView, editor: NSText, delegate: Any?, start: Int, length: Int) {
    super.select(withFrame: inputFrame(frame, in: self), in: view, editor: editor, delegate: delegate, start: start, length: length)
  }
  override func edit(withFrame frame: NSRect, in view: NSView, editor: NSText, delegate: Any?, event: NSEvent?) {
    super.edit(withFrame: inputFrame(frame, in: self), in: view, editor: editor, delegate: delegate, event: event)
  }
}

private final class MetalSecureCell: NSSecureTextFieldCell {
  override func drawingRect(forBounds rect: NSRect) -> NSRect { inputFrame(rect, in: self) }
  override func select(withFrame frame: NSRect, in view: NSView, editor: NSText, delegate: Any?, start: Int, length: Int) {
    super.select(withFrame: inputFrame(frame, in: self), in: view, editor: editor, delegate: delegate, start: start, length: length)
  }
  override func edit(withFrame frame: NSRect, in view: NSView, editor: NSText, delegate: Any?, event: NSEvent?) {
    super.edit(withFrame: inputFrame(frame, in: self), in: view, editor: editor, delegate: delegate, event: event)
  }
}

private extension NSTextField {
  func applyMetalStyle() {
    wantsLayer = true
    isBordered = false
    isBezeled = false
    focusRingType = .none
    drawsBackground = false
    textColor = .white
    font = .systemFont(ofSize: 13, weight: .regular)
    layer?.cornerRadius = ReadyControlStyle.radius
    layer?.masksToBounds = true
    showMetalFocus(false)
  }

  func showMetalFocus(_ on: Bool) {
    layer?.backgroundColor = (on ? ReadyControlStyle.raised : ReadyControlStyle.fill).cgColor
    layer?.borderWidth = on ? 2 : 1
    layer?.borderColor = (on ? ReadyControlStyle.focus : ReadyControlStyle.border).cgColor
  }
}

@MainActor
class MetalTextField: NSTextField {
  override class var cellClass: AnyClass? {
    get { MetalInputCell.self }
    set {}
  }

  override init(frame: NSRect) {
    super.init(frame: frame)
    applyMetalStyle()
  }
  required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }

  override func becomeFirstResponder() -> Bool {
    let ok = super.becomeFirstResponder()
    if ok { showMetalFocus(true) }
    return ok
  }

  // The field editor takes the focus itself; this is the end of the editing.
  override func textDidEndEditing(_ notification: Notification) {
    super.textDidEndEditing(notification)
    showMetalFocus(false)
  }
}

@MainActor
final class MetalSecureField: NSSecureTextField {
  override class var cellClass: AnyClass? {
    get { MetalSecureCell.self }
    set {}
  }

  override init(frame: NSRect) {
    super.init(frame: frame)
    applyMetalStyle()
  }
  required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }

  override func becomeFirstResponder() -> Bool {
    let ok = super.becomeFirstResponder()
    if ok { showMetalFocus(true) }
    return ok
  }

  override func textDidEndEditing(_ notification: Notification) {
    super.textDidEndEditing(notification)
    showMetalFocus(false)
  }
}

// MARK: - Metal Table Row Selection View
@MainActor
open class MetalTableRowView: NSTableRowView {
  override open var isFlipped: Bool { true }

  override open func drawSelection(in dirtyRect: NSRect) {
    // The chosen item stays identifiable while another row is being previewed.
    guard isSelected else { return }
    NSColor(white:1,alpha:0.055).setFill()
    bounds.fill()
  }

  override open func drawBackground(in dirtyRect: NSRect) {
    // Keep transparent so the underlying MetalCard shows through
  }
}

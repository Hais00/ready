// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import CoreImage
import LauncherCore
import QuartzCore

struct ReadyGameSessionIdentity:Equatable {
  let generation:UUID
  let gameID:String
  let profile:UUID
}
struct ReadyWineWindowChoice:Equatable,Identifiable {
  struct Identity:Hashable {let pid:Int32;let processVersion:UInt32;let window:UInt64;let generation:UInt64}
  let id:Identity
  let title:String
  let active:Bool
  let owner:UInt64
  let disabled:Bool
}
struct ReadyGameCloseState {
  enum Phase:String {case waitingForExit,warmingLibrary,fadingOut,restoringLibrary,fadingIn}
  let identity:ReadyGameSessionIdentity
  let preservesInterface:Bool
  var phase:Phase = .waitingForExit
}

/// Moves the existing Ready canvas out of the producer's container before its
/// native host is destroyed. No frame, texture or window is duplicated.
@MainActor enum GameCanvasReturnHandoff {
  static func preserve(_ canvas:NSView,in window:NSWindow){
    CATransaction.begin();CATransaction.setDisableActions(true)
    canvas.layer?.removeAllAnimations();canvas.alphaValue=1
    canvas.removeFromSuperview();window.contentView=canvas
    canvas.autoresizingMask=[.width,.height]
    canvas.frame=NSRect(origin:.zero,size:window.contentView?.frame.size ?? window.contentLayoutRect.size)
    CATransaction.commit()
  }
}

private class GameSessionCloseButton:NSButton, DisplayButtonAppearance {
  var invoke:(()->Void)?,onKey:((NSEvent)->Bool)?
  var closing=false{didSet{needsDisplay=true}}
  var secondary=false,selected=false
  private var hovered=false
  override var isFlipped:Bool{true}
  init(){super.init(frame:.zero);title=loc("Chiudi gioco");isBordered=false;focusRingType = .none;setButtonType(.momentaryPushIn);target=self;action=#selector(pressed);setAccessibilityIdentifier("game.session.close")}
  required init?(coder:NSCoder){fatalError("init(coder:) is not used")}
  @objc private func pressed(){if isEnabled && !closing{invoke?()}}
  override var acceptsFirstResponder:Bool{isEnabled && !closing}
  override func becomeFirstResponder()->Bool{needsDisplay=true;return true}
  override func resignFirstResponder()->Bool{needsDisplay=true;return true}
  override func keyDown(with event:NSEvent){if onKey?(event) != true{super.keyDown(with:event)}}
  override func updateTrackingAreas(){trackingAreas.forEach(removeTrackingArea);addTrackingArea(NSTrackingArea(rect:bounds,options:[.mouseEnteredAndExited,.activeInKeyWindow,.inVisibleRect],owner:self,userInfo:nil));super.updateTrackingAreas()}
  override func mouseEntered(with event:NSEvent){hovered=true;needsDisplay=true}
  override func mouseExited(with event:NSEvent){hovered=false;needsDisplay=true}
  override func resetCursorRects(){super.resetCursorRects();if isEnabled && !closing{addCursorRect(bounds,cursor:.pointingHand)}}
  var displayButtonColors: (fill: NSColor, text: NSColor, radius: Double) {
    let fill = secondary ? (selected ? 0.2 : 0.12) : (closing ? 0.18 : 0.92)
    return (NSColor(white: fill, alpha: 1), NSColor(white: secondary || closing ? 0.9 : 0.06, alpha: 1), 9)
  }
  override func draw(_ dirtyRect:NSRect){
    let path=NSBezierPath(roundedRect:bounds.insetBy(dx:1,dy:1),xRadius:9,yRadius:9)
    NSColor(white:secondary ? (isHighlighted ? 0.32:hovered ? 0.25:selected ? 0.2:0.12):(closing ? 0.18:isHighlighted ? 0.7:hovered ? 1:0.92),alpha:1).setFill();path.fill()
    if window?.firstResponder===self{NSColor.white.setStroke();path.lineWidth=2;path.stroke()}
    let p=NSMutableParagraphStyle();p.alignment = .center;p.lineBreakMode = .byTruncatingTail
    let text=NSAttributedString(string:title,attributes:[.font:NSFont.systemFont(ofSize:14,weight:.semibold),.foregroundColor:NSColor(white:secondary || closing ? 0.9:0.06,alpha:1),.paragraphStyle:p])
    text.draw(in:NSRect(x:closing ? 38:12,y:(bounds.height-text.size().height)/2,width:max(0,bounds.width-(closing ? 50:24)),height:text.size().height))
  }
}

/// The active game's widgets below the Home shelf. Closing keeps these
/// controls mounted until the producer and store session have been retired.
@MainActor final class GameSessionPageView:NSView,ReadyPageTransparentContent,ReadyPageEdgeToEdgeContent,ReadyPageViewportFillingContent {
  var onClose:(()->Void)?,onResume:(()->Void)?,onSelectWindow:((ReadyWineWindowChoice.Identity)->Void)?
  var onReturnToHomeRow: (() -> Void)?
  let gameID:String
  let embeddedOnHome: Bool
  private var homeViewport: LibraryGeometry?
  private var lastProgress: CGFloat = 1

  func presentTransition(_ progress: CGFloat) {
    guard embeddedOnHome, let layer, lastProgress != progress,
          !NSWorkspace.shared.accessibilityDisplayShouldReduceMotion else { return }
    lastProgress = progress
    CATransaction.begin()
    CATransaction.setDisableActions(true)
    layer.setAffineTransform(CGAffineTransform(translationX:0, y:(1-progress) * 72))
    layer.setGaussianBlur(progress > 0.05 && progress < 0.95 ? 12 * (1-progress) : 0)
    CATransaction.commit()
  }
  static let focusPadding: CGFloat = 10

  /// Mounted pages reserve the header and rail in the scroll view's frame,
  /// not in the document. Scrolling the widgets never moves them over a tile.
  func placeBelowRail(in viewport: CGSize, factor: CGFloat = 1) -> CGFloat {
    let geometry = LibraryGeometry(size: viewport, factor: factor)
    if homeViewport != geometry {
      homeViewport = geometry
      needsLayout = true
    }
    return max(0, homeControlsTop - Self.focusPadding)
  }
  private let closeButton=GameSessionCloseButton(),spinner=NSProgressIndicator(),status=NSTextField(wrappingLabelWithString:"")
  private let windowsHeading=NSTextField(labelWithString:loc("Finestre del gioco"))
  private var windowChoices=[ReadyWineWindowChoice](),windowButtons=[GameSessionCloseButton]()
  private var selectedIndex=0
  private(set) var closing=false
  private var finished=false
  private var achievements:NSView?,retireAchievements:(()->Void)?
  private let controller: ControllerWidgetView?
  private let sensors = SessionSensorCard()
  private let back = PerformancePillButton(loc("Indietro"))
  private var details: PerformanceWidgetView?
  var onHeightChange: (() -> Void)?

  private var inset: CGFloat {
    embeddedOnHome ? LibraryGeometry(size:bounds.size).margin : (bounds.width >= 760 ? 40 : 20)
  }
  private var usableWidth: CGFloat { max(0, bounds.width - 2 * inset) }
  private var columns: Bool { achievements != nil && usableWidth >= 636 }
  private var sideWidth: CGFloat {
    if columns { return min(416, max(288, floor(usableWidth * 0.36))) }
    return achievements == nil ? min(usableWidth, 416) : usableWidth
  }
  var homeControlsTop: CGFloat {
    guard embeddedOnHome else { return 84 }
    let geometry = homeViewport ?? enclosingCanvas?.libraryGeometry
      ?? LibraryGeometry(size: window?.contentView?.bounds.size ?? bounds.size)
    return geometry.sessionTop
  }
  private var actionTop: CGFloat {
    if !embeddedOnHome { return 104 }
    return homeViewport == nil ? homeControlsTop : Self.focusPadding
  }
  private var top: CGFloat { actionTop + 70 }
  private var sideTop: CGFloat { top + (achievements != nil && !columns ? 344 : 0) }
  private var sensorTop: CGFloat { sideTop + (controller == nil ? 0 : ControllerWidgetView.height + 16) }
  private var windowTop: CGFloat { sensorTop + SessionSensorCard.height + 24 }
  var minimumPageHeight: CGFloat {
    if closing { return actionTop + 146 }
    if let details { return top + details.preferredHeight(for: usableWidth) + 24 }
    return windowTop + (windowButtons.isEmpty ? 0 : 42 + CGFloat(windowButtons.count) * 54)
  }
  private var controls: [NSView] {
    if closing { return [closeButton] }
    if let details { return [back] + details.focusableControls }
    return [closeButton] + (controller?.focusableControls ?? []) + [sensors.action] + windowButtons
  }
  override var isFlipped: Bool { true }
  override var acceptsFirstResponder: Bool { !finished }

  init(gameID: String, title: String, controller: ControllerWidgetView? = nil, embeddedOnHome: Bool = false) {
    self.gameID = gameID
    self.controller = controller
    self.embeddedOnHome = embeddedOnHome
    super.init(frame: NSRect(x: 0, y: 0, width: 900, height: 540))
    wantsLayer = true
    identifier = NSUserInterfaceItemIdentifier("game.session.page")
    setAccessibilityLabel(loc("Sessione di %1$@", title))
    let key: (NSEvent) -> Bool = { [weak self] in self?.handleKey($0) ?? false }
    closeButton.invoke = { [weak self] in self?.onClose?() }
    closeButton.identifier = NSUserInterfaceItemIdentifier("game.session.close")
    closeButton.onKey = key
    spinner.style = .spinning
    spinner.controlSize = .small
    spinner.isIndeterminate = true
    spinner.isHidden = true
    spinner.appearance = NSAppearance(named: .darkAqua)
    spinner.setAccessibilityLabel(loc("Chiusura del gioco in corso"))
    closeButton.addSubview(spinner)
    status.font = .systemFont(ofSize: 14)
    status.textColor = NSColor(white: 0.75, alpha: 1)
    status.isHidden = true
    status.setAccessibilityIdentifier("game.session.status")
    windowsHeading.font = .systemFont(ofSize: 16, weight: .semibold)
    windowsHeading.textColor = .white
    windowsHeading.isHidden = true
    back.isHidden = true
    back.identifier = NSUserInterfaceItemIdentifier("game.session.details.back")
    back.onKey = key
    back.invoke = { [weak self] in self?.showDetails(false) }
    sensors.action.onKey = key
    sensors.action.invoke = { [weak self] in self?.showDetails(true) }
    [closeButton, status, windowsHeading, back].forEach(addSubview)
    if let controller {
      addSubview(controller)
      controller.action.onKey = key
    }
    addSubview(sensors)
    setFrameSize(NSSize(width: frame.width, height: minimumPageHeight))
  }
  required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }

  private func contentChanged() {
    needsLayout = true
    onHeightChange?()
  }

  func setAchievements(_ content: NSView?, onRetire: (() -> Void)? = nil) {
    retireAchievements?()
    achievements?.removeFromSuperview()
    achievements = content
    retireAchievements = onRetire
    if let content { addSubview(content) }
    contentChanged()
  }

  private func showDetails(_ open: Bool) {
    guard !finished, !closing, open != (details != nil) else { return }
    if open {
      let view = PerformanceWidgetView()
      view.onKey = { [weak self] in self?.handleKey($0) ?? false }
      view.onHeightChange = { [weak self] in self?.contentChanged() }
      details = view
      addSubview(view)
    } else {
      details?.removeFromSuperview()
      details = nil
    }
    sensors.metrics.observe(!open)
    contentChanged()
    layoutSubtreeIfNeeded()
    selectedIndex = open ? 0 : controls.firstIndex(of: sensors.action) ?? 0
    focusSelection()
  }

  func updateWindows(_ choices: [ReadyWineWindowChoice]) {
    guard !finished, !closing, choices != windowChoices else { return }
    let previous = windowButtons.firstIndex { window?.firstResponder === $0 }
    let selected = previous.map { windowChoices[$0].id }
    windowChoices = Array(choices.prefix(64))
    windowButtons.forEach { $0.removeFromSuperview() }
    windowButtons = []
    if windowChoices.count > 1 {
      for choice in windowChoices {
        let button = GameSessionCloseButton()
        button.secondary = true
        button.selected = choice.active
        button.title = (choice.title.isEmpty ? (choice.owner == 0 ? loc("Finestra del gioco") : loc("Finestra di dialogo")) : choice.title)
          + (choice.active ? loc(" · Attiva") : choice.disabled ? loc(" · Dialogo aperto") : "")
        button.setAccessibilityIdentifier("game.session.window.\(choice.id.pid).\(choice.id.processVersion).\(choice.id.window).\(choice.id.generation)")
        button.invoke = { [weak self] in self?.onSelectWindow?(choice.id) }
        button.onKey = { [weak self] in self?.handleKey($0) ?? false }
        addSubview(button)
        windowButtons.append(button)
      }
    }
    contentChanged()
    if let selected {
      selectedIndex = windowChoices.firstIndex { $0.id == selected }.flatMap { index in
        windowButtons.indices.contains(index) ? controls.firstIndex(of: windowButtons[index]) : nil
      } ?? 0
      focusSelection()
    }
  }

  private func focusSelection() {
    let controls = self.controls
    selectedIndex = max(0, min(selectedIndex, controls.count - 1))
    let control = controls[selectedIndex]
    window?.makeFirstResponder(closing ? self : control)
    control.scrollToVisible(control.bounds.insetBy(dx: -8, dy: -8))
  }

  func beginClosing() {
    guard !finished, !closing else { return }
    closing = true
    details?.removeFromSuperview()
    details = nil
    sensors.metrics.observe(false)
    closeButton.closing = true
    closeButton.isEnabled = false
    closeButton.title = loc("Chiusura del gioco…")
    closeButton.setAccessibilityLabel(closeButton.title)
    spinner.isHidden = false
    spinner.startAnimation(nil)
    status.stringValue = loc("Attendi la chiusura del gioco. Tornerai alla libreria al termine.")
    status.isHidden = false
    status.alphaValue = 0
    NSAnimationContext.runAnimationGroup { context in
      context.duration = 0.12
      status.animator().alphaValue = 1
    }
    retireAchievements?()
    retireAchievements = nil
    windowButtons.forEach { $0.isEnabled = false }
    window?.makeFirstResponder(self)
    contentChanged()
  }

  func focusInitial() {
    guard !finished else { return }
    layoutSubtreeIfNeeded()
    selectedIndex = embeddedOnHome ? 0 : (windowButtons.first(where: { $0.selected }).flatMap { controls.firstIndex(of: $0) } ?? 0)
    focusSelection()
  }

  @discardableResult func handleController(_ action: ControllerNavigation.Action) -> Bool {
    guard !finished else { return false }
    if closing { return true }
    let focus = window?.firstResponder as? NSView
    if let menu = focus as? MetalDropdownOverlay, menu.handleController(action) { return true }
    let controls = self.controls
    if let focus, let index = controls.firstIndex(of: focus) { selectedIndex = index }
    selectedIndex = min(selectedIndex, controls.count - 1)
    if action == .cancel {
      var ancestor = focus
      while let view = ancestor, view !== self {
        if let menu = view as? ReadyPageMenuCancellation, let focus, menu.dismissOpenMenu(focused: focus) { return true }
        ancestor = view.superview
      }
      if details != nil { showDetails(false) }
      else if let onReturnToHomeRow { onReturnToHomeRow() }
      else { onResume?() }
      return true
    }
    if details == nil, selectedIndex == 0, action == .move(.up),
       (focus === closeButton || focus === self), let onReturnToHomeRow {
      onReturnToHomeRow()
      return true
    }
    if let slider = focus as? ReadyPageSliderControl, case .move(let direction) = action,
       direction == .left || direction == .right {
      slider.adjust(direction == .left ? -1 : 1)
      return true
    }
    if details == nil, let achievements {
      if let focus, focus === achievements || focus.isDescendant(of: achievements) {
        switch action {
        case .move(.right): selectedIndex = 1
        case .move(.left): selectedIndex = 0
        case .move(.up) where ((focus as? NSTableView)?.selectedRow ?? -1) <= 0: selectedIndex = 0
        default: return false // The presenter navigates the table itself.
        }
        focusSelection()
        return true
      }
      if (selectedIndex == 0 && action == .move(.down)) ||
           (selectedIndex > 0 && action == .move(.left) && columns) ||
           (selectedIndex == 1 && action == .move(.up) && !columns),
         let control = firstFocusable(in: achievements) {
        window?.makeFirstResponder(control)
        // Reveal the start of the list without scrolling past its heading.
        achievements.scrollToVisible(NSRect(x: 0, y: 0, width: 1, height: 100))
        return true
      }
    }
    switch action {
    case .activate:
      let item = controls[selectedIndex]
      if let button = item as? ReadyPageActionControl { button.activate() }
      else { (item as? NSButton)?.performClick(nil) }
    case .move(let direction):
      let forward = direction == .down || direction == .right
      selectedIndex = (selectedIndex + (forward ? 1 : controls.count - 1)) % controls.count
      focusSelection()
    default: return false
    }
    return true
  }

  @discardableResult func handleKey(_ event: NSEvent) -> Bool {
    guard !finished, event.modifierFlags.intersection([.command, .control, .option]).isEmpty else { return false }
    if closing { return true }
    switch event.keyCode {
    case 36, 49, 76: return handleController(.activate)
    case 53: return handleController(.cancel)
    case 48: return handleController(.move(event.modifierFlags.contains(.shift) ? .up : .down))
    case 123: return handleController(.move(.left))
    case 124: return handleController(.move(.right))
    case 126: return handleController(.move(.up))
    case 125: return handleController(.move(.down))
    default: return false
    }
  }

  override func keyDown(with event: NSEvent) { if !handleKey(event) { super.keyDown(with: event) } }

  private func firstFocusable(in view: NSView) -> NSView? {
    guard !view.isHidden else { return nil }
    if view.acceptsFirstResponder { return view }
    return view.subviews.lazy.compactMap { self.firstFocusable(in: $0) }.first
  }

  override func layout() {
    super.layout()
    let overview = !closing && details == nil
    closeButton.isHidden = details != nil
    back.isHidden = details == nil
    closeButton.frame = NSRect(x: inset, y: actionTop, width: min(closing ? 260 : 190, usableWidth), height: 46)
    spinner.frame = NSRect(x: 12, y: 14, width: 18, height: 18)
    status.frame = NSRect(x: inset, y: actionTop + 62, width: usableWidth, height: 58)
    back.frame = NSRect(x: inset, y: actionTop, width: min(154, usableWidth), height: 38)
    if let details {
      details.frame = NSRect(x: inset, y: top, width: usableWidth, height: details.preferredHeight(for: usableWidth))
    }
    let sideX = columns ? bounds.width - inset - sideWidth : inset
    achievements?.isHidden = !overview
    achievements?.frame = NSRect(x: inset, y: top, width: columns ? sideX - inset - 32 : usableWidth,
                                 height: columns ? max(320, bounds.height - top - 24) : 320)
    achievements?.layoutSubtreeIfNeeded()
    controller?.isHidden = !overview
    controller?.frame = CGRect(x: sideX, y: sideTop, width: sideWidth, height: ControllerWidgetView.height)
    sensors.isHidden = !overview
    sensors.frame = CGRect(x: sideX, y: sensorTop, width: sideWidth, height: SessionSensorCard.height)
    windowsHeading.isHidden = !overview || windowButtons.isEmpty
    windowsHeading.frame = NSRect(x: sideX, y: windowTop, width: sideWidth, height: 24)
    for (index, button) in windowButtons.enumerated() {
      button.isHidden = !overview
      button.frame = NSRect(x: sideX, y: windowTop + 34 + CGFloat(index) * 54, width: sideWidth, height: 46)
    }
  }

  func finish() {
    guard !finished else { return }
    finished = true
    details?.removeFromSuperview()
    details = nil
    controller?.removeFromSuperview()
    sensors.removeFromSuperview()
    retireAchievements?()
    retireAchievements = nil
    achievements?.removeFromSuperview()
    achievements = nil
    onClose = nil
    onResume = nil
    onReturnToHomeRow = nil
    onSelectWindow = nil
    onHeightChange = nil
    windowButtons.forEach { $0.invoke = nil; $0.onKey = nil }
    closeButton.invoke = nil
    closeButton.onKey = nil
    spinner.stopAnimation(nil)
    layer?.removeAllAnimations()
    removeFromSuperview()
  }
  var snapshot: (closing: Bool, enabled: Bool, status: String) {
    (closing, closeButton.isEnabled, status.stringValue)
  }
}

// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore
import QuartzCore
import ReadyHostedView
import WebKit

/// A full-window web app. Its tab retains media and session state when detached.
@MainActor final class WebAppPage: NSView, ReadyPageEdgeToEdgeContent, ReadyPageViewportFillingContent {
  private static let entranceKey = "ready.web.fullscreen"
  private static let homeKey = "ready.web.home"
  nonisolated var minimumPageHeight: CGFloat { 200 }
  override var isFlipped: Bool { true }
  let tab: WebAppTab
  let capture: WebAppCapture
  private let viewport = NSView()
  private let message = NSTextField(wrappingLabelWithString: "")
  private let notice = NSTextField(wrappingLabelWithString: "")
  private let toolbar = WebAppToolbar()
  private let bar: BrowserBar?
  private var barModel: WebAppBarModel?
  private let start = NSView()
  private let startIcon = NSImageView()
  private let startLabel = NSTextField(labelWithString: "")
  private let hint = NSButton()
  private var hoverArea: NSTrackingArea?
  private var hideToolbar: DispatchWorkItem?
  private weak var entranceLayer: CALayer?
  private var noticeToken = UUID()
  /// The monitor's page in Ready points, and the pixels of its picture.
  private var externalSize = CGSize.zero
  private var externalPixels = CGSize.zero
  private var externalDensity: Double { externalSize.width > 0 ? externalPixels.width / externalSize.width : 1 }
  private(set) var external = false
  private var captureError = false
  var isExternal: () -> Bool = { false }
  var isPresented: () -> Bool = { false }
  var onChange: (() -> Void)?
  var onAction: ((WebAppAction) -> Void)?
  var onShare: (() -> Void)?
  var send: ((String) -> Void)?
  var onDetach: (() -> Void)?

  init(tab: WebAppTab, capture injectedCapture: WebAppCapture? = nil) {
    self.capture = injectedCapture ?? WebAppCapture()
    self.tab = tab
    self.bar = tab.service == .browser ? BrowserBar() : nil
    super.init(frame: NSRect(x: 0, y: 0, width: 1100, height: 680))
    identifier = NSUserInterfaceItemIdentifier("web." + tab.service.rawValue)
    wantsLayer = true
    viewport.wantsLayer = true
    viewport.layer?.masksToBounds = true
    addSubview(viewport)
    if let bar {
      start.wantsLayer = true
      start.layer?.backgroundColor = NSColor(white: 0.075, alpha: 1).cgColor
      startIcon.image = NSImage(systemSymbolName: "globe", accessibilityDescription: nil)?
        .withSymbolConfiguration(.init(pointSize: 64, weight: .light))
      startIcon.contentTintColor = NSColor(white: 1, alpha: 0.75)
      startLabel.stringValue = loc("Browser")
      startLabel.font = .systemFont(ofSize: 32, weight: .semibold)
      startLabel.alignment = .center
      startLabel.textColor = .white
      hint.title = loc("Cerca o inserisci un indirizzo") + "   ⌘L"
      hint.isBordered = false
      hint.font = .systemFont(ofSize: 15, weight: .medium)
      hint.target = self
      hint.action = #selector(editAddress)
      for view in [startIcon, startLabel, hint] as [NSView] { start.addSubview(view) }
      addSubview(start)
      addSubview(bar)
      bar.submit = { [weak self] value in
        guard let self else { return }
        guard let url = BrowserAddress.destination(value) else {
          self.showNotice(loc("Indirizzo non valido."))
          return
        }
        self.navigate(url)
      }
      bar.command = { [weak self] in self?.onAction?($0) }
      bar.share = { [weak self] in self?.onShare?() }
      bar.changed = { [weak self] in self?.refreshBar() }
    }
    message.alignment = .center
    message.font = .systemFont(ofSize: 16, weight: .medium)
    message.textColor = .white
    message.isHidden = true
    addSubview(message)
    notice.alignment = .center
    notice.font = .systemFont(ofSize: 13, weight: .medium)
    notice.textColor = .white
    notice.drawsBackground = true
    notice.backgroundColor = NSColor(white: 0.14, alpha: 1)
    notice.isHidden = true
    addSubview(notice)
    addSubview(toolbar, positioned: .above, relativeTo: notice)
    toolbar.onAction = { [weak self] in self?.onAction?($0) }
    tab.edge = { [weak self] in self?.reachedEdge($0) }
    capture.mayCapture = { [weak self] in self?.shouldCapture == true }
    capture.onFrame = { [weak self] surface, _ in
      guard let self, self.shouldCapture else { return }
      self.onChange?()
      self.send?(surface.name)
    }
    capture.onFailure = { [weak self] in
      self?.captureError = true
      self?.onChange?()
    }
  }

  required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }

  var editingAddress: Bool { bar?.editing == true }
  /// The toolbar command under the controller, in a page without the bar.
  private(set) var trayFocus: WebAppAction?
  /// The arrows came from the controller, not from a keyboard.
  private var controllerInput = false
  /// The controller is on the page's toolbar instead of its content.
  var toolbarFocused: Bool { bar.map { $0.focused != nil || $0.editing } ?? (trayFocus != nil) }
  private var hasContent: Bool { !isStart && tab.failure == nil }
  var currentURL: URL? { tab.location.flatMap { BrowserAddress.allowed($0) ? $0 : nil } }
  var currentTitle: String { tab.pageTitle }
  var isStart: Bool { bar != nil && currentURL == nil && tab.failure == nil && !tab.loading }

  @objc func editAddress() { bar?.selectAddress() }

  func focusPage(address: Bool = false) {
    if address, let bar { bar.selectAddress(); return }
    bar?.clearFocus()
    focusTray(nil)
    window?.makeFirstResponder(tab.view)
  }

  override var acceptsFirstResponder: Bool { true }

  /// A direction, a press or a shoulder button. The content has the focus
  /// until it reaches the top of the page, or a trigger asks for the toolbar.
  func controller(_ action: ControllerNavigation.Action) -> Bool {
    switch action {
    case .previousStore, .nextStore:
      let command: WebAppAction = action == .previousStore ? .back : .forward
      if model.can(command) { onAction?(command) }
      return true
    case .move, .activate: break
    default: return false
    }
    guard toolbarFocused || !hasContent else {
      controllerInput = true
      let focused = window?.firstResponder as? NSView
      if focused !== self, focused?.isDescendant(of: tab.view) != true { focusPage() }
      if case .move(let direction) = action { tab.arrow(direction) } else { tab.activate() }
      capture.wake()
      return true
    }
    if action == .move(.down) {
      if hasContent { focusPage() }
      return true
    }
    if let bar { return bar.controller(action) }
    let commands = WebAppAction.allCases.filter(model.can)
    guard let current = trayFocus, let index = commands.firstIndex(of: current) else { focusTray(commands.first); return true }
    switch action {
    case .move(.left): focusTray(commands[max(0, index-1)])
    case .move(.right): focusTray(commands[min(commands.count-1, index+1)])
    case .activate: onAction?(current)
    default: break
    }
    return true
  }

  /// Returns false when nothing is left to go back to: the caller leaves.
  func controllerBack() -> Bool {
    if toolbarFocused && hasContent { bar?.cancelEdit(); focusPage(); return true }
    if tab.hasOverlay { tab.closeOverlay(); return true }
    guard tab.canGoBack else { return false }
    onAction?(.back)
    return true
  }

  func focusToolbar() {
    if let bar { bar.focusAddress() } else { focusTray(WebAppAction.allCases.first(where: model.can)) }
  }

  private func focusTray(_ action: WebAppAction?) {
    guard trayFocus != action, bar == nil else { return }
    trayFocus = action
    toolbar.focused = action
    if !external { toolbar.expose(action != nil) }
    onChange?()
  }

  /// The page's focus cannot go further. Upwards is Ready's toolbar.
  private func reachedEdge(_ direction: ControllerNavigation.Direction) {
    guard controllerInput, direction == .up, !toolbarFocused, isPresented() || !external else { return }
    ReadyInterfaceSounds.play(.movement)
    focusToolbar()
  }

  /// Where a text field of the content is, in parts of this page's height.
  func area(of field: WebTextField) -> ClosedRange<CGFloat>? {
    guard let top = field.top, let bottom = field.bottom, windowSize.height > 0 else { return nil }
    let frame = pageFrame, height = windowSize.height
    return (frame.minY + top * frame.height) / height...(frame.minY + bottom * frame.height) / height
  }

  /// The user went back to the keyboard or the pointer.
  func leaveController() {
    controllerInput = false
    focusTray(nil)
  }

  func navigate(_ url: URL) {
    guard tab.service.allowsNavigation(url) else { return }
    bar?.cancelEdit()
    tab.navigate(url)
    focusPage()
    updateRoute()
    onChange?()
  }

  func goBack() { tab.goBack() }
  func goForward() { tab.goForward() }

  func shortcut(_ event: NSEvent) -> Bool {
    if bar?.handleEditShortcut(event) == true { return true }
    if event.keyCode == 53 && editingAddress { bar?.cancelEdit(); focusPage(); return true }
    guard event.modifierFlags.contains(.command) else { return false }
    switch event.charactersIgnoringModifiers?.lowercased() {
    case "l" where bar != nil: editAddress()
    case "r": retry()
    case "[": goBack()
    case "]": goForward()
    case "d" where bar != nil: onShare?()
    default: return false
    }
    return true
  }

  func refreshBar() {
    guard let bar else { return }
    let updated = bar.mirror { [weak self] in self?.send?($0) }
    if updated != barModel {
      barModel = updated
      onChange?()
    }
  }

  var model: WebAppPageModel {
    let source = capture.hasFrame ? capture.surface : nil
    let failure = captureError ? loc("Anteprima non disponibile. Ricarica la pagina o aprila nel browser.") : tab.failure
    return WebAppPageModel(service: tab.service, token: tab.token,
      back: tab.canGoBack, forward: tab.canGoForward,
      loading: tab.loading, message: failure,
      notice: notice.stringValue.isEmpty ? nil : notice.stringValue, surface: source?.name,
      width: source?.width ?? 0, height: source?.height ?? 0,
      bar: barModel, start: isStart, tray: trayFocus)
  }

  private var shouldCapture: Bool {
    external && !captureError && tab.failure == nil && window != nil && !isHiddenOrHasHiddenAncestor && isPresented()
  }

  override func viewDidMoveToWindow() {
    super.viewDidMoveToWindow()
    if window == nil {
      stop()
      onChange?()
      // The launcher canvas can be reparented to an attached game producer
      // within one stack. Keep the tab associated if the page returns.
      DispatchQueue.main.async { [weak self] in
        guard let self, self.window == nil else { return }
        self.onDetach?()
      }
    } else {
      viewport.addSubview(tab.view)
      updateRoute()
    }
  }

  func stop() {
    hideToolbar?.cancel()
    hideToolbar = nil
    trayFocus = nil
    toolbar.focused = nil
    toolbar.expose(false, animated: false)
    bar?.releaseMirror()
    barModel = nil
    capture.stop()
    tab.fieldChanged?()
    if tab.view.superview === viewport { tab.view.removeFromSuperview() }
  }

  func showNotice(_ text: String) {
    let token = UUID()
    noticeToken = token
    notice.stringValue = text
    notice.isHidden = external
    onChange?()
    DispatchQueue.main.asyncAfter(deadline: .now() + 6) { [weak self] in
      guard let self, token == self.noticeToken else { return }
      self.notice.stringValue = ""
      self.notice.isHidden = true
      self.onChange?()
    }
  }

  func retry() {
    captureError = false
    tab.reload()
    updateRoute()
  }

  func animateEntrance() {
    guard !external, window?.isVisible == true,
          let surface = enclosingScrollView?.superview?.layer ?? layer else { return }
    entranceLayer = surface
    Self.reveal(surface, key: Self.entranceKey)
  }

  /// The page's place in the window that shows it.
  private var pageFrame: CGRect {
    let top = bar == nil ? 0 : BrowserBar.height
    return external ? CGRect(x: 0, y: top, width: externalSize.width, height: externalSize.height) : viewport.frame
  }
  private var windowSize: CGSize { external ? CGSize(width: pageFrame.maxX, height: pageFrame.maxY) : bounds.size }

  /// WebKit answers on a later turn, so ask before detaching the view.
  var canCaptureBackdrop: Bool {
    !external && window?.isVisible == true && window?.occlusionState.contains(.visible) == true && !isStart
      && tab.failure == nil && tab.view.bounds.width > 100 && tab.view.bounds.height > 100
  }

  func captureBackdrop(completion: @escaping @MainActor (WebBackdrop?) -> Void) {
    let configuration = WKSnapshotConfiguration()
    configuration.afterScreenUpdates = false
    // WebKit multiplies this width by the backing scale.
    configuration.snapshotWidth = NSNumber(value: Double(min(tab.view.bounds.width, 2200 / (window?.backingScaleFactor ?? 1))))
    let frame = pageFrame, size = windowSize
    tab.view.takeSnapshot(with: configuration) { image, _ in
      guard let cg = image?.cgImage(forProposedRect: nil, context: nil, hints: nil) else { completion(nil); return }
      DispatchQueue.global(qos: .userInitiated).async {
        let picture = WebBackdrop.make(cg, frame: frame, size: size)
        DispatchQueue.main.async { completion(picture) }
      }
    }
  }

  /// Reuse the last picture published to the external renderer.
  func copyExternalBackdrop(completion: @escaping @MainActor (WebBackdrop?) -> Void) {
    let page = model
    guard external, let surface = page.surface, !isStart, externalSize != .zero else { return }
    let frame = pageFrame, size = windowSize
    guard let image = WebBackdrop.copy(surface, width: page.width, height: page.height) else {
      completion(nil)
      return
    }
    DispatchQueue.global(qos: .userInitiated).async {
      let picture = WebBackdrop.make(image, frame: frame, size: size)
      DispatchQueue.main.async { completion(picture) }
    }
  }

  func interruptEntrance() {
    entranceLayer?.removeAnimation(forKey: Self.entranceKey)
    entranceLayer = nil
  }

  static func revealHome(_ view: NSView) {
    guard view.window?.isVisible == true, let layer = view.layer else { return }
    reveal(layer, key: homeKey)
  }

  static func interruptHomeReveal(_ view: NSView) {
    view.layer?.removeAnimation(forKey: homeKey)
  }

  private static func reveal(_ layer: CALayer, key: String) {
    guard !NSWorkspace.shared.accessibilityDisplayShouldReduceMotion else { return }
    // Animate the presentation, leaving model geometry and hit testing live.
    let fade = CAKeyframeAnimation(keyPath: "opacity")
    let entering = key == entranceKey
    fade.values = [entering ? 0 : layer.opacity * 0.64, entering ? 0 : layer.opacity * 0.64, layer.opacity]
    fade.keyTimes = [0, entering ? 0.25 : 0, 1]
    fade.timingFunctions = [.init(name: .linear), .init(name: .easeInEaseOut)]
    // The page settles exactly over its own blurred copy, so it only fades.
    fade.duration = MetalCanvas.webTransition
    layer.add(fade, forKey: key)
  }

  func updateRoute() {
    guard window != nil else { capture.stop(); return }
    // The destination owns the mirror, never the tab. A returning monitor
    // may use the same dimensions, but it needs a fresh first frame.
    let destination = isExternal()
    if destination != external {
      external = destination
      capture.stop()
      captureError = false
      bar?.releaseMirror()
    }
    if external {
      hideToolbar?.cancel()
      hideToolbar = nil
      toolbar.expose(false, animated: false)
    }
    toolbar.update(model)
    bar?.external = external
    bar?.density = externalDensity
    bar?.alphaValue = external ? 0 : 1
    bar?.update(url: currentURL, back: tab.canGoBack, forward: tab.canGoForward, loading: tab.loading,
                canShare: currentURL != nil && !tab.loading && tab.failure == nil)
    start.isHidden = external || !isStart
    // Keep the live view attached for focus, text input and playback
    // while OpenPCI presents the page through the library's Vulkan renderer.
    viewport.alphaValue = external ? 0 : 1
    notice.isHidden = external || notice.stringValue.isEmpty
    let failed = tab.failure != nil
    message.isHidden = !failed || external
    message.stringValue = tab.failure ?? ""
    tab.view.isHidden = failed
    needsLayout = true
    layoutSubtreeIfNeeded()
    bar?.layoutSubtreeIfNeeded()
    refreshBar()
    if shouldCapture && !isStart && externalSize != .zero {
      capture.start(view: tab.view, width: Int(externalPixels.width), height: Int(externalPixels.height))
    } else {
      capture.stop()
    }
  }

  func setExternalSize(width: Double, height: Double, pixels: CGSize? = nil) {
    guard isExternal(), width.isFinite, height.isFinite, (1...16384).contains(width),
          (1...16384).contains(height) else { return }
    // One pixel of the page for one of the monitor, up to the surface's limit.
    let size = CGSize(width: width, height: height), wanted = pixels ?? size
    guard (1...16384).contains(wanted.width), (1...16384).contains(wanted.height) else { return }
    let fit = min(1, CGFloat(ReadyWebMaxWidth) / wanted.width, CGFloat(ReadyWebMaxHeight) / wanted.height)
    let surface = CGSize(width: max(1, (wanted.width * fit).rounded(.down)), height: max(1, (wanted.height * fit).rounded(.down)))
    guard externalSize != size || externalPixels != surface else {
      if capture.surface == nil { updateRoute() }
      return
    }
    externalSize = size
    externalPixels = surface
    captureError = false
    updateRoute()
    onChange?()
  }

  override func layout() {
    super.layout()
    let top = bar == nil ? 0 : BrowserBar.height
    viewport.frame = CGRect(x: 0, y: top, width: bounds.width, height: max(0, bounds.height-top))
    start.frame = viewport.frame
    startIcon.frame = CGRect(x: start.bounds.midX-44, y: start.bounds.midY+6, width: 88, height: 80)
    startLabel.frame = CGRect(x: 0, y: start.bounds.midY-42, width: bounds.width, height: 42)
    hint.frame = CGRect(x: 0, y: start.bounds.midY-84, width: bounds.width, height: 32)
    let barWidth = external && externalSize.width > 0 ? externalSize.width : bounds.width
    bar?.frame = CGRect(x: 0, y: 0, width: barWidth, height: top)
    // WebKit draws at the window's own density. Give it the window's points
    // and enlarge the page itself, or AppKit would stretch its picture.
    let scale = external ? 1 : interfaceMagnification
    let area = CGSize(width: viewport.frame.width * scale, height: viewport.frame.height * scale)
    if viewport.bounds.size != area { viewport.setBoundsSize(area) }
    tab.interfaceZoom = scale
    let size = external && externalSize != .zero ? externalSize : area
    tab.view.frame = CGRect(origin: .zero, size: size)
    toolbar.frame = CGRect(x: max(0, floor((bounds.width - WebAppToolbar.size.width) / 2)),
                           y: WebAppToolbar.y, width: WebAppToolbar.size.width, height: WebAppToolbar.size.height)
    notice.frame = CGRect(x: 0, y: 68, width: bounds.width, height: 44)
    message.frame = CGRect(x: 20, y: bounds.midY - 25, width: max(0, bounds.width - 40), height: 76)
  }

  override func updateTrackingAreas() {
    if let hoverArea { removeTrackingArea(hoverArea) }
    let area = NSTrackingArea(rect: .zero, options: [.mouseMoved, .mouseEnteredAndExited, .activeInKeyWindow, .inVisibleRect],
                              owner: self, userInfo: nil)
    addTrackingArea(area)
    hoverArea = area
    super.updateTrackingAreas()
  }

  override func mouseMoved(with event: NSEvent) {
    updateToolbarPointer(convert(event.locationInWindow, from: nil))
  }

  override func mouseExited(with event: NSEvent) {
    updateToolbarPointer(nil)
  }

  func updateToolbarPointer(_ point: CGPoint?) {
    guard !external, bar == nil, window != nil else { return }
    if point != nil { leaveController() }
    let edge = point.map { bounds.contains($0) && $0.y < WebAppToolbar.revealEdge } ?? false
    let inside = point.map { toolbar.exposed && toolbar.frame.insetBy(dx: -8, dy: -8).contains($0) } ?? false
    if edge || inside {
      hideToolbar?.cancel()
      hideToolbar = nil
      toolbar.expose(true)
    } else if toolbar.exposed, hideToolbar == nil {
      let work = DispatchWorkItem { [weak self] in
        self?.hideToolbar = nil
        self?.toolbar.expose(false)
      }
      hideToolbar = work
      DispatchQueue.main.asyncAfter(deadline: .now() + WebAppToolbar.hideDelay, execute: work)
    }
  }

  /// Qt supplies normalized coordinates from its own viewport. Dispatch
  /// directly to this WKWebView, without posting any system-wide events.
  func pointer(_ parts: [Substring]) {
    guard parts.count == 6, window != nil,
          let x = Double(parts[2]), let y = Double(parts[3]),
          x.isFinite, y.isFinite, (0...1).contains(x), (0...1).contains(y) else { return }
    if parts[1] != "leave" { leaveController() }
    if parts[1] == "bar" { bar?.pointer(x: x, y: y); return }
    if parts[1] == "address" { editAddress(); return }
    guard shouldCapture else { return }
    guard capture.hasFrame else { return }
    let view = tab.view
    capture.wake()
    view.readyPointer(parts)
  }
}

extension WKWebView {
  /// Invert the normalized Qt coordinates in one place for browser tabs
  /// and the ephemeral account browser.
  @MainActor func readyPointer(_ parts: [Substring]) {
    guard parts.count == 6, let window,
          let x = Double(parts[2]), let y = Double(parts[3]),
          x.isFinite, y.isFinite, (0...1).contains(x), (0...1).contains(y),
          let dx = Double(parts[4]), let dy = Double(parts[5]), dx.isFinite, dy.isFinite else { return }
    let view = self
    let local = CGPoint(x: x * view.bounds.width, y: (view.isFlipped ? y : 1 - y) * view.bounds.height)
    let point = view.convert(local, to: nil)
    if parts[1] == "wheel" {
      guard let cg = CGEvent(scrollWheelEvent2Source: nil, units: .pixel, wheelCount: 2,
          wheel1: Int32(max(-4096, min(4096, dy))), wheel2: Int32(max(-4096, min(4096, dx))), wheel3: 0) else { return }
      let screen = window.convertPoint(toScreen: point)
      cg.location = CGPoint(x: screen.x, y: (NSScreen.screens.first?.frame.maxY ?? 0) - screen.y)
      cg.setIntegerValueField(.mouseEventWindowUnderMousePointer, value: Int64(window.windowNumber))
      if let event = NSEvent(cgEvent: cg) { view.scrollWheel(with: event) }
      return
    }
    let type: NSEvent.EventType
    switch parts[1] {
    case "down", "double": type = .leftMouseDown
    case "up": type = .leftMouseUp
    case "drag": type = .leftMouseDragged
    case "move", "leave": type = .mouseMoved
    default: return
    }
    guard let event = NSEvent.mouseEvent(with: type, location: point, modifierFlags: NSEvent.modifierFlags,
      timestamp: ProcessInfo.processInfo.systemUptime, windowNumber: window.windowNumber,
      context: nil, eventNumber: 0, clickCount: parts[1] == "double" ? 2 : 1, pressure: type == .leftMouseDown ? 1 : 0)
    else { return }
    switch type {
    case .leftMouseDown: window.makeFirstResponder(view); view.mouseDown(with: event)
    case .leftMouseUp: view.mouseUp(with: event)
    case .leftMouseDragged: view.mouseDragged(with: event)
    default: view.mouseMoved(with: event)
    }
  }
}

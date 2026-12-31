// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import Carbon.HIToolbox
import QuartzCore

/// AppKit is only the existing window's event source. No popover window,
/// native control or secondary responder hierarchy is created.
@MainActor final class ControlPopoverHost {
  private weak var app: AppDelegate?
  let stage = ControlStage()
  private let sharedWiFi: ReadyWiFiControls
  let sharedBluetooth: ReadyBluetoothControls

  func prepareWiFi() {
    sharedWiFi.prepare()
  }

  /// Follows Bluetooth for the icon, when macOS already allows it. Never asks.
  func prepareBluetooth() {
    sharedBluetooth.prepare()
  }

  private(set) var current: ControlPopover?
  private var opened = 0.0
  private var monitor: Any?
  private var securedInput = false

  private func secureEditing(_ enabled: Bool) {
    guard enabled != securedInput else { return }
    if enabled {
      securedInput = EnableSecureEventInput() == noErr
    } else {
      DisableSecureEventInput()
      securedInput = false
    }
  }
  /// Its cursors stay off while the pages of the window are out of focus.
  private weak var quietWindow: NSWindow?

  init(_ app: AppDelegate, wifi: ReadyWiFiControls? = nil, bluetooth: ReadyBluetoothControls? = nil) {
    self.app = app
    sharedWiFi = wifi ?? ReadyWiFiControls(permissions: app.permissionCoordinator.backend)
    sharedBluetooth = bluetooth ?? ReadyBluetoothControls(permissions: app.permissionCoordinator.backend)
    sharedBluetooth.controllers = { [weak app] in app?.controllerService.controllers ?? [] }
    sharedBluetooth.controllerInUse = { [weak app] in app?.controllerService.inUse }
    sharedBluetooth.gameRuns = { [weak app] in app?.session?.running == true || app?.pendingLaunch != nil }
    sharedBluetooth.headerChanged = { [weak app] off in
      app?.canvas?.bluetoothOff = off
      app?.displayLibraryProbe?.scheduleLibraryRefresh()
    }
  }

  /// GUIDED: the controller or the keyboard pressed the icon, and is then in
  /// the panel until Back closes it.
  func toggle(_ panel: ControlPanel, guided: Bool = false) {
    let repeated = current?.panel == panel
    if repeated { close() } else { end() }
    guard !repeated, let app, let canvas = app.canvas else { return }
    let popup = ControlPopover(
      panel, permissions: app.permissionCoordinator.backend,
      wifiControls: panel == .wifi ? sharedWiFi : nil, bluetoothControls: sharedBluetooth)
    popup.scale = density
    popup.span = HeaderTools.span(width: interfaceWidth)
    current = popup
    opened = CACurrentMediaTime()
    (canvas.window as? ReadyWindow)?.listFocus.clear()
    popup.changed = { [weak self] in self?.present() }
    popup.dismiss = { [weak self] in self?.close() }
    canvas.onDismissControls = { [weak self] in self?.close(animated: $0) }
    canvas.refresh()
    if quietWindow == nil, let window = canvas.window {
      quietWindow = window
      window.disableCursorRects()
      NSCursor.arrow.set()
    }
    monitor = NSEvent.addLocalMonitorForEvents(matching: [
      .mouseMoved, .leftMouseDragged, .leftMouseDown, .leftMouseUp, .rightMouseDown, .rightMouseUp,
      .scrollWheel, .keyDown, .keyUp,
    ]) { [weak self] event in
      MainActor.assumeIsolated { self?.route(event) == true } ? nil : event
    }
    popup.start()
    if guided { popup.guide() }
  }

  /// The icon was pressed on the monitor with the controller or the keyboard.
  func guide() { current?.guide() }

  /// The dialog of macOS that the Bluetooth panel waits for takes the focus.
  func windowLostFocus() {
    if let current, current.panel == .bluetooth, current.bluetooth.access == .asking { return }
    if let current, current.panel == .wifi, current.wifi.asking { return }
    close()
  }

  func close(animated: Bool = true) {
    let open = current != nil
    end()
    stage.leave(animate: animated && animates)
    guard open else { return }
    if let quietWindow {
      quietWindow.enableCursorRects()
      quietWindow.resetCursorRects()
      self.quietWindow = nil
    }
    app?.displayLibraryProbe?.scheduleLibraryRefresh()
    app?.keyboard.verify()
  }

  /// The input goes back to the page at once. What is on the screen stays, for
  /// its way out or for another panel.
  private func end() {
    guard let popup = current else { return }
    current = nil
    secureEditing(false)
    popup.stop()
    if let monitor {
      NSEvent.removeMonitor(monitor)
      self.monitor = nil
    }
    app?.canvas?.onDismissControls = nil
    app?.canvas?.refresh()
  }

  private var animates: Bool { app?.canvas?.window?.isVisible == true && app?.canvas?.drawsListFocus == true }

  /// The Mac's window and the monitor show one drawing.
  private var density: CGFloat {
    max(2, app?.canvas?.pixelScale ?? 2, CGFloat(app?.displayLibraryProbe?.interfaceScale ?? 1))
  }

  /// The tools stand closer in a narrow header.
  private var interfaceWidth: CGFloat {
    if app?.canvas?.externalLibraryActive == true, let size = app?.displayLibraryProbe?.projectionViewport { return size.width }
    return app?.canvas?.bounds.width ?? 1240
  }

  func present() {
    current?.scale = density
    current?.span = HeaderTools.span(width: interfaceWidth)
    guard let app, let canvas = app.canvas, let current, let frame = current.frame else { return }
    secureEditing(current.acceptsText && canvas.window?.isKeyWindow == true)
    if canvas.externalLibraryActive { stage.leave(animate: false) }
    else {
      stage.show(frame, panel: current.panel, place: current.place, symbol: current.panel.tool.symbol(bluetoothOff: canvas.bluetoothOff),
                 choice: canvas.drawsListFocus ? current.highlightedChoice : nil, in: canvas, density: density, animate: animates)
    }
    app.displayLibraryProbe?.scheduleLibraryRefresh()
    app.keyboard.verify()
  }

  func controller(_ action: ControllerNavigation.Action) -> Bool {
    guard let current, NSApp.isActive else { return false }
    current.navigate(action)
    return true
  }

  func controlInput(_ event: NSEvent) -> Bool {
    guard let popup = current else { return false }
    if event.type == .scrollWheel {
      if abs(event.scrollingDeltaY) >= 1 {
        popup.navigate(.move(event.scrollingDeltaY > 0 ? .up : .down))
      }
      return true
    }
    return keyboard(event)
  }

  func keyboard(_ event: NSEvent) -> Bool {
    guard let popup = current, event.type == .keyDown || event.type == .keyUp else { return false }
    if event.type == .keyUp { return true }
    if event.modifierFlags.contains(.command) {
      if popup.acceptsText, event.keyCode == 9 {
        if let value = NSPasteboard.general.string(forType: .string) { popup.insert(value) }
        return true
      }
      return false
    }
    switch event.keyCode {
    case 53: popup.navigate(.cancel)
    case 36, 76: popup.navigate(.activate)
    case 48: popup.step(event.modifierFlags.contains(.shift) ? -1 : 1)
    case 123: popup.navigate(.move(.left))
    case 124: popup.navigate(.move(.right))
    case 125: popup.navigate(.move(.down))
    case 126: popup.navigate(.move(.up))
    case 51: popup.deleteBackward()
    case 49 where !popup.acceptsText: popup.navigate(.activate)
    default: if let string = event.characters { popup.insert(string) }
    }
    return true
  }

  private func route(_ event: NSEvent) -> Bool {
    guard let app, let canvas = app.canvas, current != nil,
      event.window === app.window || event.window == nil
    else { return false }
    if controlInput(event) { return true }
    if app.displayLibraryProbe?.routesControlPointer == true { return false }
    let point = canvas.convert(event.locationInWindow, from: nil)
    guard let origin = current?.frame?.origin(width: interfaceWidth) else { return true }
    let p = CGPoint(x: point.x - origin.x, y: point.y - origin.y)
    if event.type == .mouseMoved {
      let pressable = current?.frame?.hit(p) != nil || current?.frame?.iconRect.contains(p) == true
      (pressable ? NSCursor.pointingHand : .arrow).set()
    }
    switch event.type {
    case .leftMouseDown: pointer(.down, p)
    case .leftMouseUp: pointer(.up, p)
    case .mouseMoved: pointer(.move, p)
    case .leftMouseDragged: pointer(.drag, p)
    case .rightMouseDown: close()
    default: return event.type == .rightMouseUp
    }
    return true
  }

  func externalPointer(_ value: String) {
    let parts = value.split(separator: ",")
    guard parts.count == 4, let current, parts[0] == current.token,
      let kind = ControlPopover.Pointer(rawValue: String(parts[1])),
      let x = Double(parts[2]), let y = Double(parts[3]), x.isFinite, y.isFinite
    else { return }
    pointer(kind, CGPoint(x: x, y: y))
  }

  private func pointer(_ kind: ControlPopover.Pointer, _ point: CGPoint) {
    guard let popup = current, let frame = popup.frame else { return }
    // The other half of a double click is not for what comes to where the icon
    // was, be it the switch or the icon itself.
    if kind == .down, frame.body.contains(point), CACurrentMediaTime() - opened < max(0.5, NSEvent.doubleClickInterval) { return }
    // Beside the panel, or on the icon again.
    if kind == .down, !frame.body.contains(point) || frame.iconRect.contains(point) {
      close()
      return
    }
    popup.pointer(kind, at: point)
  }
}

// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import GameController
import LauncherCore

/// What Ready takes from GameController: the Home button of every pad for itself,
/// and the input of those pads only that the service cannot open.
///
/// macOS opens its own games interface on PS or Xbox unless the app in front says
/// that it handles the button. The wish lives as long as this process has the
/// controller object, so it stays connected, but nobody listens to its values: the
/// input, Home included, comes from the service.
final class ControllerFallback: @unchecked Sendable {
  private let lock = NSLock()
  private var current = [ControllerDevice]()
  private var lastServicePress = -Double.infinity
  private let router: ControllerInputRouter
  private var observers = [NSObjectProtocol]()
  private var buttons = [ObjectIdentifier: ControllerButtons]()

  private let serviceRuns: Bool
  init(router: ControllerInputRouter, serviceRuns: Bool) {
    self.router = router
    self.serviceRuns = serviceRuns
  }

  static func family(category: String) -> ControllerFamily {
    let name = category.lowercased()
    if name.contains("dualsense") { return .dualSense }
    if name.contains("dualshock") { return .dualShock4 }
    if name.contains("xbox") { return .xbox }
    return .generic
  }

  /// Whether the GameController pad NAME of CATEGORY drives the interface. With the
  /// service running only in place of a pad it lists as not readable; what it does
  /// not list at all (a wheel, a flight stick) is not a pad for menus either.
  static func handles(category: String, name: String?, devices: [ControllerDevice], serviceRuns: Bool) -> Bool {
    let wanted = family(category: category), lower = category.lowercased()
    if ["wheel", "flight", "joystick", "remote"].contains(where: { lower.contains($0) || name?.lowercased().contains($0) == true }) {
      return false
    }
    guard serviceRuns else { return true }
    let denied = devices.filter { $0.access == .denied }
    let open = devices.filter { $0.access != .denied }
    func named(_ devices: [ControllerDevice]) -> Bool {
      guard let name = name?.lowercased(), !name.isEmpty else { return false }
      return devices.contains { let other = $0.name.lowercased(); return other == name || other.contains(name) || name.contains(other) }
    }
    if denied.isEmpty { return false }
    if named(denied), !named(open) { return true }
    if open.contains(where: { $0.family == wanted }) || named(open) { return false }
    // The service may not know the family of a pad it cannot read.
    return denied.contains { $0.family == wanted || $0.family == .generic }
  }

  /// SIMULATED pads never reach macOS.
  func update(devices: [ControllerDevice], simulated: Set<UInt64>) {
    lock.lock()
    current = devices.filter { !simulated.contains($0.id) }
    lock.unlock()
    observeAll()
  }

  func start() {
    router.onPress = { [weak self] _ in
      guard let self else { return }
      self.lock.lock()
      self.lastServicePress = ProcessInfo.processInfo.systemUptime
      self.lock.unlock()
    }
    let center = NotificationCenter.default
    observers = [
      center.addObserver(forName: .GCControllerDidConnect, object: nil, queue: .main) { [weak self] note in
        guard note.object is GCController else { return }
        self?.observeAll()
      },
      center.addObserver(forName: .GCControllerDidDisconnect, object: nil, queue: .main) { [weak self] note in
        guard let self, let controller = note.object as? GCController else { return }
        self.buttons[ObjectIdentifier(controller)] = nil
        self.router.remove(Self.id(controller))
      },
    ]
    observeAll()
  }

  func stop() {
    router.onPress = nil
    observers.forEach(NotificationCenter.default.removeObserver)
    observers.removeAll()
    GCController.shouldMonitorBackgroundEvents = false
    for controller in GCController.controllers() {
      controller.extendedGamepad?.valueChangedHandler = nil
      Self.home(controller)?.preferredSystemGestureState = .enabled
    }
  }

  private static func id(_ controller: GCController) -> UInt64 {
    // The service numbers its pads from below: the top bit keeps these apart.
    UInt64(UInt(bitPattern: ObjectIdentifier(controller).hashValue)) | 1 << 63
  }

  private static func home(_ controller: GCController) -> GCControllerButtonInput? {
    controller.physicalInputProfile.buttons[GCInputButtonHome]
  }

  private func handles(_ category: String, _ name: String?) -> Bool {
    lock.lock(); defer { lock.unlock() }
    return Self.handles(category: category, name: name, devices: current, serviceRuns: serviceRuns)
  }
  private func observeAll() {
    let controllers = GCController.controllers()
    var listening = false
    for controller in controllers {
      Self.home(controller)?.preferredSystemGestureState = .disabled
      if observe(controller) { listening = true }
    }
    GCController.shouldMonitorBackgroundEvents = listening
  }

  /// Listens to CONTROLLER only in place of the service. Main thread.
  private func observe(_ controller: GCController) -> Bool {
    guard let gamepad = controller.extendedGamepad else { return false }
    let category = controller.productCategory, name = controller.vendorName
    guard handles(category, name) else {
      gamepad.valueChangedHandler = nil
      buttons[ObjectIdentifier(controller)] = nil
      router.remove(Self.id(controller)) // a direction held during the change must not keep repeating
      return false
    }
    let id = Self.id(controller), key = ObjectIdentifier(controller)
    gamepad.valueChangedHandler = { [weak self] pad, _ in
      guard let self else { return }
      var now: ControllerButtons = []
      func set(_ element: GCControllerButtonInput?, _ button: ControllerButtons) {
        if element?.isPressed == true { now.insert(button) }
      }
      set(pad.dpad.up, .up); set(pad.dpad.down, .down); set(pad.dpad.left, .left); set(pad.dpad.right, .right)
      set(pad.buttonA, .south); set(pad.buttonB, .east); set(pad.buttonX, .west); set(pad.buttonY, .north)
      set(pad.buttonMenu, .start); set(pad.buttonOptions, .back)
      set(pad.leftShoulder, .l1); set(pad.rightShoulder, .r1); set(pad.buttonHome, .guide)
      let fresh = !now.subtracting(self.buttons[key] ?? []).isEmpty
      self.buttons[key] = now
      let time = ProcessInfo.processInfo.systemUptime
      guard self.handles(category, name) else { return }
      // The same press already arrived from the service: this is an echo, whatever its name.
      self.lock.lock()
      let echo = time - self.lastServicePress < 0.05
      self.lock.unlock()
      guard !(fresh && echo) else { return }
      self.router.receive(id, buttons: now, x: pad.leftThumbstick.xAxis.value, y: pad.leftThumbstick.yAxis.value,
        lt: pad.leftTrigger.value, rt: pad.rightTrigger.value)
    }
    return true
  }
}

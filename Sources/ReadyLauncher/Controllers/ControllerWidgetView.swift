// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore

/// The active profile is also the popup's face. Device selection, remapping
/// and calibration live in the regular editor reached from the same card.
@MainActor final class ControllerWidgetView: SessionWidgetCard {
  private let service: ControllerService
  private let state: ControllerSettingsState
  let selector = SettingsDropdown()
  private let unavailable = NSTextField(wrappingLabelWithString: "")
  private var observers = [NSObjectProtocol]()
  private var ids = [UUID]()
  private var currentDevice: String?
  var onEdit: (() -> Void)?
  var onProjection: (() -> Void)?
  static let height: CGFloat = 110

  init(service: ControllerService, state: ControllerSettingsState) {
    self.service = service
    self.state = state
    super.init(title: loc("Controller"), action: loc("Modifica"))
    identifier = NSUserInterfaceItemIdentifier("game.session.controller")
    selector.identifier = NSUserInterfaceItemIdentifier("game.session.controller.profile")
    selector.setAccessibilityLabel(loc("Profilo attivo"))
    selector.onSelect = { [weak self] _ in self?.chooseProfile() }
    addSubview(selector)
    unavailable.textColor = NSColor(white: 1, alpha: 0.72)
    unavailable.font = .systemFont(ofSize: 13)
    addSubview(unavailable)
    action.identifier = NSUserInterfaceItemIdentifier("game.session.controller.edit")
    action.invoke = { [weak self] in
      guard let self, let device = self.device else { return }
      self.state.device = device.key
      self.state.family = device.family
      self.state.profile = self.service.profile(device).id
      self.onEdit?()
    }
    for name in [ControllerService.changed, ControllerStore.changed] {
      observers.append(NotificationCenter.default.addObserver(forName: name, object: nil, queue: .main) { [weak self] _ in
        MainActor.assumeIsolated { self?.reload() }
      })
    }
    reload()
  }

  required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }
  deinit { observers.forEach(NotificationCenter.default.removeObserver) }

  private var device: ControllerDevice? { service.device(key: state.device) ?? service.controllers.first }

  var focusableControls: [NSView] {
    guard selector.isEnabled else { return [] }
    return action.isEnabled ? [selector.focusableControl, action] : [selector.focusableControl]
  }

  private func reload() {
    let device = device
    let profiles = device.map { service.store.library.profiles($0.family) } ?? []
    let disabled = service.store.library.disables(game: service.session?.key)
    let names = (disabled ? [loc("Controller disattivato")] : []) + profiles.map(\.name)
    let choices = profiles.map(\.id)
    // Keep an open popup intact across unrelated service events. Never
    // apply a row from a previous pad to its replacement.
    if currentDevice != device?.key || ids != choices || selector.items != names {
      selector.removeAllItems()
      if disabled { selector.addOption(names[0], value: false) }
      for p in profiles { selector.addOption(p.name, value: p.id) }
      ids = choices
      currentDevice = device?.key
    }
    if disabled { selector.selectItem(at: 0) }
    else if let device { selector.selectValue(service.profile(device).id) }
    selector.isEnabled = !profiles.isEmpty
    selector.isHidden = profiles.isEmpty
    unavailable.isHidden = !profiles.isEmpty
    action.isHidden = profiles.isEmpty || disabled
    action.isEnabled = !action.isHidden
    if profiles.isEmpty {
      unavailable.stringValue = service.failure == nil
        ? loc("Nessun controller collegato. Collegalo con il cavo o via Bluetooth.")
        : loc("Il servizio dei controller non è partito. Riavvia Ready.")
    }
    needsLayout = true
    onProjection?()
  }

  private func chooseProfile() {
    guard let device, currentDevice == device.key, let id = selector.selectedValue as? UUID,
          service.store.library.profile(id)?.family == device.family else { reload(); return }
    state.device = device.key
    state.family = device.family
    state.profile = id
    let game = service.session?.key
    service.store.update { $0.selectDefault(id, for: device.family, game: game) }
  }

  override func layout() {
    super.layout()
    selector.frame = CGRect(x: 16, y: 54, width: max(0, bounds.width - 32), height: 38)
    unavailable.frame = CGRect(x: 16, y: 48, width: max(0, bounds.width - 32), height: 52)
  }
}

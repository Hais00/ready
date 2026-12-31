// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import IOKit
import LauncherCore

struct DisplayOutputInventory: Decodable, Equatable {
  let connector: String
  let mode: String
  let modes: [String]
  let connectors: [String]?
  var frameBits, linkRequest, colorSpace, colorFlags: Int?
  var dither: Bool?
  var hdr: Bool? // confirmed by the active monitor lease, independent of the preference
  /// The connected monitor's EDID size. Zeros and nil are a monitor or an
  /// engine that does not say it.
  var millimeters: [Int]?

  var monitor: InterfaceMonitor? { monitor(mode: mode) }
  func monitor(mode: String) -> InterfaceMonitor? {
    let size = mode.prefix { $0 != "@" }.split(separator: "x").compactMap { Double($0) }
    guard size.count == 2, size.allSatisfy({ (1...16384).contains($0) }) else { return nil }
    let physical = millimeters.flatMap { $0.count == 2 ? CGSize(width: $0[0], height: $0[1]) : nil }
    return InterfaceMonitor(connector: connector, pixels: CGSize(width: size[0], height: size[1]), millimeters: physical)
  }
}

struct DisplayOutputConfiguration: Codable, Equatable {
  var gpu: String?
  var connector: String?
  var mode: String?
  /// Before InterfaceScale this was the monitor's interface size. It still
  /// travels to the engine, and older versions of Ready require it.
  var scale: Double = 1

  private static let key = "ready.external-display.selection"
  private static var preferences: UserDefaults {
    if let suite = ProcessInfo.processInfo.environment["READY_DISPLAY_LIBRARY_TEST_PREFERENCES"],
      let isolated = UserDefaults(suiteName: suite) { return isolated }
    return .standard
  }

  static func load() -> Self {
    guard let data = preferences.data(forKey: key),
      var saved = try? JSONDecoder().decode(Self.self, from: data) else { return Self() }
    if !saved.scale.isFinite || !(0.75...2).contains(saved.scale) { saved.scale = 1 }
    return saved
  }

  /// The size chosen before InterfaceScaleSettings existed. Nil when the user
  /// never saved an output.
  static func previousScale(_ defaults: UserDefaults) -> Double? {
    guard let data = defaults.data(forKey: key), let saved = try? JSONDecoder().decode(Self.self, from: data),
          (0.75...2).contains(saved.scale) else { return nil }
    return saved.scale
  }

  func save() {
    if let data = try? JSONEncoder().encode(self) { Self.preferences.set(data, forKey: Self.key) }
  }

  static func key(for gpu: ExternalGPUDeviceInfo) -> String {
    let service = IOServiceGetMatchingService(kIOMainPortDefault, IORegistryEntryIDMatching(gpu.pciRegistryID))
    if service != IO_OBJECT_NULL {
      defer { IOObjectRelease(service) }
      var path = [CChar](repeating: 0, count: 1024)
      if IORegistryEntryGetPath(service, kIOServicePlane, &path) == KERN_SUCCESS {
        return gpu.pciID + "|" + String(cString: path)
      }
    }
    return "\(gpu.pciID)|\(gpu.pciBus)|\(gpu.pciSlot)"
  }

  /// The saved card among the attached ones: at its own port, else the same model at another port.
  /// Nil when no card was saved, or it is not attached.
  func card(in devices: [ExternalGPUDeviceInfo]) -> ExternalGPUDeviceInfo? {
    guard let gpu else { return nil }
    let supported = EngineGPUChoice.supported(devices)
    return supported.first { Self.key(for: $0) == gpu } ?? supported.first(where: isFor)
  }

  /// The saved output and mode are of this card's monitor. Without a saved card they are for any.
  func isFor(_ card: ExternalGPUDeviceInfo) -> Bool {
    gpu.map { $0.hasPrefix(card.pciID + "|") } ?? true
  }

  /// A saved card that is not attached leaves its place to one that is.
  func apply(to environment: inout [String: String], devices: [ExternalGPUDeviceInfo]) {
    let supported = EngineGPUChoice.supported(devices)
    let used: ExternalGPUDeviceInfo?
    if let id = environment["READY_LINUX_GPU_PCI_ID"] {
      used = supported.first { String($0.pciRegistryID) == id }
    } else if let vendor = DisplayLibraryProbe.vendorID(environment["READY_LINUX_GPU_VENDOR"]) {
      used = supported.first { $0.vendorID == vendor }
    } else {
      used = card(in: supported) ?? supported.randomElement()
      if let used { environment["READY_LINUX_GPU_PCI_ID"] = String(used.pciRegistryID) }
      else if gpu != nil { environment["READY_LINUX_GPU_PCI_ID"] = "0" }
    }
    if used.map(isFor) ?? true {
      if environment["READY_DISPLAY_MODE"] == nil, let mode {
        environment["READY_DISPLAY_MODE"] = mode
        environment["READY_DISPLAY_SAVED_MODE"] = "1"
      }
      if environment["READY_DISPLAY_CONNECTOR"] == nil, let connector { environment["READY_DISPLAY_CONNECTOR"] = connector }
    }
    if environment["READY_DISPLAY_LIBRARY_SCALE"] == nil {
      let interface = InterfaceScaleSettings.load()
      environment["READY_DISPLAY_LIBRARY_SCALE"] = String(interface.scale(on: interface.monitor).effective)
    }
  }
}

@MainActor
final class DisplayOutputSettingsView: NSView, ReadyDialogContentSizing {
  nonisolated var maximumViewportHeight: CGFloat { 620 }

  private let monitor = MetalCard()
  private let monitorTitle = NSTextField(labelWithString: loc("Schermo esterno"))
  private let routing = DisplayRoutingSettingsView()

  private weak var driver: OpenPCISetupCoordinator?
  private let driverTitle = NSTextField(labelWithString: "OpenPCI")
  private let driverStatus = NSTextField(wrappingLabelWithString: "")
  private let verifyDriver = ReadyActionView(title: loc("Verifica stato"))
  private let installDriver = ReadyActionView(title: loc("Installa"))
  private let removeDriver = ReadyActionView(title: loc("Rimuovi"))
  private var confirmUntil: TimeInterval = 0

  func bindOpenPCI(_ manager: OpenPCISetupCoordinator) {
    guard driver == nil else { return }
    driver = manager
    driverTitle.font = .systemFont(ofSize: 14, weight: .semibold)
    driverTitle.textColor = .white
    driverStatus.font = .systemFont(ofSize: 12)
    driverStatus.textColor = ReadyControlStyle.note
    driverStatus.isSelectable = false
    for view in [driverTitle, driverStatus, verifyDriver, installDriver, removeDriver] {
      monitor.addSubview(view)
    }
    verifyDriver.identifier = .init("display.openpci.verify")
    installDriver.identifier = .init("display.openpci.install")
    removeDriver.identifier = .init("display.openpci.remove")
    verifyDriver.onActivate = { [weak self] in
      self?.confirmUntil = 0
      self?.driver?.refreshStatus()
    }
    installDriver.onActivate = { [weak self] in
      self?.confirmUntil = 0
      self?.driver?.install()
    }
    removeDriver.onActivate = { [weak self] in self?.confirmRemoval() }
    updateOpenPCI()
    manager.refreshStatus()
  }

  private func confirmRemoval() {
    guard let driver, driver.canUninstall else { return }
    if confirmUntil > ProcessInfo.processInfo.systemUptime {
      confirmUntil = 0
      driver.uninstall()
      return
    }
    confirmUntil = ProcessInfo.processInfo.systemUptime + 8
    updateOpenPCI()
    DispatchQueue.main.asyncAfter(deadline: .now() + 8) { [weak self] in
      guard let self, self.confirmUntil <= ProcessInfo.processInfo.systemUptime else { return }
      self.confirmUntil = 0
      self.updateOpenPCI()
    }
  }

  func updateOpenPCI() {
    guard let driver else { return }
    if !driver.canUninstall { confirmUntil = 0 }
    var text = driver.status.detail.isEmpty ? loc("Caricamento…") : driver.status.detail
    if confirmUntil > ProcessInfo.processInfo.systemUptime {
      text += " · " + loc("Premi di nuovo Rimuovi entro 8 secondi per confermare.")
    } else if !driver.changesAllowed() {
      text += " · " + loc("Apri Ready sul Mac senza sessioni GPU attive prima di modificare OpenPCI.")
    }
    driverStatus.stringValue = text
    installDriver.title = driver.installed ? loc("Aggiorna") : loc("Installa")
    verifyDriver.isEnabled = !driver.busy
    installDriver.isEnabled = driver.canInstall
    installDriver.isHidden = driver.installed && !driver.canInstall
    removeDriver.isEnabled = driver.canUninstall
    removeDriver.isHidden = !driver.installed
    needsLayout = true
    NotificationCenter.default.post(name: .readyDialogContentLayoutChanged, object: self)
  }

  private func arrangeDriver(width: CGFloat, top: CGFloat) -> CGFloat {
    guard driver != nil else { return 0 }
    let inner = max(1, width - 32)
    driverTitle.frame = NSRect(x: 16, y: top, width: inner, height: 20)
    driverStatus.frame = NSRect(x: 16, y: top + 23, width: inner,
                                height: max(18, driverStatus.wrappedHeight(inner) + 2))
    var x: CGFloat = 16, y = driverStatus.frame.maxY + 9
    for button in [verifyDriver, installDriver, removeDriver] where !button.isHidden {
      let buttonWidth = min(inner, max(100, button.intrinsicContentSize.width + 10))
      if x > 16 && x + buttonWidth > width - 16 {
        x = 16
        y += 40
      }
      button.frame = NSRect(x: x, y: y, width: buttonWidth, height: 32)
      x += buttonWidth + 8
    }
    return y + 48 - top
  }

  private let gpu = SettingsDropdown()
  private let connector = SettingsDropdown()
  private let mode = SettingsDropdown()
  private let size = InterfaceScaleCard()
  private let formerScale: Double
  private var selectors: [SettingsDropdown] { [gpu, connector, mode] }
  private let labels: [NSTextField]
  private let apply = ReadyActionView(title:loc("Applica"))
  var onApply: ((DisplayOutputConfiguration) -> Void)?
  var onChooseScale: ((Double?) -> Void)? { didSet { size.onChoose = onChooseScale } }
  /// The monitor that shows Ready, or nil on the Mac, and the window's size.
  var screen: () -> (monitor: InterfaceMonitor?, window: CGSize)? = { nil } {
    didSet { size.screen = screen; size.refresh() }
  }
  /// What the card in use reports. Its outputs and modes are nobody else's.
  private var reported: DisplayOutputInventory?
  private let running: String?
  private var inventory: DisplayOutputInventory? {
    let id = gpu.selectedValue as? String ?? ""
    return running == nil || id.isEmpty || id == running ? reported : nil
  }

  /// `running`: the PCI registry number of the card that has the library now.
  init(devices:[ExternalGPUDeviceInfo], inventory:DisplayOutputInventory?, running card: UInt64? = nil,
    configuration:DisplayOutputConfiguration = .load()) {
    reported = inventory
    running = devices.first { $0.pciRegistryID == card }.map(DisplayOutputConfiguration.key)
    formerScale = configuration.scale
    labels = [loc("GPU esterna"), loc("Uscita video"), loc("Risoluzione e frequenza")].map {
      let label = NSTextField(labelWithString: $0)
      label.font = .systemFont(ofSize: 14, weight: .semibold)
      label.textColor = .white
      return label
    }
    super.init(frame: NSRect(x: 0, y: 0, width: 720, height: 347))
    appearance = NSAppearance(named: .darkAqua)
    addOption(loc("Automatica"), id: "", to: gpu)
    for device in devices where device.vendorID == 0x1002 || device.vendorID == 0x10de {
      let description = ExternalGPUDescription(device)
      addOption("\(description.name) · \(device.pciSlot) · PCI \(device.pciBus)", id: DisplayOutputConfiguration.key(for: device), to: gpu)
    }
    let attached = configuration.card(in: devices).map(DisplayOutputConfiguration.key)
    if let selected = configuration.gpu, attached == nil {
      addOption(loc("Scheda selezionata · non collegata"), id: selected, to: gpu)
    }
    // While the saved card is away, what the user changes here is for the card that replaces it.
    let replaced = configuration.gpu != nil && attached == nil && running != nil
    select(attached ?? (replaced ? running : configuration.gpu), in: gpu)
    populateMonitor(saved: replaced ? DisplayOutputConfiguration() : configuration)
    monitorTitle.font = .systemFont(ofSize: 15, weight: .bold)
    monitorTitle.textColor = .white
    monitor.addSubview(monitorTitle)
    for view in labels { monitor.addSubview(view) }
    for (menu, label) in zip(selectors, labels) {
      menu.setAccessibilityLabel(label.stringValue)
      monitor.addSubview(menu)
    }
    monitor.addSubview(apply)
    addSubview(size)
    addSubview(monitor)
    addSubview(routing)
    routing.showColorStatus(inventory)
    routing.onHeightChange = { [weak self] in self?.needsLayout = true }
    apply.onActivate = { [weak self] in
      guard let self else { return }
      self.onApply?(self.selection())
    }
    gpu.target = self
    gpu.action = #selector(gpuChanged)
    connector.target = self
    connector.action = #selector(connectorChanged)
  }

  required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }
  override var isFlipped: Bool { true }

  func updateInventory(_ inventory: DisplayOutputInventory) {
    reported = inventory
    routing.showColorStatus(inventory)
    let current = selection()
    populateMonitor(saved: current)
    size.refresh()
  }

  private func populateMonitor(saved: DisplayOutputConfiguration) {
    connector.removeAllItems()
    mode.removeAllItems()
    addOption(loc("Automatica"), id: "", to: connector)
    addOption(loc("Automatica"), id: "", to: mode)
    if let inventory {
      for name in inventory.connectors ?? [inventory.connector] {
        addOption(name, id: name, to: connector)
      }
      for value in inventory.modes { addOption(value, id: value, to: mode) }
    }
    select(saved.connector, in: connector)
    select(saved.mode, in: mode)
    connector.isEnabled = connector.items.count > 1
    updateModeAvailability()
  }

  private func addOption(_ title: String, id: String, to selector: SettingsDropdown) {
    selector.addOption(title,value:id)
  }

  private func select(_ id: String?, in selector: SettingsDropdown) {
    selector.selectValue(id ?? "")
  }

  func selection() -> DisplayOutputConfiguration {
    func value(_ selector: SettingsDropdown) -> String? {
      guard let id = selector.selectedValue as? String, !id.isEmpty else { return nil }
      return id
    }
    return DisplayOutputConfiguration(gpu: value(gpu), connector: value(connector), mode: value(mode),
      scale: formerScale)
  }

  @objc private func gpuChanged() {
    if running == nil { reported = nil }
    populateMonitor(saved: DisplayOutputConfiguration())
  }

  @objc private func connectorChanged() {
    mode.selectItem(at: 0)
    updateModeAvailability()
  }

  private func updateModeAvailability() {
    let output = connector.selectedValue as? String ?? ""
    mode.isEnabled = mode.items.count > 1 && (output.isEmpty || output == inventory?.connector)
  }

  override func layout() {
    super.layout()
    let width = bounds.width
    let stacked = width < 400
    let monitorHeight: CGFloat = stacked ? 270 : 237
    size.frame = CGRect(x: 0, y: 0, width: width, height: size.preferredHeight(for: width))
    let driverHeight = arrangeDriver(width: width, top: monitorHeight)
    monitor.frame = CGRect(x: 0, y: size.frame.maxY + 12, width: width, height: monitorHeight + driverHeight)
    monitorTitle.frame = CGRect(x: 16, y: 12, width: max(0, width - 32), height: 22)
    for (index, label) in labels.enumerated() {
      let y = CGFloat(index) * (stacked ? 55 : 45) + 46
      label.lineBreakMode = .byTruncatingTail
      if stacked {
        let w = max(0, width - 24)
        label.frame = CGRect(x: 12, y: y, width: w, height: 18)
        selectors[index].frame = CGRect(x: 12, y: y + 20, width: w, height: 27)
      } else {
        label.frame = CGRect(x: 12, y: y, width: min(245, width * 0.4), height: 24)
        selectors[index].frame = CGRect(x: label.frame.maxX + 12, y: y,
          width: max(0, width - label.frame.maxX - 24), height: 27)
      }
    }
    apply.frame = CGRect(x: max(12, width - 122), y: monitorHeight - 50, width: 108, height: 32)
    routing.frame = CGRect(x: 0, y: monitor.frame.maxY + 12, width: width,
                           height: routing.preferredHeight(for: width))
    let height = routing.frame.maxY
    if abs(frame.height - height) > 1 {
      super.setFrameSize(NSSize(width: width, height: height))
      NotificationCenter.default.post(name: .readyDialogContentLayoutChanged, object: self)
    }
  }
}

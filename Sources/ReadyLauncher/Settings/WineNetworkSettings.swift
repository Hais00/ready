// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import Darwin
import LauncherCore
import Network
import ReadyHostedView
import SystemConfiguration

/// Each launcher owns one path. All Wine processes it starts use this page
/// for the lifetime of the launcher, including changes made mid-session.
final class WineNetworkPolicyFile: @unchecked Sendable {
  static let shared = WineNetworkPolicyFile()
  static let environmentKey = "READY_WINE_NETWORK_POLICY"
  let url: URL?
  private let page: OpaquePointer?

  private init() {
    // A sandbox literal must match the physical path. Foundation can keep
    // /var/folders even after resolvingSymlinksInPath() on macOS.
    guard let root = realpath(FileManager.default.temporaryDirectory.path, nil) else {
      url = nil
      page = nil
      return
    }
    defer { free(root) }
    let directory = URL(fileURLWithPath: String(cString: root), isDirectory: true)
      .appendingPathComponent("ready-net-" + UUID().uuidString, isDirectory: true)
    guard mkdir(directory.path, 0o700) == 0 else {
      url = nil
      page = nil
      return
    }
    let file = directory.appendingPathComponent("policy")
    page = ReadyWineNetworkCreate(file.path)
    url = page == nil ? nil : file
    if page == nil { try? FileManager.default.removeItem(at: directory) }
  }

  func apply(to environment: inout [String: String]) {
    environment[Self.environmentKey] = url?.path
  }

  @MainActor func select(_ index: UInt32) {
    if let page { ReadyWineNetworkSetInterface(page, index) }
  }

  func removeFileAtExit() {
    if let url { try? FileManager.default.removeItem(at: url.deletingLastPathComponent()) }
  }

  deinit {
    if let page { ReadyWineNetworkClose(page) }
    removeFileAtExit()
  }
}

struct WineNetworkInterface: Equatable {
  let name: String
  let label: String
  let index: UInt32

  static func list() -> [Self] {
    var labels: [String: String] = [:]
    for service in SCNetworkInterfaceCopyAll() as? [SCNetworkInterface] ?? [] {
      if let bsd = SCNetworkInterfaceGetBSDName(service) as String?,
         let label = SCNetworkInterfaceGetLocalizedDisplayName(service) as String? {
        labels[bsd] = label
      }
    }
    var list: UnsafeMutablePointer<ifaddrs>?
    guard getifaddrs(&list) == 0, let list else { return [] }
    defer { freeifaddrs(list) }
    var active: [String: UInt32] = [:]
    var next: UnsafeMutablePointer<ifaddrs>? = list
    while let entry = next {
      next = entry.pointee.ifa_next
      let info = entry.pointee
      guard let family = info.ifa_addr?.pointee.sa_family,
            Int32(family) == AF_INET || Int32(family) == AF_INET6,
            info.ifa_flags & UInt32(IFF_LOOPBACK) == 0,
            info.ifa_flags & UInt32(IFF_UP | IFF_RUNNING) == UInt32(IFF_UP | IFF_RUNNING)
      else { continue }
      let name = String(cString: info.ifa_name)
      let index = if_nametoindex(info.ifa_name)
      if index != 0 { active[name] = index }
    }
    return active.keys.sorted().compactMap { name in
      active[name].map { Self(name: name, label: labels[name] ?? name, index: $0) }
    }
  }

  var title: String { name == label ? name : "\(label) · \(name)" }
}

@MainActor final class WineNetworkSettings {
  static let shared = WineNetworkSettings()
  private static let key = "ready.wine.networkInterface"
  static let changed = Notification.Name("app.ready.wine.network.changed")
  private let file = WineNetworkPolicyFile.shared
  private let monitor = NWPathMonitor()
  private(set) var preferred = UserDefaults.standard.string(forKey: key)
  private(set) var interfaces: [WineNetworkInterface] = []
  private var started = false
  var isAvailable: Bool { file.url != nil }

  func start() {
    guard !started else { return }
    started = true
    // Linux with Apple graphics runs inside this executable. The other
    // hosts also receive the path explicitly in their launch environment.
    if let url = file.url { setenv(WineNetworkPolicyFile.environmentKey, url.path, 1) }
    else { unsetenv(WineNetworkPolicyFile.environmentKey) }
    refresh()
    monitor.pathUpdateHandler = { [weak self] _ in
      DispatchQueue.main.async { self?.refresh() }
    }
    monitor.start(queue: DispatchQueue(label: "app.ready.wine.network"))
  }

  func select(_ name: String?) {
    guard isAvailable, name == nil || name == preferred || interfaces.contains(where: { $0.name == name }) else { return }
    preferred = name
    UserDefaults.standard.set(name, forKey: Self.key)
    refresh()
  }

  func refresh() {
    interfaces = WineNetworkInterface.list()
    let index = preferred.map { selected in
      interfaces.first(where: { $0.name == selected })?.index ?? UInt32.max
    } ?? 0
    file.select(index)
    NotificationCenter.default.post(name: Self.changed, object: self)
  }
}

/// Its single control changes the Wine route live. The display and other
/// settings continue to use their normal in-game read-only policy.
@MainActor final class WineNetworkSettingsView: NSView, ReadyDialogContentSizing {
  nonisolated var maximumViewportHeight: CGFloat { 140 }
  private let service: WineNetworkSettings
  private let choice = SettingsDropdown()
  private let heading = NSTextField(labelWithString: loc("Interfaccia per Wine"))
  private let status = NSTextField(wrappingLabelWithString: "")
  private var observer: NSObjectProtocol?
  override var isFlipped: Bool { true }

  init(service: WineNetworkSettings) {
    self.service = service
    super.init(frame: NSRect(x: 0, y: 0, width: 680, height: 128))
    heading.font = .systemFont(ofSize: 15, weight: .semibold)
    heading.textColor = .white
    status.font = .systemFont(ofSize: 12)
    status.textColor = ReadyControlStyle.note
    choice.setAccessibilityLabel(heading.stringValue)
    choice.onSelect = { [weak self] _ in
      guard let self, let selection = self.choice.selectedValue as? String else { return }
      self.service.select(selection.isEmpty ? nil : selection)
    }
    [heading, choice, status].forEach(addSubview)
    observer = NotificationCenter.default.addObserver(forName: WineNetworkSettings.changed, object: service, queue: .main) {
      [weak self] _ in MainActor.assumeIsolated { self?.refresh() }
    }
    refresh()
  }
  required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }
  deinit { if let observer { NotificationCenter.default.removeObserver(observer) } }

  private func refresh() {
    let selected = service.preferred
    let interfaces = service.interfaces
    let missing = selected.map { name in !interfaces.contains { $0.name == name } } ?? false
    var names = [""]
    var titles = [loc("Automatica")]
    for interface in interfaces {
      names.append(interface.name)
      titles.append(interface.title)
    }
    if missing, let selected {
      names.append(selected)
      titles.append(loc("%1$@ · non disponibile", selected))
    }
    if choice.items != titles {
      choice.removeAllItems()
      for (title, name) in zip(titles, names) { choice.addOption(title, value: name) }
    }
    choice.selectValue(selected ?? "")
    choice.isEnabled = service.isAvailable
    if !service.isAvailable {
      status.stringValue = loc("La selezione dell’interfaccia non è disponibile in questa sessione di Ready.")
    } else if missing {
      status.stringValue = loc("L’interfaccia scelta è scollegata. Ricollegala o scegli un’altra interfaccia.")
    } else {
      status.stringValue = loc("La scelta si applica subito alle nuove connessioni di Wine. Un gioco già connesso può dover riconnettersi.")
    }
    needsLayout = true
    NotificationCenter.default.post(name: .readyDialogContentLayoutChanged, object: self)
  }

  override func layout() {
    super.layout()
    let width = bounds.width
    let menuWidth = min(320, max(120, width * 0.53))
    heading.frame = CGRect(x: 0, y: 8, width: max(0, width - menuWidth - 12), height: 24)
    choice.frame = CGRect(x: width - menuWidth, y: 4, width: menuWidth, height: 32)
    status.frame = CGRect(x: 0, y: 49, width: width, height: 68)
  }
}

extension AppDelegate {
  @MainActor func showWineNetworkSettings() {
    guard !maintenanceInProgress, canNavigateInterfaceWhilePlaying else { return }
    beginSettingsSection(.network)
    let service = WineNetworkSettings.shared
    service.start()
    service.refresh()
    presentDialog(title: loc("Rete"), message: "",
      content: WineNetworkSettingsView(service: service), actions: []) { _ in }
  }
}

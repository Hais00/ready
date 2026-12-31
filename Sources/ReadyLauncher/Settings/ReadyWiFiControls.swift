// SPDX-License-Identifier: GPL-3.0-only
import CoreWLAN
import Foundation
import ReadySystemSensors
import LauncherCore

struct WiFiEntry {
  let name: String
  let security: ReadyWiFiSecurity
  let signal: Int

  var detail: String {
    let strength = signal >= -60 ? loc("Ottimo") : signal >= -75 ? loc("Buono") : loc("Debole")
    switch security {
    case .personal: return strength
    case .open: return loc("Aperta")
    case .unsupported: return loc("Altra rete")
    }
  }
}

/// Association is independent of discovery. The current AP may be hidden
/// or completely absent from scan results.
struct WiFiStatus: Equatable {
  let powered: Bool
  let ssid: Data?
  let name: String?
  let signal: Int

  var linked = false
  var connected: Bool { powered && (linked || ssid != nil || name != nil || signal < 0) }

  var anonymous: WiFiStatus {
    WiFiStatus(powered:powered, ssid:nil, name:nil, signal:signal, linked:connected)
  }
}

@MainActor protocol WiFiReading: AnyObject {
  func observe(_ change: @escaping () -> Void)
  func read(includeNames: Bool, _ completion: @escaping (WiFiStatus?) -> Void)
  func scan(_ completion: @escaping ([CWNetwork]?) -> Void)
}

/// Only read the interface on association/power events. Never trigger a scan
/// from the event delegate, including while a game is running.
private final class MacWiFiReader: NSObject, CWEventDelegate, WiFiReading {
  private let statusQueue = DispatchQueue(label: "app.ready.wifi.status")
  private let scanQueue = DispatchQueue(label: "app.ready.wifi.scan", qos: .userInitiated)
  @MainActor private var changed: (() -> Void)?

  @MainActor func observe(_ change: @escaping () -> Void) {
    guard changed == nil else { return }
    changed = change
    statusQueue.async { [weak self] in
      guard let self else { return }
      let client = CWWiFiClient.shared()
      client.delegate = self
      for event in [CWEventType.ssidDidChange, .powerDidChange, .linkDidChange] {
        try? client.startMonitoringEvent(with: event)
      }
    }
  }

  nonisolated private func update() {
    DispatchQueue.main.async { [weak self] in self?.changed?() }
  }
  nonisolated func ssidDidChangeForWiFiInterface(withName interfaceName: String) { update() }
  nonisolated func powerStateDidChangeForWiFiInterface(withName interfaceName: String) { update() }
  nonisolated func linkDidChangeForWiFiInterface(withName interfaceName: String) { update() }

  @MainActor func read(includeNames: Bool, _ completion: @escaping (WiFiStatus?) -> Void) {
    statusQueue.async {
      let status = CWWiFiClient.shared().interface().map { wifi in
        let powered = wifi.powerOn()
        let ssid = powered && includeNames ? wifi.ssidData() : nil
        let name =
          powered && includeNames ? (wifi.ssid() ?? ssid.flatMap { String(data: $0, encoding: .utf8) }) : nil
        return WiFiStatus(
          powered: powered, ssid: ssid,
          name: name?.components(separatedBy: .controlCharacters).joined(separator: " "),
          signal: powered ? wifi.rssiValue() : 0, linked: powered && wifi.transmitRate() > 0)
      }
      DispatchQueue.main.async { completion(status) }
    }
  }

  @MainActor func scan(_ completion: @escaping ([CWNetwork]?) -> Void) {
    scanQueue.async {
      let result = try? Self.nearbyNetworks()
      DispatchQueue.main.async { completion(result) }
    }
  }

  private struct Key: Hashable {
    let ssid: Data
    let security: ReadyWiFiSecurity
  }

  nonisolated private static func nearbyNetworks() throws -> [CWNetwork] {
    guard let wifi = CWWiFiClient.shared().interface(), wifi.powerOn() else {
      throw ReadyControlError.unavailable
    }
    var strongest = [Key: CWNetwork]()
    for network in try wifi.scanForNetworks(withSSID: nil) {
      guard let data = network.ssidData, !data.isEmpty, network.ssid != nil else { continue }
      let key = Key(ssid: data, security: ReadyWiFiSecurity(network))
      if let other = strongest[key], other.rssiValue >= network.rssiValue { continue }
      strongest[key] = network
    }
    return strongest.values.sorted { $0.rssiValue > $1.rssiValue }
  }
}

/// One instance for the library session. Passwords and editor focus remain
/// exclusively in the short-lived popover.
@MainActor final class ReadyWiFiControls {
  private let permissions: ReadyPermissionBackend
  typealias Send =
    @MainActor (ReadyControlRequest, @escaping (ReadyControlClient.Response) -> Void) -> Void
  private let send: Send
  private let reader: WiFiReading
  private let now: () -> TimeInterval
  private var lastScan: TimeInterval?
  private var scanID: UUID?
  private var statusID: UUID?
  private var candidates = [CWNetwork]()
  private var index: Int?
  private var waiting: Timer?
  private var panelOpen = false
  private(set) var asking = false
  var canReadNames: Bool { panelOpen && permissions.state(.wifiLocation) == .authorized }
  var locationHint: String {
    if permissions.locationServicesOff { return loc("Attiva Localizzazione sul Mac, poi consenti l’accesso a Ready.") }
    return canRequest ? loc("Consenti a Ready di vedere i nomi delle reti vicine e della rete attiva.")
      : loc("Per vedere le reti, abilita la localizzazione per Ready in Privacy e sicurezza di macOS.")
  }
  var changed: (() -> Void)?
  private(set) var busy = false
  private(set) var message = ""
  private(set) var status: WiFiStatus?
  private(set) var showingOthers = false
  private(set) var networks: [WiFiEntry] = []
  var scanning: Bool { scanID != nil }
  var selected: WiFiEntry? { index.flatMap { networks.indices.contains($0) ? networks[$0] : nil } }
  var canRequest: Bool { permissions.state(.wifiLocation) == .unknown }

  init(
    permissions: ReadyPermissionBackend, reader: WiFiReading? = nil,
    now: @escaping () -> TimeInterval = { ProcessInfo.processInfo.systemUptime },
    send: Send? = nil
  ) {
    self.permissions = permissions
    self.reader = reader ?? MacWiFiReader()
    self.send = send ?? ReadyControlClient.send
    self.now = now
  }

  func stop() {
    panelOpen = false
    asking = false
    changed = nil
    waiting?.invalidate()
    waiting = nil
    index = nil
    showingOthers = false
  }

  private func display(_ message: String, busy: Bool = false) {
    self.busy = busy
    self.message = message
    changed?()
  }

  private func discardResults() {
    lastScan = nil
    scanID = nil
    candidates = []
    networks = []
    showingOthers = false
    index = nil
  }

  private func authorized() -> Bool {
    guard canReadNames else {
      status = status?.anonymous
      discardResults()
      changed?()
      return false
    }
    return true
  }

  /// Startup and link events need only power, association and signal.
  /// Neither these reads nor opening the panel starts a scan or prompts.
  func prepare() {
    reader.observe { [weak self] in self?.readStatus() }
    readStatus()
  }

  private func readStatus() {
    let names = canReadNames
    if !names {
      status = status?.anonymous
      discardResults()
    }
    let id = UUID()
    statusID = id
    reader.read(includeNames:names) { [weak self] reading in
      guard let self, self.statusID == id else { return }
      self.statusID = nil
      guard let reading else {
        self.status = nil
        self.discardResults()
        if !self.busy { self.display(loc("Stato del Wi-Fi non disponibile.")) }
        return
      }
      // A late callback must not restore a name after consent was revoked.
      let allowed = names && self.canReadNames
      let value = allowed ? reading : reading.anonymous
      if !allowed || !value.powered || self.status?.ssid != value.ssid { self.discardResults() }
      self.status = value
      if !self.busy && !self.showingOthers && !self.asking {
        self.message = value.powered ? "" : loc("Wi-Fi disattivato")
      }
      self.changed?()
    }
  }

  func start() {
    panelOpen = true
    index = nil
    showingOthers = false
    if !busy { message = status == nil ? loc("Verifica dello stato Wi-Fi…") : "" }
    prepare()
    changed?()
  }

  func showOtherNetworks() {
    guard authorized(), status?.powered == true, !busy, index == nil else { return }
    showingOthers = true
    if scanning {
      display(loc("Ricerca delle reti vicine…"))
      return
    }
    if let lastScan, now() - lastScan < 60 {
      display(networks.isEmpty ? loc("Nessun’altra rete visibile.") : "")
      return
    }
    let id = UUID()
    scanID = id
    display(loc("Ricerca delle reti vicine…"))
    reader.scan { [weak self] results in
      guard let self, self.scanID == id, self.authorized() else { return }
      self.scanID = nil
      guard let results else {
        self.display(loc("Ricerca non riuscita. Riprova tra poco."))
        return
      }
      self.lastScan = self.now()
      self.candidates = results.filter { network in
        if let ssid = self.status?.ssid { return network.ssidData != ssid }
        return network.ssid != self.status?.name
      }
      self.networks = self.candidates.map {
        WiFiEntry(
          name: ($0.ssid ?? "").components(separatedBy: .controlCharacters).joined(separator: " "),
          security: ReadyWiFiSecurity($0), signal: $0.rssiValue)
      }
      self.display(self.networks.isEmpty ? loc("Nessun’altra rete visibile.") : "")
    }
  }

  func authorize() {
    guard panelOpen, !busy, !asking, !canReadNames else { return }
    guard canRequest else { permissions.openSettings(.wifiLocation); return }
    guard ReadySystemPermissions.selfResponsible() != false else {
      display(loc("Apri Ready dal Finder per concedere il permesso."))
      return
    }
    asking = true
    display(loc("In attesa dell’autorizzazione di macOS…"))
    permissions.request(.wifiLocation) { [weak self] state in
      guard let self, self.panelOpen else { return }
      guard state != .unavailable else {
        self.asking = false
        self.display(loc("Autorizzazione non disponibile."))
        return
      }
      let deadline = Date().addingTimeInterval(45)
      self.waiting?.invalidate()
      self.waiting = Timer.scheduledTimer(withTimeInterval: 0.5, repeats: true) {
        [weak self] timer in
        MainActor.assumeIsolated {
          guard let self else {
            timer.invalidate()
            return
          }
          if !self.canRequest || Date() > deadline {
            timer.invalidate()
            self.asking = false
            self.start()
          }
        }
      }
    }
  }

  func back() {
    if index == nil { showingOthers = false }
    index = nil
    message = ""
  }

  func select(_ i: Int) {
    guard authorized(), showingOthers, !busy, !scanning, networks.indices.contains(i) else {
      return
    }
    index = i
    switch networks[i].security {
    case .unsupported: display(loc("Metodo di accesso non supportato da Ready."))
    case .open: display(loc("Rete aperta. La connessione non richiede una password."))
    case .personal: display(loc("Ready non conserva la password."))
    }
  }

  func togglePower() {
    guard !busy, !asking, let powered = status?.powered else { return }
    discardResults()
    display(powered ? loc("Disattivazione…") : loc("Attivazione…"), busy: true)
    perform(.command(.wifiPower(!powered)))
  }

  func join(_ password: String) {
    guard !busy, authorized(), let selected, let index, candidates.indices.contains(index) else {
      return
    }
    let secret = selected.security == .personal ? password : nil
    guard selected.security.accepts(secret) else {
      display(loc("Inserisci una password valida."))
      return
    }
    display(loc("Connessione in corso…"), busy: true)
    perform(.join(candidates[index], secret))
  }

  private func perform(_ request: ReadyControlRequest) {
    send(request) { [weak self] result in
      guard let self else { return }
      switch result {
      case .success:
        self.busy = false
        self.discardResults()
        self.readStatus()
      case .failure(let error): self.display(error.explanation)
      }
    }
  }
}

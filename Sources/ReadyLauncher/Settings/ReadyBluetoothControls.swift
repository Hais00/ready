// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import LauncherCore

enum BluetoothState: Equatable {
  case on, off
  /// The Mac has no usable Bluetooth hardware.
  case unsupported
  /// The system service restarts.
  case resetting
}

/// What a device asks while it pairs.
enum BluetoothQuestion: Equatable {
  /// The same six digits are on the device: yes or no.
  case compare(String)
  /// To type on the device, usually a keyboard.
  case show(String)
  /// The device has a code of its own, such as 0000.
  case enter
}

enum BluetoothAnswer: Equatable {
  case confirm
  case code(String)
}

enum BluetoothFailure: Equatable {
  case unreachable, refused, other
}

enum BluetoothEvent: Equatable {
  case state(BluetoothState)
  /// Every paired device, connected or not.
  case devices([BluetoothDevice])
  case found(BluetoothDevice)
  case searchEnded(failed: Bool)
  /// The end of a request to connect.
  case connected(String, BluetoothFailure?)
  case question(String, BluetoothQuestion)
  case paired(String, BluetoothFailure?)
}

/// macOS's Bluetooth. Nothing here blocks: every answer is an event on the main
/// thread. The real one is MacBluetooth; the tests have their own.
@MainActor protocol BluetoothSystem: AnyObject {
  var onEvent: ((BluetoothEvent) -> Void)? { get set }
  var canSwitchPower: Bool { get }
  var canForget: Bool { get }
  /// Follows the adapter and the paired devices from now on. Only with the consent.
  func observe()
  /// Reads the paired devices and their batteries again.
  func refresh()
  func setPower(_ on: Bool)
  func search(_ on: Bool)
  func connect(_ id: String)
  func disconnect(_ id: String)
  func pair(_ id: String)
  func answer(_ answer: BluetoothAnswer, to id: String)
  /// Also undoes a pairing that ended before the person answered.
  func cancelPairing(_ id: String)
  func forget(_ id: String)
}

/// The Bluetooth of the popover. One instance for the library session, so that
/// a pairing goes on, and can still ask, when the popover closes and opens.
@MainActor final class ReadyBluetoothControls {
  enum Confirmation: Equatable { case powerOff, disconnect(String), forget(String) }
  enum Page: Equatable {
    case list, device(String), confirm(Confirmation)
    case question(String, BluetoothQuestion)
  }
  enum Work: Equatable { case connecting, disconnecting, pairing, forgetting }
  /// What the popover can show at all.
  enum Access: Equatable { case allowed, asking, unknown, denied, unavailable }

  typealias Schedule = @MainActor (TimeInterval, @escaping @MainActor () -> Void) -> Void

  private let permissions: ReadyPermissionBackend
  private let system: BluetoothSystem
  private let after: Schedule
  private let now: () -> TimeInterval
  private let properLaunch: @MainActor () -> Bool

  /// The popover redraws.
  var changed: (() -> Void)?
  /// The icon of the header, also while the popover is closed.
  var headerChanged: ((Bool) -> Void)?
  var controllers: () -> [ControllerDevice] = { [] }
  var controllerInUse: () -> ControllerDevice? = { nil }
  var gameRuns: () -> Bool = { false }

  private(set) var state: BluetoothState?
  private(set) var page = Page.list
  private(set) var paired = [BluetoothDevice]()
  private(set) var nearby = [BluetoothDevice]()
  private(set) var searching = false
  private(set) var searchFailed = false
  /// A round has ended since the popover opened.
  private(set) var searched = false
  /// The adapter is being switched.
  private(set) var switching = false
  /// Of the whole popover. Those of one device are in its row.
  private(set) var message = ""
  private var works = [String: Work]()
  private var notes = [String: String]()
  private var known = [BluetoothDevice]()
  private var found = [BluetoothDevice]()
  private var open = false
  private var observing = false
  private var asked = false, asking = false
  /// The pairing ended well before the person compared the codes.
  private var endedEarly = false
  private var listed = false, batteriesDue = false
  private var searchUntil: TimeInterval?
  private var tickets = [String: UUID]()

  static let searchTime: TimeInterval = 120, searchPause: TimeInterval = 4
  private static let most = 60

  init(
    permissions: ReadyPermissionBackend, system: BluetoothSystem? = nil,
    now: @escaping () -> TimeInterval = { ProcessInfo.processInfo.systemUptime },
    properLaunch: @escaping @MainActor () -> Bool = { ReadySystemPermissions.selfResponsible() != false },
    after: @escaping Schedule = { delay, work in
      DispatchQueue.main.asyncAfter(deadline: .now() + delay) { MainActor.assumeIsolated(work) }
    }
  ) {
    self.permissions = permissions
    self.system = system ?? MacBluetooth()
    self.now = now
    self.properLaunch = properLaunch
    self.after = after
    self.system.onEvent = { [weak self] in self?.receive($0) }
  }

  var access: Access {
    switch permissions.state(.bluetooth) {
    case .authorized: return .allowed
    case .denied, .restricted: return .denied
    case .unknown, .waiting: return asking ? .asking : .unknown
    case .unavailable: return .unavailable
    }
  }
  var canSwitchPower: Bool { system.canSwitchPower && (state == .on || state == .off) }
  var canForget: Bool { system.canForget }
  func work(_ id: String) -> Work? { works[id] }
  func note(_ id: String) -> String? { notes[id] }
  func device(_ id: String) -> BluetoothDevice? { paired.first { $0.id == id } ?? nearby.first { $0.id == id } }
  private var pairing: String? { works.first { $0.value == .pairing }?.key }

  // MARK: Life

  /// At the start of Ready. Without the consent it does nothing: only the
  /// popover asks for it.
  func prepare() {
    guard access == .allowed, !observing else { return }
    observing = true
    system.observe()
  }

  func start() {
    open = true
    message = ""
    notes.removeAll()
    page = question ?? .list
    switch access {
    case .allowed: begin()
    case .unknown where !asked: allow()
    default: break
    }
    changed?()
  }

  private func begin() {
    prepare()
    if state != nil { system.refresh() }
    found.removeAll()
    searched = false
    searchFailed = false
    arrange()
    // During a game a search takes radio time from its controllers: there it
    // waits for the button.
    searchUntil = gameRuns() ? nil : now() + Self.searchTime
    updateSearch()
  }

  func stop() {
    open = false
    changed = nil
    asking = false
    page = question ?? .list
    searchUntil = nil
    updateSearch()
  }

  /// A game starts, or has the screen again.
  func stopSearching() {
    guard searchUntil != nil || searching else { return }
    searchUntil = nil
    updateSearch()
    changed?()
  }

  /// Asks macOS. The answer comes through the state of the permission.
  func allow() {
    guard access == .unknown else { return }
    asked = true
    guard properLaunch() else {
      message = loc("Apri Ready dal Finder per concedere il permesso.")
      changed?()
      return
    }
    asking = true
    message = ""
    permissions.request(.bluetooth) { [weak self] _ in self?.consentChanged() }
    limit("consent", 60) { $0.asking = false }
    watchConsent()
    changed?()
  }

  private func watchConsent() {
    after(0.5) { [weak self] in
      guard let self, self.asking else { return }
      self.consentChanged()
      if self.asking { self.watchConsent() }
    }
  }

  private func consentChanged() {
    let value = permissions.state(.bluetooth)
    guard value != .unknown, value != .waiting else { return }
    asking = false
    if value == .authorized { if open { begin() } else { prepare() } }
    changed?()
  }

  func openSettings() { permissions.openSettings(.bluetooth) }

  // MARK: Events

  private func receive(_ event: BluetoothEvent) {
    switch event {
    case .state(let value): stateChanged(value)
    case .devices(let devices): devicesChanged(devices)
    case .found(let device):
      guard searching, !device.id.isEmpty else { return }
      if let index = found.firstIndex(where: { $0.id == device.id }) {
        // An advertisement without the name does not take it away.
        guard !device.name.isEmpty, found[index] != device else { return }
        found[index] = device
      } else if found.count < Self.most, !device.name.isEmpty { found.append(device) } else { return }
      arrange()
    case .searchEnded(let failed):
      guard searching else { return }
      searching = false
      searchFailed = failed
      searched = true
      if failed { searchUntil = nil; break }
      after(Self.searchPause) { [weak self] in
        self?.updateSearch()
        self?.changed?() // the last round: the button to search again
      }
    case .connected(let id, let failure):
      guard works[id] == .connecting else { return }
      if let failure { finish(id, note: explain(failure, id, pairing: false)) } else { finish(id); system.refresh() }
    case .question(let id, let question):
      guard works[id] == .pairing else { return }
      page = .question(id, question)
      limit(id, 60) { $0.cancelPairing(id, note: loc("Tempo scaduto. Riprova.")) }
    case .paired(let id, let failure):
      pairingEnded(id, failure)
    }
    changed?()
  }

  private func stateChanged(_ value: BluetoothState) {
    let first = state == nil
    let differs = state != value
    state = value
    headerChanged?(value == .off || value == .unsupported)
    if differs, value == .on || value == .off {
      tickets["power"] = nil
      switching = false
      message = ""
    }
    guard value == .on else {
      if value != .resetting { known.removeAll(); listed = false }
      found.removeAll()
      works.removeAll()
      notes.removeAll()
      tickets = tickets.filter { $0.key == "power" || $0.key == "consent" }
      page = .list
      arrange()
      return
    }
    if first || differs { system.refresh() }
    updateSearch()
  }

  private func devicesChanged(_ devices: [BluetoothDevice]) {
    guard state != .off else { return }
    let before = Set(known.filter(\.connected).map(\.id))
    known = devices.map {
      var device = $0
      if device.battery == nil, device.connected,
         let pad = controllers().first(where: { $0.transport == .bluetooth && $0.isBluetooth(address: device.id) }), pad.battery <= 100 {
        device.battery = BluetoothBattery(main: Int(pad.battery))
      }
      return device
    }
    let connected = Set(known.filter(\.connected).map(\.id)), all = Set(known.map(\.id))
    for (id, work) in works {
      switch work {
      case .connecting where connected.contains(id): finish(id)
      case .disconnecting where !connected.contains(id): finish(id)
      case .forgetting where !all.contains(id): finish(id)
      default: break
      }
    }
    found.removeAll { all.contains($0.id) }
    arrange()
    if case .device(let id) = page, device(id) == nil { page = .list }
    if case .confirm(let subject) = page, !stillAsks(subject) { page = .list }
    // The battery of a device that has just connected comes a little later.
    // The first list has them already.
    if open, listed, !batteriesDue, !connected.subtracting(before).isEmpty {
      batteriesDue = true
      after(3) { [weak self] in
        self?.batteriesDue = false
        if self?.open == true { self?.system.refresh() }
      }
    }
    listed = true
  }

  private func arrange() { (paired, nearby) = BluetoothDevice.sorted(paired: known, nearby: found) }

  private func stillAsks(_ subject: Confirmation) -> Bool {
    switch subject {
    case .powerOff: return state == .on
    case .disconnect(let id): return device(id)?.connected == true
    case .forget(let id): return device(id)?.paired == true
    }
  }

  // MARK: Search

  /// Only while the popover shows the list, and never beside a connection.
  private func updateSearch() {
    let due = searchUntil.map { now() < $0 } ?? false
    let wanted = open && due && state == .on && access == .allowed && !switching && works.isEmpty
    if !due { searchUntil = nil }
    guard wanted != searching else { return }
    searching = wanted
    if wanted { searchFailed = false }
    system.search(wanted)
  }

  /// The button once the search is over.
  var canSearch: Bool { open && state == .on && !switching && works.isEmpty && !searchActive }
  func search() {
    guard canSearch else { return }
    searchUntil = now() + Self.searchTime
    updateSearch()
    changed?()
  }
  /// Between two rounds the search is not over.
  var searchActive: Bool { searching || searchUntil != nil && works.isEmpty }

  // MARK: Requests

  func select(_ id: String) {
    guard let device = device(id) else { return }
    if device.paired || works[id] != nil { page = .device(id) }
    else { pair(id) }
    changed?()
  }

  func back() {
    switch page {
    case .question(let id, _): cancelPairing(id)
    case .confirm(.disconnect(let id)), .confirm(.forget(let id)): page = .device(id)
    default: page = .list
    }
    changed?()
  }

  func togglePower() {
    guard canSwitchPower, !switching else { return }
    if state == .on, !leavingWithPower.isEmpty { page = .confirm(.powerOff); changed?(); return }
    switchPower()
  }

  private func switchPower() {
    let on = state != .on
    page = .list
    if let pairing { cancelPairing(pairing) }
    switching = true
    message = on ? loc("Attivazione…") : loc("Disattivazione…")
    // Powering on is a wish to see what is there.
    if on, open, !gameRuns() { searchUntil = now() + Self.searchTime }
    updateSearch()
    system.setPower(on)
    limit("power", 10) {
      $0.switching = false
      $0.message = loc("Il Bluetooth non risponde. Riprova.")
      $0.updateSearch()
    }
    changed?()
  }

  func connect(_ id: String) {
    guard device(id)?.paired == true, works[id] == nil else { return }
    begin(id, .connecting)
    limit(id, 20) { $0.finish(id, note: $0.explain(.unreachable, id, pairing: false)) }
    system.connect(id)
    changed?()
  }

  func disconnect(_ id: String) {
    guard device(id)?.connected == true, works[id] == nil else { return }
    if isInUse(id) { page = .confirm(.disconnect(id)); changed?(); return }
    leave(id)
  }

  private func leave(_ id: String) {
    begin(id, .disconnecting)
    limit(id, 10) { $0.finish(id, note: loc("Non si è disconnesso. Riprova.")) }
    system.disconnect(id)
    changed?()
  }

  /// Always asks: a press too many would mean pairing the device again.
  func forget(_ id: String) {
    guard canForget, device(id)?.paired == true, works[id] == nil else { return }
    page = .confirm(.forget(id))
    changed?()
  }

  func confirm(code: String = "") {
    switch page {
    case .confirm(.powerOff): switchPower()
    case .confirm(.disconnect(let id)): leave(id)
    case .confirm(.forget(let id)):
      begin(id, .forgetting)
      limit(id, 10) { $0.finish(id, note: loc("Non è stato rimosso. Riprova.")) }
      system.forget(id)
    case .question(let id, .compare):
      page = .list
      system.answer(.confirm, to: id)
      if endedEarly { endedEarly = false; pairingEnded(id, nil) } else { limitPairing(id) }
    case .question(let id, .enter):
      guard Self.accepts(code: code) else { return }
      page = .list
      system.answer(.code(code), to: id)
      limitPairing(id)
    default: return
    }
    changed?()
  }

  static let longestCode = 16
  static func accepts(code: String) -> Bool {
    !code.isEmpty && code.utf8.count <= longestCode && code.utf8.allSatisfy { (32..<127).contains($0) }
  }

  // MARK: Pairing

  private func pair(_ id: String) {
    guard pairing == nil else { return }
    endedEarly = false
    begin(id, .pairing)
    limitPairing(id)
    system.pair(id)
  }

  private func limitPairing(_ id: String) {
    limit(id, 45) { $0.cancelPairing(id, note: $0.explain(.unreachable, id, pairing: true)) }
  }

  /// The question of a pairing that still waits for an answer.
  private var question: Page? {
    guard case .question(let id, _) = page, works[id] == .pairing else { return nil }
    return page
  }

  func cancelPairing(_ id: String, note: String? = nil) {
    guard works[id] == .pairing else { return }
    system.cancelPairing(id)
    endedEarly = false
    finish(id, note: note)
    system.refresh()
  }

  private func pairingEnded(_ id: String, _ failure: BluetoothFailure?) {
    guard works[id] == .pairing else { return }
    if let failure { finish(id, note: explain(failure, id, pairing: true)); return }
    // macOS can end the pairing by itself. The codes still have to be compared.
    if case .question(id, .compare) = page { endedEarly = true; return }
    finish(id)
    // Most devices connect while they pair.
    if var device = found.first(where: { $0.id == id }) {
      device.paired = true
      known.append(device)
      found.removeAll { $0.id == id }
      arrange()
    }
    system.refresh()
    after(2) { [weak self] in
      guard let self, self.state == .on, let device = self.device(id), device.paired, !device.connected else { return }
      self.connect(id)
    }
  }

  // MARK: Work

  private func begin(_ id: String, _ work: Work) {
    works[id] = work
    notes[id] = nil
    page = .list
    updateSearch()
  }

  private func finish(_ id: String, note: String? = nil) {
    works[id] = nil
    tickets[id] = nil
    notes[id] = note
    if case .question(id, _) = page { page = .list }
    updateSearch()
  }

  /// RESULT when nothing ended KEY in time.
  private func limit(_ key: String, _ delay: TimeInterval, _ result: @escaping @MainActor (ReadyBluetoothControls) -> Void) {
    let ticket = UUID()
    tickets[key] = ticket
    after(delay) { [weak self] in
      guard let self, self.tickets[key] == ticket else { return }
      self.tickets[key] = nil
      result(self)
      self.changed?()
    }
  }

  private func explain(_ failure: BluetoothFailure, _ id: String, pairing: Bool) -> String {
    switch failure {
    case .refused: return loc("Codice errato o richiesta rifiutata.")
    case .other: return pairing ? loc("Abbinamento non riuscito. Riprova.") : loc("Connessione non riuscita. Riprova.")
    case .unreachable:
      if pairing { return loc("Non risponde. Riattiva l’abbinamento.") }
      return device(id)?.kind == .controller ? loc("Non risponde. Accendi il controller.") : loc("Non risponde. Controlla che sia acceso.")
    }
  }

  // MARK: The controller in hand

  /// True also when it cannot be told apart from another controller.
  func isInUse(_ id: String) -> Bool {
    guard let pad = controllerInUse(), pad.transport == .bluetooth, let device = device(id), device.connected else { return false }
    let pads = paired.filter(\.connected)
    if pads.contains(where: { pad.isBluetooth(address: $0.id) }) { return pad.isBluetooth(address: id) }
    return device.kind == .controller
  }

  /// The devices to name before Bluetooth goes off: everything connected, when
  /// among them is what the person is using Ready with. Empty: no question.
  var leavingWithPower: [BluetoothDevice] {
    let connected = paired.filter(\.connected)
    let matters = connected.contains { $0.kind == .keyboard || $0.kind == .mouse || isInUse($0.id) }
    return matters ? connected : []
  }
}

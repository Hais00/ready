// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore
import Metal
import XCTest

@testable import ReadyLauncher

/// Bluetooth without a Mac around it. Addresses and names are invented.
@MainActor final class BluetoothFake: BluetoothSystem {
  var onEvent: ((BluetoothEvent) -> Void)?
  var canSwitchPower = true, canForget = true
  private(set) var calls = [String]()
  func take() -> [String] { defer { calls.removeAll() }; return calls }
  func observe() { calls.append("observe") }
  func refresh() { calls.append("refresh") }
  func setPower(_ on: Bool) { calls.append("power \(on)") }
  func search(_ on: Bool) { calls.append("search \(on)") }
  func connect(_ id: String) { calls.append("connect \(id.suffix(2))") }
  func disconnect(_ id: String) { calls.append("disconnect \(id.suffix(2))") }
  func pair(_ id: String) { calls.append("pair \(id.suffix(2))") }
  func answer(_ answer: BluetoothAnswer, to id: String) {
    if case .code(let code) = answer { calls.append("code \(code) \(id.suffix(2))") } else { calls.append("confirm \(id.suffix(2))") }
  }
  func cancelPairing(_ id: String) { calls.append("cancel \(id.suffix(2))") }
  func forget(_ id: String) { calls.append("forget \(id.suffix(2))") }
}

@MainActor final class BluetoothConsent: ReadyPermissionBackend {
  var changed: (() -> Void)?
  var status = ReadyPermissionState.authorized
  private(set) var requests = 0, settings = 0
  func state(_ permission: ReadyPermission) -> ReadyPermissionState { permission == .bluetooth ? status : .authorized }
  func request(_ permission: ReadyPermission, completion: @escaping (ReadyPermissionState) -> Void) {
    XCTAssertEqual(permission, .bluetooth)
    requests += 1
    completion(.waiting)
  }
  func openSettings(_ permission: ReadyPermission) {
    XCTAssertEqual(permission, .bluetooth)
    settings += 1
  }
}

/// A Mac whose clock the test moves.
@MainActor final class BluetoothStage {
  let system = BluetoothFake(), consent = BluetoothConsent()
  var clock: TimeInterval = 100
  private var waiting = [(due: TimeInterval, work: @MainActor () -> Void)]()
  var proper = true
  private(set) lazy var controls = ReadyBluetoothControls(
    permissions: consent, system: system, now: { [unowned self] in self.clock }, properLaunch: { [unowned self] in self.proper },
    after: { [unowned self] delay, work in self.waiting.append((self.clock + delay, work)) })
  private(set) lazy var panel = ControlPopover(.bluetooth, permissions: consent, bluetoothControls: controls)

  func pass(_ time: TimeInterval) {
    let end = clock + time
    while let next = waiting.enumerated().filter({ $0.element.due <= end }).min(by: { $0.element.due < $1.element.due }) {
      waiting.remove(at: next.offset)
      clock = max(clock, next.element.due)
      next.element.work()
    }
    clock = end
  }
  func send(_ event: BluetoothEvent) { system.onEvent?(event) }

  static let pad = "0a0b0c0d0e01", phones = "0a0b0c0d0e02", keys = "0a0b0c0d0e03", mouse = "0a0b0c0d0e04", new = "0a0b0c0d0e05"
  static func device(_ id: String, _ name: String, _ kind: BluetoothDevice.Kind, paired: Bool = true, on: Bool = false,
                     battery: Int? = nil) -> BluetoothDevice {
    BluetoothDevice(id: id, name: name, kind: kind, paired: paired, connected: on, battery: battery.map { BluetoothBattery(main: $0) })
  }
  static let paired = [
    device(phones, "Cuffie Salotto", .audio), device(pad, "DualSense", .controller, on: true, battery: 80),
  ]
  static let found = device(new, "Xbox Wireless Controller", .controller, paired: false)

  /// On, with two devices and the panel open.
  @discardableResult func opened(_ devices: [BluetoothDevice] = paired) -> BluetoothStage {
    panel.start()
    send(.state(.on))
    send(.devices(devices))
    _ = system.take()
    return self
  }

  var items: [ControlItem] { panel.frame?.hits.map(\.item) ?? [] }
  func press(_ item: BluetoothItem) { press(.bluetooth(item)) }
  func press(_ item: ControlItem) {
    guard let rect = panel.frame?.hits.first(where: { $0.item == item })?.rect else { XCTFail("not on the panel: \(item)"); return }
    let point = CGPoint(x: rect.midX, y: rect.midY)
    panel.pointer(.down, at: point)
    panel.pointer(.up, at: point)
  }
  /// The hash with which the input service names a pad with this address.
  static func controller(_ id: String, transport: ControllerDevice.Transport = .bluetooth) -> ControllerDevice {
    var hash: UInt64 = 0xcbf29ce484222325
    for index in 0..<6 {
      let start = id.index(id.startIndex, offsetBy: 2 * index)
      hash = (hash ^ UInt64(id[start..<id.index(start, offsetBy: 2)], radix: 16)!) &* 0x100000001b3
    }
    var device = ControllerDevice(id: 7, key: String(format: "054c0ce6-%016llx", hash), name: "DualSense", family: .dualSense)
    device.transport = transport
    device.battery = 55
    return device
  }
}

@MainActor final class BluetoothTests: XCTestCase {
  typealias Stage = BluetoothStage

  // MARK: The real one stays off

  /// The test program has a sentence for the dialog, and must still never ask.
  func testTheRealBluetoothDoesNothingOutsideReady() {
    XCTAssertFalse(MacBluetoothAccess.usable)
    XCTAssertEqual(MacBluetoothAccess.consent, .unavailable)
    let system = MacBluetooth()
    XCTAssertFalse(system.canSwitchPower)
    XCTAssertFalse(system.canForget)
    system.onEvent = { _ in XCTFail("an answer from Bluetooth") }
    system.observe(); system.refresh(); system.search(true); system.setPower(false)
    system.connect(Stage.pad); system.pair(Stage.pad); system.forget(Stage.pad)
    let permissions = ReadySystemPermissions()
    XCTAssertEqual(permissions.state(.bluetooth), .unavailable)
    permissions.request(.bluetooth) { XCTAssertEqual($0, .unavailable) }
    RunLoop.main.run(until: Date().addingTimeInterval(0.05))
  }

  func testTheAppSaysWhyItWantsBluetooth() throws {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    let data = try Data(contentsOf: root.appendingPathComponent("Resources/Info.plist"))
    let plist = try XCTUnwrap(try PropertyListSerialization.propertyList(from: data, format: nil) as? [String: Any])
    let reason = try XCTUnwrap(plist["NSBluetoothAlwaysUsageDescription"] as? String)
    let script = try String(contentsOf: root.appendingPathComponent("Scripts/build_app.sh"), encoding: .utf8)
    XCTAssertTrue(script.contains("<key>NSBluetoothAlwaysUsageDescription</key><string>\(reason)</string>"))
  }

  // MARK: Untrusted text

  func testNamesArePlainShortText() {
    XCTAssertEqual(BluetoothDevice.clean("  Pad\n\tdi\u{0}\u{7} casa  "), "Pad di casa")
    XCTAssertEqual(BluetoothDevice.clean("abc\u{202E}def\u{2066}g"), "abc def g")
    XCTAssertEqual(BluetoothDevice.clean("a" + String(repeating: "\u{0301}", count: 60)).unicodeScalars.count, 3, "a pile of accents would leave the row")
    XCTAssertEqual(BluetoothDevice.clean("👩‍💻 mouse"), "👩‍💻 mouse")
    XCTAssertEqual(BluetoothDevice.clean("\u{200D}\u{200D}"), "")
    let long = BluetoothDevice.clean(String(repeating: "x", count: 5000))
    XCTAssertEqual(long.count, BluetoothDevice.longestName)
    XCTAssertTrue(long.hasSuffix("…"))
    XCTAssertEqual(BluetoothDevice.clean("%1$@ %@ <b>&amp;</b>"), "%1$@ %@ <b>&amp;</b>", "text, never a format or markup")
    XCTAssertEqual(BluetoothDevice.address("AA:bb:CC:dd:EE:0f"), "aabbccddee0f")
    XCTAssertEqual(BluetoothDevice.address("aa-bb-cc-dd-ee-0f"), "aabbccddee0f")
    for wrong in ["", "aabbccddee", "aabbccddee0g", "aabbccddee0f0f", "Pad"] { XCTAssertNil(BluetoothDevice.address(wrong)) }
  }

  func testKindsComeFromTheClassAndThenFromTheName() {
    for (major, minor, name, kind) in [
      (5, 0x02, "?", .controller), (5, 0x01, "?", .controller), (5, 0x10, "?", .keyboard), (5, 0x30, "?", .keyboard),
      (5, 0x20, "?", .mouse), (4, 0x06, "Pro Controller", .audio), (4, 0x12, "?", .controller), (1, 3, "?", .computer),
      (2, 3, "?", .phone), (0, 0, "Xbox Wireless Controller", .controller), (31, 0, "Xbox Wireless Headset", .audio),
      (0, 0, "Wireless Controller", .controller), (0, 0, "MX Keyboard", .keyboard), (0, 0, "Lampada", .other),
    ] as [(UInt32, UInt32, String, BluetoothDevice.Kind)] {
      XCTAssertEqual(BluetoothDevice.Kind(major: major, minor: minor, name: name), kind, "\(major) \(minor) \(name)")
    }
    for kind in [BluetoothDevice.Kind.controller, .audio, .keyboard, .mouse, .phone, .computer, .other] {
      XCTAssertGreaterThan(HeaderGlyph.ink(kind.symbol, size: 16).width, 5, "\(kind) has a picture")
    }
  }

  func testTheListIsConnectedThenPairedThenNearbyByUse() {
    let near = [
      Stage.device("0a0b0c0d0e10", "Telefono", .phone, paired: false), Stage.device("0a0b0c0d0e11", "", .controller, paired: false),
      Stage.device("0a0b0c0d0e12", "Zeta", .audio, paired: false), Stage.device("0a0b0c0d0e13", "Pad 2", .controller, paired: false),
      Stage.device("0a0b0c0d0e14", "Alfa", .audio, paired: false), Stage.device(Stage.phones, "Cuffie Salotto", .audio, paired: false),
    ]
    let list = BluetoothDevice.sorted(paired: Stage.paired + [Stage.device(Stage.keys, "Accanto", .keyboard)], nearby: near)
    XCTAssertEqual(list.paired.map(\.name), ["DualSense", "Accanto", "Cuffie Salotto"])
    XCTAssertEqual(list.nearby.map(\.name), ["Pad 2", "Zeta", "Alfa", "Telefono"], "no unnamed one, none twice, the order of discovery")
  }

  func testTheReportOfMacOSGivesBatteriesAndTypes() throws {
    let json = """
      {"SPBluetoothDataType":[{"controller_properties":{"controller_state":"attrib_on"},
      "device_connected":[{"Buds":{"device_address":"0A:0B:0C:0D:0E:02","device_minorType":"Headphones",
        "device_batteryLevelLeft":"70%","device_batteryLevelRight":"64%","device_batteryLevelCase":"30%"}},
        {"Pad":{"device_address":"0A:0B:0C:0D:0E:01","device_minorType":"Gamepad","device_batteryLevelMain":"140%"}}],
      "device_not_connected":[{"K":{"device_address":"0A:0B:0C:0D:0E:03","device_minorType":"Keyboard"}},{"X":{"device_address":"no"}}]}]}
      """
    let report = BluetoothReport.parse(Data(json.utf8))
    XCTAssertEqual(report.count, 3)
    let buds = try XCTUnwrap(report[Stage.phones])
    XCTAssertEqual(buds.kind, .audio)
    XCTAssertEqual(buds.battery, BluetoothBattery(left: 70, right: 64, box: 30))
    XCTAssertEqual(buds.battery?.level, 64, "the side that ends first")
    XCTAssertEqual(report[Stage.pad], .init(kind: .controller, battery: nil), "140 % is no battery")
    XCTAssertEqual(report[Stage.keys]?.kind, .keyboard)
    for bad in ["", "[]", "{\"SPBluetoothDataType\":3}", "{\"SPBluetoothDataType\":[{\"device_connected\":[[1]]}]}"] {
      XCTAssertTrue(BluetoothReport.parse(Data(bad.utf8)).isEmpty)
    }
  }

  // MARK: Consent

  func testOnlyTheFirstOpeningOfThePanelAsks() {
    let stage = Stage()
    stage.consent.status = .unknown
    stage.controls.prepare()
    XCTAssertEqual(stage.consent.requests, 0, "the start of Ready is silent")
    XCTAssertEqual(stage.system.take(), [])
    stage.panel.start()
    XCTAssertEqual(stage.consent.requests, 1)
    XCTAssertEqual(stage.controls.access, .asking)
    XCTAssertEqual(stage.items, [], "nothing to press while macOS asks")
    XCTAssertEqual(stage.system.take(), [], "and Bluetooth is not touched")
    stage.pass(5)
    stage.consent.status = .authorized
    stage.pass(1)
    XCTAssertEqual(stage.system.take(), ["observe"])
    stage.send(.state(.on))
    XCTAssertEqual(stage.system.take(), ["refresh", "search true"])
    XCTAssertEqual(stage.consent.requests, 1)
  }

  func testAnUnansweredOrRefusedQuestionStaysClear() {
    let stage = Stage()
    stage.consent.status = .unknown
    stage.panel.start()
    stage.pass(61)
    XCTAssertEqual(stage.controls.access, .unknown)
    XCTAssertEqual(stage.items, [.bluetooth(.allow)])
    stage.press(.allow)
    XCTAssertEqual(stage.consent.requests, 2)
    stage.consent.status = .denied
    stage.pass(1)
    XCTAssertEqual(stage.items, [.bluetooth(.settings)])
    var closed = false
    stage.panel.dismiss = { closed = true }
    stage.press(.settings)
    XCTAssertEqual(stage.consent.settings, 1)
    XCTAssertTrue(closed)
    XCTAssertEqual(stage.system.take(), [])

    let second = Stage()
    second.consent.status = .restricted
    second.panel.start()
    XCTAssertEqual(second.items, [.bluetooth(.settings)])
    XCTAssertEqual(second.consent.requests, 0, "a decision is never asked again")

    // Started by a terminal, macOS would ask in its name.
    let other = Stage()
    other.consent.status = .unknown
    other.proper = false
    other.panel.start()
    XCTAssertEqual(other.consent.requests, 0)
    XCTAssertEqual(other.controls.message, loc("Apri Ready dal Finder per concedere il permesso."))
  }

  func testInitialPermissionSetupIncludesBluetooth() {
    XCTAssertTrue(ReadyPermission.allCases.contains(.bluetooth), "it has a row in the page of the permissions")
    XCTAssertEqual(ReadyPermission.startup, ReadyPermission.allCases.filter { $0 != .wifiLocation })
    let consent = BluetoothConsent()
    consent.status = .unknown
    let coordinator = ReadyPermissionCoordinator(backend: consent)
    coordinator.startSequence()
    XCTAssertEqual(consent.requests, 1)
    XCTAssertTrue(coordinator.sequenceActive)
    coordinator.requestOne(.bluetooth)
    XCTAssertEqual(consent.requests, 1)
    consent.status = .authorized
    consent.changed?()
    XCTAssertFalse(coordinator.sequenceActive)
    XCTAssertTrue(coordinator.requirementsMet)
  }

  // MARK: Search

  func testTheSearchBelongsToTheOpenPanel() {
    let stage = Stage()
    stage.panel.start()
    XCTAssertEqual(stage.system.take(), ["observe"])
    stage.send(.state(.on))
    XCTAssertEqual(stage.system.take(), ["refresh", "search true"])
    stage.send(.searchEnded(failed: false))
    XCTAssertTrue(stage.controls.searchActive, "a pause between two rounds is not the end")
    XCTAssertFalse(stage.items.contains(.bluetooth(.search)))
    stage.pass(4)
    XCTAssertEqual(stage.system.take(), ["search true"])
    stage.panel.stop()
    XCTAssertEqual(stage.system.take(), ["search false"])
    stage.send(.found(Stage.found))
    XCTAssertTrue(stage.controls.nearby.isEmpty)
    stage.pass(300)
    XCTAssertEqual(stage.system.take(), [])
  }

  func testTheSearchEndsByItselfAndCanStartAgain() {
    let stage = Stage().opened()
    for _ in 0..<20 where stage.controls.searching { stage.pass(10); stage.send(.searchEnded(failed: false)); stage.pass(4) }
    XCTAssertFalse(stage.controls.searchActive)
    XCTAssertTrue(stage.items.contains(.bluetooth(.search)))
    _ = stage.system.take()
    stage.press(.search)
    XCTAssertEqual(stage.system.take(), ["search true"])
    stage.send(.searchEnded(failed: true))
    XCTAssertTrue(stage.controls.searchFailed)
    XCTAssertTrue(stage.items.contains(.bluetooth(.search)))
    stage.pass(60)
    XCTAssertEqual(stage.system.take(), [], "a failure is not repeated in a loop")
  }

  func testAGameStopsTheSearch() {
    let stage = Stage().opened()
    stage.controls.stopSearching()
    XCTAssertEqual(stage.system.take(), ["search false"])
    stage.pass(60)
    XCTAssertEqual(stage.system.take(), [])
    stage.panel.stop()
    stage.controls.gameRuns = { true }
    let again = ControlPopover(.bluetooth, permissions: stage.consent, bluetoothControls: stage.controls)
    again.start()
    XCTAssertEqual(stage.system.take(), ["refresh"], "over a game only the button searches")
    XCTAssertTrue(again.frame?.hits.contains { $0.item == .bluetooth(.search) } == true)
    again.stop()
  }

  // MARK: Pairing

  func testANearbyControllerPairsAndConnects() {
    let stage = Stage().opened()
    stage.send(.found(Stage.found))
    stage.send(.found(Stage.device("0a0b0c0d0e20", "", .other, paired: false)))
    XCTAssertEqual(stage.controls.nearby.map(\.name), ["Xbox Wireless Controller"])
    stage.press(.device(Stage.new))
    XCTAssertEqual(stage.system.take(), ["search false", "pair 05"], "never both at once")
    XCTAssertEqual(stage.controls.work(Stage.new), .pairing)
    stage.send(.searchEnded(failed: false)) // the late end of the search that stopped
    stage.pass(4)
    XCTAssertEqual(stage.system.take(), [])
    stage.send(.paired(Stage.new, nil))
    XCTAssertEqual(stage.controls.paired.map(\.id), [Stage.pad, Stage.phones, Stage.new])
    XCTAssertEqual(stage.system.take(), ["search true", "refresh"])
    stage.send(.devices(Stage.paired + [Stage.device(Stage.new, "Xbox Wireless Controller", .controller)]))
    stage.pass(2)
    XCTAssertEqual(stage.system.take(), ["search false", "connect 05"], "paired but not connected")
    stage.send(.devices(Stage.paired + [Stage.device(Stage.new, "Xbox Wireless Controller", .controller, on: true)]))
    XCTAssertNil(stage.controls.work(Stage.new))
    XCTAssertEqual(stage.controls.page, .list)
  }

  func testTheCodesAreCompared() {
    let stage = Stage().opened()
    stage.send(.found(Stage.found))
    stage.press(.device(Stage.new))
    stage.send(.question(Stage.new, .compare("012345")))
    XCTAssertEqual(stage.items, [.back, .bluetooth(.cancel), .bluetooth(.confirm)])
    _ = stage.system.take()
    stage.press(.confirm)
    XCTAssertEqual(stage.system.take(), ["confirm 05"])
    XCTAssertEqual(stage.controls.page, .list)
    stage.send(.paired(Stage.new, nil))
    XCTAssertEqual(stage.controls.device(Stage.new)?.paired, true)
  }

  /// macOS 27 ends the pairing without waiting for the answer.
  func testAnEarlyEndDoesNotAnswerForThePerson() {
    for accepts in [true, false] {
      let stage = Stage().opened()
      stage.send(.found(Stage.found))
      stage.press(.device(Stage.new))
      stage.send(.question(Stage.new, .compare("012345")))
      stage.send(.paired(Stage.new, nil))
      XCTAssertEqual(stage.controls.page, .question(Stage.new, .compare("012345")), "the question stays")
      _ = stage.system.take()
      stage.press(accepts ? .confirm : .cancel)
      XCTAssertEqual(stage.system.take().first, accepts ? "confirm 05" : "cancel 05")
      XCTAssertEqual(stage.controls.device(Stage.new)?.paired, accepts)
      XCTAssertNil(stage.controls.work(Stage.new))
    }
    // No answer is a no.
    let stage = Stage().opened()
    stage.send(.found(Stage.found))
    stage.press(.device(Stage.new))
    stage.send(.question(Stage.new, .compare("012345")))
    stage.send(.paired(Stage.new, nil))
    _ = stage.system.take()
    stage.pass(61)
    XCTAssertEqual(stage.system.take().first, "cancel 05")
    XCTAssertEqual(stage.controls.note(Stage.new), loc("Tempo scaduto. Riprova."))
  }

  func testACodeIsTyped() {
    let stage = Stage().opened()
    stage.send(.found(Stage.device(Stage.new, "Vecchie cuffie", .audio, paired: false)))
    stage.press(.device(Stage.new))
    _ = stage.system.take()
    stage.send(.question(Stage.new, .enter))
    XCTAssertTrue(stage.panel.acceptsText)
    XCTAssertEqual(stage.panel.textField, .number)
    XCTAssertFalse(stage.items.contains(.bluetooth(.confirm)), "no empty code")
    stage.panel.navigate(.activate)
    XCTAssertEqual(stage.system.take(), [])
    for key in ["1", "2", "3", "\n", "4"] { stage.panel.insert(key) }
    stage.panel.deleteBackward()
    stage.panel.insert("0")
    XCTAssertEqual(stage.panel.password, "1230")
    stage.panel.insert(String(repeating: "9", count: 13))
    XCTAssertEqual(stage.panel.password, "1230", "sixteen at most")
    stage.panel.navigate(.activate)
    XCTAssertEqual(stage.system.take(), ["code 1230 05"])
    XCTAssertFalse(stage.panel.acceptsText)
    XCTAssertEqual(stage.panel.password, "")
    stage.send(.paired(Stage.new, .refused))
    XCTAssertEqual(stage.controls.note(Stage.new), loc("Codice errato o richiesta rifiutata."))
    for (code, valid) in [("", false), ("0000", true), ("ab 1", true), ("1234567890123456", true), ("12345678901234567", false), ("é", false), ("1\n", false)] {
      XCTAssertEqual(ReadyBluetoothControls.accepts(code: code), valid)
    }
  }

  func testAFailureStaysInItsRow() {
    let stage = Stage().opened()
    stage.send(.found(Stage.found))
    stage.press(.device(Stage.new))
    _ = stage.system.take()
    stage.pass(46)
    XCTAssertEqual(stage.system.take(), ["cancel 05", "search true", "refresh"])
    XCTAssertEqual(stage.controls.note(Stage.new), loc("Non risponde. Riattiva l’abbinamento."))
    XCTAssertEqual(stage.controls.page, .list)
    stage.press(.device(Stage.new))
    XCTAssertNil(stage.controls.note(Stage.new), "a new attempt starts clean")
    stage.send(.paired(Stage.new, .other))
    XCTAssertEqual(stage.controls.note(Stage.new), loc("Abbinamento non riuscito. Riprova."))
    stage.press(.device(Stage.phones))
    stage.press(.connect)
    stage.send(.connected(Stage.phones, .unreachable))
    XCTAssertEqual(stage.controls.note(Stage.phones), loc("Non risponde. Controlla che sia acceso."))
    // An answer that comes after its own time says nothing any more.
    stage.send(.connected(Stage.phones, nil))
    XCTAssertEqual(stage.controls.note(Stage.phones), loc("Non risponde. Controlla che sia acceso."))
  }

  func testAPairingGoesOnWhileThePanelIsClosed() {
    let stage = Stage().opened()
    stage.send(.found(Stage.found))
    stage.press(.device(Stage.new))
    stage.panel.stop()
    _ = stage.system.take()
    stage.send(.question(Stage.new, .show("482913")))
    let again = ControlPopover(.bluetooth, permissions: stage.consent, bluetoothControls: stage.controls)
    again.start()
    XCTAssertEqual(stage.controls.page, .question(Stage.new, .show("482913")))
    XCTAssertEqual(again.frame?.hits.map(\.item), [.back, .bluetooth(.cancel)])
    again.navigate(.cancel)
    XCTAssertTrue(stage.system.take().contains("cancel 05"))
    XCTAssertEqual(stage.controls.page, .list)
    again.stop()
  }

  // MARK: The controller in hand

  func testTheControllerInUseIsNamedBeforeItGoes() {
    let stage = Stage().opened()
    stage.controls.controllerInUse = { Stage.controller(Stage.pad) }
    stage.press(.device(Stage.pad))
    stage.press(.disconnect)
    XCTAssertEqual(stage.controls.page, .confirm(.disconnect(Stage.pad)))
    XCTAssertEqual(stage.system.take(), [])
    stage.press(.cancel)
    XCTAssertEqual(stage.controls.page, .device(Stage.pad))
    stage.press(.forget)
    XCTAssertEqual(stage.controls.page, .confirm(.forget(Stage.pad)))
    stage.press(.cancel)
    stage.press(.disconnect)
    stage.press(.confirm)
    XCTAssertEqual(stage.system.take(), ["search false", "disconnect 01"])
    stage.send(.devices([Stage.paired[0], Stage.device(Stage.pad, "DualSense", .controller)]))
    XCTAssertNil(stage.controls.work(Stage.pad))

    // On its cable the pad stays: no question.
    let cable = Stage().opened()
    cable.controls.controllerInUse = { Stage.controller(Stage.pad, transport: .usb) }
    cable.press(.device(Stage.pad))
    cable.press(.disconnect)
    XCTAssertEqual(cable.system.take(), ["search false", "disconnect 01"])
  }

  func testAnotherControllerIsNotTheOneInHand() {
    let second = Stage.device(Stage.new, "Pad 2", .controller, on: true)
    let stage = Stage().opened(Stage.paired + [second])
    stage.controls.controllerInUse = { Stage.controller(Stage.pad) }
    XCTAssertTrue(stage.controls.isInUse(Stage.pad))
    XCTAssertFalse(stage.controls.isInUse(Stage.new))
    XCTAssertFalse(stage.controls.isInUse(Stage.phones))
    // A pad without its address cannot be told apart: every one asks.
    stage.controls.controllerInUse = { Stage.controller("ffffffffffff") }
    XCTAssertTrue(stage.controls.isInUse(Stage.pad))
    XCTAssertTrue(stage.controls.isInUse(Stage.new))
    XCTAssertFalse(stage.controls.isInUse(Stage.phones))
  }

  func testThePowerSwitchAsksOnlyWhenItWouldCutThePersonOff() {
    let stage = Stage().opened([Stage.device(Stage.phones, "Cuffie", .audio, on: true)])
    stage.press(.power)
    XCTAssertEqual(stage.system.take(), ["search false", "power false"], "headphones just stop")
    XCTAssertTrue(stage.controls.switching)
    XCTAssertFalse(stage.items.contains(.power), "not twice")
    stage.send(.state(.off))
    XCTAssertEqual(stage.items, [.power])
    XCTAssertTrue(stage.controls.paired.isEmpty)
    stage.press(.power)
    XCTAssertEqual(stage.system.take(), ["power true"])
    stage.send(.state(.on))
    XCTAssertEqual(stage.system.take(), ["refresh", "search true"])

    let pad = Stage().opened()
    pad.controls.controllerInUse = { Stage.controller(Stage.pad) }
    pad.press(.power)
    XCTAssertEqual(pad.controls.page, .confirm(.powerOff))
    XCTAssertEqual(pad.controls.leavingWithPower.map(\.name), ["DualSense"])
    XCTAssertEqual(pad.system.take(), [])
    pad.press(.cancel)
    XCTAssertEqual(pad.controls.page, .list)
    pad.press(.power)
    pad.press(.confirm)
    XCTAssertEqual(pad.system.take(), ["search false", "power false"])
    pad.pass(11)
    XCTAssertEqual(pad.controls.message, loc("Il Bluetooth non risponde. Riprova."))
    XCTAssertTrue(pad.items.contains(.power))

    let keyboard = Stage().opened([Stage.device(Stage.keys, "Tastiera", .keyboard, on: true)])
    keyboard.press(.power)
    XCTAssertEqual(keyboard.controls.page, .confirm(.powerOff))
    keyboard.system.canSwitchPower = false
    XCTAssertFalse(keyboard.controls.canSwitchPower)
  }

  func testForgettingAlwaysAsks() {
    let stage = Stage().opened()
    stage.press(.device(Stage.phones))
    stage.press(.forget)
    XCTAssertEqual(stage.system.take(), [])
    stage.press(.confirm)
    XCTAssertEqual(stage.system.take(), ["search false", "forget 02"])
    stage.send(.devices([Stage.paired[1]]))
    XCTAssertEqual(stage.controls.paired.map(\.name), ["DualSense"])
    let old = Stage().opened()
    old.system.canForget = false
    old.press(.device(Stage.phones))
    XCTAssertFalse(old.items.contains(.bluetooth(.forget)), "a macOS without it shows no dead button")
  }

  // MARK: Changes made elsewhere

  func testTheStateFollowsMacOS() {
    let stage = Stage()
    var header = [Bool]()
    stage.controls.headerChanged = { header.append($0) }
    stage.opened()
    stage.press(.device(Stage.phones))
    stage.send(.devices([Stage.paired[1]])) // removed in the system settings
    XCTAssertEqual(stage.controls.page, .list)
    stage.send(.devices(Stage.paired + [Stage.device(Stage.keys, "Tastiera", .keyboard)]))
    stage.send(.devices(Stage.paired + [Stage.device(Stage.keys, "Tastiera", .keyboard, on: true)]))
    XCTAssertEqual(stage.controls.paired.map(\.id), [Stage.pad, Stage.keys, Stage.phones])
    _ = stage.system.take()
    stage.pass(3)
    XCTAssertEqual(stage.system.take(), ["refresh"], "once, for the battery of the new one")
    stage.send(.state(.off))
    XCTAssertEqual(stage.items, [.power])
    stage.send(.state(.resetting))
    XCTAssertEqual(stage.items, [])
    stage.send(.state(.on))
    stage.send(.state(.unsupported))
    XCTAssertEqual(stage.items, [])
    XCTAssertEqual(header, [false, true, false, false, true])
  }

  func testTheBatteryOfAPadComesFromTheInputServiceToo() {
    let stage = Stage()
    stage.controls.controllers = { [Stage.controller(Stage.pad)] }
    stage.opened([Stage.device(Stage.pad, "DualSense", .controller, on: true), Stage.device(Stage.phones, "Cuffie", .audio, on: true, battery: 20)])
    XCTAssertEqual(stage.controls.device(Stage.pad)?.battery?.level, 55)
    XCTAssertEqual(stage.controls.device(Stage.phones)?.battery?.level, 20)
  }

  // MARK: Controller and keyboard

  func testTheControllerNeverLosesTheFocus() {
    let stage = Stage().opened()
    XCTAssertNil(stage.panel.highlight)
    stage.panel.navigate(.move(.down))
    XCTAssertEqual(stage.panel.highlight, .bluetooth(.device(Stage.pad)), "the first press shows where the focus is")
    stage.panel.navigate(.move(.up))
    XCTAssertEqual(stage.panel.highlight, .power)
    stage.panel.navigate(.move(.down))
    // Others appear above and below: the same device keeps it.
    stage.panel.navigate(.move(.down))
    stage.send(.devices([Stage.device(Stage.keys, "Aaa", .keyboard, on: true)] + Stage.paired))
    stage.send(.found(Stage.found))
    XCTAssertEqual(stage.panel.highlight, .bluetooth(.device(Stage.phones)))
    stage.panel.navigate(.activate)
    XCTAssertEqual(stage.panel.highlight, .bluetooth(.connect), "the page opens on its first action")
    stage.panel.navigate(.move(.down))
    stage.panel.navigate(.activate)
    XCTAssertEqual(stage.panel.highlight, .bluetooth(.cancel), "and a question on the harmless answer")
    stage.panel.navigate(.cancel)
    XCTAssertEqual(stage.controls.page, .device(Stage.phones))
    stage.panel.navigate(.cancel)
    XCTAssertEqual(stage.panel.highlight, .bluetooth(.device(Stage.phones)), "back where it was")
    stage.send(.devices([Stage.paired[1]]))
    XCTAssertTrue(stage.items.contains { $0 == stage.panel.highlight }, "its row went away")
    stage.send(.question(Stage.new, .enter))
    XCTAssertEqual(stage.controls.page, .list, "a question without a pairing is ignored")
    var closed = false
    stage.panel.dismiss = { closed = true }
    stage.panel.navigate(.cancel)
    XCTAssertTrue(closed)
  }

  func testLongListsHavePages() {
    let many = (0..<12).map { Stage.device(String(format: "0a0b0c0d0f%02x", $0), String(format: "Dispositivo %02d", $0), .other) }
    let stage = Stage().opened(many)
    func rows() -> [String] { stage.items.compactMap { if case .bluetooth(.device(let id)) = $0 { return String(id.suffix(2)) } else { return nil } } }
    XCTAssertEqual(rows(), ["00", "01", "02", "03", "04"])
    XCTAssertFalse(stage.items.contains(.previous))
    stage.press(.next)
    stage.press(.next)
    XCTAssertEqual(rows(), ["0a", "0b"])
    XCTAssertFalse(stage.items.contains(.next))
    // The row in focus decides the page.
    stage.panel.navigate(.move(.up))
    stage.panel.navigate(.previousStore)
    XCTAssertEqual(rows(), ["05", "06", "07", "08", "09"], "the bumpers turn the pages")
    XCTAssertEqual(stage.panel.highlight, .bluetooth(.device("0a0b0c0d0f05")))
    stage.press(.previous)
    for _ in 0..<6 { stage.panel.navigate(.move(.down)) }
    XCTAssertTrue(stage.items.contains { $0 == stage.panel.highlight })
    for frame in [stage.panel.frame] { XCTAssertLessThan(frame?.size.height ?? 999, 520) }
  }

  /// Every state fits: nothing outside the panel, no two targets on each other.
  func testEveryPageFitsItsPanel() throws {
    let long = String(repeating: "Nome lunghissimo ", count: 6)
    var stages = [(String, Stage)]()
    func add(_ name: String, _ build: (Stage) -> Void) { let stage = Stage(); build(stage); stages.append((name, stage)) }
    for status in [ReadyPermissionState.unknown, .denied, .restricted, .unavailable] {
      add(status.rawValue) { $0.consent.status = status; $0.panel.start(); $0.pass(61) }
    }
    for state in [BluetoothState.off, .on, .resetting, .unsupported] { add("\(state)") { $0.panel.start(); $0.send(.state(state)) } }
    let crowd = (0..<9).map { Stage.device(String(format: "0a0b0c0d0f%02x", $0), long, .keyboard, on: true) }
    add("crowd") { $0.opened(crowd); $0.send(.found(Stage.found)) }
    add("power") { $0.opened(crowd); $0.press(.power) }
    add("forget") { $0.opened(crowd); $0.press(.device(crowd[0].id)); $0.press(.forget) }
    add("device") { $0.opened(crowd); $0.press(.device(crowd[0].id)) }
    for question in [BluetoothQuestion.compare("123456"), .show("12345678"), .enter] {
      add("\(question)") { $0.opened(); $0.send(.found(Stage.device(Stage.new, long, .other, paired: false))); $0.press(.device(Stage.new)); $0.send(.question(Stage.new, question)) }
    }
    for (name, stage) in stages {
      let frame = try XCTUnwrap(stage.panel.frame, name)
      for (index, hit) in frame.hits.enumerated() {
        XCTAssertTrue(frame.body.contains(hit.rect), "\(name): \(hit.item) leaves the panel")
        for other in frame.hits.dropFirst(index + 1) { XCTAssertFalse(hit.rect.intersects(other.rect), "\(name): \(hit.item) and \(other.item)") }
      }
      stage.panel.navigate(.move(.down))
      if !frame.hits.isEmpty { XCTAssertTrue(stage.items.contains { $0 == stage.panel.highlight }, name) }
    }
  }

  // MARK: In the window

  private func withApp(_ width: CGFloat = 1240, _ check: (AppDelegate, Stage) throws -> Void) throws {
    _ = NSApplication.shared
    guard let device = MTLCreateSystemDefaultDevice() else { throw XCTSkip("No Metal device") }
    let stage = Stage(), root = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
    let app = AppDelegate(project: root, paths: LauncherPaths(root: root))
    let frame = CGRect(x: 0, y: 0, width: width, height: 760)
    let window = ReadyWindow(contentRect: frame, styleMask: .borderless, backing: .buffered, defer: false)
    window.isReleasedWhenClosed = false
    app.window = window
    app.canvas = MetalCanvas(frame: frame, device: device, artworkCache: ArtworkCache(directory: nil, networkEnabled: false))
    window.contentView = app.canvas
    app.permissionCoordinator = ReadyPermissionCoordinator(backend: stage.consent)
    app.controlPopover = ControlPopoverHost(app, bluetooth: stage.controls)
    app.controlPopover.sharedBluetooth.gameRuns = { false }
    app.keyboard.isFront = { true }
    defer {
      app.controlPopover.close()
      app.keyboard.close()
      app.canvas.releaseGraphics()
      window.contentView = nil
      window.close()
    }
    try check(app, stage)
  }

  func testTheIconAndItsPanelInTheWindow() throws {
    for width: CGFloat in [900, 1240] {
      try withApp(width) { app, stage in
        let canvas = try XCTUnwrap(app.canvas), host = app.controlPopover
        XCTAssertFalse(canvas.bluetoothOff, "before the consent the icon says nothing")
        canvas.redraw(); canvas.renderDisplayTick()
        let tool = try XCTUnwrap(canvas.interactionSnapshot.hits.first { $0.id == "toolbar.bluetooth" })
        guard case .bluetoothControls = tool.action else { return XCTFail("another action") }
        host.toggle(.bluetooth)
        let popup = try XCTUnwrap(host.current)
        stage.send(.state(.on))
        stage.send(.devices(Stage.paired))
        // The zone grows out of the icon.
        let header = ControlPanel.bluetooth.headerRect(width: width)
        XCTAssertEqual(header.midX, tool.rect.midX, accuracy: 1)
        XCTAssertEqual(header.midY, tool.rect.midY, accuracy: 1)
        XCTAssertTrue(host.stage.shown)
        // The other half of a double click does nothing, whatever is there
        // by now. The icon itself closes the panel.
        let token = popup.token
        host.externalPointer("\(token),down,\(header.midX - width + (try XCTUnwrap(popup.frame).right)),\(header.midY - ControlFrame.top)")
        XCTAssertTrue(host.current === popup)
        XCTAssertEqual(stage.controls.state, .on)
        RunLoop.main.run(until: Date().addingTimeInterval(max(0.5, NSEvent.doubleClickInterval) + 0.05))
        host.externalPointer("\(token),down,\(try XCTUnwrap(popup.frame).icon),\(ControlFrame.row)")
        XCTAssertNil(host.current)
        host.toggle(.bluetooth)
        XCTAssertNotNil(host.current)
        host.close()
        XCTAssertFalse(host.stage.visible)
        XCTAssertFalse(stage.controls.searching)
        stage.send(.state(.off))
        XCTAssertTrue(canvas.bluetoothOff, "the icon follows also with the panel closed")
        let display = try DisplayLibraryState(canvas: canvas)
        defer { display.close() }
        try display.write(page: "library", activeGame: "")
        let model = try XCTUnwrap(try JSONSerialization.jsonObject(with: Data(contentsOf: display.model)) as? [String: Any])
        XCTAssertEqual(model["bluetoothOff"] as? Bool, true)
        let icons = try XCTUnwrap(model["icons"] as? [String: String])
        for name in ["header-bluetooth", "header-bluetooth.slash"] {
          let file = try XCTUnwrap(icons[name].flatMap(URL.init(string:)))
          XCTAssertNotNil(NSImage(contentsOf: file))
        }
      }
    }
  }

  func testMacOSCanAskWithoutClosingThePanel() throws {
    try withApp { app, stage in
      stage.consent.status = .unknown
      app.controlPopover.toggle(.bluetooth)
      app.controlPopover.windowLostFocus()
      XCTAssertNotNil(app.controlPopover.current, "the dialog of macOS took the focus")
      stage.consent.status = .authorized
      stage.pass(1)
      stage.send(.state(.on))
      app.controlPopover.windowLostFocus()
      XCTAssertNil(app.controlPopover.current)
      XCTAssertFalse(stage.controls.searching)
    }
  }

  func testTheOnScreenKeyboardTypesTheCode() throws {
    try withApp { app, stage in
      app.controlPopover.toggle(.bluetooth)
      stage.send(.state(.on))
      stage.send(.found(Stage.device(Stage.new, "Vecchie cuffie", .audio, paired: false)))
      let popup = try XCTUnwrap(app.controlPopover.current)
      popup.guide() // the only device
      XCTAssertEqual(popup.highlight, .bluetooth(.device(Stage.new)))
      popup.navigate(.activate)
      stage.send(.question(Stage.new, .enter))
      XCTAssertEqual(popup.highlight, .bluetooth(.code))
      var pressed = 0
      app.keyboard.pressing { pressed += 1 }
      XCTAssertEqual(pressed, 0)
      XCTAssertEqual(app.keyboard.keyboard?.field, .number)
      for key in ["r3c1", "r3c1", "r2c0", "r2c1"] { app.keyboard.pointer(key) }
      XCTAssertEqual(popup.password, "0012")
      XCTAssertTrue(app.keyboard.controller(.west))
      XCTAssertEqual(popup.password, "001")
      _ = stage.system.take()
      app.keyboard.pointer("enter")
      XCTAssertFalse(app.keyboard.isOpen)
      XCTAssertEqual(stage.system.take(), ["code 001 05"])
      // The pairing ends while the keyboard is open: it closes with its field.
      stage.send(.question(Stage.new, .enter))
      app.keyboard.pressing {}
      XCTAssertTrue(app.keyboard.isOpen)
      stage.send(.paired(Stage.new, .refused))
      XCTAssertFalse(app.keyboard.isOpen)
    }
  }
}

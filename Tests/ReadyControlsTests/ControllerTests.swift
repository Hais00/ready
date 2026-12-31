// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore
import ReadyInput
import XCTest

@testable import ReadyLauncher

/// A service without threads: the test is the hardware.
final class ControllerBackendStub: ControllerBackend {
  let bus = "shm:/ready-test"
  var devices = [ControllerDevice]()
  var live = ControllerLiveState()
  var configurations = [UInt64: ready_controller_config]()
  var configured = 0
  var interface = [Bool](), exclusive = [Bool](), steps = [ready_capture_step]()
  var snapshot = ready_capture_snapshot()
  var finishes = true
  let events: (ControllerBackendEvent) -> Void
  init(_ events: @escaping (ControllerBackendEvent) -> Void) { self.events = events }

  func controllers() -> [ControllerDevice] { devices }
  func latest(_ id: UInt64) -> ControllerLiveState? { live }
  func configure(_ id: UInt64, _ config: ready_controller_config) { configurations[id] = config; configured += 1 }
  func configuration(_ id: UInt64) -> ready_controller_config? { configurations[id] }
  func assign(_ id: UInt64, pad: Int) -> Bool { true }
  func setInterface(_ active: Bool) { interface.append(active) }
  func setExclusive(_ value: Bool) { exclusive.append(value) }
  func feedback(_ id: UInt64, _ feedback: ready_input_feedback) {}
  func latency(_ id: UInt64) -> ready_controller_latency { ready_controller_latency() }
  func resetLatency(_ id: UInt64) {}
  func captureBegin(_ id: UInt64, stick: Int, step: ready_capture_step) { if stick == 0 { steps.append(step) } }
  func captureSnapshot(_ id: UInt64, stick: Int) -> ready_capture_snapshot? { snapshot }
  func captureCenterSession(_ id: UInt64, stick: Int) -> Bool { if stick == 1 { snapshot.center_sessions += 1 }; return true }
  func captureFinish(_ id: UInt64, stick: Int) -> ready_flick_result? { finishes ? ready_flick_result() : nil }
  func captureCancel(_ id: UInt64, stick: Int) {}
}

final class ControllerTests: XCTestCase {
  static func device(_ id: UInt64 = 1, _ family: ControllerFamily = .dualSense, access: ControllerDevice.Access = .exclusive) -> ControllerDevice {
    ControllerDevice(id: id, key: "pad-\(id)", name: family.title, family: family, access: access)
  }
  static func measured() -> ControllerCalibration {
    var c = ControllerCalibration()
    for stick in 0...1 {
      c[stick].centerCalibrated = true
      c[stick].centerX = 126; c[stick].centerY = 130
      c[stick].circularityCalibrated = true
      c[stick].map = (0..<360).map { 120 + Float($0 % 7) }
      c[stick].mapFilled = [Bool](repeating: true, count: 360)
      c[stick].flickCalibrated = true
      c[stick].outbound = (0..<64).map { 1 + Float($0) / 1000 }
      c[stick].inbound = (0..<64).map { 1 - Float($0) / 1000 }
      c[stick].flickAngularCalibrated = true
      c[stick].angularOutbound = (0..<24).map { 1 + Float($0) / 500 }
      c[stick].angularInbound = (0..<24).map { 1 - Float($0) / 500 }
      c[stick].flickQuality = 0.96
    }
    return c
  }
  static func tuned(_ family: ControllerFamily = .dualSense) -> ControllerProfile {
    var p = ControllerProfile(name: "Prova", family: family)
    p.identity = .dualSense
    p.left.shape = .axial; p.left.deadzone = 0.07; p.left.antiDeadzone = 0.02; p.left.scaled = false
    p.left.smoothing = true; p.left.smoothingFactor = 0.3; p.left.curve = .aggressive; p.left.sensitivity = 1.7
    p.left.radialGain = 1.5; p.left.outerDeadzone = 0.1; p.left.naturalOuterCurve = false; p.left.angleSnapping = 6
    p.left.backlash = 0.04; p.left.returnAggressiveness = -0.4; p.left.angularFilter = true
    p.left.angularFilterStrength = 0.2; p.left.angularFilterAdaptive = false; p.left.bidirectional = true
    p.left.bidirectionalStrength = 0.8; p.left.bidirectionalAngular = true; p.left.bidirectionalAngularStrength = 0.5
    p.left.autoExpand = true
    p.triggerDeadzone = [0.1, 0.2]; p.triggerRange = [0.9, 0.8]
    p.remap = [12: 13, 13: 12, 18: ControllerProfile.noButton]
    p.rumble = 0.5; p.adaptiveTriggers = false; p.lightbarFromGame = false; p.lightbar = [1, 2, 3]
    p.motion = false; p.touchpad = false
    return p
  }

  // MARK: Profiles

  func testProfileRoundTripKeepsEverySetting() throws {
    var profile = Self.tuned()
    profile.raw = true
    profile.importedCalibration = Self.measured()
    let copy = try JSONDecoder().decode(ControllerProfile.self, from: JSONEncoder().encode(profile))
    XCTAssertEqual(copy, profile)
    // A file of another version: what is missing or unreadable keeps its default.
    let partial = try JSONDecoder().decode(ControllerProfile.self, from: Data(
      #"{"name":"Vecchio","family":"xbox","left":{"deadzone":0.2,"curve":99},"rumble":"forte","future":1}"#.utf8))
    XCTAssertEqual(partial.name, "Vecchio")
    XCTAssertEqual(partial.family, .xbox)
    XCTAssertEqual(partial.left.deadzone, 0.2)
    XCTAssertEqual(partial.left.curve, .linear)
    XCTAssertEqual(partial.rumble, 1)
  }

  func testNewProfileEqualsTheServiceDefault() {
    var expected = ready_controller_config()
    ready_controller_config_default(&expected)
    let actual = ControllerProfile(name: "", family: .generic).configuration(calibration: nil)
    XCTAssertEqual(actual.identity, expected.identity)
    XCTAssertEqual(readArray(actual.remap, as: UInt8.self), readArray(expected.remap, as: UInt8.self))
    XCTAssertEqual(actual.rumble, expected.rumble)
    XCTAssertEqual(actual.trigger_range.0, expected.trigger_range.0)
    XCTAssertEqual(actual.motion, expected.motion)
    XCTAssertEqual(actual.touchpad, expected.touchpad)
    XCTAssertEqual(actual.adaptive_triggers, expected.adaptive_triggers)
    XCTAssertEqual(actual.lightbar_from_game, expected.lightbar_from_game)
    XCTAssertEqual(actual.raw, expected.raw)
    let a = actual.left, b = expected.left
    XCTAssertEqual([a.deadzone, a.anti_deadzone, a.smoothing_factor, a.sensitivity, a.radial_gain, a.outer_deadzone, a.angular_filter_strength,
      a.bidirectional_strength, a.bidirectional_angular_strength, a.center_x, a.center_y],
      [b.deadzone, b.anti_deadzone, b.smoothing_factor, b.sensitivity, b.radial_gain, b.outer_deadzone, b.angular_filter_strength,
      b.bidirectional_strength, b.bidirectional_angular_strength, b.center_x, b.center_y])
    XCTAssertEqual([a.scaled, a.smoothing, a.natural_outer_curve, a.angular_filter, a.angular_filter_adaptive, a.auto_calibrate],
      [b.scaled, b.smoothing, b.natural_outer_curve, b.angular_filter, b.angular_filter_adaptive, b.auto_calibrate])
    XCTAssertEqual(a.mode, b.mode)
    XCTAssertEqual(a.curve, b.curve)
  }

  func testCalibrationFollowsTheControllerAndNotTheProfile() {
    var profile = Self.tuned()
    let own = Self.measured()
    XCTAssertFalse(profile.configuration(calibration: nil).left.circularity_calibrated)
    XCTAssertFalse(profile.configuration(calibration: nil).left.bidirectional, "a table never measured cannot be switched on")
    let config = profile.configuration(calibration: own)
    XCTAssertTrue(config.left.circularity_calibrated)
    XCTAssertTrue(config.left.bidirectional)
    XCTAssertEqual(StickCalibration(config.left), own.left)
    XCTAssertEqual(config.remap.12, 13)
    XCTAssertEqual(config.remap.18, 255)
    // The calibration of a file serves only a pad that has none.
    var imported = own
    imported.left.centerX = 100
    profile.importedCalibration = imported
    XCTAssertEqual(profile.configuration(calibration: own).left.center_x, 126)
    XCTAssertEqual(profile.configuration(calibration: nil).left.center_x, 100)
    XCTAssertEqual(profile.configuration(calibration: ControllerCalibration()).left.center_x, 100)
  }

  // MARK: Mapper files

  private func mapperFile(_ change: (inout [String: Any]) -> Void = { _ in }) throws -> Data {
    let stick: [String: Any] = ["CenterCalibrated": true, "CircularityCalibrated": true, "CenterX": 126, "CenterY": 130,
      "CenterBiasX": 0, "CenterBiasY": 0, "MinX": 3, "MaxX": 252, "MinY": 4, "MaxY": 251, "AutoCalibrate": true,
      "Map": (0..<360).map { 129.0 + Double($0 % 5) / 10 }, "MapFilled": [Bool](repeating: true, count: 360)]
    var root: [String: Any] = ["LeftStick": stick, "ControllerType": 1]
    root["RightStick"] = ["CenterCalibrated": false, "CircularityCalibrated": false, "CenterX": 128, "CenterY": 128,
      "Map": [Double](repeating: 0, count: 360), "MapFilled": [Bool]()] as [String: Any]
    for side in ["Left", "Right"] {
      let values: [String: Any] = ["Mode": 3, "Deadzone": 0.05, "AntiDeadzone": 0.01, "Scaled": false, "Smoothing": true,
        "SmoothingFactor": 0.4, "Curve": 3, "Sensitivity": 1.3, "RadialGain": 2.0, "OuterDeadzone": 0.15, "NaturalOuterCurve": false,
        "AngleSnapping": 5, "Backlash": 0.03, "ReturnAggressiveness": 0.6, "AngularFilterEnabled": true, "AngularFilterStrength": 0.5,
        "AngularFilterAdaptive": false, "BidirectionalEnabled": true, "BidirectionalLutCalibrated": side == "Left",
        "BidirectionalStrength": 0.7, "BidirectionalAngularEnabled": true, "BidirectionalAngularLutCalibrated": false,
        "BidirectionalAngularStrength": 0.45, "BidirectionalQuality": 0,
        "BidirectionalOutboundLut": [Double](repeating: side == "Left" ? 1.1 : 0, count: 64),
        "BidirectionalInboundLut": [Double](repeating: side == "Left" ? 0.9 : 0, count: 64),
        "BidirectionalAngularOutboundLut": [Double](repeating: 0, count: 24),
        "BidirectionalAngularInboundLut": [Double](repeating: 0, count: 24)]
      for (key, value) in values { root[side + "Stick" + key] = value }
    }
    change(&root)
    return try JSONSerialization.data(withJSONObject: root)
  }

  func testMapperProfileImport() throws {
    let profile = try ControllerMapperFile.read(Data([0xEF, 0xBB, 0xBF]) + mapperFile(), name: "Dal PC")
    XCTAssertEqual(profile.name, "Dal PC")
    XCTAssertEqual(profile.family, .dualShock4)
    XCTAssertFalse(profile.raw)
    let t = profile.left
    XCTAssertEqual(t.shape, .square)
    XCTAssertEqual(t.curve, .wide)
    XCTAssertEqual([t.deadzone, t.antiDeadzone, t.smoothingFactor, t.sensitivity, t.radialGain, t.outerDeadzone, t.angleSnapping,
      t.backlash, t.returnAggressiveness, t.angularFilterStrength, t.bidirectionalStrength, t.bidirectionalAngularStrength],
      [0.05, 0.01, 0.4, 1.3, 2, 0.15, 5, 0.03, 0.6, 0.5, 0.7, 0.45])
    XCTAssertEqual([t.scaled, t.smoothing, t.naturalOuterCurve, t.angularFilter, t.angularFilterAdaptive, t.bidirectional, t.bidirectionalAngular, t.autoExpand],
      [false, true, false, true, false, true, true, true])
    let calibration = try XCTUnwrap(profile.importedCalibration)
    XCTAssertEqual([calibration.left.centerX, calibration.left.centerY], [126, 130])
    XCTAssertEqual([calibration.left.minX, calibration.left.maxX, calibration.left.minY, calibration.left.maxY], [3, 252, 4, 251])
    XCTAssertTrue(calibration.left.hasMap)
    XCTAssertEqual(calibration.left.map[1], 129.1, accuracy: 0.0001)
    XCTAssertTrue(calibration.left.flickCalibrated)
    XCTAssertFalse(calibration.left.flickAngularCalibrated)
    XCTAssertFalse(calibration.right.hasMap, "zeros mean never measured")
    XCTAssertFalse(calibration.right.centerCalibrated)

    // Old files: no flags, a centre away from 128 and a map that is not the flat 64 count as measured.
    let old = try ControllerMapperFile.read(mapperFile { root in
      var stick = root["LeftStick"] as! [String: Any]
      stick["CenterCalibrated"] = nil; stick["CircularityCalibrated"] = nil; stick["MapFilled"] = nil
      root["LeftStick"] = stick
      root["ControllerType"] = nil
    }, name: "Vecchio")
    XCTAssertEqual(old.family, .dualSense)
    XCTAssertEqual(old.importedCalibration?.left.centerCalibrated, true)
    XCTAssertEqual(old.importedCalibration?.left.hasMap, true)

    XCTAssertThrowsError(try ControllerMapperFile.read(Data("{\"LastProfile\":\"Default\",\"RawMode\":true}".utf8), name: "settings"))
    XCTAssertThrowsError(try ControllerMapperFile.read(Data("no".utf8), name: "no"))
  }

  func testHostileMapperFile() throws {
    for value in ["1e30", "-1e30", "1e308", "-9223372036854775809", "1e-300"] {
      let number = NSNumber(value: Double(value)!)
      let data = try mapperFile { root in
        var stick = root["LeftStick"] as! [String: Any]
        for key in ["CenterX", "CenterY", "CenterBiasX", "CenterBiasY", "MinX", "MaxX", "MinY", "MaxY"] { stick[key] = number }
        stick["Map"] = [NSNumber](repeating: number, count: 360)
        root["LeftStick"] = stick
        root["ControllerType"] = number
        for key in root.keys where key.hasPrefix("LeftStick") && root[key] is NSNumber { root[key] = number }
        root["LeftStickBidirectionalOutboundLut"] = [NSNumber](repeating: number, count: 64)
      }
      let profile = try ControllerMapperFile.read(data, name: "x")
      let calibration = profile.importedCalibration?.left ?? StickCalibration()
      for raw in [calibration.minX, calibration.maxX, calibration.minY, calibration.maxY] { XCTAssertTrue((0...255).contains(raw), value) }
      XCTAssertTrue((0...255).contains(calibration.centerX), value)
      XCTAssertTrue((0...1).contains(calibration.flickQuality), value)
      XCTAssertTrue((0...1).contains(profile.left.deadzone), value)
      XCTAssertTrue((0.25...5).contains(profile.left.sensitivity), value)
      XCTAssertGreaterThan(profile.left.radialGain, 0, value)
      _ = profile.configuration(calibration: nil)
      _ = try ControllerMapperFile.write(profile, calibration: nil)
      _ = ControllerDrawing.image(.measured(ControllerDrawing.edge(calibration.map, filled: calibration.mapFilled), point: nil))
    }
    for text in ["[]", "{}", "{\"LeftStickMode\":null,\"LeftStick\":[]}", "{\"LeftStickMode\":{},\"LeftStickDeadzone\":\"x\",\"LeftStick\":{\"Map\":\"x\",\"MinX\":[]}}"] {
      _ = try? ControllerMapperFile.read(Data(text.utf8), name: "x")
    }
    XCTAssertEqual(wholeNumber(1e300), 1_000_000_000)
    XCTAssertEqual(wholeNumber(.nan), 0)
    XCTAssertEqual(ControllerSliderRow.percent(.infinity), "0 %")
  }

  func testExportedFileComesBackTheSame() throws {
    var profile = Self.tuned()
    let calibration = Self.measured()
    let folder = FileManager.default.temporaryDirectory.appendingPathComponent("ready-controllers-" + UUID().uuidString)
    try FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
    defer { try? FileManager.default.removeItem(at: folder) }
    let first = try ControllerMapperFile.export(profile, calibration: calibration, to: folder)
    let second = try ControllerMapperFile.export(profile, calibration: calibration, to: folder)
    XCTAssertNotEqual(first, second, "an existing file is never replaced")

    let root = try XCTUnwrap(JSONSerialization.jsonObject(with: Data(contentsOf: first)) as? [String: Any])
    XCTAssertEqual(root["LeftStickRadialGain"] as? Double, 1.5)
    XCTAssertEqual(root["LeftStickMode"] as? Int, 1)
    XCTAssertEqual(root["ControllerType"] as? Int, 0)
    XCTAssertEqual((root["LeftStick"] as? [String: Any])?["CenterX"] as? Int, 126)
    XCTAssertEqual((root["LeftStickBidirectionalOutboundLut"] as? [Any])?.count, 64)
    let text = try String(contentsOf: first, encoding: .utf8)
    XCTAssertTrue(text.contains("\"LeftStickDeadzone\" : 0.07"), "numbers are written as the mapper writes them")

    var back = try ControllerMapperFile.read(Data(contentsOf: first), name: profile.name)
    let copy = back.importedCalibration
    XCTAssertEqual(copy?.left, calibration.left)
    XCTAssertEqual(copy?.right, calibration.right)
    back.id = profile.id
    back.importedCalibration = nil
    XCTAssertEqual(back, profile)
    // Raw mode switches a whole profile off: an import never turns it on.
    profile.raw = true
    XCTAssertFalse(try ControllerMapperFile.read(ControllerMapperFile.write(profile, calibration: nil), name: "x").raw)
  }

  // MARK: Library

  func testGameAssignment() {
    var library = ControllerLibrary()
    library.ensureProfile(.dualSense)
    library.ensureProfile(.xbox)
    let standard = library.defaultProfile(.dualSense)
    let race = ControllerProfile(name: "Corse", family: .dualSense)
    library.add(race)
    let person = UUID()
    let key = ControllerLibrary.gameKey(profile: person, gameID: "local:1")
    XCTAssertEqual(library.profile(.dualSense, game: key).id, standard.id)
    library.assign(GameControllerAssignment(profiles: ["dualSense": race.id], title: "Gioco"), game: key)
    XCTAssertEqual(library.profile(.dualSense, game: key).id, race.id)
    XCTAssertEqual(library.profile(.xbox, game: key).id, library.defaultProfile(.xbox).id, "another family keeps its default")
    XCTAssertEqual(library.profile(.dualSense, game: ControllerLibrary.gameKey(profile: UUID(), gameID: "local:1")).id, standard.id,
      "the choice belongs to one person")
    library.add(ControllerProfile(name: "Corse", family: .dualSense))
    XCTAssertEqual(library.profiles(.dualSense).last?.name, "Corse 2")
    XCTAssertTrue(library.remove(race.id))
    XCTAssertNil(library.games[key], "a removed profile gives the game back to the default")
    library.assign(GameControllerAssignment(disabled: true), game: key)
    XCTAssertTrue(library.disables(game: key))
    library.assign(GameControllerAssignment(title: "Gioco"), game: key)
    XCTAssertNil(library.games[key])
    XCTAssertFalse(library.remove(library.profiles(.xbox)[0].id), "the last profile of a family stays")
  }

  @MainActor func testStoreIsPrivateAndNeverLosesAnUnreadableFile() throws {
    let folder = FileManager.default.temporaryDirectory.appendingPathComponent("ready-controllers-" + UUID().uuidString)
    defer { try? FileManager.default.removeItem(at: folder) }
    let file = ControllerStore.location(LauncherPaths(root: folder))
    let store = ControllerStore(file: file)
    store.update { library in
      library.profiles = [Self.tuned()]
      library.calibrations["pad-1"] = Self.measured()
      library.games["a"] = GameControllerAssignment(disabled: true, title: "Gioco")
      library.releasesInBackground = false
      library.exclusiveAccess = true
    }
    store.flush()
    XCTAssertNil(store.lastError)
    let mode = try FileManager.default.attributesOfItem(atPath: file.path)[.posixPermissions] as? Int
    XCTAssertEqual(mode, 0o600)
    XCTAssertEqual(ControllerStore(file: file).library, store.library)
    XCTAssertTrue(ControllerStore(file: file).library.exclusiveAccess)
    XCTAssertFalse(try JSONDecoder().decode(ControllerLibrary.self, from: Data("{}".utf8)).exclusiveAccess, "off unless chosen")
    try Data("not json".utf8).write(to: file)
    XCTAssertTrue(ControllerStore(file: file).library.profiles.isEmpty)
    XCTAssertEqual(try String(contentsOf: folder.appendingPathComponent("controllers.unreadable.json"), encoding: .utf8), "not json")
  }

  // MARK: Launch

  func testLaunchEnvironmentAndSandbox() {
    XCTAssertEqual(ControllerBus.environment(""), [:])
    XCTAssertEqual(ControllerBus.environment("shm:/ready.1"), ["READY_INPUT_BUS": "shm:/ready.1"])
    XCTAssertEqual(ControllerBus.sandboxRules("shm:/ready.1"), "(allow ipc-posix-shm-read* ipc-posix-shm-write-data (ipc-posix-name \"/ready.1\"))\n")
    XCTAssertEqual(ControllerBus.sandboxRules("file:/a/b"), "(allow file-read* file-write-data (literal \"/a/b\"))\n")
    for bad in ["", "shm:", "shm:ready", "shm:/a\") (allow default", "other:/a", "shm:/a\\b"] {
      XCTAssertEqual(ControllerBus.sandboxRules(bad), "", bad)
    }
  }

  func testOnlyAnEngineWithTheBusGetsTheControllers() throws {
    XCTAssertEqual(RuntimeConfiguration.controllerBusVersion, Int(READY_INPUT_VERSION))
    func runtime(_ text: String) throws -> RuntimeConfiguration {
      try JSONDecoder().decode(RuntimeConfiguration.self, from: Data(text.utf8))
    }
    let current = try runtime(#"{"engineDLLs":{},"graphicsPolicy":"ready-engine-v1","controllerBus":1}"#)
    let older = try runtime(#"{"engineDLLs":{},"graphicsPolicy":"ready-engine-v1"}"#)
    let later = try runtime(#"{"engineDLLs":{},"graphicsPolicy":"ready-engine-v1","controllerBus":2}"#)
    let other = try runtime(#"{"engineDLLs":{},"controllerBus":1}"#)
    XCTAssertTrue(older.isInProcessEngine, "documents of older engines stay readable")
    XCTAssertEqual([current, older, later, other].map(\.supportsControllerBus), [true, false, false, false])
    ControllerBus.address = "shm:/ready.1"
    defer { ControllerBus.address = "" }
    XCTAssertEqual(ControllerBus.environment(for: current), ["READY_INPUT_BUS": "shm:/ready.1"])
    for runtime in [older, later, other] { XCTAssertEqual(ControllerBus.environment(for: runtime), [:]) }
    // A confined Steam session of such an engine gets neither the name nor the rule.
    XCTAssertEqual(ControllerBus.environment(""), [:])
    XCTAssertEqual(ControllerBus.sandboxRules(""), "")
  }

  func testXInputChoiceWithTheEngine() throws {
    var runtime = RuntimeConfiguration()
    runtime.graphicsPolicy = RuntimeConfiguration.inProcessEnginePolicy
    XCTAssertTrue(runtime.isInProcessEngine)
    let variant = GameVariant(id: "w", platform: .windows, executable: "/g/a.exe", installed: true)
    var game = Game(id: "g", store: .local, storeID: "", title: "G", variants: [variant])
    func overrides(_ mode: ControllerInputMode?, _ start: [String: String] = [:]) throws -> String? {
      game.controllerInputMode = mode
      var environment = start
      try ControllerInputPolicy.apply(game: game, variant: variant, runtime: runtime, engine: .automatic, wine: "/w/bin/wine",
        prefix: URL(fileURLWithPath: "/p"), overlayAvailable: false, environment: &environment)
      XCTAssertNil(environment[ControllerInputPolicy.enableVariable], "nothing is captured with the bus")
      return environment["WINEDLLOVERRIDES"]
    }
    XCTAssertNil(try overrides(nil))
    XCTAssertNil(try overrides(.automatic))
    XCTAssertEqual(try overrides(.forceBuiltin, ["WINEDLLOVERRIDES": "d3d11=n"]), "d3d11=n;" + ControllerInputPolicy.builtinOverride)
    XCTAssertNil(try overrides(.gameInput), "the game's own Microsoft library would lose the controller")
    XCTAssertEqual(ControllerInputMode.gameInput.engineMode, .automatic)
    for raw in ["automatic", "gameInput", "forceBuiltin"] { XCTAssertEqual(ControllerInputMode(rawValue: raw)?.rawValue, raw) }
  }

  // MARK: Navigation

  func testPressActsAtOnceAndHeldDirectionRepeats() {
    var n = ControllerNavigator()
    XCTAssertEqual(n.update(buttons: .south, x: 0, y: 0, time: 0), [.activate])
    XCTAssertEqual(n.update(buttons: .south, x: 0, y: 0, time: 0.1), [])
    XCTAssertEqual(n.update(buttons: [.south, .east], x: 0, y: 0, time: 0.11), [.cancel])
    XCTAssertEqual(n.update(buttons: [.l1, .r1, .start, .guide], x: 0, y: 0, time: 0.2), [.guide, .menu, .previous, .next])
    XCTAssertEqual(n.update(buttons: .down, x: 0, y: 0, time: 1), [.move(.down)])
    XCTAssertEqual(n.nextRepeat, 1 + ControllerNavigator.repeatDelay)
    XCTAssertEqual(n.tick(1.2), [])
    var times = [Double](), time = 1.0
    while times.count < 12 { time += 0.01; if !n.tick(time).isEmpty { times.append(time) } }
    XCTAssertEqual(times[0], 1.36, accuracy: 0.011)
    XCTAssertEqual(times[1] - times[0], 0.14, accuracy: 0.011)
    XCTAssertEqual(times[11] - times[10], 0.07, accuracy: 0.011, "long presses speed up")
    XCTAssertEqual(n.tick(time + 30).count, 1, "a stall is not replayed as a burst")
    XCTAssertEqual(n.update(buttons: [], x: 0, y: 0, time: 50), [])
    XCTAssertNil(n.nextRepeat)
  }

  func testSettingsTriggersUseAnalogThresholdsAndEmitOncePerPress() {
    var navigator=ControllerNavigator()
    XCTAssertEqual(navigator.update(buttons:[.l1,.r1],x:0,y:0,time:0),[.previous,.next])
    XCTAssertEqual(navigator.update(buttons:[],x:0,y:0,time:0.1,lt:0.54),[])
    XCTAssertEqual(navigator.update(buttons:[],x:0,y:0,time:0.2,lt:0.56),[.settingsTab(-1)])
    XCTAssertEqual(navigator.update(buttons:[],x:0,y:0,time:0.25,lt:0.2),[])
    XCTAssertEqual(navigator.update(buttons:[],x:0,y:0,time:0.28,lt:0.7),[])
    XCTAssertEqual(navigator.update(buttons:[],x:0,y:0,time:1,lt:1,rt:0.8),[.settingsTab(1)])
    XCTAssertEqual(navigator.tick(2),[])
    navigator.confirm(buttons:[],x:0,y:0)
    XCTAssertEqual(navigator.update(buttons:[],x:0,y:0,time:3,lt:1,rt:0.1),[])
    XCTAssertEqual(navigator.update(buttons:[],x:0,y:0,time:4,lt:0.1,rt:0.8,allowTriggers:false),[])
    navigator.rebase(buttons:[],x:0,y:0,time:5,lt:0.9,rt:0.8)
    XCTAssertEqual(navigator.update(buttons:[],x:0,y:0,time:5.5,lt:1,rt:1),[])
    XCTAssertEqual(navigator.update(buttons:[],x:0,y:0,time:6),[])
    XCTAssertEqual(navigator.update(buttons:[],x:0,y:0,time:7,lt:1),[.settingsTab(-1)])
  }

  func testStickHysteresisAndDirectionChange() {
    var n = ControllerNavigator()
    XCTAssertEqual(n.update(buttons: [], x: 0.5, y: 0, time: 0), [], "below the threshold")
    XCTAssertEqual(n.update(buttons: [], x: 0.56, y: 0, time: 0.01), [.move(.right)])
    XCTAssertEqual(n.update(buttons: [], x: 0.40, y: 0, time: 0.02), [], "between the thresholds it stays held")
    XCTAssertEqual(n.update(buttons: [], x: 0.60, y: 0, time: 0.03), [], "and noise is not a second press")
    XCTAssertEqual(n.update(buttons: [], x: 0.29, y: 0, time: 0.04), [])
    XCTAssertEqual(n.update(buttons: [], x: 0.60, y: 0, time: 0.05), [.move(.right)], "a fast second flick counts")
    XCTAssertEqual(n.update(buttons: [], x: 0.6, y: 0.7, time: 0.06), [], "rolling round the edge waits")
    XCTAssertEqual(n.update(buttons: [], x: 0.1, y: 0.9, time: 0.2), [.move(.up)])
    XCTAssertEqual(n.update(buttons: [], x: .nan, y: 0.9, time: 0.3), [])
    // The diagonal of the pad keeps the direction that came first.
    XCTAssertEqual(n.update(buttons: .right, x: 0, y: 0, time: 1), [.move(.right)])
    XCTAssertEqual(n.update(buttons: [.right, .up], x: 0, y: 0, time: 1.01), [])
    XCTAssertEqual(n.update(buttons: .up, x: 0, y: 0, time: 1.02), [.move(.up)])
  }

  func testWhatIsHeldWhenTheInterfaceOpensIsNotAPress() {
    var events = [ControllerNavigator.Event]()
    var now = 0.0
    let router = ControllerInputRouter(clock: { now }, hop: { $0() }, deliver: { events.append($0) })
    defer { router.stop() }
    router.guideOnly = true
    router.receive(1, buttons: [.south, .guide], x: 1, y: 0)
    XCTAssertEqual(events, [.guide], "in a game only the Guide button is ours")
    var state = ready_input_state()
    state.buttons = ControllerButtons([.south, .guide]).rawValue
    state.lx = 32767
    router.guideOnly = false
    router.rebase(1, state)
    now = 5
    router.receive(1, buttons: [.south, .guide], x: 1, y: 0)
    XCTAssertEqual(events, [.guide])
    router.receive(1, buttons: [], x: 0, y: 0)
    router.receive(1, buttons: .south, x: 0, y: 0)
    XCTAssertEqual(events, [.guide, .activate])
  }

  func testRepeatNeedsNoFurtherReports() {
    let done = expectation(description: "repeats")
    var count = 0
    let router = ControllerInputRouter(hop: { body in DispatchQueue.main.async(execute: body) }, deliver: { event in
      XCTAssertEqual(event, .move(.left))
      count += 1
      if count == 4 { done.fulfill() }
    })
    router.receive(1, buttons: .left, x: 0, y: 0)
    wait(for: [done], timeout: 3)
    router.stop()
  }

  func testFallbackNeverDoublesAController() {
    let sony = Self.device(), denied = Self.device(2, .xbox, access: .denied)
    func handles(_ category: String, _ name: String?, _ devices: [ControllerDevice], service: Bool = true) -> Bool {
      ControllerFallback.handles(category: category, name: name, devices: devices, serviceRuns: service)
    }
    XCTAssertFalse(handles("DualSense", "DualSense", [sony]))
    XCTAssertFalse(handles("DualSense", nil, [Self.device(1, .dualSense, access: .shared)]))
    XCTAssertTrue(handles("DualSense", nil, [], service: false), "without the service GameController is all there is")
    XCTAssertTrue(handles("Xbox One", "Controller", [sony, denied]))
    XCTAssertFalse(handles("DualSense", "DualSense", [sony, denied]))
    XCTAssertFalse(handles("Xbox One", nil, [Self.device(1, .generic)]), "the same pad under another family")
    // A pad the service released because it cannot decode it, filed by GameController as it likes.
    let odd = ControllerDevice(id: 3, key: "odd", name: "Arcade Pad X", family: .generic, access: .denied)
    XCTAssertTrue(handles("Xbox One", "Arcade Pad X", [odd]))
    XCTAssertTrue(handles("HID", nil, [sony, odd]))
    XCTAssertTrue(handles("DualSense", "Arcade Pad X", [sony, odd]), "its own name tells it from the open pad")
    XCTAssertFalse(handles("DualSense", "DualSense", [sony, odd]))
    // What the service does not list at all is not a pad.
    XCTAssertFalse(handles("HID", "Racing Wheel", []))
    XCTAssertFalse(handles("HID", "Unknown", [sony]))
    XCTAssertFalse(handles("HID", "Racing Wheel", [odd]))
    XCTAssertFalse(handles("HID", "Flight Stick", [], service: false))
  }

  func testHeldDirectionEndsWithThePad() {
    var events = 0, now = 0.0
    var held: ready_input_state? = ready_input_state()
    held?.buttons = ControllerButtons.left.rawValue
    let router = ControllerInputRouter(clock: { now }, hop: { $0() }, deliver: { _ in events += 1 })
    defer { router.stop() }
    // The timer runs in real time, the clock of the test jumps past every delay.
    func repeats(_ what: () -> Void) -> Int {
      now += 10
      router.receive(1, buttons: [], x: 0, y: 0)
      router.receive(1, buttons: .left, x: 0, y: 0)
      events = 0
      what()
      now += 10
      RunLoop.main.run(until: Date().addingTimeInterval(0.5))
      return events
    }
    router.current = { _ in held }
    XCTAssertGreaterThan(repeats {}, 0)
    XCTAssertEqual(repeats { router.remove(1) }, 0, "disconnected")
    XCTAssertEqual(repeats { router.release(1) }, 0, "another access")
    XCTAssertEqual(repeats { router.stopRepeats() }, 0, "reopened")
    XCTAssertEqual(repeats { router.receive(1, buttons: [], x: 0, y: 0) }, 0, "neutral")
    XCTAssertEqual(repeats { held = ready_input_state() }, 0, "let go without a report")
    XCTAssertEqual(repeats { held = nil }, 0, "gone without a report")
    // After a release the same press counts again.
    held = ready_input_state()
    router.release(1)
    events = 0
    router.receive(1, buttons: .left, x: 0, y: 0)
    XCTAssertEqual(events, 1)
  }

  @MainActor func testAccessModeAndFallbackReachTheLauncher() {
    var info = ready_controller_info()
    info.vendor = 0x054c
    info.family = READY_FAMILY_DUALSENSE
    info.access = READY_ACCESS_EXCLUSIVE
    info.mode = READY_MODE_HID
    let reason = "L’helper di Ready non è installato."
    withUnsafeMutableBytes(of: &info.fallback) { field in _ = reason.utf8CString.withUnsafeBytes { field.copyBytes(from: $0) } }
    let seized = ControllerDevice(info)
    XCTAssertEqual(seized.mode, .hid)
    XCTAssertEqual(seized.fallback, reason)
    info.mode = READY_MODE_USB
    info.fallback.0 = 0
    let held = ControllerDevice(info)
    XCTAssertEqual(held.mode, .usb)
    XCTAssertEqual(held.fallback, "")
    let (service, _) = makeService([held])
    XCTAssertEqual(service.accessText(held), "In esclusiva via USB a 1000 Hz")
    var shared = held
    shared.access = .shared
    XCTAssertEqual(service.accessText(shared), "Condiviso con macOS")
    service.stop()
  }

  func testNintendoPadIsNamedByPosition() {
    var info = ready_controller_info()
    info.vendor = 0x057e
    info.family = READY_FAMILY_GENERIC
    let pad = ControllerDevice(info)
    XCTAssertEqual(pad.family, .generic, "it shares the profiles of the generic pads")
    XCTAssertEqual(pad.labels, .nintendo)
    XCTAssertEqual(pad.name, "Nintendo Switch")
    let names = Dictionary(uniqueKeysWithValues: ControllerButtonName.all(pad.labels).map { ($0.bit, $0.title) })
    XCTAssertEqual(names[12], "B (in basso)", "below is the button an Xbox game knows as A")
    XCTAssertEqual(names[13], "A (a destra)")
    XCTAssertEqual(names[14], "Y (a sinistra)")
    XCTAssertEqual(names[15], "X (in alto)")
    XCTAssertEqual(names[17], "Cattura")
    XCTAssertEqual(pad.labels.confirm, "B")
    XCTAssertEqual(ControllerLabels(.generic), .generic)
    XCTAssertEqual(ControllerLabels(.xbox, vendor: 0x057e), .xbox)
  }

  // MARK: Service

  @MainActor private func makeService(_ devices: [ControllerDevice]) -> (ControllerService, ControllerBackendStub) {
    var stub: ControllerBackendStub!
    let service = ControllerService(store: ControllerStore(file: nil), backend: { events in
      stub = ControllerBackendStub(events)
      stub.devices = devices
      return stub
    })
    service.start(fallback: false, environment: [:])
    return (service, stub)
  }

  @MainActor func testGameProfileIsAppliedAndRestored() throws {
    let device = Self.device()
    let (service, stub) = makeService([device])
    var front = true
    service.isFront = { front }
    XCTAssertEqual(ControllerBus.address, "shm:/ready-test")
    let person = UUID(), key = ControllerLibrary.gameKey(profile: person, gameID: "local:1")
    var race = ControllerProfile(name: "Corse", family: .dualSense)
    race.left.deadzone = 0.33
    race.identity = .dualShock4
    service.store.update { library in
      library.add(race)
      library.calibrations[device.key] = Self.measured()
      library.assign(GameControllerAssignment(profiles: ["dualSense": race.id]), game: key)
    }
    let base = try XCTUnwrap(stub.configurations[1])
    XCTAssertEqual(base.left.deadzone, 0.1)
    service.beginGame(.init(key: key, usesBus: true))
    let game = try XCTUnwrap(stub.configurations[1])
    XCTAssertEqual(game.left.deadzone, 0.33)
    XCTAssertEqual(game.identity, READY_IDENTITY_DUALSHOCK4.rawValue)
    XCTAssertEqual(game.left.center_x, 126, "the game profile keeps the calibration of the pad")
    let before = stub.configured
    service.refresh()
    XCTAssertEqual(stub.configured, before, "nothing changed: the pad is not configured again")

    service.setGameFocus(true)
    XCTAssertEqual(stub.interface.last, false)
    service.setGameFocus(false)
    XCTAssertEqual(stub.interface.last, true)
    service.setGameFocus(true)
    service.store.update { $0.assign(GameControllerAssignment(disabled: true), game: key) }
    XCTAssertEqual(stub.interface.last, true, "a disabled controller reads neutral in the game")
    service.endGame()
    XCTAssertEqual(stub.configurations[1]?.left.deadzone, 0.1)
    XCTAssertEqual(stub.interface.last, true)

    // Shared by default, games included: never seized.
    XCTAssertFalse(service.store.library.exclusiveAccess)
    XCTAssertFalse(service.exclusive)
    XCTAssertEqual(stub.exclusive, [], "the service started shared: nothing to change")
    service.beginGame(.init(key: key, usesBus: true))
    XCTAssertEqual(stub.exclusive, [], "a game on the bus does not seize the pads in the shared mode")
    service.endGame()
    service.setExclusiveAccess(true)
    XCTAssertEqual(stub.exclusive.last, true)

    service.beginGame(.init(key: "mac", usesBus: false))
    XCTAssertEqual(stub.exclusive.last, false, "a game outside the bus needs the pads in macOS")
    service.setGameFocus(true)
    XCTAssertEqual(stub.interface.last, true)
    service.endGame()
    XCTAssertEqual(stub.exclusive.last, true)

    // Another app in front: the pads go back to macOS, unless a Windows game runs.
    front = false
    service.setReleasesInBackground(false)
    RunLoop.main.run(until: Date().addingTimeInterval(1.8))
    XCTAssertEqual(stub.exclusive.last, true)
    service.setReleasesInBackground(true)
    XCTAssertEqual(stub.exclusive.last, true, "a quick change of app takes nothing away")
    RunLoop.main.run(until: Date().addingTimeInterval(1.8))
    XCTAssertEqual(stub.exclusive.last, false)
    service.beginGame(.init(key: key, usesBus: true))
    XCTAssertEqual(stub.exclusive.last, true)
    service.endGame()
    service.setExclusiveAccess(false)
    XCTAssertEqual(stub.exclusive.last, false, "turned off: shared at once")
    service.beginGame(.init(key: key, usesBus: true))
    XCTAssertEqual(stub.exclusive.last, false)
    service.endGame()
    service.stop()
    XCTAssertEqual(ControllerBus.address, "")
  }

  @MainActor func testWizardExplainsWhatIsMissingAndCancelRestoresEverything() {
    let device = Self.device()
    let (service, stub) = makeService([device])
    service.store.update { $0.calibrations[device.key] = Self.measured() }
    let original = stub.configurations[1]
    let wizard = ControllerCalibrationWizard(service: service, device: device, center: true, flick: true)
    wizard.start()
    XCTAssertEqual(wizard.step, .center)
    wizard.next()
    XCTAssertFalse(wizard.notice.isEmpty, "moving sticks are not recorded")
    XCTAssertEqual(wizard.recordedSessions, 0)
    stub.snapshot.center_stable = true
    for _ in 0..<6 { wizard.next() }
    XCTAssertEqual(wizard.recordedSessions, 6)
    wizard.next()
    XCTAssertEqual(wizard.step, .circle)
    stub.snapshot.circularity_sectors = 0.5
    wizard.next()
    XCTAssertEqual(wizard.step, .circle)
    XCTAssertTrue(wizard.notice.contains("70"))
    stub.snapshot.circularity_sectors = 0.9
    wizard.next()
    XCTAssertEqual(wizard.step, .flick)
    stub.snapshot.outbound_samples = 120; stub.snapshot.inbound_samples = 30
    wizard.next()
    XCTAssertEqual(wizard.step, .flick)
    XCTAssertTrue(wizard.notice.contains("30"))
    stub.configurations[1] = ready_controller_config()
    wizard.cancel()
    XCTAssertEqual(stub.configurations[1]?.left.center_x, original?.left.center_x, "the steps already confirmed are undone too")
    XCTAssertEqual(service.calibration(device), Self.measured())
    service.stop()
  }
}

// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import LauncherCore
import ReadyInput

extension KeyedDecodingContainer {
  /// Missing or unreadable values keep their default: a file written by another version stays usable.
  fileprivate func value<T: Decodable>(_ key: Key, or fallback: T) -> T {
    ((try? decodeIfPresent(T.self, forKey: key)) ?? nil) ?? fallback
  }
}

enum ControllerFamily: String, Codable, CaseIterable {
  case dualSense, dualShock4, xbox, generic

  init(_ family: ready_controller_family) {
    switch family {
    case READY_FAMILY_DUALSENSE: self = .dualSense
    case READY_FAMILY_DUALSHOCK4: self = .dualShock4
    case READY_FAMILY_XBOX: self = .xbox
    default: self = .generic
    }
  }

  var title: String {
    switch self {
    case .dualSense: "DualSense"
    case .dualShock4: "DualShock 4"
    case .xbox: "Xbox"
    case .generic: loc("Controller generico")
    }
  }
}

enum VirtualController: String, Codable, CaseIterable {
  case xbox360, dualShock4, dualSense

  var title: String {
    switch self {
    case .xbox360: "Xbox 360"
    case .dualShock4: "DualShock 4"
    case .dualSense: "DualSense"
    }
  }
  var detail: String {
    switch self {
    case .xbox360: loc("Riconosciuto da quasi tutti i giochi, con il percorso più corto (XInput). Scelta consigliata.")
    case .dualShock4: loc("Per i giochi che mostrano i tasti PlayStation e usano touchpad, barra luminosa e movimento.")
    case .dualSense: loc("Per i giochi con supporto DualSense: grilletti adattivi, touchpad e movimento.")
    }
  }
  var identity: UInt32 {
    switch self {
    case .xbox360: READY_IDENTITY_XBOX360.rawValue
    case .dualShock4: READY_IDENTITY_DUALSHOCK4.rawValue
    case .dualSense: READY_IDENTITY_DUALSENSE.rawValue
    }
  }
}

enum DeadzoneShape: Int, Codable, CaseIterable { case none, axial, radial, square }
enum ResponseCurve: Int, Codable, CaseIterable { case linear, squared, aggressive, wide }

/// How a stick feels: it belongs to the profile. Limits and meaning are those of the mapper.
struct StickTuning: Codable, Equatable {
  var shape = DeadzoneShape.radial
  var deadzone: Float = 0.1
  var antiDeadzone: Float = 0
  var scaled = true
  var smoothing = false
  var smoothingFactor: Float = 0.5
  var curve = ResponseCurve.linear
  var sensitivity: Float = 1
  var radialGain: Float = 1
  var outerDeadzone: Float = 0
  var naturalOuterCurve = true
  var angleSnapping: Float = 0
  var backlash: Float = 0
  var returnAggressiveness: Float = 0
  var angularFilter = false
  var angularFilterStrength: Float = 0.35
  var angularFilterAdaptive = true
  var bidirectional = false
  var bidirectionalStrength: Float = 0.9
  var bidirectionalAngular = false
  var bidirectionalAngularStrength: Float = 0.65
  var autoExpand = false

  init() {}
  init(from decoder: Decoder) throws {
    let c = try decoder.container(keyedBy: CodingKeys.self)
    self.init()
    shape = c.value(.shape, or: shape)
    deadzone = c.value(.deadzone, or: deadzone)
    antiDeadzone = c.value(.antiDeadzone, or: antiDeadzone)
    scaled = c.value(.scaled, or: scaled)
    smoothing = c.value(.smoothing, or: smoothing)
    smoothingFactor = c.value(.smoothingFactor, or: smoothingFactor)
    curve = c.value(.curve, or: curve)
    sensitivity = c.value(.sensitivity, or: sensitivity)
    radialGain = c.value(.radialGain, or: radialGain)
    outerDeadzone = c.value(.outerDeadzone, or: outerDeadzone)
    naturalOuterCurve = c.value(.naturalOuterCurve, or: naturalOuterCurve)
    angleSnapping = c.value(.angleSnapping, or: angleSnapping)
    backlash = c.value(.backlash, or: backlash)
    returnAggressiveness = c.value(.returnAggressiveness, or: returnAggressiveness)
    angularFilter = c.value(.angularFilter, or: angularFilter)
    angularFilterStrength = c.value(.angularFilterStrength, or: angularFilterStrength)
    angularFilterAdaptive = c.value(.angularFilterAdaptive, or: angularFilterAdaptive)
    bidirectional = c.value(.bidirectional, or: bidirectional)
    bidirectionalStrength = c.value(.bidirectionalStrength, or: bidirectionalStrength)
    bidirectionalAngular = c.value(.bidirectionalAngular, or: bidirectionalAngular)
    bidirectionalAngularStrength = c.value(.bidirectionalAngularStrength, or: bidirectionalAngularStrength)
    autoExpand = c.value(.autoExpand, or: autoExpand)
  }
}

/// What the wizard measured on one stick: it belongs to the physical controller.
struct StickCalibration: Codable, Equatable {
  var centerCalibrated = false, circularityCalibrated = false
  var centerX: Float = 128, centerY: Float = 128
  var centerBiasX: Float = 0, centerBiasY: Float = 0
  var minX = 0, maxX = 255, minY = 0, maxY = 255
  /// 360 radii, or empty when never measured.
  var map = [Float]()
  /// 360 flags, or empty (old mapper profiles have none).
  var mapFilled = [Bool]()
  var flickCalibrated = false, flickAngularCalibrated = false
  var flickQuality: Float = 0
  var outbound = [Float](), inbound = [Float]()
  var angularOutbound = [Float](), angularInbound = [Float]()

  init() {}
  init(from decoder: Decoder) throws {
    let c = try decoder.container(keyedBy: CodingKeys.self)
    self.init()
    centerCalibrated = c.value(.centerCalibrated, or: false)
    circularityCalibrated = c.value(.circularityCalibrated, or: false)
    centerX = c.value(.centerX, or: centerX); centerY = c.value(.centerY, or: centerY)
    centerBiasX = c.value(.centerBiasX, or: 0); centerBiasY = c.value(.centerBiasY, or: 0)
    minX = c.value(.minX, or: 0); maxX = c.value(.maxX, or: 255)
    minY = c.value(.minY, or: 0); maxY = c.value(.maxY, or: 255)
    map = c.value(.map, or: []); mapFilled = c.value(.mapFilled, or: [])
    flickCalibrated = c.value(.flickCalibrated, or: false)
    flickAngularCalibrated = c.value(.flickAngularCalibrated, or: false)
    flickQuality = c.value(.flickQuality, or: 0)
    outbound = c.value(.outbound, or: []); inbound = c.value(.inbound, or: [])
    angularOutbound = c.value(.angularOutbound, or: []); angularInbound = c.value(.angularInbound, or: [])
    if map.count != Int(READY_STICK_MAP) { map = []; circularityCalibrated = false }
    if mapFilled.count != Int(READY_STICK_MAP) { mapFilled = [] }
  }

  var hasMap: Bool { circularityCalibrated && !map.isEmpty }
  var isNeutral: Bool { self == StickCalibration() }
}

struct ControllerCalibration: Codable, Equatable {
  var left = StickCalibration(), right = StickCalibration()
  /// Name and family of the pad, so that the list stays readable when it is away.
  var controller = ""
  var family = ControllerFamily.generic
  var date: Date?

  var isNeutral: Bool { left.isNeutral && right.isNeutral }
  subscript(stick: Int) -> StickCalibration {
    get { stick == 0 ? left : right }
    set { if stick == 0 { left = newValue } else { right = newValue } }
  }
}

/// A named set of preferences for one family of controllers.
struct ControllerProfile: Codable, Equatable, Identifiable {
  static let noButton: UInt8 = 255

  var id = UUID()
  var name: String
  var family: ControllerFamily
  var identity = VirtualController.xbox360
  var raw = false
  var left = StickTuning(), right = StickTuning()
  var triggerDeadzone: [Float] = [0, 0]
  var triggerRange: [Float] = [1, 1]
  /// Physical button bit → bus button bit, only the ones that differ; 255 is "none".
  var remap = [Int: UInt8]()
  var rumble: Float = 1
  var adaptiveTriggers = true
  var lightbarFromGame = true
  var lightbar: [UInt8] = [0, 64, 255]
  var motion = true
  var touchpad = true
  /// Calibration that came with an imported file. A controller uses it only
  /// while it has none of its own.
  var importedCalibration: ControllerCalibration?

  init(name: String, family: ControllerFamily) { self.name = name; self.family = family }

  init(from decoder: Decoder) throws {
    let c = try decoder.container(keyedBy: CodingKeys.self)
    self.init(name: c.value(.name, or: loc("Profilo")), family: c.value(.family, or: .generic))
    id = c.value(.id, or: id)
    identity = c.value(.identity, or: identity)
    raw = c.value(.raw, or: raw)
    left = c.value(.left, or: left); right = c.value(.right, or: right)
    triggerDeadzone = c.value(.triggerDeadzone, or: triggerDeadzone)
    triggerRange = c.value(.triggerRange, or: triggerRange)
    if triggerDeadzone.count != 2 { triggerDeadzone = [0, 0] }
    if triggerRange.count != 2 { triggerRange = [1, 1] }
    remap = c.value(.remap, or: remap)
    rumble = c.value(.rumble, or: rumble)
    adaptiveTriggers = c.value(.adaptiveTriggers, or: adaptiveTriggers)
    lightbarFromGame = c.value(.lightbarFromGame, or: lightbarFromGame)
    lightbar = c.value(.lightbar, or: lightbar)
    if lightbar.count != 3 { lightbar = [0, 64, 255] }
    motion = c.value(.motion, or: motion)
    touchpad = c.value(.touchpad, or: touchpad)
    importedCalibration = c.value(.importedCalibration, or: nil)
  }

  subscript(stick: Int) -> StickTuning {
    get { stick == 0 ? left : right }
    set { if stick == 0 { left = newValue } else { right = newValue } }
  }

  /// Every setting as a new profile has it; name, identifier and calibration stay.
  mutating func reset() {
    var fresh = ControllerProfile(name: name, family: family)
    fresh.id = id
    fresh.importedCalibration = importedCalibration
    self = fresh
  }

  /// The configuration of the service: this profile on a controller with CALIBRATION.
  func configuration(calibration: ControllerCalibration?) -> ready_controller_config {
    let measured = calibration.flatMap { $0.isNeutral ? nil : $0 } ?? importedCalibration
    var config = ready_controller_config()
    ready_controller_config_default(&config)
    config.identity = identity.identity
    config.raw = raw
    left.write(measured?.left ?? StickCalibration(), to: &config.left)
    right.write(measured?.right ?? StickCalibration(), to: &config.right)
    config.trigger_deadzone = (triggerDeadzone[0], triggerDeadzone[1])
    config.trigger_range = (triggerRange[0], triggerRange[1])
    withUnsafeMutableBytes(of: &config.remap) { raw in
      for bit in raw.indices { raw[bit] = remap[bit] ?? UInt8(bit) }
    }
    config.rumble = rumble
    config.adaptive_triggers = adaptiveTriggers
    config.lightbar_from_game = lightbarFromGame
    config.motion = motion
    config.touchpad = touchpad
    config.lightbar = (lightbar[0], lightbar[1], lightbar[2])
    return config
  }
}

extension StickTuning {
  fileprivate func write(_ calibration: StickCalibration, to settings: inout ready_stick_settings) {
    settings.center_calibrated = calibration.centerCalibrated
    settings.circularity_calibrated = calibration.circularityCalibrated
    settings.center_x = calibration.centerX; settings.center_y = calibration.centerY
    settings.center_bias_x = calibration.centerBiasX; settings.center_bias_y = calibration.centerBiasY
    settings.min_x = Int32(clamping: calibration.minX); settings.max_x = Int32(clamping: calibration.maxX)
    settings.min_y = Int32(clamping: calibration.minY); settings.max_y = Int32(clamping: calibration.maxY)
    settings.auto_calibrate = autoExpand
    copyArray(calibration.map, to: &settings.map)
    copyArray(calibration.mapFilled, to: &settings.map_filled)
    settings.map_filled_present = !calibration.mapFilled.isEmpty
    settings.mode = ready_deadzone_mode(UInt32(shape.rawValue))
    settings.deadzone = deadzone; settings.anti_deadzone = antiDeadzone
    settings.scaled = scaled
    settings.smoothing = smoothing; settings.smoothing_factor = smoothingFactor
    settings.curve = ready_curve(UInt32(curve.rawValue))
    settings.sensitivity = sensitivity; settings.radial_gain = radialGain
    settings.outer_deadzone = outerDeadzone; settings.natural_outer_curve = naturalOuterCurve
    settings.angle_snapping = angleSnapping; settings.backlash = backlash
    settings.return_aggressiveness = returnAggressiveness
    settings.angular_filter = angularFilter
    settings.angular_filter_strength = angularFilterStrength
    settings.angular_filter_adaptive = angularFilterAdaptive
    // As the mapper: a table that was never measured cannot be switched on.
    settings.bidirectional = bidirectional && calibration.flickCalibrated
    settings.bidirectional_calibrated = calibration.flickCalibrated
    settings.bidirectional_strength = bidirectionalStrength
    settings.bidirectional_angular = bidirectionalAngular && calibration.flickAngularCalibrated
    settings.bidirectional_angular_calibrated = calibration.flickAngularCalibrated
    settings.bidirectional_angular_strength = bidirectionalAngularStrength
    settings.bidirectional_quality = calibration.flickQuality
    copyArray(calibration.outbound, to: &settings.outbound)
    copyArray(calibration.inbound, to: &settings.inbound)
    copyArray(calibration.angularOutbound, to: &settings.angular_outbound)
    copyArray(calibration.angularInbound, to: &settings.angular_inbound)
    ready_stick_settings_normalize(&settings)
  }
}

extension StickCalibration {
  /// What the service learned, taken from its current settings.
  init(_ settings: ready_stick_settings) {
    self.init()
    centerCalibrated = settings.center_calibrated
    circularityCalibrated = settings.circularity_calibrated
    centerX = settings.center_x; centerY = settings.center_y
    centerBiasX = settings.center_bias_x; centerBiasY = settings.center_bias_y
    minX = Int(settings.min_x); maxX = Int(settings.max_x)
    minY = Int(settings.min_y); maxY = Int(settings.max_y)
    if circularityCalibrated {
      map = readArray(settings.map, as: Float.self)
      mapFilled = settings.map_filled_present ? readArray(settings.map_filled, as: Bool.self) : []
    }
    flickCalibrated = settings.bidirectional_calibrated
    flickAngularCalibrated = settings.bidirectional_angular_calibrated
    flickQuality = settings.bidirectional_quality
    if flickCalibrated {
      outbound = readArray(settings.outbound, as: Float.self)
      inbound = readArray(settings.inbound, as: Float.self)
    }
    if flickAngularCalibrated {
      angularOutbound = readArray(settings.angular_outbound, as: Float.self)
      angularInbound = readArray(settings.angular_inbound, as: Float.self)
    }
  }
}

/// C arrays arrive in Swift as tuples: these copy them by memory, zero filled.
func copyArray<T, Tuple>(_ values: [T], to tuple: inout Tuple) {
  withUnsafeMutableBytes(of: &tuple) { raw in
    raw.initializeMemory(as: UInt8.self, repeating: 0)
    values.withUnsafeBytes { source in
      guard source.count == raw.count else { return }
      raw.copyMemory(from: source)
    }
  }
}
func readArray<T, Tuple>(_ tuple: Tuple, as type: T.Type) -> [T] {
  withUnsafeBytes(of: tuple) { Array($0.bindMemory(to: T.self)) }
}

/// What is printed on the buttons. The service places every pad by position, so
/// only the words change; a pad needs no family of its own to have them.
enum ControllerLabels: Equatable {
  case dualSense, dualShock4, xbox, generic, nintendo

  init(_ family: ControllerFamily, vendor: UInt16 = 0) {
    switch family {
    case .dualSense: self = .dualSense
    case .dualShock4: self = .dualShock4
    case .xbox: self = .xbox
    case .generic: self = vendor == 0x057e ? .nintendo : .generic
    }
  }
  /// How the pad is called, in a sentence about its kind.
  var kind: String {
    switch self {
    case .dualSense: "DualSense"
    case .dualShock4: "DualShock 4"
    case .xbox: "Xbox"
    case .generic: loc("Controller generico")
    case .nintendo: "Nintendo Switch"
    }
  }
  var confirm: String { self == .dualSense || self == .dualShock4 ? loc("Croce") : self == .nintendo ? "B" : "A" }
  var back: String { self == .dualSense || self == .dualShock4 ? loc("Cerchio") : self == .nintendo ? "A" : "B" }
  var previousTab: String { self == .dualSense || self == .dualShock4 ? "L1" : self == .nintendo ? "L" : "LB" }
  var nextTab: String { self == .dualSense || self == .dualShock4 ? "R1" : self == .nintendo ? "R" : "RB" }
  var triggers: (left: String, right: String) {
    switch self {
    case .xbox: ("LT", "RT")
    case .nintendo: ("ZL", "ZR")
    default: (loc("Grilletto sinistro"), loc("Grilletto destro"))
    }
  }
}

/// One button of a controller as the interface names it.
struct ControllerButtonName: Equatable {
  let bit: Int
  let title: String

  static func all(_ family: ControllerFamily) -> [ControllerButtonName] { all(ControllerLabels(family)) }

  static func all(_ labels: ControllerLabels) -> [ControllerButtonName] {
    let play = labels == .dualSense || labels == .dualShock4, nintendo = labels == .nintendo
    func name(_ sony: String, _ switchPad: String, _ other: String) -> String { play ? sony : nintendo ? switchPad : other }
    var names: [(ready_input_button, String)] = [
      // Nintendo prints the letters the other way round.
      (READY_BUTTON_SOUTH, name(loc("Croce"), loc("B (in basso)"), "A")), (READY_BUTTON_EAST, name(loc("Cerchio"), loc("A (a destra)"), "B")),
      (READY_BUTTON_WEST, name(loc("Quadrato"), loc("Y (a sinistra)"), "X")), (READY_BUTTON_NORTH, name(loc("Triangolo"), loc("X (in alto)"), "Y")),
      (READY_BUTTON_L1, name("L1", "L", "LB")), (READY_BUTTON_R1, name("R1", "R", "RB")),
      (READY_BUTTON_L3, name("L3", loc("Clic leva sinistra"), loc("Clic leva sinistra"))),
      (READY_BUTTON_R3, name("R3", loc("Clic leva destra"), loc("Clic leva destra"))),
      (READY_BUTTON_UP, loc("Su")), (READY_BUTTON_DOWN, loc("Giù")),
      (READY_BUTTON_LEFT, loc("Sinistra")), (READY_BUTTON_RIGHT, loc("Destra")),
      (READY_BUTTON_START, name("Options", "+", loc("Menu"))),
      (READY_BUTTON_BACK, labels == .dualSense ? "Create" : name("Share", "−", loc("Vista"))),
      (READY_BUTTON_GUIDE, name(loc("Tasto PS"), "HOME", loc("Tasto Xbox"))),
    ]
    switch labels {
    case .dualSense:
      names += [(READY_BUTTON_TOUCHPAD, loc("Clic del touchpad")),
        (READY_BUTTON_MUTE, loc("Microfono")), (READY_BUTTON_PADDLE1, loc("Edge · posteriore destro")),
        (READY_BUTTON_PADDLE2, loc("Edge · posteriore sinistro")), (READY_BUTTON_PADDLE3, loc("Edge · Fn destro")),
        (READY_BUTTON_PADDLE4, loc("Edge · Fn sinistro"))]
    case .dualShock4: names.append((READY_BUTTON_TOUCHPAD, loc("Clic del touchpad")))
    case .nintendo: names.append((READY_BUTTON_SHARE, loc("Cattura")))
    case .xbox:
      names += [(READY_BUTTON_SHARE, loc("Condividi")), (READY_BUTTON_PADDLE1, loc("Paletta P1")),
        (READY_BUTTON_PADDLE2, loc("Paletta P2")), (READY_BUTTON_PADDLE3, loc("Paletta P3")), (READY_BUTTON_PADDLE4, loc("Paletta P4"))]
    case .generic: break
    }
    return names.map { ControllerButtonName(bit: $0.0.rawValue.trailingZeroBitCount, title: $0.1) }
  }

  /// What a game can receive, named as on the virtual controller.
  static func targets(_ identity: VirtualController) -> [ControllerButtonName] {
    let labels: ControllerLabels = identity == .xbox360 ? .generic : identity == .dualShock4 ? .dualShock4 : .dualSense
    return all(labels).filter { $0.bit < Int(READY_BUTTON_PADDLE1.rawValue.trailingZeroBitCount) }
  }
}

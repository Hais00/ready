// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import LauncherCore
import ReadyInput

/// The JSON profiles of the Windows mapper (DualSenseMapper, calibration_v2.json
/// and the Profiles folder), with its field names. Reading a file and writing it
/// back gives the same settings.
enum ControllerMapperFile {
  enum Failure: LocalizedError {
    case unreadable, notAProfile
    var errorDescription: String? {
      switch self {
      case .unreadable: loc("Il file non è un JSON leggibile.")
      case .notAProfile: loc("Il file non contiene un profilo del mapper o di Ready.")
      }
    }
  }
  static let maximumSize = 4 * 1024 * 1024
  /// Ready's own fields travel in this object; the mapper ignores it.
  private static let extensionKey = "Ready"

  static func read(_ data: Data, name: String) throws -> ControllerProfile {
    // .NET writes a byte order mark in some versions.
    let text = data.starts(with: [0xEF, 0xBB, 0xBF]) ? data.dropFirst(3) : data[...]
    guard text.count <= maximumSize,
      let root = (try? JSONSerialization.jsonObject(with: text)) as? [String: Any] else { throw Failure.unreadable }
    guard root["LeftStick"] is [String: Any] || root["LeftStickMode"] != nil
      || root["LeftStickDeadzone"] != nil else { throw Failure.notAProfile }
    var profile = ControllerProfile(name: name, family: family(root["ControllerType"]))
    if let own = root[extensionKey], JSONSerialization.isValidJSONObject(own),
      let bytes = try? JSONSerialization.data(withJSONObject: own),
      let saved = try? JSONDecoder().decode(ControllerProfile.self, from: bytes) {
      profile = saved
      profile.id = UUID()
      profile.name = name
      profile.importedCalibration = nil
      // Raw mode switches off a whole profile: only the person turns it on.
      profile.raw = false
    }
    var calibration = ControllerCalibration()
    calibration.family = profile.family
    for (stick, side) in ["Left", "Right"].enumerated() {
      let prefix = side + "Stick"
      let data = root[prefix] as? [String: Any] ?? [:]
      profile[stick] = tuning(root, prefix: prefix, data: data)
      calibration[stick] = measured(root, prefix: prefix, data: data)
    }
    if !calibration.isNeutral { profile.importedCalibration = calibration }
    return profile
  }

  static func write(_ profile: ControllerProfile, calibration: ControllerCalibration?) throws -> Data {
    let measured = calibration.flatMap { $0.isNeutral ? nil : $0 } ?? profile.importedCalibration
      ?? ControllerCalibration()
    var root = [String: Any]()
    for (stick, side) in ["Left", "Right"].enumerated() {
      let prefix = side + "Stick"
      let t = profile[stick], c = measured[stick]
      root[prefix] = [
        "CenterCalibrated": c.centerCalibrated, "CircularityCalibrated": c.circularityCalibrated,
        "CenterX": whole(c.centerX), "CenterY": whole(c.centerY),
        "CenterBiasX": number(c.centerBiasX), "CenterBiasY": number(c.centerBiasY),
        "MinX": c.minX, "MaxX": c.maxX, "MinY": c.minY, "MaxY": c.maxY, "AutoCalibrate": t.autoExpand,
        "Map": (c.map.isEmpty ? [Float](repeating: 0, count: Int(READY_STICK_MAP)) : c.map).map(number),
        "MapFilled": c.mapFilled,
      ] as [String: Any]
      let fields: [String: Any] = [
        "Mode": t.shape.rawValue, "Deadzone": number(t.deadzone), "AntiDeadzone": number(t.antiDeadzone),
        "Scaled": t.scaled, "Smoothing": t.smoothing, "SmoothingFactor": number(t.smoothingFactor),
        "Curve": t.curve.rawValue, "Sensitivity": number(t.sensitivity), "RadialGain": number(t.radialGain),
        "OuterDeadzone": number(t.outerDeadzone), "NaturalOuterCurve": t.naturalOuterCurve,
        "AngleSnapping": number(t.angleSnapping), "Backlash": number(t.backlash),
        "ReturnAggressiveness": number(t.returnAggressiveness), "AngularFilterEnabled": t.angularFilter,
        "AngularFilterStrength": number(t.angularFilterStrength), "AngularFilterAdaptive": t.angularFilterAdaptive,
        "BidirectionalEnabled": t.bidirectional, "BidirectionalLutCalibrated": c.flickCalibrated,
        "BidirectionalStrength": number(t.bidirectionalStrength),
        "BidirectionalAngularEnabled": t.bidirectionalAngular,
        "BidirectionalAngularLutCalibrated": c.flickAngularCalibrated,
        "BidirectionalAngularStrength": number(t.bidirectionalAngularStrength),
        "BidirectionalQuality": number(c.flickQuality),
        "BidirectionalOutboundLut": table(c.outbound, READY_STICK_GAIN_BINS),
        "BidirectionalInboundLut": table(c.inbound, READY_STICK_GAIN_BINS),
        "BidirectionalAngularOutboundLut": table(c.angularOutbound, READY_STICK_SECTORS),
        "BidirectionalAngularInboundLut": table(c.angularInbound, READY_STICK_SECTORS),
      ]
      for (key, value) in fields { root[prefix + key] = value }
    }
    root["ControllerType"] = ControllerFamily.allCases.firstIndex(of: profile.family) ?? 0
    // The precise centre of finer pads and everything the mapper has no field for.
    var own = profile
    own.importedCalibration = nil
    let encoder = JSONEncoder()
    root[extensionKey] = try JSONSerialization.jsonObject(with: encoder.encode(own))
    return try JSONSerialization.data(withJSONObject: root, options: [.prettyPrinted, .sortedKeys])
  }

  /// The mapper's enumeration has the order of ControllerFamily; text is accepted too.
  private static func family(_ value: Any?) -> ControllerFamily {
    if let index = (value as? NSNumber)?.intValue, ControllerFamily.allCases.indices.contains(index) {
      return ControllerFamily.allCases[index]
    }
    switch value as? String {
    case "DualShock4": return .dualShock4
    case "Xbox": return .xbox
    case "GenericHid": return .generic
    default: return .dualSense
    }
  }

  private static func tuning(_ root: [String: Any], prefix: String, data: [String: Any]) -> StickTuning {
    var t = StickTuning()
    func float(_ key: String, _ value: inout Float, _ range: ClosedRange<Float> = 0...1) {
      if let n = root[prefix + key] as? NSNumber, n.floatValue.isFinite {
        value = min(range.upperBound, max(range.lowerBound, n.floatValue))
      }
    }
    func flag(_ key: String, _ value: inout Bool) {
      if let n = root[prefix + key] as? NSNumber { value = n.boolValue }
    }
    func option<T: RawRepresentable & CaseIterable>(_ key: String, _ value: inout T) where T.RawValue == Int {
      if let n = root[prefix + key] as? NSNumber, let known = T(rawValue: n.intValue) { value = known }
      else if let name = root[prefix + key] as? String,
        let known = T.allCases.first(where: { "\($0)".caseInsensitiveCompare(name) == .orderedSame }) { value = known }
    }
    option("Mode", &t.shape); option("Curve", &t.curve)
    float("Deadzone", &t.deadzone); float("AntiDeadzone", &t.antiDeadzone); flag("Scaled", &t.scaled)
    flag("Smoothing", &t.smoothing); float("SmoothingFactor", &t.smoothingFactor)
    float("Sensitivity", &t.sensitivity, 0.25...5); float("RadialGain", &t.radialGain, 0.01...100)
    for (key, path) in [("Sensitivity", \StickTuning.sensitivity), ("RadialGain", \StickTuning.radialGain)] {
      // Zero or less means "not set" in the mapper.
      if let n = root[prefix + key] as? NSNumber, n.floatValue <= 0 { t[keyPath: path] = 1 }
    }
    float("OuterDeadzone", &t.outerDeadzone, 0...0.9); flag("NaturalOuterCurve", &t.naturalOuterCurve)
    float("AngleSnapping", &t.angleSnapping, 0...20); float("Backlash", &t.backlash, 0...0.2)
    float("ReturnAggressiveness", &t.returnAggressiveness, -1...1)
    flag("AngularFilterEnabled", &t.angularFilter); float("AngularFilterStrength", &t.angularFilterStrength)
    flag("AngularFilterAdaptive", &t.angularFilterAdaptive)
    flag("BidirectionalEnabled", &t.bidirectional); float("BidirectionalStrength", &t.bidirectionalStrength)
    flag("BidirectionalAngularEnabled", &t.bidirectionalAngular)
    float("BidirectionalAngularStrength", &t.bidirectionalAngularStrength)
    if let n = data["AutoCalibrate"] as? NSNumber { t.autoExpand = n.boolValue }
    return t
  }

  /// CalibrationConfig.ApplyToCalibrator and ApplyBidirectionalToProcessor: which parts of a file count as measured.
  private static func measured(_ root: [String: Any], prefix: String, data: [String: Any]) -> StickCalibration {
    var c = StickCalibration()
    func float(_ key: String, _ fallback: Float) -> Float {
      guard let n = (data[key] as? NSNumber)?.floatValue, n.isFinite else { return fallback }
      return n
    }
    func flag(_ value: Any?) -> Bool { (value as? NSNumber)?.boolValue ?? false }
    func floats(_ value: Any?, _ count: Int32) -> [Float] {
      let values = (value as? [NSNumber] ?? []).map(\.floatValue)
      return values.count == Int(count) && values.allSatisfy(\.isFinite) && values.contains { abs($0) > 0.0001 } ? values : []
    }
    // The limits of ready_stick_settings_normalize, so that the page shows what is in use.
    func limited(_ key: String, _ fallback: Float, _ range: ClosedRange<Float>) -> Float {
      min(range.upperBound, max(range.lowerBound, float(key, fallback)))
    }
    let x = limited("CenterX", 128, 0...255), y = limited("CenterY", 128, 0...255)
    let biasX = limited("CenterBiasX", 0, -0.25...0.25), biasY = limited("CenterBiasY", 0, -0.25...0.25)
    if flag(data["CenterCalibrated"]) || x != 128 || y != 128 || abs(biasX) > 0.0001 || abs(biasY) > 0.0001 {
      c.centerCalibrated = true
      c.centerX = x; c.centerY = y; c.centerBiasX = biasX; c.centerBiasY = biasY
    }
    // Finite is not enough: Int(1e30) stops the program.
    func raw(_ key: String, _ fallback: Float) -> Int { Int(limited(key, fallback, 0...255)) }
    c.minX = raw("MinX", 0); c.maxX = raw("MaxX", 255)
    c.minY = raw("MinY", 0); c.maxY = raw("MaxY", 255)
    let map = floats(data["Map"], READY_STICK_MAP)
    let filled = (data["MapFilled"] as? [NSNumber] ?? []).map(\.boolValue)
    let hasFilled = filled.count == Int(READY_STICK_MAP)
    if !map.isEmpty, flag(data["CircularityCalibrated"])
      || (hasFilled ? filled.contains(true) : map.contains { abs($0 - 64) > 0.01 }) {
      c.circularityCalibrated = true
      c.map = map
      c.mapFilled = hasFilled ? filled : []
    }
    let quality = (root[prefix + "BidirectionalQuality"] as? NSNumber)?.floatValue ?? 0
    let out = floats(root[prefix + "BidirectionalOutboundLut"], READY_STICK_GAIN_BINS)
    let back = floats(root[prefix + "BidirectionalInboundLut"], READY_STICK_GAIN_BINS)
    if !out.isEmpty, !back.isEmpty, flag(root[prefix + "BidirectionalLutCalibrated"]) || quality > 0.001 {
      c.flickCalibrated = true; c.outbound = out; c.inbound = back
    }
    let angularOut = floats(root[prefix + "BidirectionalAngularOutboundLut"], READY_STICK_SECTORS)
    let angularIn = floats(root[prefix + "BidirectionalAngularInboundLut"], READY_STICK_SECTORS)
    if !angularOut.isEmpty, !angularIn.isEmpty,
      flag(root[prefix + "BidirectionalAngularLutCalibrated"]) || quality > 0.001 {
      c.flickAngularCalibrated = true; c.angularOutbound = angularOut; c.angularInbound = angularIn
    }
    if c.flickCalibrated || c.flickAngularCalibrated, quality.isFinite { c.flickQuality = min(1, max(0, quality)) }
    return c
  }

  private static func whole(_ value: Float) -> Int { value.isFinite ? Int(min(255, max(0, value)).rounded()) : 128 }
  private static func table(_ values: [Float], _ count: Int32) -> [NSNumber] {
    (values.isEmpty ? [Float](repeating: 0, count: Int(count)) : values).map(number)
  }
  /// The shortest text that reads back as the same Float (0.1, not 0.10000000149).
  private static func number(_ value: Float) -> NSNumber {
    NSDecimalNumber(string: value.isFinite ? "\(value)" : "0", locale: Locale(identifier: "en_US_POSIX"))
  }
}

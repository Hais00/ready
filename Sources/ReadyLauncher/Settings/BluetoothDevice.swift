// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import LauncherCore

/// One device as the Bluetooth popover shows it.
struct BluetoothDevice: Equatable {
  /// In the order of the list of nearby devices.
  enum Kind: Int { case controller, audio, keyboard, mouse, phone, computer, other }

  /// The address, as twelve hexadecimal digits. Never shown, logged or saved.
  let id: String
  /// From the device itself: plain text, short, without control characters.
  /// Empty when the device did not say one.
  let name: String
  var kind = Kind.other
  var paired = false
  var connected = false
  var battery: BluetoothBattery?

  init(id: String, name: String, kind: Kind = .other, paired: Bool = false, connected: Bool = false,
       battery: BluetoothBattery? = nil) {
    self.id = Self.address(id) ?? ""
    self.name = Self.clean(name)
    self.kind = kind
    self.paired = paired
    self.connected = connected
    self.battery = battery
  }

  static let longestName = 40

  /// A name comes from any device in range: it can hold line breaks, marks that
  /// reverse the text around it, or hundreds of combining accents.
  static func clean(_ name: String) -> String {
    var kept = String.UnicodeScalarView(), accents = 0
    for scalar in name.unicodeScalars.prefix(512) {
      switch scalar.properties.generalCategory {
      case .control, .format, .surrogate, .privateUse, .unassigned, .lineSeparator, .paragraphSeparator, .spaceSeparator:
        // The joiner of an emoji is the one invisible character of a normal name.
        if scalar == "\u{200D}", kept.last?.properties.isEmoji == true || kept.last == "\u{FE0F}" { kept.append(scalar) }
        else if kept.last != " " { kept.append(" ") }
        accents = 0
      case .nonspacingMark, .enclosingMark, .spacingMark:
        accents += 1
        if accents < 3 { kept.append(scalar) }
      default:
        kept.append(scalar)
        accents = 0
      }
    }
    let text = String(kept).trimmingCharacters(in: .whitespaces)
    guard text.count > longestName else { return text }
    return text.prefix(longestName - 1).trimmingCharacters(in: .whitespaces) + "…"
  }

  /// The forms macOS writes ("aa-bb-…", "AA:BB:…") are one address.
  static func address(_ text: String) -> String? {
    let digits = text.lowercased().filter { $0 != "-" && $0 != ":" }
    return digits.utf8.count == 12 && digits.allSatisfy(\.isHexDigit) ? digits : nil
  }

  /// Connected, then paired, then nearby with controllers and audio first. Two
  /// of a kind keep the order in which they were found.
  static func sorted(paired: [BluetoothDevice], nearby: [BluetoothDevice]) -> (paired: [BluetoothDevice], nearby: [BluetoothDevice]) {
    let known = paired.filter { !$0.id.isEmpty }.sorted {
      if $0.connected != $1.connected { return $0.connected }
      let order = $0.label.localizedStandardCompare($1.label)
      return order == .orderedSame ? $0.id < $1.id : order == .orderedAscending
    }
    let ids = Set(known.map(\.id))
    let found = nearby.filter { !$0.name.isEmpty && !$0.id.isEmpty && !ids.contains($0.id) }.enumerated()
      .sorted { ($0.element.kind.rawValue, $0.offset) < ($1.element.kind.rawValue, $1.offset) }
    return (known, found.map(\.element))
  }

  /// A paired device stays in the list also without a name. A nearby one does not.
  var label: String { name.isEmpty ? loc("Dispositivo senza nome") : name }
}

extension BluetoothDevice.Kind {
  /// The class a device declares. One that uses only Bluetooth Low Energy, as an
  /// Xbox controller does, has none: there the name tells.
  init(major: UInt32, minor: UInt32, name: String) {
    switch major {
    case 1: self = .computer
    case 2: self = .phone
    case 4: self = minor == 0x12 ? .controller : .audio
    case 5 where minor & 0xF == 1 || minor & 0xF == 2: self = .controller
    case 5 where minor & 0x10 != 0: self = .keyboard
    case 5 where minor & 0x20 != 0: self = .mouse
    default: self = Self(name: name)
    }
  }

  init(name: String) {
    let name = name.lowercased()
    func has(_ words: String...) -> Bool { words.contains(where: name.contains) }
    if has("headset", "headphone", "earbud", "airpods", "buds", "speaker", "soundbar", "cuffie") { self = .audio }
    else if has("controller", "gamepad", "joy-con", "dualsense", "dualshock", "8bitdo") { self = .controller }
    else if has("keyboard", "tastiera") { self = .keyboard }
    else if has("mouse", "trackpad") { self = .mouse }
    else { self = .other }
  }

  var title: String {
    switch self {
    case .controller: return loc("Controller")
    case .audio: return loc("Dispositivo audio")
    case .keyboard: return loc("Tastiera")
    case .mouse: return loc("Mouse")
    case .phone: return loc("Telefono")
    case .computer: return loc("Computer")
    case .other: return loc("Altro dispositivo")
    }
  }

  var symbol: String {
    switch self {
    case .controller: return "gamecontroller.fill"
    case .audio: return "headphones"
    case .keyboard: return "keyboard.fill"
    case .mouse: return "computermouse.fill"
    case .phone: return "iphone"
    case .computer: return "laptopcomputer"
    case .other: return HeaderGlyph.bluetooth
    }
  }
}

/// Percentages. Earphones have one for each side and one for the case.
struct BluetoothBattery: Equatable {
  var main: Int?, left: Int?, right: Int?, box: Int?

  /// The one that runs out first.
  var level: Int? { main ?? [left, right].compactMap { $0 }.min() }
  var isEmpty: Bool { level == nil && box == nil }

  var details: String {
    if left == nil && right == nil && box == nil { return level.map { loc("Batteria %1$@%", String($0)) } ?? "" }
    return [left.map { loc("Sinistro %1$@%", String($0)) }, right.map { loc("Destro %1$@%", String($0)) },
            main.map { loc("Batteria %1$@%", String($0)) }, box.map { loc("Custodia %1$@%", String($0)) }]
      .compactMap { $0 }.joined(separator: " · ")
  }

  /// "80%" or 80.
  static func percent(_ value: Any?) -> Int? {
    let number = (value as? Int) ?? (value as? String).flatMap { Int($0.trimmingCharacters(in: CharacterSet(charactersIn: " %"))) }
    return number.flatMap { (0...100).contains($0) ? $0 : nil }
  }
}

/// What `system_profiler -json SPBluetoothDataType` says about each device. It
/// has the batteries, and the type of the devices without a class.
enum BluetoothReport {
  struct Entry: Equatable { var kind: BluetoothDevice.Kind?; var battery: BluetoothBattery? }

  static func parse(_ data: Data) -> [String: Entry] {
    guard let root = try? JSONSerialization.jsonObject(with: data) as? [String: Any],
          let sections = root["SPBluetoothDataType"] as? [[String: Any]] else { return [:] }
    var result = [String: Entry]()
    for section in sections {
      for list in ["device_connected", "device_not_connected"] {
        for item in section[list] as? [[String: Any]] ?? [] {
          for case let values as [String: Any] in item.values {
            guard let id = (values["device_address"] as? String).flatMap(BluetoothDevice.address) else { continue }
            func level(_ key: String) -> Int? { BluetoothBattery.percent(values["device_batteryLevel" + key]) }
            let battery = BluetoothBattery(main: level("Main"), left: level("Left"), right: level("Right"), box: level("Case"))
            result[id] = Entry(kind: (values["device_minorType"] as? String).flatMap(kind), battery: battery.isEmpty ? nil : battery)
          }
        }
      }
    }
    return result
  }

  private static func kind(_ type: String) -> BluetoothDevice.Kind? {
    switch type {
    case "Joystick": return .controller
    case "Phone", "Smartphone": return .phone
    case "Desktop", "Laptop", "Computer": return .computer
    default:
      let kind = BluetoothDevice.Kind(name: type) // "Gamepad", "Headphones", "Magic Trackpad"
      return kind == .other ? nil : kind
    }
  }
}

extension ControllerDevice {
  /// The input service files a pad under a hash of its address.
  func isBluetooth(address id: String) -> Bool {
    guard let id = BluetoothDevice.address(id), let value = UInt64(id, radix: 16) else { return false }
    var hash: UInt64 = 0xcbf2_9ce4_8422_2325
    for shift in stride(from: 40, through: 0, by: -8) { hash = (hash ^ (value >> UInt64(shift)) & 0xFF) &* 0x100_0000_01b3 }
    return key.hasSuffix(String(format: "-%016llx", hash))
  }
}

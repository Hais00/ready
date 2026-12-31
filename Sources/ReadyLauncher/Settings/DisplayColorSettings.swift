// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import LauncherCore

/// Preferences describe a request for the next library lease. Keep them
/// separate from the owner's reported pixel format and driver controls.
struct DisplayColorSettings: Equatable {
  enum Control: String, CaseIterable {
    case hdr = "READY_DISPLAY_HDR"
    case depth = "READY_DISPLAY_DEPTH"
    case gamut = "READY_DISPLAY_GAMUT"
    case dither = "READY_DISPLAY_DITHER"

    var choices: [(Int, String)] {
      switch self {
      case .hdr: [(0, loc("Disattivato")), (1, loc("Automatico")), (2, "HDR10")]
      case .depth: [(0, loc("Automatico")), (8, "8 bit"), (10, "10 bit"), (12, "12 bit")]
      case .gamut: [(0, loc("Automatico")), (1, "sRGB"), (2, "Display P3"), (3, "BT.2020")]
      case .dither: [(1, loc("Automatico")), (0, loc("Disattivato"))]
      }
    }

    var key: String { "ready.display.color." + rawValue }
    var title: String {
      switch self {
      case .hdr: "HDR"
      case .depth: loc("Profondità colore")
      case .gamut: loc("Spazio colore")
      case .dither: "Dithering"
      }
    }

    func read(from environment: [String: String], defaults: UserDefaults) -> Int {
      let value: Int?
      if let override = environment[rawValue] {
        value = Int(override)
      } else if let saved = defaults.object(forKey: key) as? Int {
        value = saved
      } else if self == .hdr && defaults.bool(forKey: EngineVideoOutput.hdrKey) {
        value = 1 // Previous releases stored HDR as a Boolean.
      } else {
        value = nil
      }
      return choices.first { $0.0 == value }?.0 ?? choices[0].0
    }

    func save(_ value: Int, defaults: UserDefaults = .standard) {
      guard choices.contains(where: { $0.0 == value }) else { return }
      defaults.set(value, forKey: key)
    }
  }

  private let values: [Control: Int]
  init(environment: [String: String], defaults: UserDefaults = .standard) {
    values = Dictionary(uniqueKeysWithValues: Control.allCases.map { ($0, $0.read(from: environment, defaults: defaults)) })
  }

  subscript(_ control: Control) -> Int { values[control]! }

  func apply(to environment: inout [String: String]) {
    for (control, value) in values { environment[control.rawValue] = String(value) }
  }
}

extension DisplayOutputInventory {
  var activeColor: ReadyWebDisplay {
    guard let bits = frameBits, bits == 8 || bits == 10, let gamut = colorSpace, (1...3).contains(gamut) else {
      return hdr == true ? .hdr10 : .native
    }
    return ReadyWebDisplay(depth: UInt32(bits), space: UInt32(gamut), hdr: hdr == true && bits == 10 && gamut == 3)
  }

  var colorSummary: String? {
    guard let frameBits, [8, 10].contains(frameBits) else { return nil }
    let space = DisplayColorSettings.Control.gamut.choices.first { $0.0 == colorSpace }?.1 ?? "sRGB"
    var fields = [loc("Immagine a %1$@ bit", String(frameBits)), space, hdr == true ? "HDR10" : "SDR"]
    let flags = colorFlags ?? 0
    if let request = linkRequest, [8, 10, 12].contains(request), flags & 1 != 0 {
      fields.append(loc("Limite del driver a %1$@ bit", String(request)))
    } else if let request = linkRequest, [8, 10, 12].contains(request), flags & 2 != 0 {
      fields.append(loc("Segnale richiesto a %1$@ bit", String(request)))
    } else {
      fields.append(loc("Segnale gestito dal driver"))
    }
    if flags & 4 != 0 { fields.append(loc("Modalità di compatibilità")) }
    return fields.joined(separator: " · ")
  }
}

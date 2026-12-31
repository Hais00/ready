// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import LauncherCore

/// Which GPU a Windows game uses with the in-process engine (Opzioni del gioco › Grafica), per profile
/// and game. The engine selects an external GPU by PCI vendor: two cards of the same vendor are one choice.
enum EngineGPUChoice: Equatable {
  /// The external GPU OpenPCI offers when one is attached, else the Apple GPU (the engine decides at launch).
  case automatic
  /// Always the Apple GPU, even with an external GPU attached.
  case apple
  /// This external GPU vendor. While none of its cards is attached the game uses the other external GPU;
  /// with no external GPU at all the launch fails, it does not fall back to the Apple GPU.
  case external(vendorID: UInt32)

  init?(stored: String) {
    switch stored {
    case "auto": self = .automatic
    case "apple": self = .apple
    default:
      guard stored.hasPrefix("pci:"), let vendor = UInt32(stored.dropFirst(4), radix: 16) else { return nil }
      self = .external(vendorID: vendor)
    }
  }

  var stored: String {
    switch self {
    case .automatic: return "auto"
    case .apple: return "apple"
    case .external(let vendor): return String(format: "pci:%04x", vendor)
    }
  }

  private static func key(profile: UUID, gameID: String) -> String {
    "engineGPU." + profile.uuidString + "." + gameID
  }

  static func load(profile: UUID, gameID: String) -> EngineGPUChoice {
    UserDefaults.standard.string(forKey: key(profile: profile, gameID: gameID)).flatMap(EngineGPUChoice.init(stored:))
      ?? .automatic
  }

  func save(profile: UUID, gameID: String) {
    let key = Self.key(profile: profile, gameID: gameID)
    if self == .automatic { UserDefaults.standard.removeObject(forKey: key) }
    else { UserDefaults.standard.set(stored, forKey: key) }
  }

  /// The cards the engine has a driver for.
  static func supported(_ devices: [ExternalGPUDeviceInfo]) -> [ExternalGPUDeviceInfo] {
    devices.filter { $0.vendorID == 0x10de || $0.vendorID == 0x1002 }
  }

  /// The engine's switches: READY_WINE_GPU (auto by default, 0 = none, 1 = required) and
  /// READY_LINUX_GPU_VENDOR (which external GPU). Values already in the environment win.
  func apply(to environment: inout [String: String],
             devices: [ExternalGPUDeviceInfo] = ExternalGPUMonitor.connectedHardware()) {
    switch self {
    case .automatic:
      break
    case .apple:
      if environment["READY_WINE_GPU"] == nil { environment["READY_WINE_GPU"] = "0" }
    case .external(let vendor):
      if environment["READY_WINE_GPU"] == nil { environment["READY_WINE_GPU"] = "1" }
      if environment["READY_LINUX_GPU_VENDOR"] == nil {
        let attached = Self.supported(devices).map(\.vendorID)
        environment["READY_LINUX_GPU_VENDOR"] = String(format: "%04x", attached.contains(vendor) ? vendor : attached.first ?? vendor)
      }
    }
  }
}

/// One selectable GPU in the game options.
struct EngineGPUOption: Equatable {
  let choice: EngineGPUChoice
  let title: String
  let detail: String

  /// Automatic, Apple, then each attached external GPU vendor (named after its first card).
  static func available(devices: [ExternalGPUDeviceInfo], residentID: UInt64? = nil) -> [EngineGPUOption] {
    let resident = devices.first { $0.pciRegistryID == residentID }
    let automatic = resident.map { loc("Monitor esterno · %1$@", "\(ExternalGPUDescription($0).name)") }
      ?? loc("La GPU esterna se è collegata, altrimenti la GPU Apple.")
    var options = [
      EngineGPUOption(choice: .automatic, title: loc("Automatica"),
                      detail: automatic),
      EngineGPUOption(choice: .apple, title: loc("GPU Apple"),
                      detail: loc("Usa la GPU Apple anche con una GPU esterna collegata.")),
    ]
    var seen = Set<UInt32>()
    for device in devices where seen.insert(device.vendorID).inserted {
      let vendor = device.vendorID == 0x10de ? "NVIDIA" : device.vendorID == 0x1002 ? "AMD" : String(format: "PCI %04x", device.vendorID)
      let sameVendor = devices.filter { $0.vendorID == device.vendorID }.map(ExternalGPUDescription.init)
      let active = resident?.vendorID == device.vendorID
      let description = active ? resident.map(ExternalGPUDescription.init) ?? sameVendor[0] : sameVendor[0]
      // "NVIDIA GeForce RTX 2080 Ti", "AMD Radeon RX Vega 56/64": the marketing name already says the vendor
      // for NVIDIA/AMD-branded names that start with it.
      let title = description.name.hasPrefix(vendor) ? description.name : vendor + " " + description.name
      var detail = description.board.map { loc("GPU esterna · %1$@", "\($0)") } ?? loc("GPU esterna")
      if active {
        detail += " · " + loc("In uso per la libreria sul monitor esterno.")
      } else {
        detail += sameVendor.count > 1
          ? " · " + loc("%1$@ schede %2$@ collegate. Usa la prima disponibile.", "\(sameVendor.count)", vendor)
          : ". " + loc("Se non è collegata, il gioco usa un'altra GPU esterna.")
      }
      options.append(EngineGPUOption(choice: .external(vendorID: device.vendorID), title: title, detail: detail))
    }
    return options
  }

  /// The saved choice when its GPU is not attached right now, so it stays visible and selectable.
  static func unavailable(_ choice: EngineGPUChoice, devices: [ExternalGPUDeviceInfo] = []) -> EngineGPUOption? {
    guard case .external(let vendor) = choice else { return nil }
    let name = vendor == 0x10de ? "NVIDIA" : vendor == 0x1002 ? "AMD" : String(format: "PCI %04x", vendor)
    return EngineGPUOption(choice: choice, title: loc("%1$@ · non collegata", name),
                           detail: EngineGPUChoice.supported(devices).first.map {
                             loc("GPU esterna scelta per questo gioco. Finché non è collegata, il gioco usa %1$@.", ExternalGPUDescription($0).name)
                           } ?? loc("GPU esterna scelta per questo gioco. Collegala per giocare, o scegli un'altra GPU."))
  }
}

/// macOS and Wine may have different renderers and different cards for the same title.
/// Remember the model and port as well as the current registry ID, which changes
/// after a restart. Never silently substitute a different card of the same vendor.
enum NativeGPUChoice: Codable, Equatable {
  case automatic
  case apple
  case external(vendorID: UInt32, registryID: UInt64)

  private struct Saved: Codable {
    let choice: NativeGPUChoice
    let port: String?
  }

  private static func key(_ profile: UUID, _ gameID: String) -> String {
    "nativeGPU." + profile.uuidString + "." + gameID
  }

  static func load(profile: UUID, gameID: String, defaults: UserDefaults = .standard,
                   devices: @autoclosure () -> [ExternalGPUDeviceInfo] = ExternalGPUMonitor.connectedHardware()) -> Self {
    guard let data = defaults.data(forKey: key(profile, gameID)),
          let saved = try? JSONDecoder().decode(Saved.self, from: data) else { return .automatic }
    guard case .external(let vendor, let id) = saved.choice, let port = saved.port else { return saved.choice }
    let candidates = EngineGPUChoice.supported(devices()).filter { $0.vendorID == vendor }
    if let match = candidates.first(where: { DisplayOutputConfiguration.key(for: $0) == port }) {
      return .external(vendorID: vendor, registryID: match.pciRegistryID)
    }
    // A previous registry ID may now belong to a different device.
    return candidates.contains(where: { $0.pciRegistryID == id })
      ? .external(vendorID: vendor, registryID: 0) : saved.choice
  }

  func save(profile: UUID, gameID: String, defaults: UserDefaults = .standard,
            devices: @autoclosure () -> [ExternalGPUDeviceInfo] = ExternalGPUMonitor.connectedHardware()) {
    let key = Self.key(profile, gameID)
    if self == .automatic { defaults.removeObject(forKey: key); return }
    var port: String?
    if case .external(let vendor, let id) = self {
      guard let card = EngineGPUChoice.supported(devices()).first(where: {
        $0.vendorID == vendor && $0.pciRegistryID == id && id != 0
      }) else { return }
      port = DisplayOutputConfiguration.key(for: card)
    }
    if let data = try? JSONEncoder().encode(Saved(choice: self, port: port)) { defaults.set(data, forKey: key) }
  }
}

struct NativeGPUOption: Equatable {
  let choice: NativeGPUChoice
  let title: String
  let detail: String

  static func available(devices: [ExternalGPUDeviceInfo], saved: NativeGPUChoice) -> [Self] {
    var options = [
      Self(choice: .automatic, title: loc("Automatica"),
           detail: loc("Usa una GPU esterna per i giochi Metal compatibili, altrimenti la GPU Apple.")),
      Self(choice: .apple, title: loc("GPU Apple"),
           detail: loc("Usa la GPU Apple anche con una GPU esterna collegata.")),
    ]
    var seen = Set<UInt64>()
    for card in EngineGPUChoice.supported(devices) where card.pciRegistryID != 0 && seen.insert(card.pciRegistryID).inserted {
      let description = ExternalGPUDescription(card)
      let vendor = card.vendorID == 0x10de ? "NVIDIA" : "AMD"
      let title = description.name.hasPrefix(vendor) ? description.name : vendor + " " + description.name
      let detail = [loc("GPU esterna"), description.board, "PCI \(card.pciBus) · \(card.pciSlot)"].compactMap { $0 }.joined(separator: " · ")
      options.append(Self(choice: .external(vendorID: card.vendorID, registryID: card.pciRegistryID),
                          title: title, detail: detail))
    }
    if case .external(let vendor, _) = saved, !options.contains(where: { $0.choice == saved }) {
      options.append(Self(choice: saved, title: loc("%1$@ · non collegata", vendor == 0x10de ? "NVIDIA" : "AMD"),
                          detail: loc("GPU esterna scelta per questo gioco. Collegala per giocare, o scegli un'altra GPU.")))
    }
    return options
  }
}

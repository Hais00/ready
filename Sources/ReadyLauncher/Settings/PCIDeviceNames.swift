// SPDX-License-Identifier: GPL-3.0-only
import Foundation

/// Names of PCI devices from the PCI ID Project's database (Resources/OpenPCI/pci.ids, bundled under
/// ReadySupport). macOS gives an external GPU without a macOS driver no model name, only its IDs.
final class PCIDeviceNames: @unchecked Sendable {
  static let shared = PCIDeviceNames()

  struct Name: Equatable {
    /// Marketing name: "GeForce RTX 2080 Ti", "Radeon RX Vega 56/64".
    let product: String
    /// The board maker and model when the database knows the subsystem: "MSI RTX 2080 Ti GAMING X TRIO".
    let board: String?
  }

  private var vendors: [UInt32: String] = [:]
  private var devices: [UInt64: String] = [:]
  private var subsystems: [String: String] = [:]
  private var loaded = false
  private let lock = NSLock()

  /// The bundled copy, else the checkout's when Ready runs from source.
  private static func databaseURL() -> URL? {
    var candidates: [URL] = []
    if let resources = Bundle.main.resourceURL {
      candidates.append(resources.appendingPathComponent("ReadySupport/Resources/OpenPCI/pci.ids"))
    }
    if let project = ProcessInfo.processInfo.environment["READY_PROJECT_ROOT"], !project.isEmpty {
      candidates.append(URL(fileURLWithPath: project).appendingPathComponent("Resources/OpenPCI/pci.ids"))
    }
    return candidates.first { FileManager.default.isReadableFile(atPath: $0.path) }
  }

  private func load() {
    guard !loaded else { return }
    loaded = true
    guard let url = Self.databaseURL(), let data = try? Data(contentsOf: url),
      let text = String(data: data, encoding: .utf8) ?? String(data: data, encoding: .isoLatin1) else { return }
    var vendor: UInt32?
    var device: UInt32?
    for line in text.split(separator: "\n", omittingEmptySubsequences: true) {
      if line.hasPrefix("#") { continue }
      if line.hasPrefix("C ") { break }  // device classes follow the vendor list
      if line.hasPrefix("\t\t") {
        guard let vendor, let device else { continue }
        let fields = line.dropFirst(2).split(separator: " ", maxSplits: 2, omittingEmptySubsequences: true)
        guard fields.count == 3, let subVendor = UInt32(fields[0], radix: 16), let subDevice = UInt32(fields[1], radix: 16)
        else { continue }
        subsystems[String(format: "%04x:%04x:%04x:%04x", vendor, device, subVendor, subDevice)] =
          fields[2].trimmingCharacters(in: .whitespaces)
      } else if line.hasPrefix("\t") {
        guard let vendor else { continue }
        let fields = line.dropFirst().split(separator: " ", maxSplits: 1, omittingEmptySubsequences: true)
        guard fields.count == 2, let id = UInt32(fields[0], radix: 16) else { device = nil; continue }
        device = id
        devices[UInt64(vendor) << 32 | UInt64(id)] = fields[1].trimmingCharacters(in: .whitespaces)
      } else {
        let fields = line.split(separator: " ", maxSplits: 1, omittingEmptySubsequences: true)
        guard fields.count == 2, let id = UInt32(fields[0], radix: 16) else { vendor = nil; continue }
        vendor = id
        device = nil
        vendors[id] = fields[1].trimmingCharacters(in: .whitespaces)
      }
    }
  }

  /// "Micro-Star International Co., Ltd. [MSI]" -> "MSI"; "TU102 [GeForce RTX 2080 Ti Rev. A]" -> "GeForce RTX 2080 Ti".
  private static func short(_ name: String) -> String {
    var value = name
    if let open = name.lastIndex(of: "["), let close = name.lastIndex(of: "]"), open < close {
      value = String(name[name.index(after: open)..<close])
    }
    if let revision = value.range(of: " Rev. ", options: .backwards) { value = String(value[..<revision.lowerBound]) }
    return value
  }

  func name(vendor: UInt32, device: UInt32, subsystemVendor: UInt32?, subsystem: UInt32?) -> Name? {
    lock.lock()
    defer { lock.unlock() }
    load()
    guard let product = devices[UInt64(vendor) << 32 | UInt64(device)] else { return nil }
    var board: String?
    if let subsystemVendor, let subsystem,
      let model = subsystems[String(format: "%04x:%04x:%04x:%04x", vendor, device, subsystemVendor, subsystem)] {
      let maker = vendors[subsystemVendor].map(Self.short)
      board = maker.map { "\($0) \(model)" } ?? model
    } else if let subsystemVendor, subsystemVendor != vendor, let maker = vendors[subsystemVendor] {
      board = Self.short(maker)
    }
    return Name(product: Self.short(product), board: board)
  }
}

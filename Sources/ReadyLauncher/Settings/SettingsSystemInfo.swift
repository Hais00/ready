// SPDX-License-Identifier: GPL-3.0-only
import DiskArbitration
import Foundation
import IOKit
import LauncherCore

/// A read-only inventory. The UI never serializes a device path, registry ID
/// or volume UUID and never needs to acquire a GPU or start sensor sampling.
struct SettingsSystemInfo: Equatable, Sendable {
  struct Volume: Equatable, Sendable {
    let name: String
    let capacity: Int64
    let available: Int64
    let startup: Bool

    init?(name:String, capacity:Int64, available:Int64, startup:Bool = false) {
      guard capacity > 0, available >= 0 else { return nil }
      self.name = name
      self.capacity = capacity
      self.available = min(available,capacity)
      self.startup = startup
    }

    var used: Double { Double(capacity - available) / Double(capacity) }

    var space: String {
      loc("%1$@ liberi su %2$@", SettingsSystemInfo.bytes(available), SettingsSystemInfo.bytes(capacity))
    }
  }

  let model: String
  let system: String
  let chip: String
  let cpuCores: Int
  let memory: Int64
  let integratedGPU: String
  let gpuCores: Int?
  let externalGPUs: [String]
  let volumes: [Volume]
  var loading = false

  private static func bytes(_ count:Int64, memory:Bool = false) -> String {
    let format = ByteCountFormatStyle(style:memory ? .memory : .file, allowedUnits:.all,
      spellsOutZero:false, includesActualByteCount:false).locale(Locale(identifier:Localization.current.rawValue))
    return count.formatted(format)
  }

  var details: [(String,String)] {
    let graphics = gpuCores.map { loc("%1$@ · %2$@ core", integratedGPU, String($0)) } ?? integratedGPU
    var rows = [
      (loc("SoC"),chip),
      (loc("CPU"),loc("%1$@ core",String(cpuCores))),
      (loc("Memoria unificata"),Self.bytes(memory,memory:true)),
      (loc("GPU integrata"),graphics)
    ]
    if externalGPUs.isEmpty { rows.append((loc("GPU esterna"),loading ? loc("Caricamento…") : loc("Non collegata"))) }
    for gpu in externalGPUs { rows.append((loc("GPU esterna"),gpu)) }
    return rows
  }

  private static var systemVersion: String {
    let v = ProcessInfo.processInfo.operatingSystemVersion
    return "macOS \(v.majorVersion).\(v.minorVersion)" + (v.patchVersion == 0 ? "" : ".\(v.patchVersion)")
  }

  /// The first frame needs no PCI database, disk I/O or registry enumeration.
  static func initial() -> Self {
    let host = ProcessInfo.processInfo
    let chip = PerformanceSensorGroup.hostChipName ?? "Apple Silicon"
    return Self(model:loc("Sistema"),system:systemVersion,chip:chip,cpuCores:host.processorCount,
      memory:Int64(clamping:host.physicalMemory),integratedGPU:chip,gpuCores:nil,externalGPUs:[],
      volumes:[],loading:true)
  }

  static func read() -> Self {
    let host = ProcessInfo.processInfo
    let product = IORegistryEntryFromPath(kIOMainPortDefault,"IODeviceTree:/product")
    defer { if product != 0 { IOObjectRelease(product) } }
    let model = string(product,key:"product-name") ?? "Mac"
    let chip = string(product,key:"product-soc-name") ?? PerformanceSensorGroup.hostChipName ?? "Apple Silicon"
    let gpu = appleGPU()
    let external = ExternalGPUMonitor.connectedHardware().map { device in
      let name = ExternalGPUDescription(device).name
      let vendor = device.vendorID == 0x10de ? "NVIDIA" : device.vendorID == 0x1002 ? "AMD" : ""
      return vendor.isEmpty || name.localizedCaseInsensitiveContains(vendor) ? name : "\(vendor) \(name)"
    }
    return Self(model:model,system:systemVersion,chip:chip,cpuCores:host.processorCount,
      memory:Int64(clamping:host.physicalMemory),integratedGPU:gpu?.name ?? chip,
      gpuCores:gpu?.cores,externalGPUs:external,volumes:mountedVolumes())
  }

  private static func string(_ object:io_object_t, key:String) -> String? {
    guard object != 0, let value = IORegistryEntryCreateCFProperty(
      object,key as CFString,kCFAllocatorDefault,0)?.takeRetainedValue() else { return nil }
    let text = (value as? String) ?? (value as? Data).flatMap {
      String(data:$0.prefix { $0 != 0 },encoding:.utf8)
    }
    return text.flatMap { $0.isEmpty ? nil : $0 }
  }

  private static func appleGPU() -> (name:String,cores:Int?)? {
    guard let matching = IOServiceMatching("IOGPU") else { return nil }
    var iterator:io_iterator_t = 0
    guard IOServiceGetMatchingServices(kIOMainPortDefault,matching,&iterator) == KERN_SUCCESS else { return nil }
    defer { IOObjectRelease(iterator) }
    while case let entry = IOIteratorNext(iterator), entry != 0 {
      defer { IOObjectRelease(entry) }
      guard let name = string(entry,key:"model"), name.hasPrefix("Apple") else { continue }
      let cores = IORegistryEntryCreateCFProperty(entry,"gpu-core-count" as CFString,
        kCFAllocatorDefault,0)?.takeRetainedValue() as? NSNumber
      return (name, cores.flatMap { $0.intValue > 0 ? $0.intValue : nil })
    }
    return nil
  }

  /// Report each visible local volume independently. APFS volumes can share
  /// space, so summing their advertised capacities would overstate the disk.
  private static func mountedVolumes() -> [Volume] {
    let session = DASessionCreate(nil)
    let roots = FileManager.default.mountedVolumeURLs(includingResourceValuesForKeys:nil,
      options:.skipHiddenVolumes) ?? []
    var result = [Volume]()
    var seen = Set<String>()
    for url in [URL(fileURLWithPath:"/",isDirectory:true)] + roots {
      if Task.isCancelled { break }
      let startup = url.path == "/"
      guard startup || url.deletingLastPathComponent().path == "/Volumes",
            (try? url.resourceValues(forKeys:[.volumeIsLocalKey]).volumeIsLocal) == true else { continue }
      let disk = session.flatMap { DADiskCreateFromVolumePath(nil,$0,url as CFURL) }
      let attributes = disk.flatMap { DADiskCopyDescription($0) as? [String:Any] }
      if attributes?[kDADiskDescriptionDeviceModelKey as String] as? String == "Disk Image" ||
         attributes?[kDADiskDescriptionDeviceProtocolKey as String] as? String == "Disk Image" { continue }
      guard let values = try? url.resourceValues(forKeys:[
        .volumeNameKey,.volumeUUIDStringKey,.volumeTotalCapacityKey,.volumeAvailableCapacityKey]),
        let capacity = values.volumeTotalCapacity, let available = values.volumeAvailableCapacity,
        let volume = Volume(name:values.volumeName ?? (startup ? loc("Disco di avvio") : url.lastPathComponent),
                            capacity:Int64(capacity),available:Int64(available),startup:startup),
        seen.insert(values.volumeUUIDString ?? url.path).inserted else { continue }
      result.append(volume)
    }
    return result.sorted {
      if $0.startup != $1.startup { return $0.startup }
      if $0.capacity != $1.capacity { return $0.capacity > $1.capacity }
      return $0.name.localizedStandardCompare($1.name) == .orderedAscending
    }
  }
}

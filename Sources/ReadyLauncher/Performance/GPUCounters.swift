// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import LauncherCore
import ReadyTelemetry

/// A capability belongs to the actual adapter in the current acquisition.
/// No PCI model table or vendor defaults are used for availability.
struct GPUCounterProfile: Equatable, Sendable {
  let vendor: UInt32
  let device: UInt32
  let driver: String
  let supported: UInt64
  let retry: UInt64
  static let known = (UInt64(1) << READY_GPU_SENSOR_COUNT.rawValue) - 1

  var displayName: String {
    PCIDeviceNames.shared.name(vendor: vendor, device: device, subsystemVendor: nil, subsystem: nil)?.product
      ?? String(format: "GPU %04x:%04x", vendor, device)
  }

  init(vendor: UInt32, device: UInt32, driver: String, supported: UInt64, retry: UInt64 = 0) {
    self.vendor = vendor
    self.device = device
    self.driver = driver
    self.supported = supported & Self.known
    self.retry = retry & Self.known
  }

  init?(wire: String) {
    let words = wire.split(separator: " ")
    guard words.count == 6, words[0] == "v1",
          let vendor = UInt16(words[1]), vendor > 0, let device = UInt16(words[2]),
          words[3].count <= 31, words[3].utf8.allSatisfy({
            (48...57).contains($0) || (97...122).contains($0) || $0 == 45 || $0 == 46
          }),
          let supported = UInt64(words[4]), let retry = UInt64(words[5]),
          (supported | retry) & ~Self.known == 0 else { return nil }
    self.init(vendor: UInt32(vendor), device: UInt32(device), driver: String(words[3]),
              supported: supported, retry: retry)
  }
}

/// One definition supplies the picker, request mask and display value.
/// E.g. a VRAM percentage requires both the numerator and denominator.
/// Absent channels do not remove the user's selections on a second card.
enum GPUCounters {
  enum Reading {
    case direct(ReadyGPUSensor)
    case fraction(ReadyGPUSensor, ReadyGPUSensor)
    case fan(Int), duty(Int), target(Int)
    case link(ReadyGPUSensor, ReadyGPUSensor)
    case performance, reasons

    var mask: UInt64 {
      switch self {
      case .direct(let key): return bit(key)
      case .fraction(let used, let total), .link(let used, let total): return bit(used) | bit(total)
      case .fan(let i): return (bit(READY_GPU_FAN_RPM) | bit(READY_GPU_FAN_PERCENT)) << i
      case .duty(let i): return bit(READY_GPU_FAN_PERCENT) << i
      case .target(let i): return bit(READY_GPU_FAN_TARGET_PERCENT) << i
      case .performance: return bit(READY_GPU_PERFORMANCE_STATE)
      case .reasons: return bit(READY_GPU_CLOCK_LIMIT_REASONS)
      }
    }

    func available(_ bits: UInt64) -> Bool {
      switch self {
      case .fan, .link: return bits & mask != 0
      case .duty(let i):
        // There is already a single percentage row on fans without a tachometer.
        return bits & mask != 0 && bits & (bit(READY_GPU_FAN_RPM) << i) != 0
      default: return bits & mask == mask
      }
    }
  }

  struct Entry {
    let sensor: PerformanceSensor
    let reading: Reading
  }

  static func bit(_ key: ReadyGPUSensor) -> UInt64 { UInt64(1) << key.rawValue }

  static let entries: [Entry] = {
    var values = [Entry]()
    func add(_ id: String, _ title: String, _ label: String, _ unit: String, _ source: Reading, _ decimals: Int = 0) {
      let sensor = PerformanceSensor(id: "gpu." + id, group: .gpu, title: title, label: label, unit: unit, decimals: decimals)
      values.append(Entry(sensor: sensor, reading: source))
    }
    add("load", loc("Carico GPU"), loc("GPU"), "%", .direct(READY_GPU_LOAD_PERCENT))
    add("core_clock", loc("Frequenza core"), loc("CORE"), "MHz", .direct(READY_GPU_CORE_CLOCK_MHZ))
    add("memory_clock", loc("Frequenza memoria"), loc("MEM"), "MHz", .direct(READY_GPU_MEMORY_CLOCK_MHZ))
    add("shader_clock", loc("Frequenza shader"), loc("SM"), "MHz", .direct(READY_GPU_SHADER_CLOCK_MHZ))
    add("video_clock", loc("Frequenza video"), loc("VIDEO"), "MHz", .direct(READY_GPU_VIDEO_CLOCK_MHZ))
    add("core_clock_max", loc("Massimo core"), loc("CORE MAX"), "MHz", .direct(READY_GPU_CORE_CLOCK_MAX_MHZ))
    add("memory_clock_max", loc("Massimo memoria"), loc("MEM MAX"), "MHz", .direct(READY_GPU_MEMORY_CLOCK_MAX_MHZ))
    add("shader_clock_max", loc("Massimo shader"), loc("SM MAX"), "MHz", .direct(READY_GPU_SHADER_CLOCK_MAX_MHZ))
    add("video_clock_max", loc("Massimo video"), loc("VID MAX"), "MHz", .direct(READY_GPU_VIDEO_CLOCK_MAX_MHZ))
    add("temperature", loc("Temperatura GPU"), loc("TEMP"), "°C", .direct(READY_GPU_TEMPERATURE_C))
    add("hotspot", loc("Temperatura hotspot"), loc("HOTSPOT"), "°C", .direct(READY_GPU_HOTSPOT_C))
    add("memory_temperature", loc("Temperatura memoria"), loc("VRAM °C"), "°C", .direct(READY_GPU_MEMORY_TEMPERATURE_C))
    add("slowdown", loc("Soglia di rallentamento"), loc("SLOW"), "°C", .direct(READY_GPU_SLOWDOWN_C))
    add("shutdown", loc("Soglia di spegnimento"), loc("OFF"), "°C", .direct(READY_GPU_SHUTDOWN_C))
    add("core_limit", loc("Limite termico GPU"), loc("GPU LIM °C"), "°C", .direct(READY_GPU_CORE_LIMIT_C))
    add("memory_limit", loc("Limite termico memoria"), loc("VRAM LIM °C"), "°C", .direct(READY_GPU_MEMORY_LIMIT_C))
    add("power", loc("Consumo GPU"), loc("POWER"), "W", .direct(READY_GPU_POWER_W))
    add("power_instant", loc("Potenza istantanea"), loc("P NOW"), "W", .direct(READY_GPU_POWER_INSTANT_W), 1)
    add("power_limit", loc("Limite di potenza"), loc("LIMIT"), "W", .direct(READY_GPU_POWER_LIMIT_W))
    add("energy", loc("Energia da avvio driver"), loc("ENERGY"), "J", .direct(READY_GPU_ENERGY_J))
    add("voltage", loc("Tensione core"), loc("VDDC"), "mV", .direct(READY_GPU_CORE_VOLTAGE_MV))
    add("fan_count", loc("Numero ventole"), loc("FANS"), "", .direct(READY_GPU_FAN_COUNT))
    for i in 0..<Int(READY_TELEMETRY_FANS) {
      let number = String(i + 1)
      let id = i == 0 ? "fan" : "fan" + number
      add(id, loc("Ventola %1$@", number), loc("FAN %1$@", number), "", .fan(i))
      add(id + "_duty", loc("Ventola %1$@ in %", number), loc("FAN %1$@ %", number), "%", .duty(i))
      add(id + "_target", loc("Obiettivo ventola %1$@ (%)", number), loc("FAN %1$@ SET %", number), "%", .target(i))
    }
    add("fan_target_rpm", loc("Obiettivo ventola 1 (RPM)"), loc("FAN 1 SET RPM"), "RPM", .direct(READY_GPU_FAN_TARGET_RPM))
    add("vram", loc("VRAM usata"), loc("VRAM USED"), "MiB", .direct(READY_GPU_VRAM_USED_MIB))
    add("vram_total", loc("VRAM totale"), loc("VRAM TOT"), "MiB", .direct(READY_GPU_VRAM_TOTAL_MIB))
    add("vram_percent", loc("VRAM usata (%)"), loc("VRAM %"), "%", .fraction(READY_GPU_VRAM_USED_MIB, READY_GPU_VRAM_TOTAL_MIB))
    add("vram_reserved", loc("VRAM riservata"), loc("VRAM RSV"), "MiB", .direct(READY_GPU_VRAM_RESERVED_MIB))
    add("memory_controller", loc("Carico controller memoria"), loc("MC"), "%", .direct(READY_GPU_MEMORY_CONTROLLER_PERCENT))
    add("visible_vram", loc("VRAM visibile usata"), loc("VIS"), "MiB", .direct(READY_GPU_VISIBLE_VRAM_USED_MIB))
    add("visible_vram_total", loc("VRAM visibile totale"), loc("VIS TOT"), "MiB", .direct(READY_GPU_VISIBLE_VRAM_TOTAL_MIB))
    add("gtt", loc("GTT usata"), loc("GTT"), "MiB", .direct(READY_GPU_GTT_USED_MIB))
    add("gtt_total", loc("GTT totale"), loc("GTT TOT"), "MiB", .direct(READY_GPU_GTT_TOTAL_MIB))
    add("bar1", loc("BAR1 usata"), loc("BAR1"), "MiB", .direct(READY_GPU_BAR1_USED_MIB))
    add("bar1_total", loc("BAR1 totale"), loc("BAR1 TOT"), "MiB", .direct(READY_GPU_BAR1_TOTAL_MIB))
    add("pcie_link", loc("Collegamento PCIe"), loc("PCIE"), "", .link(READY_GPU_PCIE_GENERATION, READY_GPU_PCIE_WIDTH))
    add("pcie_max", loc("Massimo PCIe"), loc("PCIE MAX"), "", .link(READY_GPU_PCIE_GENERATION_MAX, READY_GPU_PCIE_WIDTH_MAX))
    add("pcie_rx", loc("PCIe verso la GPU"), loc("PCIE RX"), "MiB/s", .direct(READY_GPU_PCIE_RX_MIB_S), 1)
    add("pcie_tx", loc("PCIe dalla GPU"), loc("PCIE TX"), "MiB/s", .direct(READY_GPU_PCIE_TX_MIB_S), 1)
    add("pcie_replays", loc("Ritrasmissioni PCIe"), loc("REPLAY"), "", .direct(READY_GPU_PCIE_REPLAYS))
    add("encoder", loc("Codifica video hardware"), loc("VENC"), "%", .direct(READY_GPU_ENCODER_PERCENT))
    add("decoder", loc("Decodifica video hardware"), loc("VDEC"), "%", .direct(READY_GPU_DECODER_PERCENT))
    add("pstate", loc("Stato prestazioni"), loc("PSTATE"), "", .performance)
    add("limit", loc("Limite delle frequenze"), loc("LIMIT BY"), "", .reasons)
    return values
  }()

  static let byID = Dictionary(uniqueKeysWithValues: entries.map { ($0.sensor.id, $0.reading) })

  static func requested(_ ids: [String]) -> UInt64 {
    ids.reduce(0) { $0 | (byID[$1]?.mask ?? 0) }
  }

  static func apply(_ gpu: ReadyTelemetryGPU, now: UInt64, to snapshot: inout PerformanceSnapshot) {
    let header = gpu.block
    let versioned = header.schema == READY_GPU_CATALOG_V1
    let driver = withUnsafeBytes(of: gpu.driver) { String(decoding: $0.prefix { $0 != 0 }, as: UTF8.self) }
    snapshot.gpuVendor = gpu.vendor
    snapshot.gpuDevice = gpu.device
    snapshot.gpuDriver = driver
    let fresh = now >= gpu.updated_ns && now - gpu.updated_ns <= GPUReadingHold.limit
    withUnsafeBytes(of: header.values) { bytes in
      let raw = bytes.bindMemory(to: Double.self)
      var known = header.supported
      if !versioned {
        known = 0
        // Old producers used just 36 slots. The remaining bytes have no meaning.
        for i in 0..<min(36, raw.count) where raw[i].isFinite { known |= 1 << i }
      }
      snapshot.gpuProfile = GPUCounterProfile(vendor: gpu.vendor, device: gpu.device, driver: driver,
        supported: known, retry: versioned ? header.retry : 0)
      let valid = versioned ? header.valid & known : known
      func value(_ key: ReadyGPUSensor, _ offset: Int = 0) -> Double? {
        let i = Int(key.rawValue) + offset
        guard valid & (1 << i) != 0, raw[i].isFinite else { return nil }
        return raw[i]
      }
      func integer(_ d: Double?) -> Int? { d.flatMap { Int(exactly: $0.rounded()) } }
      for entry in entries where entry.reading.available(known) {
        let id = entry.sensor.id
        guard fresh || (versioned && header.request & entry.reading.mask != 0 &&
          staticMask & entry.reading.mask == entry.reading.mask) else { continue }
        switch entry.reading {
        case .direct(let key): snapshot.values[id] = value(key)
        case .fraction(let numerator, let denominator):
          if let used = value(numerator), let total = value(denominator), total > 0 {
            snapshot.values[id] = used / total * 100
          }
        case .fan(let i):
          if let rpm = integer(value(READY_GPU_FAN_RPM, i)) {
            snapshot.values[id] = Double(rpm)
            snapshot.texts[id] = "\(rpm) RPM"
          } else if let duty = integer(value(READY_GPU_FAN_PERCENT, i)) {
            snapshot.values[id] = Double(duty)
            snapshot.texts[id] = "\(duty) %"
          }
        case .duty(let i): snapshot.values[id] = value(READY_GPU_FAN_PERCENT, i)
        case .target(let i): snapshot.values[id] = value(READY_GPU_FAN_TARGET_PERCENT, i)
        case .link(let gen, let width):
          let fields = [integer(value(gen)).map { "Gen\($0)" }, integer(value(width)).map { "×\($0)" }].compactMap { $0 }
          if !fields.isEmpty { snapshot.texts[id] = fields.joined(separator: " ") }
        case .performance:
          if let p = integer(value(READY_GPU_PERFORMANCE_STATE)) {
            snapshot.values[id] = Double(p)
            snapshot.texts[id] = "P\(p)"
          }
        case .reasons:
          if let d = value(READY_GPU_CLOCK_LIMIT_REASONS), let bits = UInt64(exactly: d) {
            snapshot.texts[id] = reasons.first { bits & $0.0 != 0 }?.1 ?? (bits == 0 ? loc("Nessuno") : "0x" + String(bits, radix: 16))
          }
        }
      }
    }
  }

  private static let staticMask = requested(["gpu.core_clock_max", "gpu.memory_clock_max", "gpu.shader_clock_max",
    "gpu.video_clock_max", "gpu.pcie_max", "gpu.slowdown", "gpu.shutdown", "gpu.memory_limit", "gpu.core_limit",
    "gpu.fan_count", "gpu.gtt_total", "gpu.visible_vram_total"])

  private static let reasons: [(UInt64, String)] = [
    (0x80, loc("Termico HW")), (0x40, loc("Termico")), (0x100, loc("Freno HW")), (0x8, loc("Rallentamento HW")),
    (0x4, loc("Potenza")), (0x20, loc("Sync boost")), (0x2, loc("Clock app")), (0x1, loc("Inattiva"))
  ]
}

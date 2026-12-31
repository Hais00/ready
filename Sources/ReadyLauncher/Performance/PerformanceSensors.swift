// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore

/// Every counter Ready can show: rendering (from the engine's present times),
/// the external GPU's own sensors (from its driver, inside the engine), the
/// game's processes and the Mac (from Ready's sensors helper).
enum PerformanceSensorGroup:String,CaseIterable,Codable {
  case frames,stream,gpu,game,system
  var title:String {
    switch self {
    case .frames:loc("Frame")
    case .stream:loc("Uscita")
    case .gpu:loc("GPU esterna")
    case .game:loc("Processo gioco")
    case .system:loc("Mac")
    }
  }
  func title(in channels: PerformanceChannels) -> String {
    switch self {
    case .gpu: channels.gpu?.displayName ?? title
    case .system: Self.hostChipName ?? title
    default: title
    }
  }

  static let hostChipName: String? = {
    var length = 0
    guard sysctlbyname("machdep.cpu.brand_string", nil, &length, nil, 0) == 0,
      (2...256).contains(length) else { return nil }
    var bytes = [CChar](repeating: 0, count: length)
    guard sysctlbyname("machdep.cpu.brand_string", &bytes, &length, nil, 0) == 0 else { return nil }
    let name = String(decoding: bytes.prefix { $0 != 0 }.map { UInt8(bitPattern: $0) }, as: UTF8.self)
    return name.isEmpty ? nil : name
  }()
  /// Label colour in the on-screen display, one per group.
  var tint:NSColor {
    switch self {
    case .frames:NSColor(white:0.86,alpha:1)
    case .stream:NSColor(red:1.00,green:0.55,blue:0.40,alpha:1)
    case .gpu:NSColor(red:0.40,green:0.80,blue:1.00,alpha:1)
    case .game:NSColor(red:1.00,green:0.78,blue:0.35,alpha:1)
    case .system:NSColor(red:0.95,green:0.55,blue:0.85,alpha:1)
    }
  }
}

struct PerformanceSensorSection {
  let group: PerformanceSensorGroup
  let title: String
  let sensors: [PerformanceSensor]
}

struct PerformanceSensor:Hashable,Identifiable {
  let id:String
  let group:PerformanceSensorGroup
  /// Name in the chooser.
  let title:String
  /// Short label in the on-screen display.
  let label:String
  let unit:String
  let decimals:Int

  func format(_ snapshot:PerformanceSnapshot)->String {
    if let text=snapshot.texts[id]{return text}
    guard let value=snapshot.values[id],value.isFinite else{return "—"}
    return Self.number(value,decimals:decimals)+(unit.isEmpty ? "":" "+unit)
  }
  static func number(_ value:Double,decimals:Int)->String {
    String(format: "%.*f", locale: Locale.current, decimals, value)
  }
}

enum PerformanceSensors {
  private static func s(_ id:String,_ group:PerformanceSensorGroup,_ title:String,_ label:String,_ unit:String,_ decimals:Int=0)->PerformanceSensor {
    PerformanceSensor(id:id,group:group,title:title,label:label,unit:unit,decimals:decimals)
  }
  static let all:[PerformanceSensor]=[
    s("fps",.frames,loc("FPS del gioco"),loc("GAME FPS"),""),
    s("frametime",.frames,loc("Ultimo frame gioco"),loc("GAME FT"),"ms",2),
    s("frametime.gpu",.frames,loc("Intervallo GPU"),loc("GPU FT"),"ms",2),
    s("fps.liveLow1",.frames,loc("1% low gioco · 10 s"),loc("1% 10s"),""),
    s("frames.stutter",.frames,loc("Scatti del gioco"),loc("GAME STUT"),""),
    s("fps.average",.frames,loc("FPS medi"),loc("AVG"),""),
    s("fps.minimum",.frames,loc("Peggior secondo"),loc("MIN 1s"),""),
    s("fps.maximum",.frames,loc("FPS massimi (per secondo)"),loc("MAX"),""),
    s("fps.low1",.frames,loc("1% low · sessione"),loc("1% TOT"),""),
    s("fps.low01",.frames,loc("0,1% low · sessione"),loc("0.1% TOT"),""),
    s("frametime.p99",.frames,loc("Frametime P99"),loc("P99"),"ms",1),
    s("frametime.p95",.frames,loc("Frametime P95"),loc("P95"),"ms",1),
    s("frames",.frames,loc("Frame del gioco"),loc("FRAMES"),""),

    s("stream.transport",.stream,loc("Trasporto verso la finestra"),loc("OUT"),""),
    s("stream.resolution",.stream,loc("Risoluzione dello stream"),loc("RES"),""),
    s("stream.fps",.stream,loc("FPS in uscita (Metal o flip KMS)"),loc("OUT FPS"),""),
    s("stream.unshown",.stream,loc("Callback Metal senza tempo"),loc("SENZA TS"),""),
    s("stream.frametime",.stream,loc("Ultimo frame uscita"),loc("OUT FT"),"ms",2),
    s("stream.liveLow1",.stream,loc("1% low uscita · 10 s"),loc("OUT 1% 10s"),""),
    s("stream.low01",.stream,loc("Uscita 0,1% · sessione"),loc("OUT 0.1% TOT"),""),
    s("stream.minimum",.stream,loc("Peggior secondo uscita"),loc("OUT MIN 1s"),""),
    s("stream.stutter",.stream,loc("Scatti in uscita"),loc("OUT STUT"),""),
    s("stream.late",.stream,loc("Campioni fuori ordine"),loc("LATE"),""),
    s("stream.fps.average",.stream,loc("FPS medi in uscita"),loc("OUT AVG"),""),
    s("stream.low1",.stream,loc("Uscita 1% · sessione"),loc("OUT 1% TOT"),""),
    s("stream.p99",.stream,loc("Frametime P99 in uscita"),loc("OUT P99"),"ms",1),
    s("stream.encode",.stream,loc("Encoding sulla GPU"),loc("ENC"),"ms",2),
    s("stream.decode",.stream,loc("Decoding sul Mac"),loc("DEC"),"ms",2),
    s("stream.display",.stream,loc("Presentazione nella finestra"),loc("PRES"),"ms",2),
    s("stream.gpu_wait",.stream,loc("Attesa della GPU (gioco + encoding)"),loc("GPU WAIT"),"ms",1),
    s("stream.latency",.stream,loc("Latenza present → uscita"),loc("LAT"),"ms",1),
    s("stream.bitrate",.stream,loc("Bitrate reale"),loc("RATE"),"Mbps"),
    s("stream.target",.stream,loc("Bitrate impostato (effettivo)"),loc("TARGET"),"Mbps"),
    s("stream.frame_size",.stream,loc("Dimensione media del frame"),loc("SIZE"),"KB"),

  ] + GPUCounters.entries.map(\.sensor) + [
    s("game.cpu",.game,loc("CPU del gioco"),loc("PROC CPU"),"%"),
    s("game.memory",.game,loc("Memoria del gioco"),loc("PROC RAM"),"GB",2),
    s("game.threads",.game,loc("Thread del gioco"),loc("THREADS"),""),

    s("system.cpu",.system,loc("Uso CPU"),loc("CPU"),"%"),
    s("system.cpu_performance",.system,loc("Core performance"),loc("P-CPU"),"%"),
    s("system.cpu_efficiency",.system,loc("Core efficienza"),loc("E-CPU"),"%"),
    s("system.cpu_frequency",.system,loc("Frequenza core performance"),loc("P-CPU CLK"),"MHz"),
    s("system.cpu_temperature",.system,loc("Temperatura CPU"),loc("CPU °C"),"°C"),
    s("system.cpu_power",.system,loc("Consumo CPU"),loc("CPU W"),"W",1),
    s("system.gpu",.system,loc("GPU Apple"),loc("AGPU"),"%"),
    s("system.gpu_frequency",.system,loc("Frequenza GPU Apple"),loc("AGPU CLK"),"MHz"),
    s("system.gpu_temperature",.system,loc("Temperatura GPU Apple"),loc("AGPU °C"),"°C"),
    s("system.gpu_power",.system,loc("Consumo GPU Apple"),loc("AGPU W"),"W",1),
    s("system.ane_power",.system,loc("Consumo Neural Engine"),loc("ANE W"),"W",1),
    s("system.package_power",.system,loc("Consumo SoC"),loc("SOC W"),"W",1),
    s("system.system_power",.system,loc("Consumo del sistema"),loc("SYS W"),"W",1),
    s("system.memory",.system,loc("RAM usata"),loc("RAM"),"GB",1),
    s("system.memory_percent",.system,loc("RAM usata (%)"),loc("RAM %"),"%"),
    s("system.swap",.system,loc("Swap usato"),loc("SWAP"),"GB",1),
    s("system.memory_pressure",.system,loc("Pressione memoria"),loc("PRESSURE"),""),
    s("system.fan",.system,loc("Ventola del Mac"),loc("FAN"),"RPM"),
    s("system.thermal",.system,loc("Stato termico"),loc("THERMAL"),""),
  ]
  static let byID=Dictionary(uniqueKeysWithValues:all.map{($0.id,$0)})
  static let defaultSelection=["fps","stream.fps","frametime","stream.frametime","fps.liveLow1","fps.low1","gpu.load","gpu.temperature","gpu.core_clock","gpu.vram",
                               "gpu.power","system.cpu","system.memory"]
}

/// One reading of every available counter. Missing values are absent.
struct PerformanceSnapshot {
  var values=[String:Double]()
  var texts=[String:String]()
  var graphEnd: UInt64 = 0
  var frameTimes = [FrameSample]()
  var streamFrameTimes = [FrameSample]()
  var gpuFrameTimes = [FrameSample]()
  var streamInfo=StreamInfo()
  var gpuVendor:UInt32=0,gpuDevice:UInt32=0
  var gpuDriver=""
  var gpuProfile: GPUCounterProfile?
  var systemChannels: Set<String>?
  var outputTimeMissing = false
  var availableChannels: PerformanceChannels {
    PerformanceChannels(gpu: gpuProfile, system: systemChannels, transport: streamInfo.transport,
                        outputTimeMissing: outputTimeMissing)
  }
  var availableSensorSections: [PerformanceSensorSection] {
    sensorCatalogue(includeUnavailable: false)
  }

  func sensorCatalogue(includeUnavailable: Bool) -> [PerformanceSensorSection] {
    let channels = availableChannels
    let sensors = includeUnavailable ? PerformanceSensors.all : PerformanceSensors.all.filter { channels.offers($0.id) }
    return sensorSections(sensors, order: PerformanceSensorGroup.allCases)
  }

  func selectedSensorSections(_ settings: PerformanceOverlaySettings) -> [PerformanceSensorSection] {
    let selected = settings.visible(in: self).selectedSensors
    let order = settings.groupOrder + PerformanceSensorGroup.allCases
    return sensorSections(selected, order: order)
  }

  private func sensorSections(_ sensors: [PerformanceSensor], order: [PerformanceSensorGroup]) -> [PerformanceSensorSection] {
    let grouped = Dictionary(grouping: sensors, by: \.group)
    let channels = availableChannels
    var seen = Set<PerformanceSensorGroup>()
    return order.compactMap { group in
      guard seen.insert(group).inserted, let sensors = grouped[group] else { return nil }
      return PerformanceSensorSection(group: group, title: group.title(in: channels), sensors: sensors)
    }
  }
  /// Card tuning: what the card allows and the outcome of the last request
  /// including the library's live owner. Pending means the engine has not answered yet.
  var usesGPUService = false
  var tuningCapabilities=GPUTuningCapabilities()
  var tuningStatus=GPUTuningStatus()
  var tuningPending=false
  var gameID:String?,gameTitle:String?
  var sessionID: UUID?
  var sessionSeconds: UInt64?
  var hasFrames:Bool{values["frames"].map{$0>0} ?? false}
  var hasGPU:Bool{gpuVendor != 0}
}

/// Distinguish the driver inventory from today's numerical readings.
/// The same filter drives the AppKit and Qt models and the direct atlas.
struct PerformanceChannels: Equatable {
  private static let baseSystemChannels: Set<String> = [
    "system.cpu", "system.memory", "system.memory_percent", "system.swap", "system.memory_pressure", "system.thermal"
  ]
  var gpu: GPUCounterProfile?
  var system: Set<String>?
  var transport: StreamInfo.Transport = .none
  var outputTimeMissing = false

  func offers(_ id: String) -> Bool {
    if id.hasPrefix("gpu.") {
      guard transport != .apple, let gpu, let source = GPUCounters.byID[id] else { return false }
      return source.available(gpu.supported)
    }
    if id.hasPrefix("system.") { return (system ?? Self.baseSystemChannels).contains(id) }
    guard transport != .none else { return true }
    if outputTimeMissing && id.hasPrefix("stream.") {
      // The submitted stream can have settings and callbacks but no
      // measured display clock on a virtual or fully occluded display.
      switch id {
      case "stream.transport", "stream.resolution", "stream.target", "stream.unshown": break
      default: return false
      }
    }
    switch id {
    case "frametime.gpu": return transport != .apple
    case "stream.target", "stream.bitrate", "stream.encode", "stream.frame_size":
      return transport == .pyrowave
    case "stream.decode", "stream.gpu_wait":
      return transport == .pyrowave || transport == .framebuffer
    case "stream.display", "stream.unshown":
      return transport != .display
    default: return true
    }
  }
}

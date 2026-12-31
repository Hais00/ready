// SPDX-License-Identifier: GPL-3.0-only
import Darwin
import Foundation
import IOKit

/// One reading of the Mac's sensors. Keys are the ids Ready's performance
/// overlay uses ("system.cpu", "system.gpu_power", ...); values are numbers in
/// the units the overlay shows. Texts carry the few non-numeric readings.
public struct SystemSensorReading:Codable,Equatable,Sendable {
  public var values:[String:Double]
  public var texts:[String:String]
  public var source:String
  public init(values:[String:Double]=[:],texts:[String:String]=[:],source:String="") {
    self.values=values;self.texts=texts;self.source=source
  }
}

/// Reads CPU, memory, Apple GPU, power, temperature and fan sensors without
/// powermetrics: Mach host statistics, the IOAccelerator's statistics,
/// IOReport energy counters and performance-state residencies, the HID
/// temperature sensors and the SMC. Call `sample()` about once a second from
/// one thread.
public final class SystemSensorSampler {
  private var previousTicks:[[UInt32]]?
  private let performanceCPUs:Set<Int>,efficiencyCPUs:Set<Int>
  private let ioReport=IOReportSampler()
  private let hid=HIDTemperatures()
  private let smc=SMCReader()
  private let eTable=DVFSTables.megahertz(1),pTable=DVFSTables.megahertz(5),gpuTable=DVFSTables.megahertz(9)
  private let fans:Int

  public init() {
    (performanceCPUs,efficiencyCPUs)=Self.topology()
    fans=Int(smc?.value("FNum") ?? 0)
  }

  /// Raw IOReport channels of the last sample, for `--dump`.
  public private(set) var rawChannels=[String:Double]()

  public func sample()->SystemSensorReading {
    var reading=SystemSensorReading(source:"in-process")
    cpuUsage(into:&reading)
    memory(into:&reading)
    appleGPU(into:&reading)
    if let report=ioReport?.sample() {
      socActivity(report,into:&reading)
      rawChannels=report.power.merging(report.states.mapValues{Double($0.count)}.reduce(into:[:]){$0["states:"+$1.key]=$1.value}){a,_ in a}
    }
    temperatures(into:&reading)
    if let smc {
      if let watts=smc.value("PSTR"),watts>0,watts<2000{reading.values["system.system_power"]=watts}
      if fans>0,let rpm=smc.value("F0Ac"){reading.values["system.fan"]=rpm}
    }
    switch ProcessInfo.processInfo.thermalState {
    case .nominal:reading.texts["system.thermal"]="Normale"
    case .fair:reading.texts["system.thermal"]="Medio"
    case .serious:reading.texts["system.thermal"]="Elevato"
    case .critical:reading.texts["system.thermal"]="Critico"
    @unknown default:break
    }
    return reading
  }

  // MARK: CPU

  /// CPUs by cluster from the device tree ("cluster-type" E/P, "logical-cpu-id").
  private static func topology()->(Set<Int>,Set<Int>) {
    var performance=Set<Int>(),efficiency=Set<Int>()
    let cpus=IORegistryEntryFromPath(kIOMainPortDefault,"IODeviceTree:/cpus")
    if cpus != 0 {
      defer{IOObjectRelease(cpus)}
      var iterator:io_iterator_t=0
      if IORegistryEntryGetChildIterator(cpus,kIODeviceTreePlane,&iterator)==KERN_SUCCESS {
        defer{IOObjectRelease(iterator)}
        while case let entry=IOIteratorNext(iterator),entry != 0 {
          defer{IOObjectRelease(entry)}
          func data(_ key:String)->Data? {
            IORegistryEntryCreateCFProperty(entry,key as CFString,kCFAllocatorDefault,0)?.takeRetainedValue() as? Data
          }
          guard let type=data("cluster-type"),let id=data("logical-cpu-id"),id.count>=4 else{continue}
          let index=Int(id.withUnsafeBytes{$0.loadUnaligned(as:UInt32.self).littleEndian})
          if type.first==UInt8(ascii:"P"){performance.insert(index)}else if type.first==UInt8(ascii:"E"){efficiency.insert(index)}
        }
      }
    }
    if performance.isEmpty && efficiency.isEmpty {
      // Fallback: efficiency cores are numbered first.
      var e:Int32=0,size=MemoryLayout<Int32>.size
      if sysctlbyname("hw.perflevel1.logicalcpu",&e,&size,nil,0) != 0{e=0}
      var total:Int32=0;size=MemoryLayout<Int32>.size
      _=sysctlbyname("hw.logicalcpu",&total,&size,nil,0)
      efficiency=Set(0..<Int(e));performance=Set(Int(e)..<Int(total))
    }
    return (performance,efficiency)
  }

  private func cpuUsage(into reading:inout SystemSensorReading) {
    var count:natural_t=0,infoCount:mach_msg_type_number_t=0
    var info:processor_info_array_t?
    guard host_processor_info(mach_host_self(),PROCESSOR_CPU_LOAD_INFO,&count,&info,&infoCount)==KERN_SUCCESS,
      let info else{return}
    defer{vm_deallocate(mach_task_self_,vm_address_t(UInt(bitPattern:info)),vm_size_t(Int(infoCount)*MemoryLayout<integer_t>.stride))}
    var ticks=[[UInt32]]()
    for cpu in 0..<Int(count) {
      let base=cpu*Int(CPU_STATE_MAX)
      ticks.append((0..<Int(CPU_STATE_MAX)).map{UInt32(bitPattern:info[base+$0])})
    }
    defer{previousTicks=ticks}
    guard let previous=previousTicks,previous.count==ticks.count else{return}
    var busy=[Double](),total=[Double]()
    for(now,before)in zip(ticks,previous) {
      let d=(0..<Int(CPU_STATE_MAX)).map{Double(now[$0] &- before[$0])}
      let all=d.reduce(0,+)
      busy.append(all-d[Int(CPU_STATE_IDLE)]);total.append(all)
    }
    func percent(_ cpus:[Int])->Double? {
      let t=cpus.reduce(0.0){$0+total[$1]};guard t>0 else{return nil}
      return cpus.reduce(0.0){$0+busy[$1]}/t*100
    }
    reading.values["system.cpu"]=percent(Array(0..<busy.count))
    reading.values["system.cpu_performance"]=percent(performanceCPUs.filter{$0<busy.count}.sorted())
    reading.values["system.cpu_efficiency"]=percent(efficiencyCPUs.filter{$0<busy.count}.sorted())
  }

  // MARK: Memory

  private func memory(into reading:inout SystemSensorReading) {
    var stats=vm_statistics64(),count=mach_msg_type_number_t(MemoryLayout<vm_statistics64>.stride/MemoryLayout<integer_t>.stride)
    let status=withUnsafeMutablePointer(to:&stats){$0.withMemoryRebound(to:integer_t.self,capacity:Int(count)){
      host_statistics64(mach_host_self(),HOST_VM_INFO64,$0,&count)}}
    var total:UInt64=0,size=MemoryLayout<UInt64>.size
    _=sysctlbyname("hw.memsize",&total,&size,nil,0)
    if status==KERN_SUCCESS,total>0 {
      let page=Double(vm_kernel_page_size)
      // Activity Monitor's "Memory Used": app memory + wired + compressed.
      let app=Double(stats.internal_page_count)-Double(stats.purgeable_count)
      let used=(app+Double(stats.wire_count)+Double(stats.compressor_page_count))*page
      reading.values["system.memory"]=used/1_073_741_824
      reading.values["system.memory_percent"]=used/Double(total)*100
    }
    var swap=xsw_usage();size=MemoryLayout<xsw_usage>.size
    if sysctlbyname("vm.swapusage",&swap,&size,nil,0)==0{reading.values["system.swap"]=Double(swap.xsu_used)/1_073_741_824}
    var level:Int32=0;size=MemoryLayout<Int32>.size
    if sysctlbyname("kern.memorystatus_vm_pressure_level",&level,&size,nil,0)==0 {
      reading.texts["system.memory_pressure"]=level>=4 ? "Critica":level>=2 ? "Attenzione":"Normale"
    }
  }

  // MARK: Apple GPU

  private func appleGPU(into reading:inout SystemSensorReading) {
    var iterator:io_iterator_t=0
    guard IOServiceGetMatchingServices(kIOMainPortDefault,IOServiceMatching("IOAccelerator"),&iterator)==KERN_SUCCESS else{return}
    defer{IOObjectRelease(iterator)}
    while case let service=IOIteratorNext(iterator),service != 0 {
      defer{IOObjectRelease(service)}
      guard let stats=IORegistryEntryCreateCFProperty(service,"PerformanceStatistics" as CFString,kCFAllocatorDefault,0)?
        .takeRetainedValue() as? [String:Any] else{continue}
      if let load=(stats["Device Utilization %"] as? NSNumber)?.doubleValue{reading.values["system.gpu"]=load;break}
    }
  }

  // MARK: IOReport

  private func socActivity(_ report:IOReportSampler.Reading,into reading:inout SystemSensorReading) {
    var cpu=0.0,gpu=0.0,ane=0.0,dram=0.0,any=false
    for(name,watts)in report.power {
      let n=name.uppercased()
      if n.hasSuffix("CPU ENERGY") || n=="CPU ENERGY"{cpu+=watts;any=true}
      else if n.hasPrefix("GPU") && n.contains("ENERGY"){gpu+=watts;any=true}
      else if n.hasPrefix("ANE"){ane+=watts;any=true}
      else if n.hasPrefix("DRAM"){dram+=watts;any=true}
    }
    if any {
      // Without root, recent macOS freezes the CPU energy counters (the GPU's keep
      // running): a CPU that is busy but spent no energy is a frozen counter.
      let cpuLive=cpu>0 || (reading.values["system.cpu"] ?? 0)<1
      if cpuLive{reading.values["system.cpu_power"]=cpu}
      reading.values["system.gpu_power"]=gpu
      reading.values["system.ane_power"]=ane
      if cpuLive{reading.values["system.package_power"]=cpu+gpu+ane+dram}
    }
    // P-cluster frequency: the busiest P cluster's active-state average.
    var pFrequency:Double?
    for(channel,states)in report.states where channel.uppercased().hasPrefix("PCPU") {
      if let activity=IOReportSampler.activity(states,table:pTable),activity.active>0.01 {
        pFrequency=max(pFrequency ?? 0,activity.megahertz)
      }
    }
    if let pFrequency{reading.values["system.cpu_frequency"]=pFrequency}
    else if !pTable.isEmpty,report.states.keys.contains(where:{$0.uppercased().hasPrefix("PCPU")}){reading.values["system.cpu_frequency"]=0}
    if let states=report.states.first(where:{$0.key.uppercased().hasPrefix("GPUPH")})?.value,
      let activity=IOReportSampler.activity(states,table:gpuTable) {
      reading.values["system.gpu_frequency"]=activity.megahertz
      if reading.values["system.gpu"]==nil{reading.values["system.gpu"]=activity.active*100}
    }
  }

  // MARK: Temperatures

  private func temperatures(into reading:inout SystemSensorReading) {
    guard let sensors=hid?.read(),!sensors.isEmpty else{return}
    var cpu=[Double](),gpu=[Double](),die=[Double]()
    for(name,value)in sensors {
      let n=name.lowercased()
      if n.contains("gpu"){gpu.append(value)}
      else if n.contains("acc") || n.contains("cpu"){cpu.append(value)}
      else if n.contains("tdie"){die.append(value)}
    }
    if cpu.isEmpty{cpu=die}
    if let hottest=cpu.max(){reading.values["system.cpu_temperature"]=hottest}
    if let hottest=gpu.max(){reading.values["system.gpu_temperature"]=hottest}
  }
}

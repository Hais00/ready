// SPDX-License-Identifier: GPL-3.0-only
import CoreFoundation
import Darwin
import Foundation

/// libIOReport, the private library Apple's own tools read the SoC's energy
/// counters and performance-state residencies from. No root is needed.
final class IOReportSampler {
  private typealias CopyChannels = @convention(c) (CFString?, CFString?, UInt64, UInt64, UInt64) -> Unmanaged<CFMutableDictionary>?
  private typealias MergeChannels = @convention(c) (CFMutableDictionary, CFDictionary, CFTypeRef?) -> Void
  private typealias CreateSubscription = @convention(c) (UnsafeMutableRawPointer?, CFMutableDictionary,
    UnsafeMutablePointer<Unmanaged<CFMutableDictionary>?>, UInt64, CFTypeRef?) -> OpaquePointer?
  private typealias CreateSamples = @convention(c) (OpaquePointer, CFMutableDictionary, CFTypeRef?) -> Unmanaged<CFDictionary>?
  private typealias CreateDelta = @convention(c) (CFDictionary, CFDictionary, CFTypeRef?) -> Unmanaged<CFDictionary>?
  private typealias ChannelString = @convention(c) (CFDictionary) -> Unmanaged<CFString>?
  private typealias SimpleInteger = @convention(c) (CFDictionary, Int32) -> Int64
  private typealias StateCount = @convention(c) (CFDictionary) -> Int32
  private typealias StateName = @convention(c) (CFDictionary, Int32) -> Unmanaged<CFString>?
  private typealias StateResidency = @convention(c) (CFDictionary, Int32) -> Int64

  private let createSamples:CreateSamples
  private let createDelta:CreateDelta
  private let group:ChannelString,subGroup:ChannelString,name:ChannelString,unit:ChannelString
  private let simple:SimpleInteger
  private let stateCount:StateCount,stateName:StateName,stateResidency:StateResidency
  private let subscription:OpaquePointer
  private let channels:CFMutableDictionary
  private var previous:CFDictionary?
  private var previousTime:UInt64=0

  struct Reading {
    /// Watts per "Energy Model" channel name.
    var power=[String:Double]()
    /// Per performance-state channel (for example "ECPU", "PCPU", "GPUPH"):
    /// residency per state name, in the order the hardware lists them.
    var states=[String:[(name:String,residency:Double)]]()
    var seconds=0.0
  }

  init?() {
    guard let library=dlopen("/usr/lib/libIOReport.dylib",RTLD_NOW) else{return nil}
    func symbol<T>(_ name:String,_ type:T.Type)->T? {dlsym(library,name).map{unsafeBitCast($0,to:type)}}
    guard let copy=symbol("IOReportCopyChannelsInGroup",CopyChannels.self),
      let merge=symbol("IOReportMergeChannels",MergeChannels.self),
      let subscribe=symbol("IOReportCreateSubscription",CreateSubscription.self),
      let samples=symbol("IOReportCreateSamples",CreateSamples.self),
      let delta=symbol("IOReportCreateSamplesDelta",CreateDelta.self),
      let group=symbol("IOReportChannelGetGroup",ChannelString.self),
      let subGroup=symbol("IOReportChannelGetSubGroup",ChannelString.self),
      let name=symbol("IOReportChannelGetChannelName",ChannelString.self),
      let unit=symbol("IOReportChannelGetUnitLabel",ChannelString.self),
      let simple=symbol("IOReportSimpleGetIntegerValue",SimpleInteger.self),
      let stateCount=symbol("IOReportStateGetCount",StateCount.self),
      let stateName=symbol("IOReportStateGetNameForIndex",StateName.self),
      let stateResidency=symbol("IOReportStateGetResidency",StateResidency.self)
    else{return nil}
    let wanted:[(String,String?)]=[("Energy Model",nil),("CPU Stats","CPU Complex Performance States"),
                                   ("GPU Stats","GPU Performance States")]
    var merged:CFMutableDictionary?
    for(groupName,subGroupName)in wanted {
      guard let found=copy(groupName as CFString,subGroupName as CFString?,0,0,0)?.takeRetainedValue() else{continue}
      if let merged{merge(merged,found,nil)}else{merged=found}
    }
    guard let merged else{return nil}
    var subscribed:Unmanaged<CFMutableDictionary>?
    // Samples are taken over the requested channels (as Apple's tools do), not the subscription's copy.
    guard let subscription=subscribe(nil,merged,&subscribed,0,nil) else{return nil}
    subscribed?.release()
    let channels=merged
    self.createSamples=samples;self.createDelta=delta
    self.group=group;self.subGroup=subGroup;self.name=name;self.unit=unit
    self.simple=simple;self.stateCount=stateCount;self.stateName=stateName;self.stateResidency=stateResidency
    self.subscription=subscription;self.channels=channels
  }

  /// The counters accumulated since the previous call (nil on the first).
  func sample()->Reading? {
    guard let current=createSamples(subscription,channels,nil)?.takeRetainedValue() else{return nil}
    let now=clock_gettime_nsec_np(CLOCK_UPTIME_RAW)
    defer{previous=current;previousTime=now}
    guard let previous,now>previousTime,
      let delta=createDelta(previous,current,nil)?.takeRetainedValue(),
      let items=(delta as NSDictionary)["IOReportChannels"] as? [NSDictionary]
    else{return nil}
    var reading=Reading();reading.seconds=Double(now-previousTime)/1e9
    for item in items {
      let channel=item as CFDictionary
      let groupName=group(channel)?.takeUnretainedValue() as String? ?? ""
      let channelName=name(channel)?.takeUnretainedValue() as String? ?? ""
      if groupName=="Energy Model" {
        let label=unit(channel)?.takeUnretainedValue() as String? ?? ""
        let scale:Double
        switch label.trimmingCharacters(in:.whitespaces) {
        case "mJ":scale=1e-3
        case "uJ","µJ":scale=1e-6
        case "nJ":scale=1e-9
        default:continue
        }
        reading.power[channelName]=Double(simple(channel,0))*scale/reading.seconds
      } else {
        var states=[(name:String,residency:Double)]()
        for index in 0..<stateCount(channel) {
          let stateLabel=stateName(channel,index)?.takeUnretainedValue() as String? ?? ""
          states.append((stateLabel,Double(stateResidency(channel,index))))
        }
        if !states.isEmpty{reading.states[channelName]=states}
      }
    }
    return reading
  }

  /// Residency-weighted frequency of the active states and the share of time
  /// spent active. Idle and off states come first; the rest follow the DVFS
  /// table in order.
  static func activity(_ states:[(name:String,residency:Double)],table:[Double])->(megahertz:Double,active:Double)? {
    let idle:Set<String>=["IDLE","OFF","DOWN"]
    let active=states.filter{!idle.contains($0.name.uppercased())}
    let total=states.reduce(0){$0+$1.residency}
    let busy=active.reduce(0){$0+$1.residency}
    guard total>0 else{return nil}
    guard busy>0,!table.isEmpty else{return (0,busy/total)}
    // Tables may start with an "off" entry the residencies do not list.
    let offset=max(0,table.count-active.count)
    var weighted=0.0
    for(index,state)in active.enumerated() {
      let entry=min(table.count-1,index+offset)
      weighted+=state.residency*table[entry]
    }
    return (weighted/busy,busy/total)
  }
}

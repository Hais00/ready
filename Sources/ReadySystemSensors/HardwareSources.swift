// SPDX-License-Identifier: GPL-3.0-only
import CoreFoundation
import Darwin
import Foundation
import IOKit

/// The SoC's DVFS tables in the power manager's device-tree node, in MHz:
/// "voltage-states1" E cores, "5" P cores, "9" GPU. Entries are 8 bytes
/// (frequency, voltage). The "-sram" copies hold kHz; older chips store Hz;
/// M4's plain tables store a period (65 536 000 / value = MHz).
enum DVFSTables {
  static func megahertz(_ index:Int)->[Double] {
    let service=IOServiceGetMatchingService(kIOMainPortDefault,IOServiceNameMatching("pmgr"))
    guard service != 0 else{return []}
    defer{IOObjectRelease(service)}
    for suffix in ["-sram",""] {
      guard let data=IORegistryEntryCreateCFProperty(service,"voltage-states\(index)\(suffix)" as CFString,kCFAllocatorDefault,0)?
        .takeRetainedValue() as? Data,data.count>=8 else{continue}
      let raw=stride(from:0,to:data.count-7,by:8).map{offset in
        data.subdata(in:offset..<offset+4).withUnsafeBytes{$0.loadUnaligned(as:UInt32.self).littleEndian}
      }
      return raw.map{value in
        let v=Double(value)
        if v==0{return 0}
        if v>=1e8{return v/1e6}       // Hz
        if v>=1e5{return v/1e3}       // kHz
        return 65_536_000/v           // period
      }
    }
    return []
  }
}

/// Temperature sensors as the HID event system publishes them (PMU dies,
/// CPU and GPU thermal sensors). Readable by any process.
final class HIDTemperatures {
  private typealias Create = @convention(c) (CFAllocator?) -> Unmanaged<AnyObject>?
  private typealias SetMatching = @convention(c) (AnyObject, CFDictionary) -> Int32
  private typealias CopyServices = @convention(c) (AnyObject) -> Unmanaged<CFArray>?
  private typealias CopyProperty = @convention(c) (AnyObject, CFString) -> Unmanaged<CFTypeRef>?
  private typealias CopyEvent = @convention(c) (AnyObject, Int64, Int32, Int64) -> Unmanaged<AnyObject>?
  private typealias FloatValue = @convention(c) (AnyObject, Int32) -> Double
  private let copyProperty:CopyProperty,copyEvent:CopyEvent,floatValue:FloatValue
  private let client:AnyObject
  private let services:[AnyObject]
  private var names=[String]()
  private static let temperatureEvent:Int64=15

  init?() {
    guard let iokit=dlopen("/System/Library/Frameworks/IOKit.framework/IOKit",RTLD_NOW) else{return nil}
    func symbol<T>(_ name:String,_ type:T.Type)->T? {dlsym(iokit,name).map{unsafeBitCast($0,to:type)}}
    guard let create=symbol("IOHIDEventSystemClientCreate",Create.self),
      let setMatching=symbol("IOHIDEventSystemClientSetMatching",SetMatching.self),
      let copyServices=symbol("IOHIDEventSystemClientCopyServices",CopyServices.self),
      let copyProperty=symbol("IOHIDServiceClientCopyProperty",CopyProperty.self),
      let copyEvent=symbol("IOHIDServiceClientCopyEvent",CopyEvent.self),
      let floatValue=symbol("IOHIDEventGetFloatValue",FloatValue.self),
      let client=create(kCFAllocatorDefault)?.takeRetainedValue()
    else{return nil}
    _=setMatching(client,["PrimaryUsagePage":0xff00,"PrimaryUsage":5] as CFDictionary)
    guard let list=copyServices(client)?.takeRetainedValue() as? [AnyObject],!list.isEmpty else{return nil}
    self.copyProperty=copyProperty;self.copyEvent=copyEvent;self.floatValue=floatValue
    self.client=client;self.services=list
    names=list.map{(copyProperty($0,"Product" as CFString)?.takeRetainedValue() as? String) ?? ""}
  }

  /// Current reading of every sensor, by product name (duplicates keep the hottest).
  func read()->[String:Double] {
    var result=[String:Double]()
    for(index,service)in services.enumerated() {
      guard let event=copyEvent(service,Self.temperatureEvent,0,0)?.takeRetainedValue() else{continue}
      let value=floatValue(event,Int32(Self.temperatureEvent<<16))
      guard value.isFinite,value > -40,value<150 else{continue}
      let name=names[index]
      result[name]=max(result[name] ?? -.infinity,value)
    }
    return result
  }
}

/// The System Management Controller, read through its user client
/// (kSMCHandleYPCEvent with the classic 80-byte SMCKeyData_t).
final class SMCReader {
  private var connection:io_connect_t=0
  private var info=[UInt32:(size:UInt32,type:UInt32)]()

  init?() {
    let service=IOServiceGetMatchingService(kIOMainPortDefault,IOServiceMatching("AppleSMC"))
    guard service != 0 else{return nil}
    defer{IOObjectRelease(service)}
    guard IOServiceOpen(service,mach_task_self_,0,&connection)==KERN_SUCCESS else{return nil}
  }
  deinit{if connection != 0{IOServiceClose(connection)}}

  private static func code(_ key:String)->UInt32{key.utf8.prefix(4).reduce(0){$0<<8|UInt32($1)}}

  private func call(_ input:[UInt8])->[UInt8]? {
    var output=[UInt8](repeating:0,count:80),size=80
    let status=input.withUnsafeBytes{inBytes in output.withUnsafeMutableBytes{outBytes in
      IOConnectCallStructMethod(connection,2,inBytes.baseAddress,80,outBytes.baseAddress,&size)}}
    guard status==KERN_SUCCESS,output[40]==0 else{return nil}
    return output
  }
  private static func put32(_ value:UInt32,_ bytes:inout [UInt8],at offset:Int) {
    withUnsafeBytes(of:value.littleEndian){for(i,b)in $0.enumerated(){bytes[offset+i]=b}}
  }
  private static func get32(_ bytes:[UInt8],at offset:Int)->UInt32 {
    bytes[offset..<offset+4].withUnsafeBytes{$0.loadUnaligned(as:UInt32.self).littleEndian}
  }

  /// A numeric key ("flt ", "ui8 ", "ui16", "ui32", "sp78", "fpe2"), or nil.
  func value(_ key:String)->Double? {
    let k=Self.code(key)
    if info[k]==nil {
      var input=[UInt8](repeating:0,count:80)
      Self.put32(k,&input,at:0);input[42]=9
      guard let out=call(input) else{return nil}
      info[k]=(Self.get32(out,at:28),Self.get32(out,at:32))
    }
    guard let(size,type)=info[k],size>0,size<=32 else{return nil}
    var input=[UInt8](repeating:0,count:80)
    Self.put32(k,&input,at:0);Self.put32(size,&input,at:28);input[42]=5
    guard let out=call(input) else{return nil}
    let bytes=Array(out[48..<48+Int(size)])
    switch String(bytes:withUnsafeBytes(of:type.bigEndian,Array.init),encoding:.ascii) ?? "" {
    case "flt ":return size==4 ? Double(bytes.withUnsafeBytes{$0.loadUnaligned(as:Float32.self)}):nil
    case "ui8 ":return Double(bytes[0])
    case "ui16":return size>=2 ? Double(UInt16(bytes[0])<<8|UInt16(bytes[1])):nil
    case "ui32":return size>=4 ? Double(bytes.prefix(4).reduce(UInt32(0)){$0<<8|UInt32($1)}):nil
    case "sp78":return size>=2 ? Double(Int16(bitPattern:UInt16(bytes[0])<<8|UInt16(bytes[1])))/256:nil
    case "fpe2":return size>=2 ? Double(UInt16(bytes[0])<<8|UInt16(bytes[1]))/4:nil
    default:return nil
    }
  }
}

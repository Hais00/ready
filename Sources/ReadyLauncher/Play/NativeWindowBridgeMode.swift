// SPDX-License-Identifier: GPL-3.0-only
import Foundation

/// Load commands help choose a producer. Only a successful handoff and a
/// presented frame tell us which API a game actually used.
enum NativeWindowBridgeMode: Equatable {
  case windows, metalLayer, metalSurface, externalMetal
  case removableMetal(registryID: UInt64)

  var nativeMetalRegistryID: UInt64? {
    if case .removableMetal(let id) = self { return id }
    return nil
  }

  struct Graphics: OptionSet {
    let rawValue: UInt8
    static let metal = Self(rawValue: 1)
    static let vulkan = Self(rawValue: 2)
    static let openGL = Self(rawValue: 4)
    static let appKit = Self(rawValue: 8)
  }

  struct Linkage {
    var graphics: Graphics = []
    var protectedImage = false

    mutating func record(_ path: String) {
      let name = (path as NSString).lastPathComponent
      switch name {
      case "Metal", "MetalKit": graphics.insert(.metal)
      case "Vulkan", "MoltenVK", "libMoltenVK.dylib", "libvulkan.dylib", "libvulkan.1.dylib": graphics.insert(.vulkan)
      case "OpenGL": graphics.insert(.openGL)
      case "Cocoa", "AppKit": graphics.insert(.appKit)
      default: break
      }
      if Self.protectedComponent(path) { protectedImage = true }
    }

    static func protectedComponent(_ name: String) -> Bool {
      let normalized = name.lowercased().replacingOccurrences(of: "_", with: "")
        .replacingOccurrences(of: "-", with: "")
      return normalized.contains("easyanticheat") || normalized.contains("battleye") ||
        normalized.contains("startprotectedgame") || normalized.contains("libbeclient")
    }
  }

  /// Parse the same slice the Apple Silicon launcher selects. NativeBinaryProbe
  /// separately verifies architecture, platform, file type and FAT boundaries.
  static func linkage(_ data: Data) -> Linkage? {
    guard data.count >= 32 else { return nil }
    func number(_ offset:Int,_ little:Bool)->UInt32? {
      guard offset>=0,offset<=data.count-4 else{return nil}
      var value:UInt32=0;for i in 0..<4{value|=UInt32(data[offset+i])<<((little ? i:3-i)*8)};return value
    }
    var base=0,size=data.count
    let fat=number(0,false) ?? 0
    if [UInt32(0xcafebabe),0xbebafeca,0xcafebabf,0xbfbafeca].contains(fat) {
      let little=fat==0xbebafeca || fat==0xbfbafeca,wide=fat==0xcafebabf || fat==0xbfbafeca
      let stride=wide ? 32:20
      guard let count=number(4,little),count>0,count<=64,8+Int(count)*stride<=data.count else{return nil}
      func long(_ offset:Int)->UInt64? {
        guard let a=number(offset,little),let b=number(offset+4,little)else{return nil}
        return little ? UInt64(a)|(UInt64(b)<<32):(UInt64(a)<<32)|UInt64(b)
      }
      var selected:(Int,Int)?,intel:(Int,Int)?
      for i in 0..<Int(count){let at=8+i*stride
        guard let cpu=number(at,little),let start=wide ? long(at+8):number(at+8,little).map(UInt64.init),let length=wide ? long(at+16):number(at+12,little).map(UInt64.init),start<=UInt64(data.count),length<=UInt64(data.count)-start else{return nil}
        if cpu==0x0100000c{selected=(Int(start),Int(length))};if cpu==0x01000007{intel=(Int(start),Int(length))}
      }
      guard let slice=selected ?? intel else{return nil};base=slice.0;size=slice.1
    }
    guard size>=32,let magic=number(base,false),magic==0xcffaedfe || magic==0xfeedfacf else{return nil}
    let little=magic==0xcffaedfe
    guard let count=number(base+16,little),let bytes=number(base+20,little),count<=4096,bytes<=1024*1024,Int(bytes)<=size-32 else{return nil}
    var offset=base+32, result=Linkage();let end=offset+Int(bytes)
    for _ in 0..<count {
      guard offset<=end-8,let command=number(offset,little),let length=number(offset+4,little),length>=8,Int(length)<=end-offset else{return nil}
      if [UInt32(0xc),0x80000018,0x8000001f,0x80000023].contains(command){
        guard length>=24,let name=number(offset+8,little),name>=24,name<length else{return nil}
        let content=data[(offset+Int(name))..<(offset+Int(length))];guard let zero=content.firstIndex(of:0),let path=String(data:content[..<zero],encoding:.utf8)else{return nil}
        result.record(path)
      } else if command == 0x19 {
        guard length >= 72 else { return nil }
        let name = data[(offset+8)..<(offset+24)].prefix { $0 != 0 }
        if name.elementsEqual("__RESTRICT".utf8) { result.protectedImage = true }
      }
      offset+=Int(length)
    }
    return offset == end ? result : nil
  }
}

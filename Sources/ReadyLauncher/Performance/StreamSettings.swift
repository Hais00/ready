// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import LauncherCore
import ReadyTelemetry

/// How the game's frames travel to Ready's window when they are streamed with
/// PyroWave (encoded on the external GPU, decoded on the Mac). Shared by every
/// game; changes reach a running game from its next frame.
struct StreamSettings:Codable,Equatable {
  static let defaultMegabits=2000
  /// The choices offered, in Mbps. The engine spreads the rate over the
  /// window's screen refresh and keeps each frame between 64 KiB and 8 MiB.
  static let steps=[50,100,150,200,225,250,500,750,900,1000,1500,2000,2500,3000,4000,5000,6000,8000]
  static let minimumFrameBytes=64.0*1024,maximumFrameBytes=8.0*1024*1024

  enum Preset: String, Codable { case auto, custom }
  var preset = Preset.auto
  var requestedRate: UInt32 { preset == .auto ? 0 : UInt32(clamping: min(20_000, max(50, megabitsPerSecond))) }
  func resolved(width: Int, height: Int) -> ReadyStreamPreset {
    ready_stream_preset(UInt32(clamping: width), UInt32(clamping: height), requestedRate, UInt32(clamping: chroma))
  }
  var megabitsPerSecond=defaultMegabits
  var chroma=444
  enum Return: String, Codable, CaseIterable {
    case pyrowave, framebuffer
    var title: String { self == .pyrowave ? "PyroWave" : loc("Framebuffer puro") }
  }
  var transport = Return.pyrowave

  init(){}
  init(from decoder:Decoder) throws {
    let c=try decoder.container(keyedBy:CodingKeys.self)
    preset = (try? c.decode(Preset.self, forKey: .preset)) ?? .auto
    chroma = (try? c.decode(Int.self, forKey: .chroma)) == 420 ? 420 : 444
    transport = (try? c.decode(Return.self, forKey: .transport)) ?? .pyrowave
    megabitsPerSecond = min(20_000, max(50, (try? c.decode(Int.self, forKey: .megabitsPerSecond)) ?? Self.defaultMegabits))
  }

  /// Bytes per frame at REFRESH Hz, as the engine clamps them.
  func frameBytes(refresh:Double)->Double {
    let raw=Double(megabitsPerSecond)*1e6/8/max(1,refresh)
    return min(Self.maximumFrameBytes,max(Self.minimumFrameBytes,raw))
  }
  /// The rate the engine really uses at REFRESH Hz (after the per-frame bounds).
  func effectiveMegabits(refresh:Double)->Double{frameBytes(refresh:refresh)*8*max(1,refresh)/1e6}

  private static let key="pyrowaveStream.v1"
  static let changed=Notification.Name("app.ready.performance.stream-settings")

  static func load()->StreamSettings {
    guard let data=UserDefaults.standard.data(forKey:key),
      let settings=try? JSONDecoder().decode(StreamSettings.self,from:data) else{return StreamSettings()}
    return settings
  }
  func save() {
    guard let data=try? JSONEncoder().encode(self) else{return}
    UserDefaults.standard.set(data,forKey:Self.key)
    NotificationCenter.default.post(name:Self.changed,object:nil)
  }
  static func update(_ change:(inout StreamSettings)->Void){var s=load();change(&s);s.save()}
}

/// The stream settings the engine reports for the running game.
struct StreamInfo:Equatable {
  enum Transport:UInt32 {case none=0,pyrowave=1,framebuffer=2,display=3,apple=4}
  var transport=Transport.none
  var chroma:UInt32=0
  var sourceWidth:UInt32=0,sourceHeight:UInt32=0
  var outputWidth:UInt32=0,outputHeight:UInt32=0
  var refresh=0.0
  var targetMegabits=0.0
  var budgetBytes:UInt64=0

  var title:String {
    switch transport {
    case .none:"—"
    case .pyrowave:"PyroWave"
    case .framebuffer:"Framebuffer"
    case .display:loc("Uscita diretta")
    case .apple:"Metal"
    }
  }
}

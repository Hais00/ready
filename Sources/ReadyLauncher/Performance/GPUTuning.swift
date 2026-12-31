// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import LauncherCore

/// One set of card settings (Impostazioni › Prestazioni): fans, clocks and
/// voltage, power and temperature limits, lighting. Values left at their
/// neutral setting are not sent: the card keeps its own default for them.
struct GPUTuningProfile:Codable,Equatable,Identifiable {
  enum FanMode:String,Codable,CaseIterable {
    case automatic,fixed,curve
    var title:String{switch self{case .automatic:loc("Automatiche");case .fixed:loc("Valore fisso");case .curve:loc("Curva")}}
  }
  enum LEDMode:String,Codable,CaseIterable {
    case unchanged,off,steady,breathing,cycle
    var title:String {
      switch self{case .unchanged:loc("Come impostati dalla scheda");case .off:loc("Spenti");case .steady:loc("Colore fisso")
      case .breathing:loc("Respiro");case .cycle:loc("Ciclo dei colori")}
    }
    var engineName:String{switch self{case .unchanged:"default";case .off:"off";case .steady:"static";case .breathing:"breathing";case .cycle:"cycle"}}
  }
  /// Low latency for every game, as the Windows drivers' setting (NVIDIA Low Latency Mode, AMD
  /// Anti-Lag): the engine decides when the game may begin its next frame.
  enum LowLatencyMode:String,Codable,CaseIterable {
    case off,on,ultra
    var title:String{switch self{case .off:loc("Spenta");case .on:loc("Attiva");case .ultra:loc("Ultra")}}
  }
  struct FanPoint:Codable,Equatable{var temperature:Int;var percent:Int}
  /// One level of the AMD clock/voltage table (pp_od_clk_voltage).
  struct ClockPoint:Codable,Equatable{var level:Int;var megahertz:Int;var millivolts:Int}

  var id=UUID()
  var name:String
  var fanMode=FanMode.automatic
  var fanPercent=50
  var fanCurve=GPUTuningProfile.defaultCurve
  var powerPercent=100
  var temperatureLimit=0          // °C; 0 = the card's own target
  var coreOffset=0,memoryOffset=0 // NVIDIA, MHz
  var coreMaximum=0               // NVIDIA, MHz; 0 = no cap
  var amdCurveEnabled=false
  var amdCore=[ClockPoint](),amdMemory=[ClockPoint]()
  var ledMode=LEDMode.unchanged
  var ledColor="FF2D2D"
  var ledBrightness=100
  var ledSpeed=1
  var lowLatency:LowLatencyMode?  // nil = off (profiles saved before this setting existed)

  static let defaultCurve=[FanPoint(temperature:30,percent:30),FanPoint(temperature:50,percent:40),
                           FanPoint(temperature:65,percent:55),FanPoint(temperature:75,percent:75),
                           FanPoint(temperature:85,percent:100)]

  init(name:String){self.name=name}

  /// Whether every setting is left to the card.
  var isStock:Bool{requestText.isEmpty}

  /// The engine's request ("key=value" lines, Docs/GPU_TUNING.md).
  var requestText:String {
    var lines=[String]()
    switch fanMode {
    case .automatic:break
    case .fixed:lines+=["fan.mode=fixed","fan.percent=\(fanPercent)"]
    case .curve:
      lines+=["fan.mode=curve","fan.curve="+fanCurve.sorted{$0.temperature<$1.temperature}
        .map{"\($0.temperature):\($0.percent)"}.joined(separator:",")]
    }
    if powerPercent != 100{lines.append("power.percent=\(powerPercent)")}
    if temperatureLimit>0{lines.append("temperature.limit=\(temperatureLimit)")}
    if coreOffset != 0{lines.append("clock.core_offset=\(coreOffset)")}
    if memoryOffset != 0{lines.append("clock.memory_offset=\(memoryOffset)")}
    if coreMaximum>0{lines.append("clock.core_max=\(coreMaximum)")}
    // amdgpu cannot report the initial table until it has booted with
    // OverDrive. The switch is meaningful even before there are points.
    if amdCurveEnabled {
      lines.append("amd.overdrive=1")
      if !amdCore.isEmpty{lines.append("amd.sclk="+amdCore.map{"\($0.level):\($0.megahertz):\($0.millivolts)"}.joined(separator:";"))}
      if !amdMemory.isEmpty{lines.append("amd.mclk="+amdMemory.map{"\($0.level):\($0.megahertz):\($0.millivolts)"}.joined(separator:";"))}
    }
    if ledMode != .unchanged {
      lines+=["led.mode="+ledMode.engineName,"led.color="+ledColor,"led.brightness=\(ledBrightness)","led.speed=\(ledSpeed)"]
    }
    if let mode=lowLatency,mode != .off{lines.append("latency.mode="+mode.rawValue)}
    return lines.isEmpty ? "":lines.joined(separator:"\n")+"\n"
  }
}

/// What the card in use allows, as the engine reports it (capability lines).
struct GPUTuningCapabilities:Equatable {
  var values=[String:String]()
  init(text:String) {
    for line in text.split(separator:"\n") {
      guard let eq=line.firstIndex(of:"=") else{continue}
      values[String(line[..<eq])]=String(line[line.index(after:eq)...])
    }
  }
  init(){}
  var isEmpty:Bool{values.isEmpty}
  func number(_ key:String)->Double?{values[key].flatMap(Double.init)}
  func flag(_ key:String)->Bool{values[key]=="1"}
  var vendor:String{values["vendor"] ?? ""}
  var isNVIDIA:Bool{vendor=="nvidia"}
  var isAMD:Bool{vendor=="amdgpu"}
  func range(_ key:String)->ClosedRange<Int>? {
    guard let text=values[key] else{return nil}
    let parts=text.split(separator:":").compactMap{Int($0)}
    return parts.count==2 && parts[0]<=parts[1] ? parts[0]...parts[1]:nil
  }
  /// The card's AMD table now (level:MHz:mV;...).
  func points(_ key:String)->[GPUTuningProfile.ClockPoint] {
    (values[key] ?? "").split(separator:";").compactMap { item in
      let p=item.split(separator:":").compactMap{Int($0)}
      return p.count==3 ? GPUTuningProfile.ClockPoint(level:p[0],megahertz:p[1],millivolts:p[2]):nil
    }
  }
}

/// The engine's answer to the last request: "key=ok detail" / "key=error detail".
struct GPUTuningStatus:Equatable {
  struct Item:Equatable{let key:String;let ok:Bool;let detail:String}
  var items=[Item]()
  init(text:String) {
    for line in text.split(separator:"\n") {
      guard let eq=line.firstIndex(of:"=") else{continue}
      let rest=line[line.index(after:eq)...]
      let ok=rest.hasPrefix("ok")
      let detail=rest.split(separator:" ",maxSplits:1).dropFirst().first.map(String.init) ?? ""
      items.append(Item(key:String(line[..<eq]),ok:ok,detail:detail))
    }
  }
  init(){}
  var errors:[Item]{items.filter{!$0.ok}}
}

/// Profiles, which one each game uses, and the capabilities last reported by
/// each card (so the editor knows the ranges between sessions).
struct GPUTuningStore:Codable,Equatable {
  static let changed=Notification.Name("app.ready.gpuTuning.changed")
  private static let key="gpuTuning.v1"

  var profiles=[GPUTuningProfile(name:loc("Predefinito"))]
  var defaultProfile:UUID?
  var games=[String:UUID]()            // game id → profile
  var gameTitles=[String:String]()
  var cards=[String:String]()          // "vvvv:dddd" → capability text
  var lastCard:String?

  static func load()->GPUTuningStore {
    guard let data=UserDefaults.standard.data(forKey:key),
          var store=try? JSONDecoder().decode(GPUTuningStore.self,from:data) else{return GPUTuningStore()}
    if store.profiles.isEmpty{store.profiles=[GPUTuningProfile(name:loc("Predefinito"))]}
    return store
  }
  func save() {
    if let data=try? JSONEncoder().encode(self){UserDefaults.standard.set(data,forKey:Self.key)}
  }
  @discardableResult static func update(_ change:(inout GPUTuningStore)->Void)->GPUTuningStore {
    var store=load()
    let before=store
    change(&store)
    if store != before {
      store.save()
      NotificationCenter.default.post(name:changed,object:nil)
    }
    return store
  }

  func profile(_ id:UUID?)->GPUTuningProfile?{id.flatMap{id in profiles.first{$0.id==id}}}
  var defaultProfileValue:GPUTuningProfile{profile(defaultProfile) ?? profiles[0]}
  /// The service boots amdgpu once. Enable its OverDrive interface if an
  /// assigned profile needs it, without applying that game's clock table.
  var libraryRequest: String {
    let profile = defaultProfileValue
    var text = profile.requestText
    if text.isEmpty || text == "amd.overdrive=1\n" { text += "library.idle=1\n" }
    if !profile.amdCurveEnabled && profiles.contains(where: { $0.amdCurveEnabled && games.values.contains($0.id) }) {
      text += "amd.overdrive=1\n"
    }
    return text
  }
  /// The game's own profile, else the default one.
  func profile(forGame gameID:String?)->GPUTuningProfile {
    if let gameID,let own=profile(games[gameID]){return own}
    return defaultProfileValue
  }
  func capabilities(card:String?)->GPUTuningCapabilities {
    guard let card=card ?? lastCard,let text=cards[card] else{return GPUTuningCapabilities()}
    return GPUTuningCapabilities(text:text)
  }
  mutating func remove(_ id:UUID) {
    guard profiles.count>1 else{return}
    profiles.removeAll{$0.id==id}
    if defaultProfile==id{defaultProfile=nil}
    games=games.filter{$0.value != id}
  }
  static func cardKey(vendor:UInt32,device:UInt32)->String{String(format:"%04x:%04x",vendor,device)}
}

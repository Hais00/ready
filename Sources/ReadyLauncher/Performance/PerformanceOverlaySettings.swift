// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import LauncherCore

/// What the on-screen display shows and where. Shared by every game.
struct PerformanceOverlaySettings:Codable,Equatable {
  enum Corner:String,Codable,CaseIterable {
    case topLeft,topRight,bottomLeft,bottomRight
    var title:String {
      switch self {
      case .topLeft:loc("In alto a sinistra")
      case .topRight:loc("In alto a destra")
      case .bottomLeft:loc("In basso a sinistra")
      case .bottomRight:loc("In basso a destra")
      }
    }
  }
  enum Layout:String,Codable,CaseIterable {
    case column,row
    var title:String{self == .column ? loc("Colonna"):loc("Riga")}
  }
  enum Size:String,Codable,CaseIterable {
    case small,medium,large
    var title:String {switch self{case .small:loc("Piccola");case .medium:loc("Media");case .large:loc("Grande")}}
    var scale:Double {switch self{case .small:0.85;case .medium:1;case .large:1.3}}
  }

  /// Which frame times the graph draws: the game's presents, the frames
  /// shown in Ready's window (the stream), or both.
  enum GraphSource:String,Codable,CaseIterable {
    case game,stream,both,gpu
    var title:String {switch self{case .game:loc("Grafico: gioco");case .stream:loc("Grafico: uscita");case .both:loc("Grafico: gioco + uscita");case .gpu:loc("Grafico: GPU")}}
  }

  // Old profiles only had the game clock in the default selection.
  // Remember explicit opt-outs after the first edit.
  private var hasOutputSelection = true
  private var hasLiveLow = true
  var showOnGame=false
  var sensors=PerformanceSensors.defaultSelection
  private var sensorOrder: [String] = []
  private var orderedGroups: [PerformanceSensorGroup] = []
  var corner=Corner.topLeft
  var layout=Layout.column
  var size=Size.medium
  var backgroundOpacity=0.45
  var showGraph=true
  var graphSource=GraphSource.game

  init(){}
  /// Settings saved by older versions lack the newer keys: those keep their defaults.
  init(from decoder:Decoder) throws {
    let c=try decoder.container(keyedBy:CodingKeys.self)
    let d=PerformanceOverlaySettings()
    showOnGame=(try? c.decodeIfPresent(Bool.self,forKey:.showOnGame)) ?? d.showOnGame
    sensors=(try? c.decodeIfPresent([String].self,forKey:.sensors)) ?? d.sensors
    if (try? c.decode(Bool.self,forKey:.hasOutputSelection)) != true,
       let index = sensors.firstIndex(of:"fps"), !sensors.contains("stream.fps") {
      sensors.insert("stream.fps", at:index+1)
    }
    if (try? c.decode(Bool.self,forKey:.hasLiveLow)) != true {
      for (anchor, live) in [("fps.low1","fps.liveLow1"), ("stream.low1","stream.liveLow1")] {
        if let index = sensors.firstIndex(of: anchor), !sensors.contains(live) {
          sensors.insert(live, at:index)
        }
      }
    }
    sensorOrder = (try? c.decode([String].self, forKey: .sensorOrder)) ?? []
    orderedGroups = (try? c.decode([PerformanceSensorGroup].self, forKey: .orderedGroups)) ?? []
    corner=(try? c.decodeIfPresent(Corner.self,forKey:.corner)) ?? d.corner
    layout=(try? c.decodeIfPresent(Layout.self,forKey:.layout)) ?? d.layout
    size=(try? c.decodeIfPresent(Size.self,forKey:.size)) ?? d.size
    backgroundOpacity=(try? c.decodeIfPresent(Double.self,forKey:.backgroundOpacity)) ?? d.backgroundOpacity
    showGraph=(try? c.decodeIfPresent(Bool.self,forKey:.showGraph)) ?? d.showGraph
    graphSource=(try? c.decodeIfPresent(GraphSource.self,forKey:.graphSource)) ?? d.graphSource
  }

  var selectedSensors:[PerformanceSensor]{sensors.compactMap{PerformanceSensors.byID[$0]}}

  var groupOrder: [PerformanceSensorGroup] {
    var seen = Set<PerformanceSensorGroup>()
    return (orderedGroups + selectedSensors.map(\.group) + PerformanceSensorGroup.allCases).filter { seen.insert($0).inserted }
  }

  /// Never save this projection. A selection made with one card remains
  /// available when that card returns, even if another driver lacks it.
  func visible(in snapshot: PerformanceSnapshot) -> Self {
    var copy = self
    let channels = snapshot.availableChannels
    copy.sensors = sensors.filter(channels.offers)
    if graphSource == .gpu && !channels.offers("frametime.gpu") { copy.graphSource = .game }
    if channels.outputTimeMissing && (graphSource == .stream || graphSource == .both) { copy.graphSource = .game }
    return copy
  }

  mutating func toggle(_ id: String) {
    guard PerformanceSensors.byID[id] != nil else { return }
    orderedGroups = groupOrder
    if let index = sensors.firstIndex(of: id) {
      rememberSensorOrder()
      sensors.remove(at: index)
      return
    }
    rememberSensorOrder()
    if let position = sensorOrder.firstIndex(of: id) {
      let following = Set(sensorOrder.dropFirst(position + 1))
      let insertion = sensors.firstIndex(where: following.contains) ?? sensors.endIndex
      sensors.insert(id, at: insertion)
    } else {
      sensors.append(id)
      sensorOrder.append(id)
    }
  }

  private mutating func rememberSensorOrder() {
    let remembered = Set(sensorOrder)
    sensorOrder.append(contentsOf: sensors.filter { !remembered.contains($0) })
  }

  mutating func move(_ id: String, by offset: Int, among visibleIDs: [String]) {
    guard let group = PerformanceSensors.byID[id]?.group, let index = sensors.firstIndex(of: id) else { return }
    let visible = Set(visibleIDs)
    let slots = sensors.indices.filter { visible.contains(sensors[$0]) && PerformanceSensors.byID[sensors[$0]]?.group == group }
    guard let placement = slots.firstIndex(of: index),
      slots.indices.contains(placement + offset) else { return }
    rememberSensorOrder()
    let target = slots[placement + offset]
    if let from = sensorOrder.firstIndex(of: id), let to = sensorOrder.firstIndex(of: sensors[target]) {
      sensorOrder.swapAt(from, to)
    }
    sensors.swapAt(index, target)
  }

  mutating func moveGroup(_ group: PerformanceSensorGroup, by offset: Int, among visibleGroups: [PerformanceSensorGroup]) {
    let visible = Set(visibleGroups)
    var order = groupOrder
    let slots = order.indices.filter { visible.contains(order[$0]) }
    guard let placement = slots.firstIndex(where: { order[$0] == group }),
      slots.indices.contains(placement + offset) else { return }
    order.swapAt(slots[placement], slots[placement + offset])
    orderedGroups = order
  }

  private static let key="performanceOverlay.v1"
  static let changed=Notification.Name("app.ready.performance.overlay-settings")

  static func load(from defaults: UserDefaults = .standard)->PerformanceOverlaySettings {
    guard let data=defaults.data(forKey:key),
      var settings=try? JSONDecoder().decode(PerformanceOverlaySettings.self,from:data) else{return PerformanceOverlaySettings()}
    var seen = Set<String>()
    settings.sensors=settings.sensors.filter{seen.insert($0).inserted}
    return settings
  }
  func save(to defaults: UserDefaults = .standard) {
    guard let data=try? JSONEncoder().encode(self) else{return}
    defaults.set(data,forKey:Self.key)
    NotificationCenter.default.post(name:Self.changed,object:nil)
  }
  /// Keep an existing HUD configuration authoritative during migration.
  static func migrateLegacyHUD(in defaults: UserDefaults = .standard) {
    guard defaults.object(forKey: key) == nil else { return }
    var settings = Self()
    settings.showOnGame = true
    settings.save(to: defaults)
  }

  static func update(_ change:(inout PerformanceOverlaySettings)->Void) {
    var settings=load();change(&settings);settings.save()
  }
}

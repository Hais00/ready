// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import ReadyInput

/// What Qt needs to draw the controller by itself on the external display. Places
/// and words travel with the page; only what moves is sent while it moves.
struct DisplayControllerContent: Encodable {
  typealias Rect = DisplayPerformanceContent.Rect
  struct Stick: Encodable {
    let title: String
    let rect: Rect
    let centerX: CGFloat, centerY: CGFloat, radius: CGFloat
    /// Parts of the travel. ZONE is "round", "cross" or "".
    let deadzone: Double, outer: Double
    let zone: String
    /// Its press among the buttons.
    let bit: Int
  }
  struct Trigger: Encodable { let title: String; let name: Rect; let bar: Rect }
  struct Button: Encodable { let title: String; let bit: Int; let rect: Rect }
  struct Map: Encodable { let title: String; let name: Rect; let rect: Rect }

  var sticks = [Stick]()
  var triggers = [Trigger]()
  var buttons = [Button]()
  var maps = [Map]()

  @MainActor init(_ view: ControllerPreviewView) {
    let layout = view.arrangement(view.bounds.width)
    let presses = [READY_BUTTON_L3, READY_BUTTON_R3].map { $0.rawValue.trailingZeroBitCount }
    sticks = zip(zip(view.sticks, layout.sticks), presses).map { pair, bit in
      let (stick, frame) = pair
      let tuning = stick.tuning
      let cross = tuning.shape == .axial || tuning.shape == .square
      return Stick(title: stick.title, rect: Rect(frame),
        centerX: frame.minX + stick.center.x, centerY: frame.minY + stick.center.y, radius: stick.radius,
        deadzone: Double(tuning.deadzone), outer: Double(tuning.outerDeadzone),
        zone: tuning.shape == .none || tuning.deadzone <= 0 ? "" : cross ? "cross" : "round", bit: bit)
    }
    triggers = view.displayTriggers.enumerated().map { index, title in
      Trigger(title: title, name: Rect(layout.triggerNames[index]), bar: Rect(layout.triggers[index]))
    }
    buttons = zip(view.displayButtons, layout.buttons).map { Button(title: $0.title, bit: $0.bit, rect: Rect($1)) }
  }
  @MainActor init(_ view: ControllerMapPair) {
    maps = zip(ControllerMapPair.names, ControllerMapPair.frames(view.bounds.width)).map {
      Map(title: $0, name: Rect($1.title), rect: Rect($1.map))
    }
  }
}

/// One line for the display's control channel: its kind, then JSON.
struct DisplayControllerMessage: Equatable {
  enum Kind: String { case live = "controller-live", maps = "controller-maps" }
  let kind: Kind
  let json: String
  var line: String { kind.rawValue + " " + json }

  private struct Live: Encodable {
    /// Per stick: x and y as the game receives them (up positive), then the raw position (down positive).
    let sticks: [[Double]]
    let triggers: [Double]
    let buttons: UInt32
  }
  private struct Maps: Encodable {
    struct Stick: Encodable { var radii: [Double]?, spokes: [Int]?, bars: [Int]?, point: [Double]? }
    let sticks: [Stick]
    let progress: String
  }

  private init<T: Encodable>(_ kind: Kind, _ value: T) {
    let encoder = JSONEncoder()
    encoder.outputFormatting = .sortedKeys
    self.kind = kind
    json = (try? encoder.encode(value)).map { String(decoding: $0, as: UTF8.self) } ?? "{}"
  }
  private static func round(_ value: Double, _ steps: Double) -> Double { (value * steps).rounded() / steps }

  static func live(_ live: ControllerLiveState) -> Self {
    let s = live.processed
    func unit(_ value: Int16) -> Double { round(Double(max(-32767, value)) / 32767, 1000) }
    func raw(_ value: Float) -> Double { round((Double(value) - 128) / 127.5, 1000) }
    return Self(.live, Live(
      sticks: [[unit(s.lx), unit(s.ly), raw(live.raw[0]), raw(live.raw[1])], [unit(s.rx), unit(s.ry), raw(live.raw[2]), raw(live.raw[3])]],
      triggers: [s.lt, s.rt].map { round(Double($0) / 65535, 1000) }, buttons: s.buttons))
  }

  static func maps(_ sticks: [ControllerStickDrawing], progress: String) -> Self {
    func pair(_ p: CGPoint) -> [Double] { [round(p.x, 10), round(p.y, 10)] }
    return Self(.maps, Maps(sticks: sticks.map { stick in
      switch stick {
      case .measured(let radii, let point): return .init(radii: radii.map { round($0, 10) }, point: point.map(pair))
      case .flick(let spokes, let bars, let point): return .init(spokes: spokes, bars: bars, point: pair(point))
      }
    }, progress: progress))
  }
}

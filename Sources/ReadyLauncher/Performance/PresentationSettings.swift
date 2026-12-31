// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import LauncherCore

/// Vulkan presentation policy shared by the two Wine backends. Selecting a
/// profile for editing never changes the game's actual display or transport.
struct PresentationSettings: Equatable {
  enum Output: String, CaseIterable {
    case monitor, pyrowave, framebuffer

    init(route: ResidentVideoRoute, monitorAvailable: Bool = true) {
      self = monitorAvailable && !route.macGame
        ? .monitor : (route.transport == .pyrowave ? .pyrowave : .framebuffer)
    }
    static var current: Self { Self(route: .current) }
    var title: String {
      switch self {
      case .monitor: loc("Monitor della GPU")
      case .pyrowave: loc("Mac · PyroWave")
      case .framebuffer: loc("Mac · Framebuffer")
      }
    }
    var key: String { "ready.presentation.v1." + rawValue }
  }

  enum Preset: String, Codable, CaseIterable {
    case auto, performance, lowLatency, ultra, custom
    var title: String {
      switch self {
      case .auto: loc("Automatico")
      case .performance: loc("Prestazioni")
      case .lowLatency: loc("Latenza bassa")
      case .ultra: loc("Ultra")
      case .custom: loc("Personalizzato")
      }
    }
  }

  enum Mode: String, Codable, CaseIterable {
    case auto, fifo, immediate, mailbox
    var title: String {
      switch self {
      case .auto: loc("Automatica")
      case .fifo: loc("FIFO · VSync")
      case .immediate: loc("Immediate")
      case .mailbox: loc("Mailbox")
      }
    }
  }

  enum Scheduling: String, Codable, CaseIterable {
    case auto, on, off
    var title: String {
      switch self {
      case .auto: loc("Automatica")
      case .on: loc("Asincrona")
      case .off: loc("Sincrona")
      }
    }
  }

  struct Values: Codable, Equatable {
    var mode: Mode = .auto
    var images = 0
    var renderQueue = 0
    var inFlight = 0
    var scheduling: Scheduling = .auto

    static let imageChoices = [0] + Array(2...8)
    static let renderChoices = Array(0...8)
    static let flightChoices = Array(0...3)

    mutating func validate() {
      if !Self.imageChoices.contains(images) { images = 0 }
      if !Self.renderChoices.contains(renderQueue) { renderQueue = 0 }
      if !Self.flightChoices.contains(inFlight) { inFlight = 0 }
    }
  }

  private struct Selection: Codable, Equatable {
    var preset: Preset = .auto
    var custom = Values()
  }

  let output: Output
  private var selection = Selection()
  var preset: Preset {
    get { selection.preset }
    set { selection.preset = newValue }
  }
  var values: Values {
    switch preset {
    case .auto: return Values()
    case .performance, .lowLatency, .ultra:
      let onMac: Mode = preset == .ultra ? .immediate : .mailbox
      return Values(mode: output == .monitor ? .auto : onMac, images: 3,
                    renderQueue: preset == .performance ? 3 : 1,
                    inFlight: preset == .performance ? 3 : (preset == .lowLatency ? 2 : 1),
                    scheduling: .on)
    case .custom: return selection.custom
    }
  }

  mutating func customize(_ change: (inout Values) -> Void) {
    var next = values
    change(&next)
    next.validate()
    selection = Selection(preset: .custom, custom: next)
  }

  var environment: [String: String] {
    let v = values
    return [
      "READY_PRESENT_MODE": v.mode.rawValue,
      "READY_SWAPCHAIN_IMAGES": String(v.images),
      "READY_RENDER_QUEUE": String(v.renderQueue),
      "READY_FRAMES_IN_FLIGHT": String(v.inFlight),
      "READY_PRESENT_ASYNC": v.scheduling.rawValue
    ]
  }

  static func load(for output: Output = .current, defaults: UserDefaults = .standard) -> Self {
    var settings = Self(output: output)
    if let data = defaults.data(forKey: output.key),
       var saved = try? JSONDecoder().decode(Selection.self, from: data) {
      saved.custom.validate()
      settings.selection = saved
    }
    return settings
  }

  func save(defaults: UserDefaults = .standard) {
    if let data = try? JSONEncoder().encode(selection) {
      defaults.set(data, forKey: output.key)
    }
  }
}

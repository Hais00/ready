// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import LauncherCore

enum ReadyWebApp: Hashable, Encodable, Sendable {
  case browser, installed(InstalledWebApp)

  var rawValue: String {
    switch self {
    case .browser: "browser"
    case .installed(let item): "web-" + item.id.uuidString.lowercased()
    }
  }
  var saved: InstalledWebApp? { if case .installed(let app) = self { return app }; return nil }
  func encode(to encoder: Encoder) throws {
    var value = encoder.singleValueContainer()
    try value.encode(rawValue)
  }
  var title: String {
    switch self {
    case .browser: loc("Browser")
    case .installed(let item): item.name
    }
  }
  var subtitle: String {
    switch self {
    case .browser: loc("Naviga sul web")
    case .installed(let item): item.url.host ?? loc("Web app")
    }
  }
  var home: URL {
    switch self {
    case .browser: URL(string: "about:blank")!
    case .installed(let item): item.url
    }
  }
  var dockID: String { "nav." + rawValue }
  var symbol: ReadyDockSymbol { .browser }

  func allowsNavigation(_ url: URL) -> Bool {
    BrowserAddress.allowed(url) || url.absoluteString == "about:blank"
  }
}

enum WebAppAction: String, CaseIterable, Codable {
  case home, back, forward, reload, browser, close
  var label: String {
    switch self {
    case .home: loc("Home")
    case .back: loc("Indietro")
    case .forward: loc("Avanti")
    case .reload: loc("Ricarica")
    case .browser: loc("Apri nel browser")
    case .close: loc("Chiudi")
    }
  }
  var symbol: String {
    switch self {
    case .home: "house"
    case .back: "chevron.left"
    case .forward: "chevron.right"
    case .reload: "arrow.clockwise"
    case .browser: "safari"
    case .close: "xmark"
    }
  }
}

enum WebMediaAction: String, CaseIterable, Codable {
  case previous, toggle, next
  func symbol(playing: Bool) -> String {
    switch self {
    case .previous: "backward.end.fill"
    case .toggle: playing ? "pause.fill" : "play.fill"
    case .next: "forward.end.fill"
    }
  }
  func label(playing: Bool) -> String {
    switch self {
    case .previous: loc("Brano precedente")
    case .toggle: playing ? loc("Pausa") : loc("Riproduci")
    case .next: loc("Brano successivo")
    }
  }
}

/// The media session Ready controls, from any web app or the browser.
/// `stamp` is the wall-clock time of `position`; renderers extrapolate the
/// elapsed time while playing instead of receiving periodic updates.
struct WebPlayback: Encodable, Equatable {
  let service: ReadyWebApp
  let title: String
  let artist: String
  let playing: Bool
  let previous: Bool
  let next: Bool
  var source = ""
  var album = ""
  /// Key of the site's icon in `MetalCanvas.siteIcons`, once it is loaded,
  /// and the toolbar glyph that stands in for it.
  var icon: String?
  var symbol: String { service.symbol.rawValue }
  var seekable = false
  var position = 0.0
  var duration = 0.0
  var rate = 1.0
  var stamp = 0.0
  var video = false

  private enum CodingKeys: String, CodingKey {
    case service, title, artist, playing, previous, next, source, album, icon, symbol, seekable, position, duration, rate,
         stamp, video
  }

  func encode(to encoder: Encoder) throws {
    var values = encoder.container(keyedBy: CodingKeys.self)
    try values.encode(service, forKey: .service)
    for (key, text) in [(CodingKeys.title, title), (.artist, artist), (.source, source), (.album, album), (.symbol, symbol)] {
      try values.encode(text, forKey: key)
    }
    for (key, flag) in [(CodingKeys.playing, playing), (.previous, previous), (.next, next), (.seekable, seekable), (.video, video)] {
      try values.encode(flag, forKey: key)
    }
    for (key, number) in [(CodingKeys.position, position), (.duration, duration), (.rate, rate), (.stamp, stamp)] {
      try values.encode(number, forKey: key)
    }
    try values.encodeIfPresent(icon, forKey: .icon)
  }

  func can(_ action: WebMediaAction) -> Bool {
    switch action {
    case .previous: previous
    case .next: next
    case .toggle: true
    }
  }

  func elapsed(at now: Date = Date()) -> Double {
    guard duration > 0 else { return 0 }
    guard playing else { return min(position, duration) }
    return min(duration, max(0, position + max(0, now.timeIntervalSince1970 - stamp) * rate))
  }

  /// Seconds of playback per pixel of a bar of `width` points, so a
  /// renderer redraws only when the bar would visibly move.
  func tick(width: Double) -> TimeInterval? {
    guard playing, duration > 0, rate > 0, width > 0 else { return nil }
    return max(0.25, min(5, duration / rate / width))
  }
}

/// One entry of the source picker.
struct WebMediaSource: Encodable, Equatable {
  let id: String
  let title: String
  let source: String
  let icon: String?
  let symbol: String
  let playing: Bool
}

/// The most recent start wins. Picking a source counts as a start, so it
/// stays selected until another source begins to play.
enum WebMediaSelection {
  struct Candidate: Equatable {
    let id: ReadyWebApp
    let playing: Bool
    let activity: Date
  }

  static func choose(_ sessions: [Candidate], current: ReadyWebApp?, picked: ReadyWebApp?) -> ReadyWebApp? {
    let eligible = sessions.filter { $0.playing || $0.id == picked }
    if let best = eligible.max(by: { $0.activity < $1.activity }) { return best.id }
    if let current, sessions.contains(where: { $0.id == current }) { return current }
    return sessions.max(by: { $0.activity < $1.activity })?.id
  }
}

struct WebAppPageModel: Encodable, Equatable {
  let service: ReadyWebApp
  let token: String
  let back: Bool
  let forward: Bool
  let loading: Bool
  let message: String?
  let notice: String?
  let surface: String?
  let width: Int
  let height: Int
  var bar: WebAppBarModel?
  var start: Bool = false
  /// The toolbar command under the controller.
  var tray: WebAppAction?
  func can(_ action: WebAppAction) -> Bool {
    switch action {
    case .browser: service.saved != nil
    case .back: back
    case .forward: forward
    default: true
    }
  }
}

struct WebAppBarModel: Encodable, Equatable {
  let surface: String
  let width: Int
  let height: Int
}

struct WebAppChrome: Equatable {
  var installed: [InstalledWebApp] = []
  var playback: WebPlayback?
  /// Every other session, when more than one exists.
  var sources: [WebMediaSource] = []
  var page: WebAppPageModel?
  var running: [ReadyWebApp] = []

  static let symbols = Set(WebAppAction.allCases.map(\.symbol))
    .union([true, false].flatMap { playing in WebMediaAction.allCases.map { $0.symbol(playing: playing) } })
    .union(["trash", "chevron.down", "globe"])
}

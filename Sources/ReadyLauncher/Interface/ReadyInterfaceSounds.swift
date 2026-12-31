// SPDX-License-Identifier: GPL-3.0-only
import AVFoundation
import Foundation

@MainActor
enum ReadyInterfaceSounds {
  enum Cue: String, CaseIterable {
    case movement = "pebble"
    case back = "pebble-back"
    case installationComplete = "crest"
    case message = "lantern"
  }

  /// The players, and every call to them. A sound starts by asking the audio service, and its samples come from the
  /// disk Ready runs from: neither may hold the key press that asked for it.
  private final class Desk: @unchecked Sendable {
    let queue = DispatchQueue(label: "app.ready.interface-sounds", qos: .userInteractive)
    private var players: [Cue: [AVAudioPlayer]] = [:]
    private let lock = NSLock()
    private var loaded: Set<Cue> = []

    func has(_ cue: Cue) -> Bool { lock.withLock { loaded.contains(cue) } }

    func load() {
      for cue in Cue.allCases where players[cue] == nil {
        guard let url = Bundle.main.url(forResource: cue.rawValue, withExtension: "wav",
                                        subdirectory: "ReadyInterfaceSounds"),
              let samples = try? Data(contentsOf: url) else { continue }
        let voices = (0..<(cue == .movement || cue == .back ? 1 : 3)).compactMap { _ -> AVAudioPlayer? in
          guard let player = try? AVAudioPlayer(data: samples) else { return nil }
          player.volume = 0.65
          return player
        }
        guard !voices.isEmpty else { continue }
        players[cue] = voices
        _ = lock.withLock { loaded.insert(cue) }
      }
    }

    func start(_ cue: Cue) {
      guard let voices = players[cue],
            let player = voices.first(where: { !$0.isPlaying }) ??
              voices.max(by: { $0.currentTime < $1.currentTime }) else { return }
      player.currentTime = 0
      player.play()
    }
  }
  private static let desk = Desk()
  private static var prepared = false
  private static var navigationAt: TimeInterval = -.infinity
  private static var lastBack: TimeInterval = -.infinity

  /// Reads every cue, away from the main thread. Before the first one is wanted.
  static func prepare() {
    guard !prepared else { return }
    prepared = true
    desk.queue.async { desk.load() }
  }

  /// Returns true only if Ready can play the cue. A notification can use
  /// its existing system sound when the optional render is unavailable.
  @discardableResult
  static func play(_ cue: Cue) -> Bool {
    let now = ProcessInfo.processInfo.systemUptime
    if cue == .movement && now - navigationAt < 0.045 { return false }
    if cue == .back && now - lastBack < 0.075 { return false }
    prepare()
    guard desk.has(cue) else { return false }
    desk.queue.async { desk.start(cue) }
    if cue == .back || cue == .movement { navigationAt = now }
    if cue == .back { lastBack = now }
    return true
  }
}

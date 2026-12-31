// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore
import QuartzCore

/// Why a game did not start, in one line for its own Play button. The same
/// button tries again: a failed game opens no dialog and covers no page.
enum GameLaunchFailure {
  static let ground = NSColor(srgbRed: 0xb8 / 255, green: 0x33 / 255, blue: 0x2b / 255, alpha: 1)
  static let picked = NSColor(srgbRed: 0xd2 / 255, green: 0x46 / 255, blue: 0x3c / 255, alpha: 1)
  /// A notice about this moment, not about the game.
  static let passing: TimeInterval = 8

  static func line(_ message: String) -> String {
    let words = message.split(whereSeparator: { $0.isWhitespace || $0.isNewline }).joined(separator: " ")
    return words.isEmpty ? loc("Avvio non riuscito") : String(words.prefix(500))
  }

  static func label(_ message: String) -> String { loc("Riprova l’avvio del gioco") + ". " + message }

  /// Where the sign and the words go in a button of this size. Same in ReadyFailureLabel.qml.
  static func layout(_ size: CGSize) -> (sign: CGRect, words: CGRect) {
    let height = size.height, side = height * 0.34
    let sign = CGRect(x: height * 0.36, y: (height - side) / 2, width: side, height: side)
    let left = height * 0.82
    return (sign, CGRect(x: left, y: 0, width: max(0, size.width - left - height * 0.3), height: height))
  }
}

/// One line of text that moves only while it is longer than its place. The
/// movement belongs to Core Animation. Same as ReadyMarquee.qml.
@MainActor final class MarqueeLayer: CALayer {
  private let track = CALayer(), first = SceneText(), second = SceneText(), fade = CAGradientLayer()
  private var shown = ""

  override init() {
    super.init()
    masksToBounds = true
    fade.startPoint = CGPoint(x: 0, y: 0.5)
    fade.endPoint = CGPoint(x: 1, y: 0.5)
    fade.colors = [0, 1, 1, 0].map { NSColor(white: 0, alpha: $0).cgColor }
    addSublayer(track)
    track.addSublayer(first)
    track.addSublayer(second)
  }
  nonisolated override init(layer: Any) { super.init(layer: layer) }
  required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }

  /// Whether the words move, and how far in one turn.
  static func turn(width: CGFloat, room: CGFloat, size: CGFloat) -> (distance: CGFloat, duration: Double)? {
    guard width + size * 1.2 > room else { return nil }
    let distance = width + size * 2.5
    return (distance, Double(distance / (size * 4)))
  }
  static let rest = 1.3

  func show(_ text: String, size: CGFloat, weight: NSFont.Weight = .semibold, scale: CGFloat, still: Bool) {
    let font = NSFont.systemFont(ofSize: size, weight: weight)
    let width = ceil((text as NSString).size(withAttributes: [.font: font]).width) + 1
    let turn = Self.turn(width: width, room: bounds.width, size: size)
    let edge = size * 0.6
    let state = "\(text)|\(size)|\(scale)|\(bounds.size)|\(still)"
    guard state != shown else { return }
    shown = state
    track.removeAllAnimations()
    track.frame = bounds
    guard let turn, !still else {
      let room = turn == nil ? bounds : bounds.insetBy(dx: edge, dy: 0)
      LibraryScene.label(first, text: text, frame: room, size: size, weight: weight, scale: scale)
      first.alignmentMode = turn == nil ? .center : .left
      second.isHidden = true
      mask = nil
      return
    }
    for (layer, x) in [(first, edge), (second, edge + turn.distance)] {
      LibraryScene.label(layer, text: text, frame: CGRect(x: x, y: 0, width: width, height: bounds.height), size: size, weight: weight, scale: scale)
      layer.alignmentMode = .left
      layer.truncationMode = .none
      layer.isHidden = false
    }
    fade.frame = bounds
    let part = NSNumber(value: Double(min(0.5, edge / max(1, bounds.width))))
    fade.locations = [0, part, NSNumber(value: 1 - part.doubleValue), 1]
    mask = fade
    let move = CAKeyframeAnimation(keyPath: "transform.translation.x")
    move.values = [0, 0, -turn.distance]
    move.keyTimes = [0, NSNumber(value: Self.rest / (Self.rest + turn.duration)), 1]
    move.duration = Self.rest + turn.duration
    move.repeatCount = .infinity
    move.isRemovedOnCompletion = false
    track.add(move, forKey: "marquee")
  }

  func clear() {
    guard !shown.isEmpty else { return }
    shown = ""
    track.removeAllAnimations()
    first.string = nil
    second.string = nil
  }

  var moving: Bool { track.animation(forKey: "marquee") != nil }
}

extension AppDelegate {
  /// The game's button shows ERROR until the next attempt. While the game
  /// still has the screen, or something else is open, it waits there.
  func showLaunchFailure(_ error: Error, gameID: String, keepingEarlier: Bool = false, passing: Bool = false) {
    let message = GameLaunchFailure.line(locError(error))
    FileHandle.standardError.write(Data("READY_LAUNCH error=\(error.localizedDescription) game=\(gameID)\n".utf8))
    MainActor.assumeIsolated {
      if !keepingEarlier || canvas.launchFailures[gameID] == nil { canvas.launchFailures[gameID] = message }
      if passing {
        DispatchQueue.main.asyncAfter(deadline: .now() + GameLaunchFailure.passing) { [weak self] in
          MainActor.assumeIsolated {
            guard let self, self.canvas.launchFailures[gameID] == message else { return }
            self.canvas.launchFailures[gameID] = nil
            self.launchFailuresChanged()
          }
        }
      }
      guard !gameCloseActive, session?.running != true || gameInterfaceVisible else { return }
      if pendingLaunch == nil, session?.running != true {
        // The answer to a press somewhere else, for example on an invitation.
        // After a launch had begun, leaving Home was the player's choice.
        let asked = launchSplash == nil && !passing && canvas.section != .library && canvas.section != .game
        if launchSplash?.backgroundPreparation == true { finishLaunchSplash(animatedChrome: false) }
        if asked { navigateToLibrary(preservingSelection: true); canvas.showHome(gameID: gameID) }
        canvas.showStatus("")
      }
      launchFailuresChanged()
      NSAccessibility.post(element: canvas as Any, notification: .announcementRequested,
        userInfo: [.announcement: message, .priority: NSAccessibilityPriorityLevel.high.rawValue])
    }
  }

  @MainActor func launchFailuresChanged() {
    refreshGameDetails()
    canvas.refresh()
    displayLibraryProbe?.scheduleLibraryRefresh()
  }
}

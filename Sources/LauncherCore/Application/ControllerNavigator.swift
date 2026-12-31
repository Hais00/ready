// SPDX-License-Identifier: GPL-3.0-only
import Foundation

/// Buttons of a controller with the bit positions of Ready's controller bus.
public struct ControllerButtons: OptionSet, Hashable {
  public let rawValue: UInt32
  public init(rawValue: UInt32) { self.rawValue = rawValue }
  public static let up = Self(rawValue: 1 << 0), down = Self(rawValue: 1 << 1)
  public static let left = Self(rawValue: 1 << 2), right = Self(rawValue: 1 << 3)
  public static let start = Self(rawValue: 1 << 4), back = Self(rawValue: 1 << 5)
  public static let l1 = Self(rawValue: 1 << 8), r1 = Self(rawValue: 1 << 9)
  public static let guide = Self(rawValue: 1 << 10)
  public static let south = Self(rawValue: 1 << 12), east = Self(rawValue: 1 << 13)
  public static let west = Self(rawValue: 1 << 14), north = Self(rawValue: 1 << 15)
  public static let directions: Self = [.up, .down, .left, .right]
}

/// Turns the states of one controller into interface events: a press acts at
/// once, a held direction repeats and speeds up, and the stick needs to come
/// back near the centre before the same direction counts as a new press.
/// The left button of the face repeats too: it deletes on the keyboard.
public struct ControllerNavigator {
  public enum Direction: Equatable { case up, down, left, right }
  public enum Event: Equatable {
    case move(Direction), activate, cancel, west, north, menu, guide, previous, next, settingsTab(Int)
  }

  public static let engage: Float = 0.55, release: Float = 0.30
  public static let repeatDelay = 0.36, repeatInterval = 0.14, fastInterval = 0.07
  static let fastAfter = 8
  /// A stick rolling from one direction to another does not emit both at once.
  static let stickChange = 0.08

  private struct Trigger {
    private var held = false
    private var lastPress = -Double.infinity

    mutating func update(_ value: Float, time: TimeInterval) -> Bool {
      if !value.isFinite || value < ControllerNavigator.release {
        held = false
      } else if !held && value >= ControllerNavigator.engage {
        held = true
        guard time - lastPress >= 0.12 else { return false }
        lastPress = time
        return true
      }
      return false
    }
  }

  private var leftTrigger = Trigger(), rightTrigger = Trigger()
  private var buttons: ControllerButtons = []
  private var stickDirection: Direction?
  private var stickTime = -Double.infinity
  private var held: Direction?
  private var repeats = 0, westRepeats = 0
  private var nextMove: TimeInterval?, nextWest: TimeInterval?
  /// When `tick` has to be called again for what is held.
  public var nextRepeat: TimeInterval? { [nextMove, nextWest].compactMap { $0 }.min() }

  public init() {}

  /// What is held now counts as already handled. Used when the interface takes
  /// the controller back from a game.
  public mutating func rebase(
    buttons now: ControllerButtons, x: Float, y: Float, time: TimeInterval,
    lt: Float = 0, rt: Float = 0
  ) {
    _ = leftTrigger.update(lt, time: time)
    _ = rightTrigger.update(rt, time: time)
    buttons = now
    held = direction(now, x: x, y: y, time: time)
    stopRepeating()
  }

  /// Before a repeat: what the controller holds at this moment. What it does not hold
  /// has nothing to repeat, even if no report ever said that it was released.
  public mutating func confirm(buttons now: ControllerButtons, x: Float, y: Float) {
    if !now.contains(.west) { nextWest = nil }
    let centred = !(max(abs(x), abs(y)) >= Self.release)
    if now.isDisjoint(with: .directions), centred {
      held = nil
      stickDirection = nil
      nextMove = nil
    }
  }
  /// The controller went away, or somebody else has it now.
  public mutating func release() {
    buttons = []
    leftTrigger = Trigger(); rightTrigger = Trigger()
    held = nil
    stickDirection = nil
    stopRepeating()
  }

  /// What is held now stops repeating until it is pressed again.
  public mutating func stopRepeating() {
    nextMove = nil
    nextWest = nil
  }

  public mutating func update(
    buttons now: ControllerButtons, x: Float, y: Float, time: TimeInterval,
    lt: Float = 0, rt: Float = 0, allowTriggers: Bool = true
  ) -> [Event] {
    let direction = direction(now, x: x, y: y, time: time)
    let pressed = now.subtracting(buttons)
    buttons = now
    var events = [Event]()
    if pressed.contains(.guide) { events.append(.guide) }
    if pressed.contains(.start) { events.append(.menu) }
    if pressed.contains(.south) { events.append(.activate) }
    if pressed.contains(.east) { events.append(.cancel) }
    if pressed.contains(.west) {
      events.append(.west)
      westRepeats = 0
      nextWest = time + Self.repeatDelay
    } else if !now.contains(.west) { nextWest = nil }
    if pressed.contains(.north) { events.append(.north) }
    if pressed.contains(.l1) { events.append(.previous) }
    if pressed.contains(.r1) { events.append(.next) }
    let left = leftTrigger.update(lt, time: time)
    let right = rightTrigger.update(rt, time: time)
    if allowTriggers && left != right { events.append(.settingsTab(left ? -1 : 1)) }
    if direction != held {
      held = direction
      repeats = 0
      nextMove = direction == nil ? nil : time + Self.repeatDelay
      if let direction { events.append(.move(direction)) }
    }
    return events + tick(time)
  }

  public mutating func tick(_ time: TimeInterval) -> [Event] {
    // Counted from now: a stalled interface does not receive a burst later.
    func again(_ due: inout TimeInterval?, _ count: inout Int) -> Bool {
      guard let at = due, time >= at else { return false }
      count += 1
      due = time + (count >= Self.fastAfter ? Self.fastInterval : Self.repeatInterval)
      return true
    }
    var events = [Event]()
    if let held, again(&nextMove, &repeats) { events.append(.move(held)) }
    if again(&nextWest, &westRepeats) { events.append(.west) }
    return events
  }

  private mutating func direction(
    _ now: ControllerButtons, x: Float, y: Float, time: TimeInterval
  ) -> Direction? {
    let pad: [(ControllerButtons, Direction)] = [(.up, .up), (.down, .down), (.left, .left), (.right, .right)]
    let pressed = pad.filter { now.contains($0.0) }.map(\.1)
    if !pressed.isEmpty {
      stickDirection = nil
      // On a diagonal the direction that came first stays.
      if let held, pressed.contains(held) { return held }
      return pressed[0]
    }
    guard x.isFinite, y.isFinite else { stickDirection = nil; return nil }
    let magnitude = max(abs(x), abs(y))
    if magnitude < Self.release { stickDirection = nil; return nil }
    guard magnitude >= Self.engage else { return stickDirection }
    let value: Direction = abs(x) >= abs(y) ? (x > 0 ? .right : .left) : (y > 0 ? .up : .down)
    if value != stickDirection {
      if stickDirection != nil, time - stickTime < Self.stickChange { return stickDirection }
      stickDirection = value
      stickTime = time
    }
    return stickDirection
  }
}

// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import LauncherCore
import ReadyInput

/// Finds presses and held directions on the thread that reports them, so that
/// the main thread only receives finished actions, at once and in order.
final class ControllerInputRouter: @unchecked Sendable {
  private let lock = NSLock()
  private var navigators = [UInt64: ControllerNavigator]()
  private var waitingMoves = 0
  private let queue = DispatchQueue(label: "ready.controllers.repeat", qos: .userInteractive)
  private var timer: DispatchSourceTimer?
  private var stopped = false
  /// While a game has the pads only the Guide button is ours: the rest of a
  /// state that arrives with it was pressed for the game.
  var guideOnly: Bool {
    get { lock.lock(); defer { lock.unlock() }; return guide }
    set {
      lock.lock()
      guide = newValue
      if newValue { for id in navigators.keys { navigators[id]?.stopRepeating() }; scheduleRepeat() }
      lock.unlock()
    }
  }
  private var guide = false
  /// Every new button press a service pad reports, on the reporting thread.
  var onPress: ((UInt64) -> Void)?
  /// The button for pictures and films of an Xbox Series or Switch pad, also during a game: a game
  /// never receives it. Delivered like the navigation events.
  var onShare: (() -> Void)?
  private var pressed = [UInt64: UInt32]()
  /// The service pad with the latest press: its buttons name those on screen.
  var latest: UInt64? { lock.lock(); defer { lock.unlock() }; return last }
  private var last: UInt64?
  /// What a service pad holds now; nil when it is gone. Asked before every repeat,
  /// from the repeat queue: a pad can stop reporting with a direction still held.
  var current: ((UInt64) -> ready_input_state?)?
  /// GameController's pads have the top bit set; they always report a release.
  static func isServicePad(_ id: UInt64) -> Bool { id >> 63 == 0 }
  private let deliver: (ControllerNavigator.Event) -> Void
  private let hop: (@escaping () -> Void) -> Void
  private let clock: () -> TimeInterval

  init(
    clock: @escaping () -> TimeInterval = { ProcessInfo.processInfo.systemUptime },
    hop: @escaping (@escaping () -> Void) -> Void = ControllerNavigation.enqueue,
    deliver: @escaping (ControllerNavigator.Event) -> Void
  ) {
    self.clock = clock
    self.hop = hop
    self.deliver = deliver
  }

  func receive(_ id: UInt64, _ state: ready_input_state) {
    lock.lock()
    let new = state.buttons & ~(pressed[id] ?? 0)
    let fresh = !guide && new != 0
    let share = !stopped && new & READY_BUTTON_SHARE.rawValue != 0
    pressed[id] = state.buttons
    if new != 0 { last = id }
    let observer = onPress
    lock.unlock()
    if fresh { observer?(id) }
    if share { hop { [weak self] in self?.onShare?() } }
    receive(id, buttons: ControllerButtons(rawValue: state.buttons),
      x: Float(state.lx) / 32767, y: Float(state.ly) / 32767,
      lt: Float(state.lt) / 65535, rt: Float(state.rt) / 65535)
  }

  func receive(_ id: UInt64, buttons: ControllerButtons, x: Float, y: Float, lt: Float = 0, rt: Float = 0) {
    lock.lock()
    guard !stopped else { lock.unlock(); return }
    let events = navigators[id, default: ControllerNavigator()].update(
      buttons: guide ? buttons.intersection(.guide) : buttons, x: guide ? 0 : x, y: guide ? 0 : y, time: clock(),
      lt: lt, rt: rt, allowTriggers: !guide)
    scheduleRepeat()
    lock.unlock()
    send(events)
  }

  /// What STATE holds now is not a new press.
  func rebase(_ id: UInt64, _ state: ready_input_state) {
    lock.lock()
    navigators[id, default: ControllerNavigator()].rebase(
      buttons: ControllerButtons(rawValue: state.buttons), x: Float(state.lx) / 32767, y: Float(state.ly) / 32767,
      time: clock(), lt: Float(state.lt) / 65535, rt: Float(state.rt) / 65535)
    scheduleRepeat()
    lock.unlock()
  }

  /// Something about the pads changed. A pad that only reports changes may have
  /// missed a release, so a held direction waits for the next press.
  func stopRepeats() {
    lock.lock()
    for id in navigators.keys { navigators[id]?.stopRepeating() }
    scheduleRepeat()
    lock.unlock()
  }

  /// The pad is open in another way: nothing is held until it says so again.
  func release(_ id: UInt64) {
    lock.lock()
    navigators[id]?.release()
    pressed[id] = nil
    scheduleRepeat()
    lock.unlock()
  }

  func remove(_ id: UInt64) {
    lock.lock()
    navigators[id] = nil
    pressed[id] = nil
    scheduleRepeat()
    lock.unlock()
  }

  func stop() {
    lock.lock()
    stopped = true
    navigators.removeAll()
    timer?.cancel()
    timer = nil
    lock.unlock()
  }

  private func send(_ events: [ControllerNavigator.Event]) {
    for event in events {
      var move = false
      if case .move = event {
        // A stalled main thread must not replay a long row of moves afterwards.
        lock.lock()
        let full = waitingMoves >= 4
        if !full { waitingMoves += 1 }
        lock.unlock()
        if full { continue }
        move = true
      }
      hop { [weak self] in
        guard let self else { return }
        if move { self.lock.lock(); self.waitingMoves -= 1; self.lock.unlock() }
        self.deliver(event)
      }
    }
  }

  /// With the lock held. Controllers that only report changes still repeat.
  private func scheduleRepeat() {
    guard let due = navigators.values.compactMap(\.nextRepeat).min() else {
      timer?.cancel()
      timer = nil
      return
    }
    let timer = self.timer ?? {
      let created = DispatchSource.makeTimerSource(queue: queue)
      created.setEventHandler { [weak self] in self?.tick() }
      created.resume()
      self.timer = created
      return created
    }()
    timer.schedule(deadline: .now() + max(0, due - clock()), leeway: .milliseconds(4))
  }

  private func tick() {
    lock.lock()
    let now = clock(), ask = current
    let due = ask == nil ? [] : navigators.filter { Self.isServicePad($0.key) && ($0.value.nextRepeat ?? .infinity) <= now }.map(\.key)
    lock.unlock()
    // Outside the lock: the service may be delivering a report that waits for it.
    let states = due.map { ($0, ask?($0)) }
    lock.lock()
    for (id, state) in states {
      if let state {
        navigators[id]?.confirm(buttons: ControllerButtons(rawValue: state.buttons),
          x: Float(state.lx) / 32767, y: Float(state.ly) / 32767)
      } else {
        navigators[id]?.release()
      }
    }
    var events = [ControllerNavigator.Event]()
    for id in navigators.keys { events += navigators[id]?.tick(now) ?? [] }
    scheduleRepeat()
    lock.unlock()
    send(events)
  }
}

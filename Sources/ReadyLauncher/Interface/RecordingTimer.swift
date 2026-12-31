// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import QuartzCore

extension RecordingIndicator {
  /// The time in the button: the seconds before a recording begins, then how
  /// long it has run. Nil when there is nothing to stop.
  func clock(at now: Date = Date()) -> String? {
    let now = now.timeIntervalSince1970
    if let until { return String(max(1, Int((until - now - 0.02).rounded(.up)))) }
    if starting { return "0:00" }
    guard recording, let since else { return nil }
    let seconds = max(0, Int(now - since + 0.02)), rest = String(format: "%02d", seconds % 60)
    return seconds < 3600 ? "\(seconds / 60):\(rest)" : String(format: "%d:%02d:", seconds / 3600, seconds / 60 % 60) + rest
  }

  /// Seconds until `clock` says something else.
  func nextTick(at now: Date = Date()) -> TimeInterval? {
    let now = now.timeIntervalSince1970
    let left = until.map { $0 - now } ?? since.map { $0 - now } ?? 0
    guard until != nil || (recording && since != nil) else { return nil }
    let part = left - left.rounded(.down)
    return part > 0.02 ? part : part + 1
  }
}

/// The recording button while it counts: its red reaches out to the left and
/// holds the time beside the square that stops it. Where the tabs and the
/// media widget leave no room for that, it holds only the time, in small
/// digits. ReadyHeader.qml repeats these numbers.
struct RecordingTimerLayout: Equatable {
  /// The red at its first moment is as large as the glyph of the header.
  static let seed: CGFloat = 20
  static let height: CGFloat = 28
  static let square: CGFloat = 8
  /// Kept free at the left of the button, for hours.
  static let room: CGFloat = 72

  let wide: Bool
  /// The middle of the glyph in the header, and then of the square.
  let center: CGPoint
  let button: CGRect
  let text: CGRect
  /// How much more than its glyph the button takes.
  let room: CGFloat
  /// The pointer and the line under the button have all of it.
  let target: CGRect

  init(_ header: HeaderTools, clock: String) {
    let frame = header.frame(.record), usual = header.target(.record)
    wide = header.holdsTimer
    center = CGPoint(x: frame.midX, y: frame.midY)
    // The digits have one width, so that no second moves anything.
    let colons = CGFloat(clock.filter { $0 == ":" }.count), digits = CGFloat(clock.count) - colons
    let width = wide ? digits * 9.61 + colons * 4.7 : digits * 7.28 + colons * 3.68
    let left = wide ? 13 + width + 11 : max(14, width)
    button = CGRect(x: center.x - left, y: center.y - Self.height / 2, width: left + 14, height: Self.height)
    text = wide ? CGRect(x: button.minX + 11, y: button.minY, width: width, height: Self.height)
      : CGRect(x: button.midX - width / 2, y: button.minY, width: width, height: Self.height)
    room = wide ? max(0, left - 19).rounded(.up) : 0
    target = usual.union(CGRect(x: button.minX, y: usual.minY, width: button.width, height: usual.height))
  }

  func label(_ clock: String) -> NSAttributedString {
    NSAttributedString(string: clock, attributes: [
      .font: NSFont.monospacedDigitSystemFont(ofSize: wide ? 15 : 11, weight: .semibold), .foregroundColor: NSColor.white])
  }
  func place(_ label: NSAttributedString) -> CGRect {
    let size = label.size()
    return CGRect(x: text.midX - size.width / 2, y: text.midY - size.height / 2, width: size.width, height: size.height)
  }

  /// For pictures of the header, where nothing moves.
  func draw(_ clock: String) {
    func round(_ rect: CGRect, _ radius: CGFloat, _ color: NSColor) {
      color.setFill()
      NSBezierPath(roundedRect: rect, xRadius: radius, yRadius: radius).fill()
    }
    round(button, Self.height / 2, HeaderTools.recordingTint)
    let side = Self.square
    if wide { round(CGRect(x: center.x - side / 2, y: center.y - side / 2, width: side, height: side), 1.5, .white) }
    let label = label(clock)
    label.draw(at: place(label).origin)
  }
}

/// The moving form of it: compositor layers, so that the raster of the header
/// is not drawn again for each second.
@MainActor final class RecordingTimer {
  static let travel = 0.42, fade = 0.15
  /// The header leaves its own glyph out.
  private(set) var shown = false
  /// What the button takes from the header now, for what stands at its left.
  private(set) var room: CGFloat = 0
  /// More digits have come: the header must make more room.
  var resized: (() -> Void)?

  private var open = false
  /// It was just pressed. Later it only comes back with the header.
  private var pressed = false
  private var animates = false
  private var leaves: Double?
  private var motion: CanvasOverlayMotion?
  private var indicator = RecordingIndicator()
  private var header: HeaderTools?
  private var layout: RecordingTimerLayout?
  private var timer: Timer?
  private var text = "", density: CGFloat = 2, still = false
  /// A panel has its place, and it is not seen.
  private var away = false
  private var convert: ((CGRect) -> CGRect)?
  let layer = CALayer()
  private let glyph = CALayer()
  /// The middle of the glyph in its picture.
  private var drawn: CGPoint?
  /// The red and, inside the same bounds, what it holds. The bounds have the
  /// middle of the square as their origin, so that it stays where it is.
  private let red = CALayer(), inside = CALayer(), square = CALayer()
  private var digits: CALayer?

  init() {
    layer.name = "Ready.recordingTimer"
    layer.zPosition = 101
    red.backgroundColor = HeaderTools.recordingTint.cgColor
    red.shadowColor = .black
    red.shadowOpacity = 0.35
    red.shadowRadius = 5
    red.shadowOffset = CGSize(width: 0, height: 2)
    inside.masksToBounds = true
    square.backgroundColor = .white
    square.cornerRadius = 1.5
    square.bounds = CGRect(x: 0, y: 0, width: RecordingTimerLayout.square, height: RecordingTimerLayout.square)
    inside.addSublayer(square)
    for part in [glyph, red, inside] { layer.addSublayer(part) }
  }

  var moving: Bool { motion != nil || leaves != nil }

  /// Once for each frame of the header. True when the header needs a new
  /// raster, because its glyph goes or comes back.
  func follow(_ next: RecordingIndicator, header: HeaderTools, at time: Double, animate: Bool, still: Bool) -> Bool {
    let before = shown, clock = next.clock(), wanted = clock != nil
    indicator = next
    self.still = still
    animates = animate
    if wanted != open {
      open = wanted
      pressed = wanted
      leaves = wanted || !animate ? nil : time + (still ? Self.fade : Self.travel)
    }
    if let end = leaves, time >= end { leaves = nil }
    shown = open || leaves != nil
    let target = clock.map { RecordingTimerLayout(header, clock: $0).room } ?? 0
    if target != CGFloat(motion?.to ?? Double(room)) {
      motion = animate && !still ? .init(from: Double(room), to: Double(target), began: time, duration: Self.travel) : nil
      if motion == nil { room = target }
    }
    if let now = motion {
      room = (CGFloat(now.value(at: time)) * 2).rounded() / 2
      if time >= now.began + now.duration { motion = nil; room = target }
    }
    return shown != before
  }

  /// To a panel of the header, or back.
  func yield(_ away: Bool, animate: Bool) {
    guard self.away != away else { return }
    self.away = away
    let from = layer.presentation()?.opacity ?? layer.opacity
    CATransaction.begin()
    CATransaction.setDisableActions(true)
    layer.opacity = away ? 0 : 1
    if animate, layer.superlayer != nil {
      ControlStage.animate(layer, "opacity", from: CGFloat(from), to: away ? 0 : 1, after: away ? 0 : ControlStage.gather - ControlStage.resume - 0.05,
                           duration: away ? ControlStage.yield : ControlStage.resume, timing: ControlStage.out)
    } else { layer.removeAnimation(forKey: "opacity") }
    CATransaction.commit()
  }

  func reset() {
    timer?.invalidate()
    timer = nil
    layer.removeFromSuperlayer()
    digits?.removeFromSuperlayer()
    digits = nil
    for part in [glyph, red, inside] { part.removeAllAnimations() }
    layout = nil
    header = nil
    drawn = nil
    text = ""
  }

  /// CONVERT turns the canvas's coordinates into those of PARENT.
  func present(_ header: HeaderTools, in parent: CALayer, scale: CGFloat, slide: CGFloat, opacity: Float, convert: @escaping (CGRect) -> CGRect) {
    guard shown, header.tools.contains(.record) else {
      // The header shows its own glyph from this same frame on.
      if layer.superlayer != nil { reset() }
      return
    }
    CATransaction.begin()
    CATransaction.setDisableActions(true)
    if layer.superlayer !== parent { parent.addSublayer(layer) }
    layer.frame = parent.bounds.offsetBy(dx: 0, dy: slide)
    layer.opacity = away ? 0 : opacity
    CATransaction.commit()
    self.convert = convert
    if density != scale { drawn = nil }
    density = scale
    update(header, animate: animates && (pressed || layout != nil))
    pressed = false
  }

  /// ANIMATE is for a button that opens, closes or gets more digits. A header
  /// that changes only takes it along.
  private func update(_ header: HeaderTools, animate: Bool) {
    guard let convert else { return }
    let clock = open ? indicator.clock() ?? text : text, fresh = layout == nil
    let next = RecordingTimerLayout(header, clock: clock), animate = animate && (fresh || self.header == header)
    self.header = header
    CATransaction.begin()
    CATransaction.setDisableActions(true)
    defer { CATransaction.commit() }

    let middle = convert(CGRect(origin: next.center, size: .zero)).origin
    let seed = RecordingTimerLayout.seed, idle = CGRect(x: next.center.x - seed / 2, y: next.center.y - seed / 2, width: seed, height: seed)
    if fresh { shape(idle, around: next.center, convert, animate: false); red.opacity = 0; inside.opacity = 0; glyph.opacity = 1; text = "" }
    if drawn != next.center, let picture = HeaderPicture.glyph(HeaderTools.Tool.record.symbol(), at: next.center, scale: density) {
      drawn = next.center
      glyph.contents = picture.image
      glyph.frame = convert(picture.frame)
    }
    square.isHidden = !next.wide
    shape(open ? next.button : idle, around: next.center, convert, animate: animate && !still)
    // The red comes over the glyph, and gives it back at the end of its way.
    let slow = still ? Self.fade : open ? 0.16 : 0.2, late = open || still ? 0 : Self.travel - 0.2
    for (part, level) in [(red, open), (inside, open), (glyph, !open)] as [(CALayer, Bool)] where part.opacity != (level ? 1 : 0) {
      let from = part.presentation()?.opacity ?? part.opacity
      part.opacity = level ? 1 : 0
      if animate { ControlStage.animate(part, "opacity", from: CGFloat(from), to: level ? 1 : 0, after: late, duration: slow, timing: ControlStage.round) }
    }

    if !open {
      if let old = digits, old.opacity != 0 {
        old.opacity = 0
        if animate { ControlStage.animate(old, "opacity", from: 1, to: 0, duration: 0.2, timing: ControlStage.out) }
      }
    } else if clock != text || layout != next {
      let label = next.label(clock), place = next.place(label), counts = indicator.until != nil || indicator.starting, layer = CALayer()
      layer.contents = picture(label, place.size)
      layer.bounds = CGRect(origin: .zero, size: place.size)
      layer.position = CGPoint(x: place.midX - next.center.x, y: 0)
      inside.addSublayer(layer)
      if let old = digits {
        old.removeAllAnimations()
        if counts, animate, clock != text {
          old.opacity = 0
          ControlStage.animate(old, "opacity", from: 1, to: 0, duration: 0.14, timing: ControlStage.out)
          ControlStage.animate(layer, "opacity", from: 0, to: 1, duration: 0.2, timing: ControlStage.out)
          if !still { ControlStage.animate(layer, "transform.scale", from: 1.35, to: 1, duration: 0.26, timing: ControlStage.out) }
          DispatchQueue.main.asyncAfter(deadline: .now() + 0.14) { old.removeFromSuperlayer() }
        } else { old.removeFromSuperlayer() }
      } else if animate {
        ControlStage.animate(layer, "opacity", from: 0, to: 1, after: still ? 0 : 0.12, duration: still ? Self.fade : 0.24, timing: ControlStage.round)
      }
      digits = layer
      text = clock
    }
    layout = next
    schedule()
  }

  /// The red, from the end of its last way or from where it is.
  private func shape(_ frame: CGRect, around center: CGPoint, _ convert: (CGRect) -> CGRect, animate: Bool) {
    let place = convert(frame), bounds = CGRect(x: frame.minX - center.x, y: -frame.height / 2, width: frame.width, height: frame.height)
    let position = CGPoint(x: place.midX, y: place.midY), radius = frame.height / 2
    for part in [red, inside] where part.bounds != bounds || part.position != position {
      let shown = part.presentation() ?? part
      let from: [(String, Any, Any)] = [("bounds", shown.bounds, bounds), ("position", shown.position, position), ("cornerRadius", shown.cornerRadius, radius)]
      part.bounds = bounds
      part.position = position
      part.cornerRadius = radius
      for (path, start, end) in from {
        guard animate else { part.removeAnimation(forKey: path); continue }
        let animation = CABasicAnimation(keyPath: path)
        animation.fromValue = start
        animation.toValue = end
        animation.duration = Self.travel
        animation.timingFunction = ControlStage.round
        part.add(animation, forKey: path)
      }
    }
  }

  private func schedule() {
    timer?.invalidate()
    timer = nil
    guard open, let wait = indicator.nextTick() else { return }
    let next = Timer(timeInterval: wait, repeats: false) { [weak self] _ in
      MainActor.assumeIsolated {
        guard let self, self.open, let header = self.header else { return }
        let before = self.layout?.button
        self.update(header, animate: true)
        if self.layout?.button != before { self.resized?() }
      }
    }
    next.tolerance = 0.01
    RunLoop.main.add(next, forMode: .common)
    timer = next
  }

  private func picture(_ label: NSAttributedString, _ size: CGSize) -> CGImage? {
    guard let raster = CanvasRaster(width: Int((size.width * density).rounded(.up)), height: Int((size.height * density).rounded(.up))) else { return nil }
    raster.draw(logicalSize: size, scale: density) { _ in label.draw(at: .zero) }
    return raster.context.makeImage()
  }
}

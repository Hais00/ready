// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore
import ReadyInput

/// Drawings as images, so that the external display shows them like any picture.
enum ControllerDrawing {
  private static func image(_ size: NSSize, _ draw: (CGContext) -> Void) -> NSImage {
    let scale = 2
    guard let context = CGContext(
      data: nil, width: Int(size.width) * scale, height: Int(size.height) * scale, bitsPerComponent: 8, bytesPerRow: 0,
      space: CGColorSpace(name: CGColorSpace.sRGB)!, bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue)
    else { return NSImage(size: size) }
    // y grows downwards, as in the reports of a stick.
    context.scaleBy(x: CGFloat(scale), y: CGFloat(-scale))
    context.translateBy(x: 0, y: -size.height)
    let previous = NSGraphicsContext.current
    NSGraphicsContext.current = NSGraphicsContext(cgContext: context, flipped: true)
    draw(context)
    NSGraphicsContext.current = previous
    return context.makeImage().map { NSImage(cgImage: $0, size: size) } ?? NSImage(size: size)
  }

  private static func frame(_ context: CGContext, center: CGPoint, radius: CGFloat) {
    context.setStrokeColor(NSColor(white: 1, alpha: 0.16).cgColor)
    context.setLineWidth(1)
    context.strokeEllipse(in: CGRect(x: center.x - radius, y: center.y - radius, width: radius * 2, height: radius * 2))
    context.setStrokeColor(NSColor(white: 1, alpha: 0.08).cgColor)
    context.move(to: CGPoint(x: center.x - radius, y: center.y)); context.addLine(to: CGPoint(x: center.x + radius, y: center.y))
    context.move(to: CGPoint(x: center.x, y: center.y - radius)); context.addLine(to: CGPoint(x: center.x, y: center.y + radius))
    context.strokePath()
  }

  /// The measured edge of a stick: one radius per degree. A turn skips some degrees:
  /// the nearest measured one stands in, a real gap falls to the centre.
  static func edge(_ map: [Float], filled: [Bool]) -> [CGFloat] {
    map.indices.map { degree in
      let known = filled.isEmpty ? degree : [0, 1, -1, 2, -2, 3, -3, 4, -4, 5, -5].lazy
        .map { (degree + $0 + map.count) % map.count }.first { filled[$0] }
      return CGFloat(min(140, max(0, known.map { map[$0] } ?? 8)))
    }
  }

  static func image(_ stick: ControllerStickDrawing, size: CGFloat = 220) -> NSImage {
    switch stick {
    case .measured(let radii, let point): return map(radii, point: point, size: size)
    case .flick(let spokes, let bars, let point): return flick(spokes, bars, point: point, size: size)
    }
  }

  // ReadyControllerMaps.qml draws the same two pictures on the external display.
  private static func map(_ radii: [CGFloat], point: CGPoint?, size: CGFloat) -> NSImage {
    image(NSSize(width: size, height: size)) { context in
      let center = CGPoint(x: size / 2, y: size / 2), radius = size / 2 - 10, unit = radius / 140
      frame(context, center: center, radius: 127.5 * unit)
      let path = CGMutablePath()
      for (degree, r) in radii.enumerated() {
        let angle = CGFloat(degree) * .pi / 180
        let p = CGPoint(x: center.x + cos(angle) * r * unit, y: center.y + sin(angle) * r * unit)
        degree > 0 ? path.addLine(to: p) : path.move(to: p)
      }
      if !radii.isEmpty {
        path.closeSubpath()
        context.addPath(path)
        context.setFillColor(ControllerStyle.accent.withAlphaComponent(0.16).cgColor)
        context.fillPath()
        context.addPath(path)
        context.setStrokeColor(ControllerStyle.accent.cgColor)
        context.setLineWidth(2)
        context.setLineJoin(.round)
        context.strokePath()
      }
      if let point {
        let p = CGPoint(x: center.x + point.x * unit, y: center.y + point.y * unit)
        context.setFillColor(NSColor.white.cgColor)
        context.fillEllipse(in: CGRect(x: p.x - 4, y: p.y - 4, width: 8, height: 8))
      }
    }
  }

  /// The flick step: one spoke per direction, one bar per distance. The outer
  /// half of a spoke and the upper half of a bar tell the way out, the other
  /// halves the way back.
  private static func flick(_ spokes: [Int], _ bars: [Int], point: CGPoint, size: CGFloat) -> NSImage {
    let missing = ReadyControlStyle.track.cgColor, done = ControllerStyle.accent.cgColor
    return image(NSSize(width: size, height: size)) { context in
      let center = CGPoint(x: size / 2, y: size / 2 - 12), radius = size / 2 - 22
      frame(context, center: center, radius: radius * 0.66)
      context.setLineWidth(5)
      context.setLineCap(.round)
      for (sector, seen) in spokes.enumerated() {
        let angle = (CGFloat(sector) + 0.5) / CGFloat(spokes.count) * 2 * .pi
        func spoke(_ from: CGFloat, _ to: CGFloat, _ color: CGColor) {
          context.setStrokeColor(color)
          context.move(to: CGPoint(x: center.x + cos(angle) * radius * from, y: center.y + sin(angle) * radius * from))
          context.addLine(to: CGPoint(x: center.x + cos(angle) * radius * to, y: center.y + sin(angle) * radius * to))
          context.strokePath()
        }
        if seen != 3 { spoke(0.74, 1, missing) }
        if seen > 0 { spoke(seen == 1 ? 0.89 : 0.74, seen == 2 ? 0.85 : 1, done) }
      }
      let width = (size - 20) / CGFloat(max(1, bars.count))
      for (bin, seen) in bars.enumerated() {
        let x = 10 + CGFloat(bin) * width, across = max(1, width - 0.5)
        context.setFillColor(missing)
        if seen != 3 { context.fill(CGRect(x: x, y: size - 16, width: across, height: 10)) }
        context.setFillColor(done)
        if seen > 0 { context.fill(CGRect(x: x, y: seen == 2 ? size - 11 : size - 16, width: across, height: seen == 3 ? 10 : 5)) }
      }
      let p = CGPoint(x: center.x + point.x / 128 * radius * 0.66, y: center.y + point.y / 128 * radius * 0.66)
      context.setFillColor(NSColor.white.cgColor)
      context.fillEllipse(in: CGRect(x: p.x - 4, y: p.y - 4, width: 8, height: 8))
    }
  }

  /// Travel → output of a stick, computed by the code that plays: a sweep to the
  /// right on a stick without defects and without the filters that need time.
  static func response(_ tuning: StickTuning) -> [CGPoint] {
    var still = tuning
    still.smoothing = false
    still.angularFilter = false
    still.returnAggressiveness = 0
    still.bidirectional = false
    still.bidirectionalAngular = false
    still.autoExpand = false
    var profile = ControllerProfile(name: "", family: .generic)
    profile.left = still
    var flat = ControllerCalibration()
    flat.left.circularityCalibrated = true
    flat.left.map = [Float](repeating: 127, count: Int(READY_STICK_MAP))
    var settings = profile.configuration(calibration: flat).left
    let stick = UnsafeMutableRawPointer.allocate(byteCount: ready_stick_size(), alignment: 16)
    defer { stick.deallocate() }
    let handle = OpaquePointer(stick)
    ready_stick_init(handle)
    ready_stick_apply(handle, &settings)
    return (0...127).map { travel in
      var x: Float = 0, y: Float = 0
      ready_stick_process(handle, 128 + Float(travel), 128, &x, &y)
      return CGPoint(x: CGFloat(travel) / 127, y: CGFloat(x))
    }
  }

  static func response(_ tuning: StickTuning, size: NSSize) -> NSImage {
    let points = response(tuning)
    return image(size) { context in
      let area = CGRect(x: 8, y: 8, width: size.width - 16, height: size.height - 16)
      context.setStrokeColor(NSColor(white: 1, alpha: 0.10).cgColor)
      context.setLineWidth(1)
      for quarter in 0...4 {
        let f = CGFloat(quarter) / 4
        context.move(to: CGPoint(x: area.minX + area.width * f, y: area.minY)); context.addLine(to: CGPoint(x: area.minX + area.width * f, y: area.maxY))
        context.move(to: CGPoint(x: area.minX, y: area.minY + area.height * f)); context.addLine(to: CGPoint(x: area.maxX, y: area.minY + area.height * f))
      }
      context.strokePath()
      context.setStrokeColor(NSColor(white: 1, alpha: 0.28).cgColor)
      context.setLineDash(phase: 0, lengths: [3, 3])
      context.move(to: CGPoint(x: area.minX, y: area.maxY)); context.addLine(to: CGPoint(x: area.maxX, y: area.minY))
      context.strokePath()
      context.setLineDash(phase: 0, lengths: [])
      context.setStrokeColor(ControllerStyle.accent.cgColor)
      context.setLineWidth(2)
      for (index, point) in points.enumerated() {
        let p = CGPoint(x: area.minX + area.width * point.x, y: area.maxY - area.height * min(1, max(0, point.y)))
        index == 0 ? context.move(to: p) : context.addLine(to: p)
      }
      context.strokePath()
    }
  }
}

/// One stick, live: what the game receives (the white disc) and what the
/// hardware says (the dark point), with the zones of the profile. Plain layers,
/// cheap at every refresh.
@MainActor final class ControllerStickView: NSView {
  private final class Shape: NSView {
    init(border: NSColor?, fill: NSColor?) {
      super.init(frame: .zero)
      wantsLayer = true
      layer?.borderColor = border?.cgColor
      layer?.borderWidth = border == nil ? 0 : 1.5
      layer?.backgroundColor = fill?.cgColor
    }
    required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }
    func place(_ center: CGPoint, _ width: CGFloat, _ height: CGFloat, round: Bool) {
      frame = NSRect(x: center.x - width / 2, y: center.y - height / 2, width: width, height: height)
      layer?.cornerRadius = round ? width / 2 : 1
    }
  }
  private let edge = Shape(border: NSColor(white: 1, alpha: 0.25), fill: NSColor(white: 0, alpha: 0.25))
  private let horizontal = Shape(border: nil, fill: NSColor(white: 1, alpha: 0.08))
  private let vertical = Shape(border: nil, fill: NSColor(white: 1, alpha: 0.08))
  private let outer = Shape(border: NSColor(white: 1, alpha: 0.5), fill: nil)
  private let zone = Shape(border: NSColor(white: 1, alpha: 0.6), fill: NSColor(white: 1, alpha: 0.14))
  private let zoneBar = Shape(border: nil, fill: NSColor(white: 1, alpha: 0.14))
  private let raw = Shape(border: .white, fill: ReadyControlStyle.dark)
  private let dot = Shape(border: nil, fill: ControllerStyle.accent)
  private let name = ControllerStyle.label(size: 12, weight: .semibold)
  private let values = NSTextField(labelWithString: "")
  var tuning = StickTuning() { didSet { if tuning != oldValue { needsLayout = true } } }
  var pressed = false { didSet { if pressed != oldValue { edge.layer?.borderColor = (pressed ? NSColor.white : NSColor(white: 1, alpha: 0.25)).cgColor } } }
  private var position = CGPoint.zero, rawPosition = CGPoint.zero
  override var isFlipped: Bool { true }

  init(_ title: String) {
    super.init(frame: .zero)
    for shape in [edge, horizontal, vertical, outer, zoneBar, zone, dot, raw] { addSubview(shape) }
    name.stringValue = title
    name.alignment = .center
    values.font = .monospacedDigitSystemFont(ofSize: 11, weight: .medium)
    values.textColor = ControllerStyle.dim
    values.alignment = .center
    addSubview(name)
    addSubview(values)
  }
  required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }

  /// X and Y -1...1 with up positive; rawX and rawY 0...255 with down positive.
  func show(x: CGFloat, y: CGFloat, rawX: CGFloat, rawY: CGFloat) {
    position = CGPoint(x: x, y: -y)
    rawPosition = CGPoint(x: (rawX - 128) / 127.5, y: (rawY - 128) / 127.5)
    let text = String(format: "%+.2f  %+.2f", x, y).replacingOccurrences(of: ".", with: ",")
    if values.stringValue != text { values.stringValue = text }
    placeDots()
  }
  var radius: CGFloat { max(10, min(bounds.width, bounds.height - 40) / 2 - 8) }
  var center: CGPoint { CGPoint(x: bounds.midX, y: 20 + radius + 4) }
  var title: String { name.stringValue }
  private func placeDots() {
    let c = center, r = radius
    raw.place(CGPoint(x: c.x + rawPosition.x * r, y: c.y + rawPosition.y * r), 8, 8, round: true)
    dot.place(CGPoint(x: c.x + position.x * r, y: c.y + position.y * r), 14, 14, round: true)
  }
  override func layout() {
    super.layout()
    let c = center, r = radius
    name.frame = NSRect(x: 0, y: 0, width: bounds.width, height: 18)
    edge.place(c, r * 2, r * 2, round: true)
    horizontal.place(c, r * 2, 1, round: false)
    vertical.place(c, 1, r * 2, round: false)
    let outside = r * 2 * CGFloat(1 - tuning.outerDeadzone)
    outer.isHidden = tuning.outerDeadzone <= 0
    outer.place(c, outside, outside, round: true)
    let size = r * 2 * CGFloat(tuning.deadzone)
    zone.isHidden = tuning.shape == .none || tuning.deadzone <= 0
    zoneBar.isHidden = tuning.shape != .axial && tuning.shape != .square || tuning.deadzone <= 0
    if tuning.shape == .axial || tuning.shape == .square { // both work axis by axis
      zone.place(c, size, r * 1.9, round: false)
      zoneBar.place(c, r * 1.9, size, round: false)
    } else {
      zone.place(c, size, size, round: true)
    }
    placeDots()
    values.frame = NSRect(x: 0, y: c.y + r + 6, width: bounds.width, height: 16)
  }
}

/// Both sticks, the triggers and the buttons of one pad.
@MainActor final class ControllerPreviewView: NSView {
  let sticks = [ControllerStickView(loc("Leva sinistra")), ControllerStickView(loc("Leva destra"))]
  private let triggers = [MetalProgressBar(), MetalProgressBar()]
  private let triggerNames = [ControllerStyle.label(size: 11, color: ControllerStyle.dim), ControllerStyle.label(size: 11, color: ControllerStyle.dim)]
  private var buttons = [(bit: Int, label: NSTextField, box: NSView)]()
  private var labels: ControllerLabels?
  private var showsButtons: Bool
  override var isFlipped: Bool { true }

  init(buttons: Bool = true) {
    showsButtons = buttons
    super.init(frame: .zero)
    sticks.forEach(addSubview)
    if buttons { triggers.forEach(addSubview); triggerNames.forEach(addSubview) }
  }
  required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }

  func configure(labels: ControllerLabels, profile: ControllerProfile) {
    for stick in 0...1 { sticks[stick].tuning = profile[stick] }
    guard showsButtons, labels != self.labels else { return }
    self.labels = labels
    buttons.forEach { $0.box.removeFromSuperview() }
    buttons = ControllerButtonName.all(labels).filter { $0.bit < READY_BUTTON_PADDLE1.rawValue.trailingZeroBitCount }.map { item in
      let box = NSView(), label = ControllerStyle.label(item.title, size: 10, weight: .semibold, color: ControllerStyle.dim)
      box.wantsLayer = true
      box.layer?.cornerRadius = 7
      box.layer?.backgroundColor = ReadyControlStyle.fill.cgColor
      label.alignment = .center
      label.maximumNumberOfLines = 1
      label.lineBreakMode = .byTruncatingTail
      box.addSubview(label)
      addSubview(box)
      return (item.bit, label, box)
    }
    needsLayout = true
  }

  private var triggerTitles: (left: String, right: String) { (labels ?? .generic).triggers }

  func show(_ live: ControllerLiveState?) {
    let s = live?.processed ?? ready_input_state(), raw = live?.raw ?? [128, 128, 128, 128]
    func unit(_ v: Int16) -> CGFloat { CGFloat(max(-32767, v)) / 32767 }
    sticks[0].show(x: unit(s.lx), y: unit(s.ly), rawX: CGFloat(raw[0]), rawY: CGFloat(raw[1]))
    sticks[1].show(x: unit(s.rx), y: unit(s.ry), rawX: CGFloat(raw[2]), rawY: CGFloat(raw[3]))
    sticks[0].pressed = s.buttons & READY_BUTTON_L3.rawValue != 0
    sticks[1].pressed = s.buttons & READY_BUTTON_R3.rawValue != 0
    guard showsButtons else { return }
    for (index, value) in [s.lt, s.rt].enumerated() {
      let progress = Double(value) / 65535
      if abs(triggers[index].progress - progress) > 0.002 || (progress == 0) != (triggers[index].progress == 0) { triggers[index].progress = progress }
      let text = (index == 0 ? triggerTitles.left : triggerTitles.right) + "  \(Int((progress * 100).rounded())) %"
      if triggerNames[index].stringValue != text { triggerNames[index].stringValue = text }
    }
    for item in buttons {
      let on = s.buttons >> UInt32(item.bit) & 1 != 0
      let color = on ? NSColor.black : ControllerStyle.dim
      guard item.label.textColor != color else { continue }
      item.label.textColor = color
      item.box.layer?.backgroundColor = (on ? ControllerStyle.accent : ReadyControlStyle.fill).cgColor
    }
  }

  /// Where everything goes, for this view and for the external display.
  struct Layout {
    var sticks = [NSRect](), triggerNames = [NSRect](), triggers = [NSRect](), buttons = [NSRect]()
    var height: CGFloat = 0
  }
  /// The external display draws it natively from the states its owner sends.
  var drawnByDisplay = false
  /// The widest a stick can be.
  var maximumDial: CGFloat = 190 { didSet { needsLayout = true } }
  func arrangement(_ width: CGFloat) -> Layout {
    var layout = Layout()
    let dial = min(maximumDial, max(110, (width - 20) / 2))
    let wide = showsButtons && width > dial * 2 + 280
    layout.sticks = (0...1).map { index in
      let x = wide ? CGFloat(index) * (dial + 14) : width / 2 + (index == 0 ? -dial - 8 : 8)
      return NSRect(x: x, y: 0, width: dial, height: dial + 40)
    }
    layout.height = dial + 44
    guard showsButtons else { return layout }
    let left = wide ? dial * 2 + 44 : 0, available = width - left
    var y: CGFloat = wide ? 0 : dial + 52
    let half = (available - 16) / 2
    for index in 0...1 {
      let x = left + CGFloat(index) * (half + 16)
      layout.triggerNames.append(NSRect(x: x, y: y, width: half, height: 16))
      layout.triggers.append(NSRect(x: x, y: y + 18, width: half, height: 12))
    }
    y += 44
    let columns = max(3, Int(available / 104)), w = (available - CGFloat(columns - 1) * 6) / CGFloat(columns)
    layout.buttons = buttons.indices.map { index in
      NSRect(x: left + CGFloat(index % columns) * (w + 6), y: y + CGFloat(index / columns) * 30, width: w, height: 24)
    }
    let rows = (buttons.count + columns - 1) / columns
    layout.height = max(wide ? layout.height : 0, y + CGFloat(rows) * 30)
    return layout
  }
  func height(_ width: CGFloat) -> CGFloat { arrangement(width).height }
  override func layout() {
    super.layout()
    let layout = arrangement(bounds.width)
    for (stick, frame) in zip(sticks, layout.sticks) { stick.frame = frame }
    for (name, frame) in zip(triggerNames, layout.triggerNames) { name.frame = frame }
    for (bar, frame) in zip(triggers, layout.triggers) { bar.frame = frame }
    for (item, frame) in zip(buttons, layout.buttons) {
      item.box.frame = frame
      item.label.frame = NSRect(x: 3, y: 5, width: frame.width - 6, height: 14)
    }
  }
  var displayButtons: [(bit: Int, title: String)] { buttons.map { ($0.bit, $0.label.stringValue) } }
  var displayTriggers: [String] { showsButtons ? [triggerTitles.left, triggerTitles.right] : [] }
}

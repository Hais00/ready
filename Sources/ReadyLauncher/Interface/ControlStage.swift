// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import CoreImage
import QuartzCore

/// The controls of the header on the Mac. They take the place of its icons and
/// its clock; the tabs, the media widget and the page stay as they are. The
/// pressed icon goes to the middle of that place, its name comes out of it to
/// the left, its switch to the right, and the other elements below, one after
/// the other. Behind them the page goes out of focus and gets a little darker,
/// without an edge. Closing is the same backwards.
/// ReadyControls.qml has these shapes and times.
@MainActor final class ControlStage {
  /// The blur is there before the elements, and leaves after them.
  static let soften = 0.24, linger = 0.06, sharpen = 0.34
  static let focusing = CAMediaTimingFunction(name: .easeInEaseOut)
  /// The shade. Without transparency it is all there is.
  static let dim: Float = 0.2, solid: Float = 0.94
  static let gather = 0.46
  /// The icon to the middle. Its name and its switch follow it, then the rest.
  static let glide = 0.46, beside = 0.1
  static let wait = 0.2, stagger = 0.035, arrival = 0.34, departure = 0.2
  /// Less than there is between the icon and what stands beside it: they never
  /// meet, however far the icon has to go.
  static let travel: CGFloat = 20, sideways: CGFloat = 8
  /// The header's other icons and its clock, which give their place away.
  static let yield = 0.16, resume = 0.18
  /// The icon, and the elements.
  static let round = CAMediaTimingFunction(controlPoints: 0.4, 0, 0.25, 1)
  static let out = CAMediaTimingFunction(controlPoints: 0.2, 0.7, 0.25, 1)
  static let back = CAMediaTimingFunction(controlPoints: 0.5, 0, 0.8, 0.4)

  let root = CALayer()
  /// A little out of focus soon behind the edge, and more and more further in.
  /// With one alone, the sharp page would show through its soft edge. Behind
  /// the elements all are whole. Each one blurs what the others have blurred.
  let veils = [Veil(radius: 1, soft: 48), Veil(radius: 2, soft: 72), Veil(radius: 4, soft: ControlFrame.beside - 8)]
  private let shade = Form(soft: ControlFrame.beside - 8, ink: 0.034)
  /// For the header's own icons and its clock, over the blur.
  private let header = CALayer()
  private let elements = CALayer(), focus = CALayer()
  private let indicator = ReadyListIndicator()
  private var bands = [String: Band]()
  private var icon: Icon?
  private var panel: ControlPanel?
  private var place: String?
  private var opened = 0.0
  private var epoch = 0
  private(set) var shown = false
  /// Also while it leaves.
  var visible: Bool { root.superlayer != nil }

  init() {
    root.name = "Ready.systemControls"
    root.zPosition = 1000
    shade.name = "Ready.systemControls.shade"
    for layer in [shade, header, elements, focus] { root.addSublayer(layer) }
  }

  // MARK: Layers

  /// A soft dot stretched from its middle: whole in the zone, and gone over
  /// SOFT points at its left and its lower edge.
  final class Form: CALayer {
    private var soft: CGFloat = 0
    convenience init(soft: CGFloat, ink: CGFloat) {
      self.init()
      self.soft = soft
      contents = Self.dot(Int(soft), ink)
      let middle = soft / (2 * soft + 1), point = 1 / (2 * soft + 1)
      contentsCenter = CGRect(x: middle, y: middle, width: point, height: point)
      anchorPoint = .zero
    }
    private static func dot(_ reach: Int, _ ink: CGFloat) -> CGImage? {
      let side = 2 * reach + 1
      guard let raster = CanvasRaster(width: side, height: side) else { return nil }
      for y in 0..<side {
        for x in 0..<side {
          let part = max(0, 1 - hypot(Double(x - reach), Double(y - reach)) / Double(reach)), alpha = part * part * (3 - 2 * part)
          let tone = UInt8((alpha * ink * 255).rounded())
          let pixel = raster.data.advanced(by: y * raster.bytesPerRow + x * 4).assumingMemoryBound(to: UInt8.self)
          (pixel[0], pixel[1], pixel[2], pixel[3]) = (tone, tone, tone, UInt8((alpha * 255).rounded()))
        }
      }
      return raster.context.makeImage()
    }

    /// Its soft edges at the top and the right are outside. With other elements
    /// in the zone, its lower edge moves.
    @MainActor func fit(_ zone: CGRect, animate: Bool) {
      let size = CGSize(width: zone.width + soft, height: zone.height + soft), corner = CGPoint(x: zone.minX, y: zone.minY - soft)
      guard bounds.size != size || position != corner else { return }
      let from = animation(forKey: "bounds.size.height") == nil ? bounds.height : presentation()?.bounds.height ?? bounds.height
      let animate = animate && position == corner && bounds.width == size.width
      position = corner
      bounds = CGRect(origin: .zero, size: size)
      if animate { ControlStage.animate(self, "bounds.size.height", from: from, to: size.height, duration: ControlStage.arrival, timing: ControlStage.round) }
      else { removeAnimation(forKey: "bounds.size.height") }
    }
  }

  /// What the canvas has behind the elements, web pages too, out of focus. A
  /// view, because its filter sees only what lies beside it.
  final class Veil: NSView {
    private let radius: CGFloat, form: Form
    static let path = "backgroundFilters.blur.inputRadius"
    /// In the canvas.
    private(set) var zone = CGRect.zero

    init(radius: CGFloat, soft: CGFloat) {
      self.radius = radius
      form = Form(soft: soft, ink: 1)
      super.init(frame: .zero)
      wantsLayer = true
      layerUsesCoreImageFilters = true
      layer?.name = "Ready.systemControls.veil"
      layer?.zPosition = 990
      layer?.mask = form
    }
    required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }
    override var isFlipped: Bool { true }
    override func hitTest(_ point: NSPoint) -> NSView? { nil }

    func fit(_ canvas: CGRect, zone: CGRect, animate: Bool) {
      // The blur looks further than the zone. Nothing else of the page needs it.
      let left = max(0, (zone.minX - 64).rounded(.down)), frame = CGRect(x: left, y: 0, width: canvas.width - left, height: canvas.height)
      let moved = self.frame != frame
      if moved { self.frame = frame }
      self.zone = zone
      form.fit(zone.offsetBy(dx: -left, dy: 0), animate: animate && !moved)
      // There is nothing beyond the window: without the clamp the blur would be
      // darker at its edge.
      if layer?.backgroundFilters?.isEmpty != false, let blur = CIFilter(name: "CIGaussianBlur", parameters: [kCIInputRadiusKey: radius]) {
        blur.name = "blur"
        let clamp = CIFilter(name: "CIColorClamp", parameters: ["inputMinComponents": CIVector(x: 0, y: 0, z: 0, w: 1)])
        layer?.backgroundFilters = [blur, clamp].compactMap { $0 }
      }
    }

    /// The page itself goes out of focus and comes back: the opacity of a layer
    /// does nothing to what its filters show.
    func turn(open: Bool, animate: Bool, still: Bool) {
      guard let layer else { return }
      let running = layer.animation(forKey: Self.path) != nil
      let from = running ? layer.presentation()?.value(forKeyPath: Self.path) as? CGFloat ?? radius : open ? 0 : radius
      layer.setValue(open ? radius : 0, forKeyPath: Self.path)
      guard animate else { layer.removeAnimation(forKey: Self.path); return }
      ControlStage.animate(layer, Self.path, from: from, to: open ? radius : 0, after: open || still ? 0 : ControlStage.linger,
                           duration: still ? 0.15 : open ? ControlStage.soften : ControlStage.sharpen, timing: ControlStage.focusing)
    }
  }

  /// Above the blur, with the same shape.
  private func turnShade(open: Bool, animate: Bool, still: Bool) {
    let full = NSWorkspace.shared.accessibilityDisplayShouldReduceTransparency ? Self.solid : Self.dim
    let from = shade.animation(forKey: "opacity") == nil ? open ? 0 : shade.opacity : shade.presentation()?.opacity ?? shade.opacity
    shade.opacity = open ? full : 0
    guard animate else { shade.removeAnimation(forKey: "opacity"); return }
    Self.animate(shade, "opacity", from: CGFloat(from), to: open ? CGFloat(full) : 0, after: open || still ? 0 : Self.linger,
                 duration: still ? 0.15 : open ? Self.soften : Self.sharpen, timing: Self.focusing)
  }

  private final class Band: CALayer {
    var side = ControlFrame.Element.Side.below
    /// From the top, those beside the icon first.
    var order = 0
    /// How far the icon goes with it. Name, icon and switch stay together.
    var pull: CGFloat = 0
    /// Where it comes from.
    var away: CGPoint {
      switch side {
      case .left: CGPoint(x: pull + ControlStage.sideways, y: 0)
      case .right: CGPoint(x: pull - ControlStage.sideways, y: 0)
      case .below: CGPoint(x: 0, y: -ControlStage.travel)
      }
    }
  }

  private final class Icon: CALayer {
    /// In the header.
    var home = CGPoint.zero
    private var drawn = ""
    private var density: CGFloat = 1, shift = CGPoint.zero
    /// The very picture that the header has at MIDDLE.
    func show(_ symbol: String, at middle: CGPoint, scale: CGFloat, _ convert: (CGRect) -> CGRect) {
      let key = "\(symbol) \(middle) \(scale)"
      guard key != drawn, let picture = HeaderPicture.glyph(symbol, at: middle, scale: scale) else { return }
      drawn = key
      density = scale
      contents = picture.image
      let frame = convert(picture.frame), place = convert(CGRect(origin: middle, size: .zero)).origin
      bounds = CGRect(origin: .zero, size: frame.size)
      home = CGPoint(x: frame.midX, y: frame.midY)
      shift = CGPoint(x: home.x - place.x, y: home.y - place.y)
    }
    /// With its middle at POINT, on whole pixels.
    func position(at point: CGPoint) -> CGPoint {
      func whole(_ value: CGFloat, _ half: CGFloat) -> CGFloat { ((value - half) * density).rounded() / density + half }
      return CGPoint(x: whole(point.x + shift.x, bounds.width / 2), y: whole(point.y + shift.y, bounds.height / 2))
    }
  }

  static func animate(_ layer: CALayer, _ path: String, from: CGFloat, to: CGFloat, after delay: Double = 0,
                              duration: Double, timing: CAMediaTimingFunction) {
    let animation = CABasicAnimation(keyPath: path)
    animation.fromValue = from
    animation.toValue = to
    animation.duration = duration
    animation.timingFunction = timing
    if delay > 0 {
      animation.beginTime = layer.convertTime(CACurrentMediaTime(), from: nil) + delay
      animation.fillMode = .backwards
    }
    layer.add(animation, forKey: path)
  }

  private weak var canvas: MetalCanvas?

  /// From the icon to its place, or back.
  private func move(_ layer: Band, in arriving: Bool, after delay: Double, still: Bool) {
    let running = layer.animation(forKey: "opacity") != nil || !arriving
    let shown = running ? layer.presentation() ?? layer : nil
    let away = layer.away, beside = layer.side != .below, path = beside ? "transform.translation.x" : "transform.translation.y"
    let far = beside ? away.x : away.y
    let from = CGFloat(shown?.opacity ?? 0), shift = shown.map { $0.value(forKeyPath: path) as? CGFloat ?? 0 } ?? far
    layer.opacity = arriving ? 1 : 0
    layer.transform = arriving || still ? CATransform3DIdentity : CATransform3DMakeTranslation(away.x, away.y, 0)
    let duration = still ? 0.15 : arriving ? Self.arrival : Self.departure, timing = arriving ? Self.out : Self.back
    Self.animate(layer, "opacity", from: from, to: arriving ? 1 : 0, after: delay, duration: duration, timing: timing)
    guard !still else { return }
    let along = beside && layer.pull != 0
    Self.animate(layer, path, from: shift, to: arriving ? 0 : far, after: along ? 0 : delay,
                 duration: along ? (arriving ? Self.glide : Self.gather) : duration, timing: along ? Self.round : timing)
  }

  /// Between the header and the middle of the panel.
  private func glide(_ icon: Icon, to end: CGPoint, from start: CGPoint? = nil, duration: Double, still: Bool) {
    let from = start ?? icon.presentation()?.position ?? icon.position
    icon.position = end
    if still { Self.animate(icon, "opacity", from: 0, to: 1, duration: 0.15, timing: Self.out); return }
    Self.animate(icon, "position.x", from: from.x, to: end.x, duration: duration, timing: Self.round)
    Self.animate(icon, "position.y", from: from.y, to: end.y, duration: duration, timing: Self.round)
  }

  // MARK: What it shows

  /// CHOICE is the row with the focus, in the raster of FRAME.
  func show(_ frame: ControlFrame, panel: ControlPanel, place: String, symbol: String, choice: CGRect?,
            in canvas: MetalCanvas, density: CGFloat, animate: Bool) {
    guard let parent = canvas.layer else { return }
    let still = NSWorkspace.shared.accessibilityDisplayShouldReduceMotion
    let button = panel.headerRect(width: canvas.bounds.width), origin = frame.origin(width: canvas.bounds.width)
    let opening = !shown
    shown = true
    self.canvas = canvas
    CATransaction.begin()
    CATransaction.setDisableActions(true)
    defer { CATransaction.commit() }
    for veil in veils where veil.superview !== canvas { canvas.addSubview(veil, positioned: .above, relativeTo: nil) }
    if root.superlayer !== parent { parent.addSublayer(root) }
    root.frame = canvas.convertToLayer(canvas.bounds)
    for layer in [header, elements, focus] { layer.frame = root.bounds }
    func local(_ rect: CGRect) -> CGRect { root.convert(canvas.convertToLayer(rect), from: parent) }

    let renewed = !opening && self.place != place, other = self.panel != panel
    // The name and the switch stay when only the page below them changes.
    let kept = Set(frame.elements.filter { $0.side != .below }.map(\.id))
    if renewed || (opening && other) { retire(keeping: other ? [] : kept, icon: other, animate: animate && renewed) }
    self.panel = panel
    self.place = place
    let zone = frame.zone(width: canvas.bounds.width), solid = NSWorkspace.shared.accessibilityDisplayShouldReduceTransparency
    for veil in veils {
      veil.isHidden = solid
      veil.fit(canvas.bounds, zone: zone, animate: animate && !still && !opening)
    }
    shade.fit(local(zone), animate: animate && !still && !opening)
    let middle = local(frame.iconRect.offsetBy(dx: origin.x, dy: origin.y))
    let known = self.icon != nil, icon = self.icon ?? Icon()
    if !known { self.icon = icon; root.addSublayer(icon) }
    icon.show(symbol, at: CGPoint(x: button.midX, y: button.midY), scale: canvas.pixelScale ?? 2, local)
    let target = icon.position(at: CGPoint(x: middle.midX, y: middle.midY)), start = icon.home
    let moved = opening || !known ? 0 : icon.position.x - target.x
    if animate, opening || !known { glide(icon, to: target, from: known ? nil : start, duration: Self.glide, still: still) }
    else if icon.position != target {
      // With the switch the group is wider, and its icon elsewhere.
      if animate { glide(icon, to: target, duration: Self.glide, still: still) } else { icon.removeAllAnimations(); icon.position = target }
    }
    if opening {
      epoch += 1
      opened = CACurrentMediaTime()
      veils.forEach { $0.turn(open: true, animate: animate, still: still) }
      turnShade(open: true, animate: animate, still: still)
      canvas.lendHeader(to: header)
    }
    if opening || other {
      canvas.headerIcons.leave(with: panel.tool, animate: animate, still: still)
      canvas.yieldRecordingTimer(true, animate: animate)
    }

    // While it opens again, those on their way out turn around.
    let before = opening ? [] : Set(bands.keys), wanted = Set(frame.elements.map(\.id))
    for (id, band) in bands where !wanted.contains(id) { band.removeFromSuperlayer(); bands[id] = nil }
    let elapsed = CACurrentMediaTime() - opened
    var below = 0, fresh = 0
    for (order, element) in frame.elements.enumerated() {
      let band = bands[element.id] ?? Band()
      if band.superlayer == nil { bands[element.id] = band; elements.addSublayer(band) }
      band.side = element.side
      band.order = order
      // A layer on its way has no frame of its own to set.
      let rect = local(element.rect.offsetBy(dx: origin.x, dy: origin.y))
      band.bounds = CGRect(origin: .zero, size: rect.size)
      let end = CGPoint(x: rect.midX, y: rect.midY)
      if before.contains(element.id), band.position.x != end.x, animate, !still {
        Self.animate(band, "position.x", from: band.presentation()?.position.x ?? band.position.x, to: end.x, duration: Self.glide, timing: Self.round)
      }
      band.position = end
      band.contents = frame.image
      band.contentsRect = CGRect(x: element.left / frame.size.width, y: element.top / frame.size.height,
                                 width: element.width / frame.size.width, height: element.height / frame.size.height)
      let turn = opening || renewed ? below : fresh
      if element.side == .below { below += 1 }
      guard !before.contains(element.id) else { continue }
      if element.side == .below { fresh += 1 }
      band.pull = opening || other ? start.x - target.x : before.isEmpty ? 0 : moved
      guard animate else { band.removeAllAnimations(); band.opacity = 1; band.transform = CATransform3DIdentity; continue }
      let due = element.side == .below ? Self.wait + Double(min(turn, 10)) * Self.stagger : Self.beside
      move(band, in: true, after: renewed ? (element.side == .below ? due - Self.wait : 0) : max(0, due - elapsed), still: still)
    }
    if let choice {
      indicator.show(local(choice.offsetBy(dx: origin.x, dy: origin.y)), in: focus, animate: animate && !still)
      if opening || renewed, animate {
        Self.animate(focus, "opacity", from: 0, to: 1, after: (renewed ? 0 : Self.wait) + 3 * Self.stagger, duration: Self.arrival, timing: Self.out)
      }
    } else { indicator.clear() }
    focus.opacity = 1
  }

  /// Other elements take their place: these go at once, where they are.
  private func retire(keeping kept: Set<String>, icon other: Bool, animate: Bool) {
    let old = CALayer()
    old.frame = root.bounds
    for (id, band) in bands where !kept.contains(id) { old.addSublayer(band); bands[id] = nil }
    if other, let icon { old.addSublayer(icon); self.icon = nil }
    guard animate else { return }
    root.insertSublayer(old, below: elements)
    old.opacity = 0
    Self.animate(old, "opacity", from: 1, to: 0, duration: 0.12, timing: .init(name: .easeOut))
    DispatchQueue.main.asyncAfter(deadline: .now() + 0.15) { old.removeFromSuperlayer() }
  }

  func leave(animate: Bool) {
    guard shown || (visible && !animate) else { return }
    shown = false
    epoch += 1
    indicator.clear()
    guard animate, veils[0].window != nil else { clear(); return }
    let token = epoch, still = NSWorkspace.shared.accessibilityDisplayShouldReduceMotion
    CATransaction.begin()
    CATransaction.setDisableActions(true)
    for band in bands.values {
      band.pull = icon.map { $0.home.x - $0.position.x } ?? 0
      move(band, in: false, after: Double(min(bands.count - 1 - band.order, 6)) * 0.012, still: still)
    }
    if let icon { glide(icon, to: icon.home, duration: Self.gather, still: still) }
    veils.forEach { $0.turn(open: false, animate: true, still: still) }
    turnShade(open: false, animate: true, still: still)
    canvas?.headerIcons.comeBack(animate: true, still: still)
    canvas?.yieldRecordingTimer(false, animate: true)
    CATransaction.commit()
    // One frame after the end of the longest.
    DispatchQueue.main.asyncAfter(deadline: .now() + (still ? 0.15 : Self.gather) + 0.02) { [weak self] in
      if let self, !self.shown, self.epoch == token { self.clear() }
    }
  }

  /// The header gets its icon back in the same frame that takes this one away.
  private func clear() {
    CATransaction.begin()
    CATransaction.setDisableActions(true)
    defer { CATransaction.commit() }
    if let canvas, panel != nil {
      canvas.headerIcons.comeBack(animate: false, still: false)
      canvas.headerIcons.complete()
      canvas.yieldRecordingTimer(false, animate: false)
      canvas.lendHeader(to: nil)
    }
    veils.forEach { $0.turn(open: false, animate: false, still: false); $0.removeFromSuperview() }
    turnShade(open: false, animate: false, still: false)
    root.removeFromSuperlayer()
    indicator.clear()
    bands.values.forEach { $0.removeFromSuperlayer() }
    bands = [:]
    icon?.removeFromSuperlayer()
    icon = nil
    panel = nil
    place = nil
  }
}

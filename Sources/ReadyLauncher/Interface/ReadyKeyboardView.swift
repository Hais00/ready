// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import CoreImage
import LauncherCore
import QuartzCore

/// The on-screen keyboard on the Mac: a sheet of frosted glass over the page.
/// ReadyKeyboard.qml has the same shapes, colors and times.
@MainActor final class ReadyKeyboardView: NSView {
  static let radius: CGFloat = 26, keyRadius: CGFloat = 11, grown: CGFloat = 3
  static let level: CGFloat = 2000
  static let step = 0.09, flash = 0.22, entrance = 0.2, travel: CGFloat = 18
  static let tint = CGColor(srgbRed: 28 / 255, green: 28 / 255, blue: 30 / 255, alpha: 0.62)
  static let sheet = CGColor(srgbRed: 33 / 255, green: 33 / 255, blue: 35 / 255, alpha: 1)
  /// Also behind the controls of the header.
  static var frost: [CIFilter] {
    [CIFilter(name: "CIGaussianBlur", parameters: [kCIInputRadiusKey: 23]),
     CIFilter(name: "CIColorControls", parameters: [kCIInputSaturationKey: 1.4])].compactMap { $0 }
  }
  private nonisolated static func white(_ alpha: CGFloat) -> CGColor { CGColor(srgbRed: 1, green: 1, blue: 1, alpha: alpha) }
  private nonisolated static func black(_ alpha: CGFloat) -> CGColor { CGColor(srgbRed: 0, green: 0, blue: 0, alpha: alpha) }

  /// A key was pressed with the pointer.
  var onPress: ((String) -> Void)?
  private(set) var picture: KeyboardPicture
  private(set) var focus = KeyboardFocus()
  private(set) var scale: CGFloat = 1
  private let shade = Shade(), face = CALayer()
  private var keys = [String: KeyLayer]()
  private var density: CGFloat = 2

  /// The shadow, outside the glass only: that must not blur it. A view of its
  /// own below, because the glass cuts everything at its edge.
  private final class Shade: NSView {
    override var isFlipped: Bool { true }
    override func hitTest(_ point: NSPoint) -> NSView? { nil }
    func fit(_ frame: CGRect, radius: CGFloat) {
      self.frame = frame
      guard let layer else { return }
      let shape = CGPath(roundedRect: bounds, cornerWidth: radius, cornerHeight: radius, transform: nil)
      layer.masksToBounds = false
      layer.shadowOpacity = 0.42
      layer.shadowRadius = 26
      layer.shadowOffset = CGSize(width: 0, height: 12)
      layer.shadowPath = shape
      let outside = CAShapeLayer(), path = CGMutablePath()
      path.addRect(bounds.insetBy(dx: -90, dy: -90))
      path.addPath(shape)
      outside.path = path
      outside.fillRule = .evenOdd
      layer.mask = outside
    }
  }

  init(_ picture: KeyboardPicture) {
    self.picture = picture
    super.init(frame: .zero)
    wantsLayer = true
    // The filters show what the canvas has below this very view, web pages too;
    // in a view inside this one they would find nothing. Not a material of
    // macOS: those take a color from the desktop's picture, which the external
    // monitor does not have.
    layerUsesCoreImageFilters = true
    layer?.masksToBounds = true
    layer?.borderColor = Self.white(0.17)
    layer?.zPosition = Self.level // over the popups of the canvas
    layer?.addSublayer(face)
    setAccessibilityElement(true)
    setAccessibilityRole(.group)
    setAccessibilityLabel(loc("Tastiera a schermo"))
  }
  required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }

  override var isFlipped: Bool { true }
  override var acceptsFirstResponder: Bool { false } // the text field keeps the keys
  override func acceptsFirstMouse(for event: NSEvent?) -> Bool { false }
  override func resetCursorRects() { addCursorRect(bounds, cursor: .pointingHand) }

  override func mouseDown(with event: NSEvent) {
    let point = convert(event.locationInWindow, from: nil)
    if let key = key(at: point) { onPress?(key) }
  }
  override func rightMouseDown(with event: NSEvent) {}

  func key(at point: CGPoint) -> String? {
    let half = 4.0 // no dead gap between two keys
    return picture.keys.first {
      CGRect(x: $0.x - half, y: $0.y - half, width: $0.w + 2 * half, height: $0.h + 2 * half)
        .contains(CGPoint(x: point.x / scale, y: point.y / scale))
    }?.id
  }

  // MARK: What it shows

  func show(_ picture: KeyboardPicture) {
    guard picture != self.picture || keys.isEmpty else { return }
    self.picture = picture
    fit()
  }

  func show(_ focus: KeyboardFocus) {
    let old = self.focus
    guard focus != old else { return }
    self.focus = focus
    CATransaction.begin()
    CATransaction.setAnimationDuration(Self.step)
    for id in [old.selected, focus.selected] where !id.isEmpty { keys[id]?.select(id == focus.selected) }
    CATransaction.commit()
    if focus.presses != old.presses, focus.presses > 0 { keys[focus.pressed]?.flash(Self.flash) }
    setAccessibilityValue(picture.keys.first { $0.id == focus.selected }?.name)
  }

  override func viewDidMoveToSuperview() {
    super.viewDidMoveToSuperview()
    guard let superview else { shade.removeFromSuperview(); return }
    shade.wantsLayer = true
    shade.layer?.zPosition = Self.level - 1
    superview.addSubview(shade, positioned: .below, relativeTo: self)
  }
  override func viewDidMoveToWindow() {
    super.viewDidMoveToWindow()
    fit()
  }
  override func viewDidChangeBackingProperties() {
    super.viewDidChangeBackingProperties()
    fit()
  }
  override func resize(withOldSuperviewSize oldSize: NSSize) { fit() }

  /// Every size is multiplied instead of the layer, so that text stays sharp.
  private func fit() {
    guard let page = superview?.bounds.size, page.width > 0, page.height > 0 else { return }
    let place = picture.place(in: page)
    scale = place.scale
    frame = place.frame
    density = pixelScale ?? 2
    CATransaction.begin()
    CATransaction.setDisableActions(true)
    face.frame = bounds
    let radius = Self.radius * scale
    layer?.cornerRadius = radius
    layer?.borderWidth = max(1 / density, scale)
    layer?.backgroundFilters = picture.solid ? nil : Self.frost
    layer?.backgroundColor = picture.solid ? Self.sheet : Self.tint
    shade.fit(frame, radius: radius)
    let ids = Set(picture.keys.map(\.id))
    for (id, layer) in keys where !ids.contains(id) { layer.removeFromSuperlayer(); keys[id] = nil }
    for key in picture.keys {
      let layer = keys[key.id] ?? KeyLayer()
      if layer.superlayer == nil { face.addSublayer(layer); keys[key.id] = layer }
      layer.show(key, scale: scale, density: density)
      layer.select(key.id == focus.selected)
    }
    CATransaction.commit()
    window?.invalidateCursorRects(for: self)
  }

  // MARK: In and out

  func enter() {
    let fade = CABasicAnimation(keyPath: "opacity")
    fade.fromValue = 0
    animate(fade)
    guard !picture.still else { return }
    let move = CABasicAnimation(keyPath: "transform.translation.y")
    move.fromValue = travelled
    animate(move)
  }

  func leave() {
    onPress = nil
    guard window != nil else { removeFromSuperview(); return }
    CATransaction.begin()
    CATransaction.setCompletionBlock { [weak self] in MainActor.assumeIsolated { self?.removeFromSuperview() } }
    let fade = CABasicAnimation(keyPath: "opacity")
    fade.toValue = 0
    fade.isRemovedOnCompletion = false
    fade.fillMode = .forwards
    animate(fade)
    if !picture.still {
      let move = CABasicAnimation(keyPath: "transform.translation.y")
      move.toValue = travelled
      move.isRemovedOnCompletion = false
      move.fillMode = .forwards
      animate(move)
    }
    CATransaction.commit()
  }
  /// Leaving, it is already gone for the pointer.
  override func hitTest(_ point: NSPoint) -> NSView? { onPress != nil && frame.contains(point) ? self : nil }

  /// From the edge of the page it stands on.
  private var travelled: CGFloat {
    let up = frame.midY < (superview?.bounds.midY ?? 0)
    // The canvas is flipped, a content view need not be.
    return (up ? -1 : 1) * Self.travel * (superview?.isFlipped == true ? 1 : -1)
  }
  private func animate(_ animation: CABasicAnimation) {
    animation.duration = Self.entrance
    animation.timingFunction = CAMediaTimingFunction(name: .easeOut)
    for layer in [layer, shade.layer] { layer?.add(animation, forKey: animation.keyPath) }
  }

  // MARK: One key

  private final class KeyLayer: CALayer {
    private let plate = CALayer(), label = SceneText(), outline = CAShapeLayer(), light = CALayer()
    private let hint = SceneText(), hintOutline = CAShapeLayer()
    private var tone = KeyboardPicture.Tone.character
    private var chosen = false, scale: CGFloat = 1

    override init() {
      super.init()
      for layer in [plate, light, label, outline, hint, hintOutline] { addSublayer(layer) }
      for layer in [outline, hintOutline] {
        layer.fillColor = nil
        layer.lineCap = .round
        layer.lineJoin = .round
      }
      label.alignmentMode = .center
      hint.alignmentMode = .right
      light.opacity = 0
    }
    override init(layer: Any) { super.init(layer: layer) }
    required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }

    func show(_ key: KeyboardPicture.Key, scale: CGFloat, density: CGFloat) {
      tone = key.tone
      self.scale = scale
      frame = CGRect(x: key.x * scale, y: key.y * scale, width: key.w * scale, height: key.h * scale)
      label.isHidden = key.text == nil
      if let text = key.text { set(label, text, size: (key.tone == .character ? 21 : 16) * scale,
        weight: key.tone == .character ? .regular : .medium, middle: bounds.midY, x: 0, width: bounds.width, density: density) }
      draw(outline, key.icon, box: 24 * scale, at: CGPoint(x: bounds.midX, y: bounds.midY), line: 1.7 * scale)
      hint.isHidden = key.hint == nil
      let inset = 8 * scale
      if let text = key.hint { set(hint, text, size: 11 * scale, weight: .semibold, middle: 11 * scale,
        x: 0, width: bounds.width - inset, density: density) }
      draw(hintOutline, key.hintIcon, box: 11 * scale, at: CGPoint(x: bounds.maxX - inset - 5.5 * scale, y: 11 * scale), line: 1.3 * scale)
    }

    private func set(_ layer: CATextLayer, _ text: String, size: CGFloat, weight: NSFont.Weight, middle: CGFloat,
                     x: CGFloat, width: CGFloat, density: CGFloat) {
      let size = size.rounded() // as Qt's
      let font = NSFont.systemFont(ofSize: size, weight: weight)
      layer.contentsScale = density
      layer.font = font
      layer.fontSize = size
      layer.string = text
      let line = font.ascender - font.descender
      layer.frame = CGRect(x: x, y: middle - line / 2, width: width, height: ceil(line) + 2)
    }

    private func draw(_ layer: CAShapeLayer, _ icon: String?, box: CGFloat, at center: CGPoint, line: CGFloat) {
      layer.isHidden = icon == nil
      guard let icon else { return }
      layer.frame = CGRect(x: center.x - box / 2, y: center.y - box / 2, width: box, height: box)
      layer.path = KeyboardIcon.path(icon, scale: box / 24)
      layer.lineWidth = line
    }

    func select(_ value: Bool) {
      chosen = value
      zPosition = value ? 1 : 0
      let grown = value ? ReadyKeyboardView.grown * scale : 0
      for layer in [plate, light] {
        layer.frame = bounds.insetBy(dx: -grown, dy: -grown)
        layer.cornerRadius = ReadyKeyboardView.keyRadius * scale + grown
      }
      paint()
    }

    private func paint() {
      let quiet: CGFloat = switch tone {
      case .character: 0.13
      case .function: 0.07
      case .on: 0.32
      case .locked: 0.5
      }
      plate.backgroundColor = white(chosen ? 0.96 : quiet)
      let ink = chosen ? black(0.88) : white(0.95), faint = chosen ? black(0.5) : white(0.55)
      label.foregroundColor = ink
      outline.strokeColor = ink
      hint.foregroundColor = faint
      hintOutline.strokeColor = faint
    }

    func flash(_ duration: Double) {
      let animation = CABasicAnimation(keyPath: "opacity")
      light.backgroundColor = chosen ? black(1) : white(1)
      animation.fromValue = chosen ? 0.28 : 0.5
      animation.toValue = 0
      animation.duration = duration
      animation.timingFunction = CAMediaTimingFunction(name: .easeOut)
      light.add(animation, forKey: "flash")
    }
  }
}

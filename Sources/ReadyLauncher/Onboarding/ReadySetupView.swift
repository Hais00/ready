// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import CoreImage
import WebKit
import LauncherCore
import ReadyHostedView

struct SetupMark: Encodable {
  let width, center: CGFloat
  let color: String
}

struct SetupPrior: Encodable {
  let surface: String
  let width, height: Int
  let mark: SetupMark?
  let direction: CGFloat
  let footer: CGFloat?
}

@MainActor private final class SetupDisplayTarget: NSObject {
  weak var owner: ReadySetupView?
  @objc func tick(_ link: CADisplayLink) { owner?.displayFrame(link) }
}

struct ReadySetupSurface: Encodable {
  let surface: String
  let width, height: Int
  let pointWidth, pointHeight: CGFloat
  let hueShift: Double
  let mark: SetupMark?
  let prior: SetupPrior?
  let footer: CGFloat?
  let browser: StoreLoginDisplay?
  let indicator: [CGFloat]?
  let qrProgress: [CGFloat]?
  let accountOverlay: Bool
  let navigating: Bool
  let leaving: Bool
}

@MainActor final class ReadySetupView: ReadyFlippedView {
  typealias Action = ReadySetupScreen.Action
  struct Target {
    let rect: CGRect
    let action: Action
    let title: String
    let enabled: Bool
    let indicator: CGRect
  }
  nonisolated static let slideDuration: CFTimeInterval = 0.38
  static let extent = CGSize(width: 1000, height: 600)
  private var page = ReadySetupView.extent
  private var density: CGFloat = 1
  private let underline = TabUnderline()
  private let qrProgress = ReadyQRProgress()
  private var progressRect: CGRect?
  private(set) var indicator: CGRect?
  private var tilt = CGPoint.zero
  private var destination = CGPoint.zero
  private let foreground = CALayer()
  private let outgoing = CALayer()
  private var footers = [CALayer]()
  private let gold = CAMetalLayer()
  private var priorWriter: OpaquePointer?
  private var prior: SetupPrior?
  private var running = false
  private var scheduled = false
  private var lastFrame = 0.0
  private let displayTarget = SetupDisplayTarget()
  private let shade = CALayer()
  private let shaderHost = CALayer()
  private weak var canvas: MetalCanvas?
  private let accountOverlay: Bool
  private let backdrop: CanvasColorBackdrop
  private let device: MTLDevice
  private lazy var wordmark = ReadyMetallicType(device:device)
  private(set) var selection: ReadyTheme
  private(set) var preview: ReadyTheme
  func choose(_ color: ReadyTheme) {
    guard screen.step == .colors else { return }
    selection = color
    updateAccessibility()
    updatePreview()
    dirty = true
    paint()
  }
  private func updatePreview() {
    var next = selection
    if screen.step == .colors, case .color(let color) = focus ?? hover { next = color }
    guard next != preview else { return }
    preview = next
    backdrop.theme = next
    geometryChanged?()
    dirty = true
  }
  private var raster: CanvasRaster?
  private var name = ""
  private var writer: OpaquePointer?
  private var tick: CADisplayLink?
  private var started = CACurrentMediaTime()
  private var transition = 0.0
  private var previous: ReadySetupScreen?
  private var direction = 1.0
  private var dirty = true { didSet { if dirty { schedulePaint() } } }
  private var hover: Action?
  private var down: Action?
  private var focus: Action?
  private var pointerTracking: NSTrackingArea?
  private var reduced: Bool { NSWorkspace.shared.accessibilityDisplayShouldReduceMotion }
  private(set) var targets = [Target]()
  private(set) var screen: ReadySetupScreen
  private(set) var leaving = false
  var accept: ((Action) -> Void)?
  var playCue: (ReadyInterfaceSounds.Cue) -> Void = { ReadyInterfaceSounds.play($0) }
  var notify: ((String) -> Void)?
  var geometryChanged: (() -> Void)?
  private var monitorScale: CGFloat?
  private var monitorViewport: CGSize?
  var usesMonitor: Bool { monitorScale != nil }

  func route(scale: CGFloat?, viewport: CGSize?) {
    guard scale != monitorScale || viewport != monitorViewport else { return }
    endSlide()
    monitorScale = scale
    tick?.isPaused = usesMonitor || reduced
    monitorViewport = viewport
    hover = nil
    down = nil
    underline.reset()
    destination = .zero
    updatePreview()
    layoutBackdrop()
    dirty = true
    paint()
    geometryChanged?()
  }

  var projection: ReadySetupSurface? {
    guard writer != nil, let raster else { return nil }
    return ReadySetupSurface(surface:name,width:raster.width,height:raster.height,
      pointWidth:page.width,pointHeight:page.height,hueShift:preview.hueShift,mark:mark(screen),prior:prior,footer:screen.progress == nil ? buttonY(screen)-3 : nil,browser:account?.displayLogin,
      indicator:indicator.map { [$0.minX,$0.minY,$0.width,$0.height] },
      qrProgress:progressRect.map { [$0.minX,$0.minY,$0.width,$0.height] },
      accountOverlay:accountOverlay,navigating:focus != nil,leaving:leaving)
  }

  init(canvas: MetalCanvas, initial: ReadySetupScreen) {
    self.screen = initial
    device = canvas.device
    selection = canvas.theme
    preview = canvas.theme
    self.canvas = canvas
    accountOverlay = initial.step == .signIn
    backdrop = canvas.colorBackdrop
    super.init(frame: canvas.bounds)
    autoresizingMask = [.width,.height]
    wantsLayer = true
    layer?.backgroundColor = NSColor.black.cgColor
    layer?.zPosition = 600
    layer?.addSublayer(shaderHost)
    shade.name = "Ready.sectionShade"
    shade.backgroundColor = NSColor.black.cgColor
    shade.opacity = Float(MetalCanvas.backdropOpacity)
    shade.zPosition = 2
    shaderHost.addSublayer(shade)
    outgoing.zPosition = 2
    layer?.addSublayer(outgoing)
    gold.device = device
    gold.isOpaque = false
    gold.isHidden = true
    gold.framebufferOnly = true
    gold.maximumDrawableCount = 3
    gold.colorspace = CGColorSpace(name:CGColorSpace.sRGB)
    gold.zPosition = 4
    layer?.addSublayer(gold)
    foreground.zPosition = 3
    foreground.contentsGravity = .resize
    layer?.addSublayer(foreground)

    setAccessibilityElement(false)
  }
  required init?(coder: NSCoder) { nil }
  deinit {
    tick?.invalidate()
    if let writer { ReadyWebFrameClose(writer) }
    if let priorWriter { ReadyWebFrameClose(priorWriter) }
  }

  func begin() {
    started = CACurrentMediaTime()
    running = true
    canvas?.lendBackdrop(to:self)
    backdrop.theme = selection
    layoutBackdrop()
    if !reduced && !accountOverlay {
      let fade = CABasicAnimation(keyPath: "opacity")
      fade.fromValue = 0
      fade.toValue = 1
      fade.preferredFrameRateRange = frameRate
      fade.duration = 0.76
      fade.timingFunction = CAMediaTimingFunction(controlPoints: 0.22, 0.8, 0.22, 1)
      shaderHost.add(fade, forKey: "appear")
    }
    displayTarget.owner = self
    if window != nil {
      let link = displayLink(target:displayTarget,selector:#selector(SetupDisplayTarget.tick(_:)))
      link.preferredFrameRateRange = frameRate
      link.add(to:.main,forMode:.common)
      link.isPaused = usesMonitor || reduced
      tick = link
    }
    paint()
    if !reduced {
      animate(foreground,"opacity",from:0,to:1,duration:0.38,delay:0.12)
      animate(foreground,"position.y",from:foreground.position.y+12,to:foreground.position.y,duration:0.38,delay:0.12)
    }
  }
  func leave() {
    leaving = true
    // Fade only the foreground. The library takes the live surface back
    // immediately, with one shade instead of two overlapping dark layers.
    CATransaction.begin()
    CATransaction.setDisableActions(true)
    canvas?.reclaimBackdrop(from:self)
    shaderHost.isHidden = true
    layer?.backgroundColor = nil
    CATransaction.commit()
    NSAnimationContext.runAnimationGroup { context in
      context.duration = reduced ? 0 : 0.38
      context.timingFunction = CAMediaTimingFunction(name: .easeInEaseOut)
      animator().alphaValue = 0
    }
  }
  func stop() {
    running = false
    endSlide()
    tick?.invalidate()
    tick = nil
    underline.reset()
    qrProgress.reset()
    canvas?.reclaimBackdrop(from:self)
    removeFromSuperview()
  }
  func show(_ next: ReadySetupScreen, backwards: Bool = false) {
    guard next != screen else { return }
    let changing = next.step != screen.step && !(next.progress != nil && screen.progress != nil)
    let picture = foreground.contents
    if changing {
      endSlide()
      previous = reduced ? nil : screen
      transition = CACurrentMediaTime()
      direction = backwards ? -1 : 1
      if !reduced { rotateSurface(screen) }
      hover = nil
      focus = nil
      down = nil
    }
    screen = next
    updatePreview()
    dirty = true
    // Status notifications can arrive in bursts during a slide. Keep the
    // incoming page in the compositor and coalesce updates on the main queue.
    if changing || previous == nil { paint() }
    if changing {
      if let previous { startSlide(from:previous,picture:picture) }
      if usesMonitor { geometryChanged?() }
    }
  }
  override func layout() { super.layout(); layoutBackdrop() }
  override func viewDidChangeBackingProperties() {
    super.viewDidChangeBackingProperties()
    layoutBackdrop()
  }

  // The host canvas already expresses its bounds in Ready points. The
  // monitor's Qt viewport is in the same units, with its own pixel scale.
  static func contentRect(in rect: CGRect, scale: CGFloat = 1) -> CGRect {
    let w = min(extent.width,rect.width), h = min(extent.height,rect.height)
    return CGRect(x:((rect.midX-w/2)*scale).rounded()/scale,y:((rect.midY-h/2)*scale).rounded()/scale,
                  width:w,height:h)
  }

  private func layoutBackdrop() {
    let local = pixelScale ?? interfaceMagnification
    let frame = Self.contentRect(in:bounds,scale:local)
    let available = usesMonitor ? (monitorViewport ?? Self.extent) : bounds.size
    let size = Self.contentRect(in:CGRect(origin:.zero,size:available)).size
    guard size.width > 0, size.height > 0 else { return }
    // Same physical limits as ReadyWebFrame. No page-wide enlargement.
    let scale = min(monitorScale ?? local,CGFloat(ReadyWebMaxWidth)/size.width,CGFloat(ReadyWebMaxHeight)/size.height)
    CATransaction.begin()
    CATransaction.setDisableActions(true)
    shade.frame = bounds
    shaderHost.frame = bounds
    let moved = foreground.bounds.size != frame.size || foreground.position != CGPoint(x:frame.midX,y:frame.midY)
    if moved {
      endSlide()
      foreground.frame = frame
    }
    foreground.contentsScale = local
    if running && !leaving {
      backdrop.update(in:shaderHost,bounds:bounds,scale:local,visible:!usesMonitor && window != nil,followsDisplay:true)
    }
    CATransaction.commit()
    let w = Int((size.width*scale).rounded()), h = Int((size.height*scale).rounded())
    guard raster?.width != w || raster?.height != h || density != scale || page != size else {
      if moved && !usesMonitor { updateAccessibility(); dirty = true }
      return
    }
    guard let buffer = CanvasRaster(width:w,height:h) else { return }
    endSlide()
    let next = Self.newName()
    let newWriter = ReadyWebFrameCreate(next,UInt32(w),UInt32(h))
    if usesMonitor && newWriter == nil { return }
    if let writer { ReadyWebFrameClose(writer) }
    writer = newWriter
    name = next
    raster = buffer
    page = size
    density = scale
    underline.reset()
    dirty = true
    if running { paint(); updateAccessibility() }
    if usesMonitor { geometryChanged?() }
  }

  override var acceptsFirstResponder: Bool { true }
  override func updateTrackingAreas() {
    super.updateTrackingAreas()
    if let pointerTracking { removeTrackingArea(pointerTracking) }
    let area = NSTrackingArea(rect: bounds, options: [.inVisibleRect,.activeInKeyWindow,.mouseEnteredAndExited,.mouseMoved],
                              owner: self, userInfo: nil)
    addTrackingArea(area)
    pointerTracking = area
  }
  private func target(at point: CGPoint) -> Action? {
    guard previous == nil, !leaving else { return nil }
    return targets.first { $0.enabled && $0.rect.contains(point) }?.action
  }
  private func point(_ event: NSEvent) -> CGPoint {
    let p = convert(event.locationInWindow, from: nil), r = foreground.frame
    return CGPoint(x:p.x-r.minX,y:p.y-r.minY)
  }
  // AppKit, the controller and the external display share one selection.
  // Switching input devices over the same item must not replay its sound.
  private func select(_ value: Action?, pointer: Bool, audible: Bool = true) {
    let old = focus ?? hover
    guard old != value || pointer != (focus == nil) else { return }
    hover = pointer ? value : nil
    focus = pointer ? nil : value
    if audible, let value, old != value, previous == nil, !leaving,
       targets.contains(where: { $0.action == value && $0.enabled }) {
      playCue(.movement)
    }
    updatePreview()
    dirty = true
  }
  private func pointAt(_ p: CGPoint, audible: Bool = true) {
    destination = CGPoint(x:min(1,max(-1,2*p.x/page.width-1)),y:min(1,max(-1,2*p.y/page.height-1)))
    select(target(at:p),pointer:true,audible:audible)
  }
  override func mouseMoved(with event: NSEvent) { pointAt(point(event)) }
  override func mouseExited(with event: NSEvent) { destination = .zero; select(nil,pointer:true) }
  override func mouseDragged(with event: NSEvent) { mouseMoved(with: event) }
  override func mouseDown(with event: NSEvent) { down = target(at: point(event)); dirty = true }
  override func mouseUp(with event: NSEvent) {
    let selected = down
    down = nil; dirty = true
    if let selected, target(at: point(event)) == selected { performAction(selected) }
  }
  override func keyDown(with event: NSEvent) {
    switch event.keyCode {
    case 48: move(event.modifierFlags.contains(.shift) ? -1 : 1)
    case 123,126: move(-1)
    case 124,125: move(1)
    case 36,76,49: if !event.isARepeat { performAction(focus ?? .next) }
    case 53: if !event.isARepeat { performAction(.back) }
    default: super.keyDown(with:event)
    }
  }
  func move(_ step: Int) {
    let items = targets.filter(\.enabled).map(\.action)
    guard !items.isEmpty else { return }
    let i = (focus ?? hover).flatMap { items.firstIndex(of:$0) } ?? (step > 0 ? -1 : 0)
    select(items[(i + step + items.count) % items.count],pointer:false)
  }
  func performAction(_ requested: Action? = nil) {
    let action = requested ?? focus ?? .next
    guard !leaving, previous == nil, targets.contains(where: { $0.action == action && $0.enabled }) else { return }
    playCue(action == .back ? .back : .movement)
    if let account { account.inlineAction(action) } else { accept?(action) }
  }
  func input(_ value: String) {
    let fields = value.split(separator: ",")
    switch value {
    case "back": performAction(.back)
    case "activate": performAction()
    case "prev": move(-1)
    case "next": move(1)
    default:
      guard fields.count == 3, let x = Double(fields[1]), let y = Double(fields[2]), x.isFinite, y.isFinite else { return }
      let p = CGPoint(x:x*page.width,y:y*page.height)
      let click = fields[0] == "click"
      pointAt(p,audible:!click)
      if click, let hit = target(at:p) { performAction(hit) }
    }
  }

  private static func newName() -> String {
    "/rw-" + UUID().uuidString.replacingOccurrences(of:"-",with:"").prefix(24).lowercased()
  }

  // Drive only the live shaders from the display. The compositor slides
  // two immutable page textures while text, icons and controls stay cached.
  @objc fileprivate func displayFrame(_ link: CADisplayLink) {
    // The view display link already stops when hidden. The window occlusion
    // flag can be false while macOS still composites a shared window.
    guard !usesMonitor, !leaving, window?.isVisible == true, !isHiddenOrHasHiddenAncestor else { return }
    backdrop.displayFrame()
    let now = link.targetTimestamp
    let dt = min(0.1,max(0,now-lastFrame))
    lastFrame = now
    let step = 1-exp(-8*dt)
    tilt.x += (destination.x-tilt.x)*step
    tilt.y += (destination.y-tilt.y)*step
    if dirty { paint() }
    if !reduced && !gold.isHidden { drawGold(at:now) }
  }

  private func schedulePaint() {
    guard running, !scheduled else { return }
    scheduled = true
    DispatchQueue.main.async { [weak self] in
      guard let self else { return }
      self.scheduled = false
      if self.running && self.dirty { self.paint() }
    }
  }

  private var live: Bool { !usesMonitor && window != nil }
  private func mark(_ state: ReadySetupScreen) -> SetupMark? {
    guard state.wordmark else { return nil }
    let choosing = state.step == .colors
    let width = choosing ? min(page.width,compact ? 605 : 744) : page.width
    let center = page.height/2 - (choosing ? (compact ? 68 : 79) : 49)
    return SetupMark(width:width, center:center, color:preview.rawValue)
  }

  private func drawGold(at now:Double) {
    guard live, let wordmark, let mark = mark(screen) ?? previous.flatMap(mark) else { return }
    let age = max(0,now-started)
    let reveal = reduced ? 1 : 1 - pow(max(0,1-age/1.6),3)
    wordmark.present(on:gold,width:mark.width,density:max(2,density),time:reduced ? 0 : age+1.28*reveal,
                     reveal:reveal,tilt:reduced ? .zero : tilt,tint:backdrop.logoTint(at:now))
  }

  private func layoutGold() {
    guard live, let mark = mark(screen) ?? previous.flatMap(mark), let wordmark else {
      gold.isHidden = true
      return
    }
    let width = mark.width*ReadyMetallicType.scale
    let height = width/wordmark.aspect
    let frame = CGRect(x:foreground.frame.midX-width/2,y:foreground.frame.minY+mark.center-height/2,width:width,height:height)
    let size = CGSize(width:(width*max(2,density)).rounded(),height:(height*max(2,density)).rounded())
    let changed = gold.isHidden || gold.drawableSize != size
    gold.frame = frame
    gold.contentsScale = density
    if changed { gold.drawableSize = size }
    gold.isHidden = false
    if changed || reduced { drawGold(at:CACurrentMediaTime()) }
  }

  private var frameRate: CAFrameRateRange {
    guard let hz = window?.screen?.maximumFramesPerSecond, hz > 0 else { return .default }
    let rate = Float(hz)
    return CAFrameRateRange(minimum:rate,maximum:rate,preferred:rate)
  }

  private func animate(_ layer: CALayer, _ key: String, from: CGFloat, to: CGFloat,
                       duration: Double = ReadySetupView.slideDuration, delay: Double = 0) {
    guard from != to else { return }
    let movement = CABasicAnimation(keyPath:key)
    movement.fromValue = from
    movement.toValue = to
    movement.duration = duration
    movement.preferredFrameRateRange = frameRate
    movement.timingFunction = key == "position.x"
      ? CAMediaTimingFunction(controlPoints:0.29,0.17,0.30,1)
      : CAMediaTimingFunction(controlPoints:0.22,0.65,0.23,1)
    if delay > 0 {
      movement.beginTime = layer.convertTime(CACurrentMediaTime(),from:nil)+delay
      movement.fillMode = .backwards
    }
    layer.add(movement,forKey:key)
  }

  private func slide(_ layer: CALayer, entering: Bool) {
    let sign: CGFloat = entering ? 1 : -1
    let offset = direction*sign*min(page.width*0.25,248)
    let center = layer.position.x
    animate(layer,"position.x",from:center+(entering ? offset : 0),to:center+(entering ? 0 : offset))
    layer.opacity = entering ? 1 : 0
    animate(layer,"opacity",from:entering ? 0 : 1,to:entering ? 1 : 0,duration:entering ? 0.31 : 0.23)
  }

  private func pageMask(_ state: ReadySetupScreen) -> CALayer? {
    guard state.progress == nil else { return nil }
    let mask = CALayer()
    mask.backgroundColor = NSColor.black.cgColor
    mask.frame = CGRect(x:0,y:0,width:page.width,height:buttonY(state)-3)
    return mask
  }

  /// Keep navigation centred, independent of the page's horizontal movement.
  private func footer(_ state: ReadySetupScreen, picture: Any?, offset: CGFloat,
                      entering: Bool, blur: Bool) {
    guard state.progress == nil, let picture else { return }
    let top = buttonY(state)-3
    let footer = CALayer()
    footer.zPosition = 5
    footer.frame = CGRect(x:foreground.frame.minX,y:foreground.frame.minY+top,
                          width:page.width,height:page.height-top)
    footer.contents = picture
    footer.contentsScale = density
    footer.contentsRect = CGRect(x:0,y:top/page.height,width:1,height:1-top/page.height)
    layer?.addSublayer(footer)
    footers.append(footer)
    let mid = footer.position.y
    animate(footer,"position.y",from:mid+(entering ? offset : 0),to:mid+(entering ? 0 : offset))
    footer.opacity = entering ? 1 : 0
    animate(footer,"opacity",from:entering ? 0 : 1,to:entering ? 1 : 0,
            duration:blur ? 0.16 : 0.24,delay:blur && entering ? 0.12 : 0)
    if blur, let filter = CIFilter(name:"CIGaussianBlur") {
      filter.name = "soften"
      filter.setValue(entering ? 0 : 6,forKey:kCIInputRadiusKey)
      footer.filters = [filter]
      animate(footer,"filters.soften.inputRadius",from:entering ? 6 : 0,to:entering ? 0 : 6,
              duration:0.18,delay:entering ? 0.10 : 0)
    }
  }

  private func startSlide(from old: ReadySetupScreen, picture: Any?) {
    CATransaction.begin()
    CATransaction.setDisableActions(true)
    if !usesMonitor {
      tick?.preferredFrameRateRange = frameRate
      outgoing.frame = foreground.frame
      outgoing.contentsScale = density
      outgoing.contents = picture
      outgoing.mask = pageMask(old)
      foreground.mask = pageMask(screen)
      slide(outgoing,entering:false)
      slide(foreground,entering:true)
      if !gold.isHidden {
        if let source = mark(old), let dest = mark(screen) {
          animate(gold,"position.y",from:foreground.frame.minY+source.center,to:gold.position.y)
          animate(gold,"transform.scale",from:source.width/dest.width,to:1)
        } else { slide(gold,entering:screen.wordmark) }
      }
      let shift = buttonY(old)-buttonY(screen)
      footer(old,picture:picture,offset:-shift,entering:false,blur:old.exit != screen.exit)
      footer(screen,picture:foreground.contents,offset:shift,entering:true,blur:old.exit != screen.exit)
    }
    CATransaction.commit()
    let generation = transition
    DispatchQueue.main.asyncAfter(deadline:.now()+Self.slideDuration) { [weak self] in
      guard let self, self.transition == generation, self.previous != nil else { return }
      self.endSlide()
    }
  }

  private func endSlide() {
    guard previous != nil else { return }
    previous = nil
    CATransaction.begin()
    CATransaction.setDisableActions(true)
    outgoing.removeAllAnimations()
    outgoing.contents = nil
    outgoing.mask = nil
    foreground.removeAllAnimations()
    foreground.mask = nil
    gold.removeAllAnimations()
    gold.opacity = 1
    gold.isHidden = !screen.wordmark || !live
    footers.forEach { $0.removeFromSuperlayer() }
    footers.removeAll()
    CATransaction.commit()
    if let priorWriter { ReadyWebFrameClose(priorWriter); self.priorWriter = nil }
    prior = nil
    if usesMonitor { geometryChanged?() }
    if account != nil || focus != nil { dirty = true }
  }

  private func rotateSurface(_ old: ReadySetupScreen) {
    guard usesMonitor, let raster, let writer else { return }
    let next = Self.newName()
    guard let fresh = ReadyWebFrameCreate(next,UInt32(raster.width),UInt32(raster.height)) else { return }
    prior = SetupPrior(surface:name,width:raster.width,height:raster.height,mark:mark(old),direction:direction,
                       footer:old.progress == nil ? buttonY(old)-3 : nil)
    priorWriter = writer
    self.writer = fresh
    name = next
  }

  private func paint() {
    guard dirty, let raster else { return }
    let age = CACurrentMediaTime()-started
    let oldTargets = targets
    let previousProgress = progressRect
    progressRect = nil
    targets.removeAll(keepingCapacity:true)
    dirty = false
    raster.draw(logicalSize:page,scale:density) { c in
      c.clear(CGRect(origin:.zero,size:page))
      drawBody(screen,time:age,context:c)
      if screen.progress == nil { drawButtons(y:buttonY(screen),context:c) }
    }
    if oldTargets.map(\.title) != targets.map(\.title) || oldTargets.map(\.enabled) != targets.map(\.enabled) || (account != nil && previous == nil) {
      updateAccessibility()
    }
    if let focus, !targets.contains(where: { $0.enabled && $0.action == focus }) { self.focus = nil }
    let selected = focus ?? hover
    let line = previous == nil ? targets.first { $0.enabled && $0.action == selected }?.indicator : nil
    let changed = line != indicator
    indicator = line
    qrProgress.present(in:foreground,rect:usesMonitor ? nil : progressRect,animate:!reduced)
    if usesMonitor, let writer {
      if changed || previousProgress != progressRect { geometryChanged?() }
      if ReadyWebFramePublish(writer, raster.data, raster.bytesPerRow, raster.bytesPerRow*raster.height) > 0 {
        notify?(String(name))
      }
    } else {
      if changed || (line != nil && underline.layer.superlayer == nil) {
        underline.present(line,in:foreground,animate:!reduced,returning:selected == nil)
      }
      CATransaction.begin(); CATransaction.setDisableActions(true)
      foreground.contents = raster.context.makeImage()
      layoutGold()
      CATransaction.commit()
    }
  }

  private func updateAccessibility() {
    let children = targets.compactMap { hit -> NSAccessibilityElement? in
      if case .field = hit.action { return nil } // Native editors have their own accessibility elements.
      let r = foreground.frame, k = r.width / page.width
      let rect = CGRect(x:r.minX + hit.rect.minX*k, y:r.minY + hit.rect.minY*k, width:hit.rect.width*k, height:hit.rect.height*k)
      let item = SetupAccessibleButton()
      item.setAccessibilityRole(.button)
      item.setAccessibilityLabel(hit.title)
      item.setAccessibilityEnabled(hit.enabled)
      if case .color(let theme) = hit.action { item.setAccessibilitySelected(theme == selection) }
      item.setAccessibilityParent(self)
      item.setAccessibilityFrameInParentSpace(CGRect(x:rect.minX,y:bounds.height-rect.maxY,width:rect.width,height:rect.height))
      item.press = { [weak self] in self?.performAction(hit.action) }
      return item
    }
    let editors = subviews.filter { !$0.isHidden }
    setAccessibilityChildren(editors.map { $0 as Any } + children.map { $0 as Any })
  }

  private func buttonY(_ page: ReadySetupScreen) -> CGFloat {
    if page.wordmark && page.step != .colors { return self.page.height/2 + (compact ? 112 : 140) }
    // Keep navigation stationary across the setup pages.
    return self.page.height - (compact ? 60 : 64)
  }
  private var compact: Bool { page.height < 550 || page.width < 900 }
  private func drawBody(_ page: ReadySetupScreen, time: Double, context c: CGContext) {
    c.saveGState()
    defer { c.restoreGState() }
    let w = self.page.width, h = self.page.height
    if page.step == .accounts { drawStores(page); return }
    if page.step == .signIn {
      if let account { drawLogin(account,context:c) }
      return
    }
    if page.wordmark {
      let choosing = page.step == .colors
      if !usesMonitor, let mark = mark(page) {
        let center = CGPoint(x:w/2,y:mark.center)
        if !live, let image = wordmark?.image(width:mark.width,density:max(2,density),time:time,reveal:1,tilt:.zero,color:preview) {
          let size = CGSize(width:CGFloat(image.width)/max(2,density),height:CGFloat(image.height)/max(2,density))
          c.interpolationQuality = .high
          CanvasGeometry.drawUpright(image,in:CGRect(x:center.x-size.width/2,y:center.y-size.height/2,width:size.width,height:size.height),context:c)
        } else if wordmark == nil {
          ReadyMetallicType.drawFallback(center:center,width:mark.width,color:preview)
        }
      }
      if choosing { drawColors(page.title) }
      if let shownProgress = page.progress {
        let track = CGRect(x:w/2-153,y:h/2+95,width:306,height:4)
        rounded(track,radius:2,color:NSColor(white:1,alpha:0.22))
        rounded(CGRect(x:track.minX,y:track.minY,width:max(4,track.width*shownProgress),height:4),radius:2,color:.white)
        text(page.note,rect:CGRect(x:20,y:h/2+121,width:w-40,height:42),size:17,weight:.medium,color:ReadyControlStyle.note)
      }
      return
    }
    let grid = page.step == .permissions
    let titleY, noteGap: CGFloat
    switch page.step {
    case .helper, .driver:
      titleY = h/2 - (compact ? 209 : 234)
      noteGap = compact ? 52 : 58
    case .permissions:
      titleY = compact ? 7 : 16
      noteGap = compact ? 64 : 86
    default:
      titleY = h/2 - (compact ? 220 : 254)
      noteGap = compact ? 74 : 98
    }
    heading(page.title,rect:CGRect(x:24,y:titleY,width:w-48,height:63),size:compact ? 37 : 44)
    text(page.note,rect:CGRect(x:30,y:titleY+noteGap,width:w-60,height:58),
         size:compact ? 16 : 18,weight:.regular,color:ReadyControlStyle.note)
    let columns = grid ? max(1,(page.rows.count + 2)/3) : 1
    let width: CGFloat = grid ? min(330,(w-24)/CGFloat(columns)) : 540
    for (i,row) in page.rows.enumerated() {
      let col = grid ? i/3 : 0, slot = grid ? i%3 : i
      let x = w/2 - width*CGFloat(columns)/2 + CGFloat(col)*width
      let gridTop: CGFloat = compact ? 144 : 177
      let stride = (buttonY(page) - gridTop - (compact ? 18 : 32))/3
      let rowGap: CGFloat = compact ? 98 : 112
      let y = grid ? gridTop + CGFloat(slot)*stride :
        h/2 + (page.rows.count > 1 ? -54 : -12) + CGFloat(slot)*rowGap
      let inset: CGFloat = grid && !compact ? 20 : 6
      let box = CGRect(x:x+inset,y:y,width:width-inset*2,height:grid ? stride-4 : 80)
      let iconSize: CGFloat = grid ? 20 : 25
      let icon = NSImage(systemSymbolName:row.symbol,accessibilityDescription:nil)?
        .withSymbolConfiguration(.init(pointSize:iconSize,weight:.medium).applying(.init(paletteColors:[.white])))
      if let icon {
        let side: CGFloat = grid && compact ? 21 : 26
        let rect = CGRect(x:box.minX+6,y:box.midY-side/2,width:side,height:side)
        icon.draw(in:CanvasGeometry.aspectFit(icon.size,in:rect),from:.zero,operation:.sourceOver,
                  fraction:row.enabled || row.done ? 1 : 0.65,respectFlipped:true,hints:nil)
      }
      let start = box.minX + (grid && compact ? 39 : 51)
      let room = box.maxX-start-(grid && compact ? 27 : 36)
      let lineY: CGFloat
      let statusFont = NSFont.systemFont(ofSize:grid ? 12.5 : 15)
      if grid || page.step == .helper || page.step == .driver {
        // Keep the status close to the last line even when a translated name wraps.
        let style = NSMutableParagraphStyle()
        style.paragraphSpacing = 3
        let label = NSMutableAttributedString(string:row.title+"\n",attributes:[
          .font:NSFont.systemFont(ofSize:grid ? (compact ? 13 : 14.5) : 20,weight:.semibold),
          .foregroundColor:NSColor.white,.paragraphStyle:style])
        label.append(NSAttributedString(string:row.value,attributes:[
          .font:statusFont,.foregroundColor:ReadyControlStyle.note]))
        let options: NSString.DrawingOptions = [.usesLineFragmentOrigin,.truncatesLastVisibleLine]
        let limit = CGSize(width:room,height:box.height-12)
        let height = min(limit.height,ceil(label.boundingRect(with:limit,options:options).height))
        let top = ((box.midY-height/2)*density).rounded()/density
        label.draw(with:CGRect(x:start,y:top,width:room,height:height),options:options)
        lineY = top + height + 3
      } else {
        text(row.title,rect:CGRect(x:start,y:box.midY-35,width:room,height:40),size:20,
             weight:.semibold,alignment:.left)
        text(row.value,rect:CGRect(x:start,y:box.midY+9,width:room,height:30),size:15,
             weight:.regular,color:ReadyControlStyle.note,alignment:.left)
        lineY = box.midY + 37
      }
      if row.done || row.enabled {
        let symbol = row.done ? "checkmark.circle" : "chevron.right"
        if let image = NSImage(systemSymbolName:symbol,accessibilityDescription:nil)?
          .withSymbolConfiguration(.init(pointSize:17,weight:.medium).applying(.init(paletteColors:[row.done ? NSColor.systemGreen : .white]))) {
          let side: CGFloat = grid && compact ? 15 : 20
          image.draw(in:CanvasGeometry.aspectFit(image.size,in:CGRect(x:box.maxX-side-3,y:box.midY-side/2,width:side,height:side)),from:.zero,
                     operation:.sourceOver,fraction:1,respectFlipped:true,hints:nil)
        }
      }
      let length = (row.value as NSString).size(withAttributes:[.font:statusFont]).width
      let line = CGRect(x:start,y:lineY,width:min(room,ceil(length)),height:2.5)
      targets.append(.init(rect:box,action:row.action,title:row.title + ", " + row.value,enabled:row.enabled,indicator:line))
    }
  }

  // MARK: Account selection and sign-in

  weak var account: StoreAccountPopup?
  var browserRect: CGRect {
    CGRect(x:26,y:76,width:page.width-52,height:page.height-156)
  }
  func resetLoginFocus() {
    hover = nil
    focus = nil
    down = nil
    loginChanged()
  }
  func loginChanged() {
    guard screen.step == .signIn else { return }
    dirty = true
    needsLayout = true
  }
  func focusLoginButton(_ action: Action) {
    _ = window?.makeFirstResponder(self)
    select(action,pointer:false)
  }

  private func logo(_ store: Store, in rect: CGRect, opacity: CGFloat = 1) {
    guard let image = PlatformLogos.icon(for:store) else { return }
    image.draw(in:CanvasGeometry.aspectFit(image.size,in:rect),from:.zero,operation:.sourceOver,
               fraction:opacity,respectFlipped:true,hints:nil)
  }

  private func drawStores(_ screen: ReadySetupScreen) {
    let cx = page.width/2, cy = page.height/2
    let count = CGFloat(screen.rows.count)
    let gap = min(436, (page.width-64)/max(2,count))
    let side: CGFloat = compact ? 80 : 102
    heading(screen.title,rect:CGRect(x:18,y:compact ? 12 : 20,width:page.width-36,height:55),
            size:compact ? 35 : 42)
    text(screen.note,rect:CGRect(x:30,y:compact ? 86 : 113,width:page.width-60,height:50),
         size:compact ? 15 : 17,weight:.regular,color:ReadyControlStyle.note)
    for (i,row) in screen.rows.enumerated() {
      guard case let .account(store) = row.action else { continue }
      let x = cx + (CGFloat(i)-(count-1)/2)*gap
      let y = cy - 48
      let mark = CGRect(x:x-side/2,y:y,width:side,height:side)
      let nameY = mark.maxY + (compact ? 30 : 36)
      let detailY = nameY + (compact ? 50 : 56)
      let hasDetail = row.done && !row.value.isEmpty
      let bottom = hasDetail ? detailY + 24 : nameY + 32
      let hit = CGRect(x:x-gap/2+20,y:y-12,width:gap-40,height:bottom+28-y)
      logo(store,in:mark,opacity:row.enabled && down == row.action ? 0.62 : 1)
      text(row.title,rect:CGRect(x:hit.minX,y:nameY,width:hit.width,height:32),
           size:23,weight:.semibold,lineBreak:.byTruncatingMiddle)
      if hasDetail {
        text("✓  " + row.value,rect:CGRect(x:hit.minX,y:detailY,width:hit.width,height:24),size:16,
             weight:.medium,lineBreak:.byTruncatingMiddle)
      }
      let length = min(hit.width,ceil((row.title as NSString).size(withAttributes:[.font:NSFont.systemFont(ofSize:23,weight:.semibold)]).width))
      targets.append(.init(rect:hit,action:row.action,title:hasDetail ? row.title + ", " + row.value : row.title,
                           enabled:row.enabled,indicator:CGRect(x:x-length/2,y:nameY+38,width:length,height:2.5)))
    }
  }

  private func loginLink(_ title: String, action: Action, rect: CGRect, active: Bool = true) {
    let selected = (focus ?? hover) == action
    text(title,rect:rect,size:16,weight:selected ? .semibold : .medium,color:selected ? .white : ReadyControlStyle.note)
    guard active else { return }
    let width = min(rect.width,ceil((title as NSString).size(withAttributes:[.font:NSFont.systemFont(ofSize:16,weight:.semibold)]).width))
    targets.append(.init(rect:rect,action:action,title:title,enabled:true,
                         indicator:CGRect(x:rect.midX-width/2,y:rect.midY+14,width:width,height:2.5)))
  }

  private func drawLogin(_ form: StoreAccountPopup, context: CGContext) {
    let w = page.width, h = page.height, cx = w/2, cy = h/2
    let fields = form.fields
    let inBrowser = form.loginBrowser != nil
    let header: CGFloat = inBrowser ? 36 : (compact ? 43 : 49)
    let side: CGFloat = inBrowser ? 32 : 48
    let title = inBrowser ? form.loginHostName : form.store.title
    let fontSize: CGFloat = inBrowser ? 17 : 32
    let titleWidth = min(w-140,ceil((title as NSString).size(withAttributes:[.font:NSFont.systemFont(ofSize:fontSize,weight:.bold)]).width)+4)
    let x = cx - (side+23+titleWidth)/2
    logo(form.store,in:CGRect(x:x,y:header-side/2,width:side,height:side))
    heading(title,rect:CGRect(x:x+side+23,y:header-26,width:titleWidth,height:52),size:fontSize)
    if form.signedIn {
      text(form.loginName,rect:CGRect(x:40,y:cy-125,width:w-80,height:42),size:23,weight:.semibold)
      var links: [(String,Action)] = [(loc("Sincronizza libreria"),.sync),(loc("Riconnetti"),.reconnect),
                                      (loc("Modalità offline"),.offline),(loc("Esci dall’account"),.signOut)]
      if form.store == .xbox { links.removeFirst() }
      for (i,pair) in links.enumerated() {
        loginLink(pair.0,action:pair.1,rect:CGRect(x:cx-220,y:cy-72+CGFloat(i)*44,width:440,height:40))
      }
      text(form.loginMessage,rect:CGRect(x:30,y:cy+106,width:w-60,height:44),size:15,weight:.regular)
      return
    }
    if form.usesSignInPage {
      if let browser = form.loginBrowser {
        let rect = browserRect.offsetBy(dx:foreground.frame.minX,dy:foreground.frame.minY)
        if browser.frame != rect {
          browser.frame = rect
          form.updateLoginRoute()
          geometryChanged?()
        }
        browser.alphaValue = previous == nil ? 1 : 0
      } else {
        text(form.loginMessage,rect:CGRect(x:60,y:cy-68,width:w-120,height:136),
             size:20,weight:.medium,color:ReadyControlStyle.note)
        if form.removesStoredSession {
          loginLink(loc("Esci dall’account"),action:.signOut,rect:CGRect(x:cx-220,y:cy+80,width:440,height:40))
        }
      }
      return
    }

    if let prompt = form.guardPrompt {
      drawGuard(form,prompt)
      return
    }
    if previous == nil { fields.show(in:self,guardOnly:false) }
    let formWidth: CGFloat = compact ? 284 : 332
    let left = cx - (compact ? 343 : 421)
    let right = cx + (compact ? 196 : 253)
    let top = cy - (compact ? 112 : 130)
    let qrWidth: CGFloat = compact ? 168 : 202
    let inputs: [(ReadySetupScreen.LoginField,String)] = [(.username,loc("Nome account")),(.password,loc("Password"))]
    context.saveGState()
    if form.qrScanned { context.setAlpha(0.45) }
    for (i,pair) in inputs.enumerated() {
      let editor = fields.editor(pair.0)
      let rect = CGRect(x:left,y:top+4+CGFloat(i)*(compact ? 104 : 126),width:formWidth,height:compact ? 74 : 80)
      let selected = fields.active == pair.0 || (focus ?? hover) == .field(pair.0)
      let input = CGRect(x:left,y:rect.minY+33,width:formWidth,height:31)
      let line = CGRect(x:left,y:rect.maxY-3,width:formWidth,height:1)
      text(pair.1,rect:CGRect(x:left,y:rect.minY,width:formWidth,height:22),size:15,weight:.medium,
           color:selected ? .white : ReadyControlStyle.note,alignment:.left)
      rounded(line,radius:0.5,color:NSColor(white:1,alpha:selected ? 1 : 0.38))
      let placement = input.offsetBy(dx:foreground.frame.minX,dy:foreground.frame.minY)
      if editor.frame != placement { editor.frame = placement }
      if editor.isEnabled == form.submitting { editor.isEnabled = !form.submitting }
      targets.append(.init(rect:rect,action:.field(pair.0),title:pair.1,enabled:!form.submitting,indicator:line))
      if usesMonitor {
        let shown = pair.0 == .username ? editor.stringValue : String(repeating:"•",count:min(24,editor.stringValue.count))
        text(shown + (fields.active == pair.0 ? "│" : ""),rect:input,size:20,weight:.medium,alignment:.left)
      }
    }
    context.restoreGState()
    text(form.loginMessage,rect:CGRect(x:left,y:top+(compact ? 205 : 241),width:formWidth,height:60),
         size:15,weight:.regular,color:ReadyControlStyle.note,alignment:.left)

    let qrRect = CGRect(x:right-qrWidth/2,y:top,width:qrWidth,height:qrWidth)
    if form.qrScanned {
      let box = qrRect.insetBy(dx:-6,dy:-6)
      context.saveGState()
      NSBezierPath(roundedRect:box,xRadius:12,yRadius:12).addClip()
      if let image = form.loginQR {
        CanvasGeometry.drawUpright(image,in:box,context:context)
      } else {
        rounded(box,radius:12,color:NSColor(white:0.23,alpha:1))
      }
      context.restoreGState()
      if previous == nil { progressRect = box }
      text(loc("In attesa di conferma…"),rect:CGRect(x:right-153,y:qrRect.maxY+(compact ? 29 : 41),
           width:306,height:58),size:14,weight:.regular,color:ReadyControlStyle.note)
    } else if let image = form.loginQR {
      context.saveGState()
      context.interpolationQuality = .none
      let pixels = floor(qrWidth*density / CGFloat(image.width/8))
      let actual = min(qrWidth,CGFloat(image.width/8)*max(1,pixels)/density)
      rounded(qrRect.insetBy(dx:-6,dy:-6),radius:12,color:.white)
      let box = CGRect(x:round((right-actual/2)*density)/density,y:round((qrRect.midY-actual/2)*density)/density,
                       width:actual,height:actual)
      CanvasGeometry.drawUpright(image,in:box,context:context)
      context.restoreGState()
      text(loc("Inquadra il codice QR con l’app Steam sul tuo smartphone per accedere."),
           rect:CGRect(x:right-153,y:qrRect.maxY+(compact ? 29 : 41),width:306,height:58),size:14,
           weight:.regular,color:ReadyControlStyle.note)
    } else {
      loginLink(loc("Accedi con QR"),action:.newQR,
                rect:CGRect(x:right-125,y:qrRect.midY-22,width:250,height:44),active:!form.submitting)
    }
  }

  private func drawGuard(_ form: StoreAccountPopup, _ prompt: ReadyGuardPrompt) {
    let cx = page.width/2, cy = page.height/2
    let width = min(page.width-72,660)
    func band(_ offset: CGFloat, _ height: CGFloat) -> CGRect {
      CGRect(x:cx-width/2,y:cy+offset,width:width,height:height)
    }
    if form.choosingGuard {
      heading(loc("Altri metodi"),rect:band(-124,48),size:compact ? 26 : 31)
      let methods = prompt.alternatives
      for (i,method) in methods.enumerated() {
        loginLink(method.title,action:.guardMethod(method),rect:band(-56+CGFloat(i)*52,42),active:!form.submitting)
      }
      loginLink(loc("Usa il codice QR"),action:.newQR,rect:band(-56+CGFloat(methods.count)*52,42),active:!form.submitting)
      if form.submitting { text(form.loginMessage,rect:band(104,36),size:15,weight:.regular) }
      return
    }
    let code = prompt.method.needsCode
    let start: CGFloat = code ? (compact ? -132 : -146) : -82
    heading(prompt.method.title,rect:band(start,48),size:compact ? 26 : 31)
    text(prompt.method.instructions,rect:band(start+55,52),size:18,weight:.regular,color:ReadyControlStyle.note)
    if code {
      let fields = form.fields
      if previous == nil { fields.show(in:self,guardOnly:true) }
      let input = CGRect(x:cx-140,y:cy-9,width:280,height:34)
      let line = CGRect(x:input.minX,y:input.maxY+6,width:input.width,height:1)
      let rect = input.insetBy(dx:0,dy:-10)
      let editor = fields.code
      let placement = input.offsetBy(dx:foreground.frame.minX,dy:foreground.frame.minY)
      if editor.frame != placement { editor.frame = placement }
      if editor.isEnabled == form.submitting { editor.isEnabled = !form.submitting }
      rounded(line,radius:0.5,color:NSColor(white:1,alpha:fields.active == .guardCode ? 1 : 0.6))
      targets.append(.init(rect:rect,action:.field(.guardCode),title:prompt.method.title,enabled:!form.submitting,indicator:line))
      if usesMonitor {
        let masked = String(repeating:"•",count:min(24,editor.stringValue.count))
        text(masked + (fields.active == .guardCode ? "│" : ""),rect:input,size:20,weight:.medium)
      }
    }
    if !form.loginMessage.isEmpty {
      text(form.loginMessage,rect:band(code ? 43 : 30,38),size:15,weight:.medium,color:ReadyControlStyle.note)
    }
    let hasChoice = !prompt.alternatives.isEmpty
    loginLink(hasChoice ? loc("Scegli un altro metodo") : loc("Usa il codice QR"),
              action:hasChoice ? .guardOptions : .newQR,rect:band(code ? 89 : 75,42),active:!form.submitting)
  }

  private func drawColors(_ title: String) {
    let center = page.width/2, middle = page.height/2
    let row = middle + (compact ? 66 : 93)
    let colors = ReadyTheme.allCases
    let pitch = min(84,(page.width-80)/CGFloat(colors.count))
    heading(title,rect:CGRect(x:0,y:compact ? 14 : 21,width:page.width,height:45),
         size:compact ? 24 : 28,weight:.semibold)
    for (i,color) in colors.enumerated() {
      let x = center + (CGFloat(i) - CGFloat(colors.count-1)/2)*pitch
      let circle = CGRect(x:x-17,y:row-17,width:34,height:34)
      color.swatch.setFill()
      NSBezierPath(ovalIn:circle).fill()
      if color == selection {
        let ring = NSBezierPath(ovalIn:circle.insetBy(dx:-4,dy:-4))
        ring.lineWidth = 2
        NSColor.white.setStroke()
        ring.stroke()
      }
      let box = CGRect(x:x-pitch/2,y:row-27,width:pitch,height:54)
      targets.append(.init(rect:box,action:.color(color),title:color.title,enabled:true,
                           indicator:CGRect(x:x-13,y:row+27,width:26,height:2.5)))
    }
    text(preview.title,rect:CGRect(x:0,y:row+46,width:page.width,height:29),size:17,weight:.medium)
  }

  private func drawButtons(y: CGFloat, context c: CGContext) {
    let left = screen.exit ? loc("Esci") : loc("Indietro")
    let right = account?.submitTitle ?? (screen.retry ? loc("Riprova") : loc("Continua"))
    let backOnly = account?.onlyBack == true
    // Share the library's text metrics, targets and indicator geometry.
    let labels = LibraryTabs(width:page.width,titles:[left,right,""]).tabs.prefix(backOnly ? 1 : 2)
    guard let first = labels.first, let last = labels.last else { return }
    let dx = page.width/2 - (first.target.minX + last.target.maxX)/2
    let dy = y + 25 - first.target.midY
    for (i,tab) in labels.enumerated() {
      let action: Action = i == 0 ? .back : .next
      let enabled = i == 0 ? screen.back : screen.next && account?.canSubmit != false
      let padding: CGFloat = backOnly ? 0 : (compact ? 24 : 38)
      let shift = dx + (i == 0 ? -padding : padding)
      let rect = tab.target.offsetBy(dx:shift,dy:dy)
      targets.append(.init(rect:rect,action:action,title:tab.active.string,enabled:enabled,
                           indicator:tab.underline.offsetBy(dx:shift,dy:dy)))
      let selected = enabled && (focus ?? hover) == action
      let label = tab.label(active:selected)
      c.saveGState()
      if !enabled || action == down { c.setAlpha(enabled ? 0.6 : 0.35) }
      let origin = tab.origin(active:selected)
      label.draw(at:CGPoint(x:origin.x+shift,y:origin.y+dy))
      c.restoreGState()
    }
  }
  private func rounded(_ rect: CGRect, radius: CGFloat, color: NSColor) {
    color.setFill()
    NSBezierPath(roundedRect:rect,xRadius:radius,yRadius:radius).fill()
  }
  private func heading(_ value: String, rect: CGRect, size: CGFloat, weight: NSFont.Weight = .bold) {
    // Quartz shadows use device pixels even though the page is in Ready points.
    let context = NSGraphicsContext.current?.cgContext
    context?.saveGState()
    defer { context?.restoreGState() }
    let radius = min(12, size * 0.3) * density
    context?.setShadow(offset:CGSize(width:0,height:-radius/4),blur:radius,color:CGColor(gray:0,alpha:0.68))
    text(value,rect:rect,size:size,weight:weight)
  }

  private func text(_ value: String, rect: CGRect, size: CGFloat, weight: NSFont.Weight,
                    color: NSColor = .white, alignment: NSTextAlignment = .center,
                    lineBreak: NSLineBreakMode = .byWordWrapping) {
    let para = NSMutableParagraphStyle()
    para.alignment = alignment
    para.lineBreakMode = lineBreak
    let attr = NSAttributedString(string:value, attributes:[.font:NSFont.systemFont(ofSize:size,weight:weight),
                                                            .foregroundColor:color,.paragraphStyle:para])
    let options: NSString.DrawingOptions = [.usesLineFragmentOrigin,.truncatesLastVisibleLine]
    let h = min(rect.height,ceil(attr.boundingRect(with:CGSize(width:rect.width,height:1000),options:options).height))
    attr.draw(with:CGRect(x:rect.minX,y:rect.midY-h/2,width:rect.width,height:h),options:options)
  }
}

private final class SetupAccessibleButton: NSAccessibilityElement {
  var press: (() -> Void)?
  override func accessibilityPerformPress() -> Bool { press?(); return true }
}

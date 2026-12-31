// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import QuartzCore
import CoreImage
import LauncherCore

/// Core Animation owns the visible rail, picture fades and label movement.
/// Only the selection and its immediate neighbours need layers. These are
/// never created on behalf of the library on the external display.
@MainActor
final class LibraryScene {
  private let root = CALayer()
  private let foreground = CALayer()
  private let artwork = CALayer()
  private let shade = CAGradientLayer()
  private let edge = CAGradientLayer()
  private let rows = LibraryRows<Tile>()
  private let details = CALayer()
  /// Title and subtitle, which make room for the choice of a library.
  private let words = CALayer()
  private let choice = InstallChoiceScene()
  private var choosing = false
  private let name = SceneText()
  private let subtitle = SceneText()
  private let primary = CALayer()
  private let primaryText = SceneText()
  private let failureText = MarqueeLayer()
  private let failureIcon = CALayer()
  private let secondary = CALayer()
  private let secondaryIcon = CALayer()
  private let alphabet = LibraryAlphabetBar()
  private var lastSelection: String?
  private let pictures = PictureStack()
  /// The artwork is on screen or on its way there, not leaving.
  private var showsArt = false
  /// Set while the previous item's picture waits for the right one.
  private var held: UUID?
  private var fadeID = 0
  private var lastPlace = 0
  private var lastCatalogue = ""
  private var sessionBackdrop = false
  /// The last frame of a web page, dissolving into its blurred copy.
  private let veil = CALayer()
  private var pendingVeil: CGImage?
  private var previousSize: CGSize = .zero
  private var wasVisible = false
  private var lastMotion: CGFloat = 1

  var hasArt: Bool { showsArt }
  private(set) var coversBackdrop = false
  var onArtworkTransitionFinished: (() -> Void)?
  var visibleIDs: [String] { Array(rows.tiles.keys) }

  init() {
    root.name = "Ready.home"
    root.zPosition = 3
    root.masksToBounds = true
    artwork.name = "Ready.artwork"
    artwork.opacity = 0
    artwork.masksToBounds = true
    shade.startPoint = CGPoint(x: 0, y: 0.6)
    shade.endPoint = CGPoint(x: 1, y: 0.6)
    shade.colors = [0.69, 0.41, 0.08].map { NSColor(white: 0, alpha: $0).cgColor }
    shade.locations = [0, 0.36, 1]
    edge.startPoint = CGPoint(x: 0.5, y: 0)
    edge.endPoint = CGPoint(x: 0.5, y: 1)
    edge.colors = [0.48, 0.02, 0.01, 0.45].map { NSColor(white: 0, alpha: $0).cgColor }
    edge.locations = [0, 0.26, 0.53, 1]
    foreground.name = "Ready.homeContent"
    // These gradients give images and live game frames contrast. They
    // must not tint the shader when there is no artwork.
    veil.name = "Ready.webVeil"
    veil.contentsGravity = .resizeAspectFill
    veil.isHidden = true
    artwork.addSublayer(pictures)
    artwork.addSublayer(veil)
    artwork.addSublayer(shade)
    artwork.addSublayer(edge)
    root.addSublayer(artwork)
    root.addSublayer(foreground)
    for layer in [rows.layer, details] { foreground.addSublayer(layer) }
    for layer in [words, choice.root, primary, secondary, alphabet.layer] { details.addSublayer(layer) }
    for layer in [name, subtitle] { words.addSublayer(layer) }
    primary.addSublayer(primaryText)
    primary.addSublayer(failureText)
    primary.addSublayer(failureIcon)
    failureIcon.contentsGravity = .resizeAspect
    failureIcon.contents = Self.icon("arrow.clockwise")
    secondary.addSublayer(secondaryIcon)
    primaryText.alignmentMode = .center
    secondaryIcon.contentsGravity = .resizeAspect
    secondaryIcon.contents = Self.icon("ellipsis")
    for layer in [name, subtitle] {
      layer.shadowColor = NSColor.black.cgColor
      layer.shadowRadius = 9
      layer.shadowOffset = CGSize(width: 0, height: 2)
      layer.shadowOpacity = 0.45
    }
  }

  static func icon(_ symbol: String) -> CGImage? {
    guard let r = CanvasRaster(width: 96, height: 96) else { return nil }
    r.draw(logicalSize: CGSize(width: 32, height: 32), scale: 3) { _ in
      let style = NSImage.SymbolConfiguration(pointSize: 20, weight: .semibold).applying(.init(paletteColors: [.white]))
      guard let image = NSImage(systemSymbolName: symbol, accessibilityDescription: nil)?.withSymbolConfiguration(style) else { return }
      let rect = CanvasGeometry.aspectFit(image.size, in: CGRect(x: 2, y: 2, width: 28, height: 28))
      image.draw(in: rect, from: .zero, operation: .sourceOver, fraction: 1, respectFlipped: true, hints: nil)
    }
    return r.context.makeImage()
  }

  static func label(_ layer: CATextLayer, text: String, frame: CGRect, size: CGFloat,
                    weight: NSFont.Weight = .regular, gray: CGFloat = 1, scale: CGFloat) {
    let font = NSFont.systemFont(ofSize: size, weight: weight)
    let line = ceil(font.ascender - font.descender + font.leading + 2)
    layer.frame = CGRect(x: frame.minX, y: frame.midY - line/2, width: max(0, frame.width), height: line).integral
    layer.contentsScale = scale
    layer.truncationMode = .end
    layer.isWrapped = false
    layer.string = NSAttributedString(string: text, attributes: [
      .font: font, .foregroundColor: NSColor(white: gray, alpha: 1)
    ])
  }

  /// A long text shrinks by a fifth before it loses its end.
  static func fitted(_ text: String, size: CGFloat, weight: NSFont.Weight, width: CGFloat) -> CGFloat {
    let full = (text as NSString).size(withAttributes: [.font: NSFont.systemFont(ofSize: size, weight: weight)]).width
    return full <= width ? size : max(size * 0.8, size * max(0, width) / full - 0.2)
  }

  /// The distance from the middle of a centered line to its baseline.
  private static func baseline(_ size: CGFloat) -> CGFloat {
    let font = NSFont.systemFont(ofSize: size, weight: .bold)
    return font.ascender - ceil(font.ascender - font.descender + font.leading + 2) / 2
  }

  private final class Tile: CALayer {
    let face = CALayer(), image = CALayer(), initials = SceneText(), ring = CALayer()
    let active = CALayer(), shadow = CALayer(), spinner = CAShapeLayer()
    var symbol: String?
    override init() {
      super.init()
      addSublayer(face)
      face.masksToBounds = true
      face.cornerCurve = .continuous
      face.backgroundColor = NSColor(white: 0.065, alpha: 0.92).cgColor
      [image, initials, shadow, spinner].forEach { face.addSublayer($0) }
      image.contentsGravity = .resizeAspectFill
      initials.alignmentMode = .center
      shadow.backgroundColor = NSColor(white: 0, alpha: 0.52).cgColor
      ring.cornerCurve = .continuous
      ring.borderWidth = 2
      ring.borderColor = NSColor.white.cgColor
      [ring, active].forEach { addSublayer($0) }
      active.backgroundColor = NSColor.white.cgColor
      active.cornerRadius = 1.5
      spinner.fillColor = nil
      spinner.lineCap = .round
      spinner.strokeColor = NSColor.white.cgColor
      spinner.lineWidth = 3
    }
    override init(layer: Any) { super.init(layer: layer) }
    required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }

    @MainActor func display(_ item: LibraryHubItem, _ cover: CGImage?, site: WebAppIcon? = nil, selected: Bool, hovered: Bool,
                            scale: CGFloat, animate: Bool, reduceMotion: Bool) {
      let side = bounds.width, height = bounds.height
      // An opaque square site icon fills the rounded tile like an app icon.
      let fill = item.web?.saved != nil && cover != nil && site?.traits.fullBleed == true
      let pad = item.web == nil || fill ? 0 : side * 0.2
      face.frame = bounds
      // A book cover has tighter corners than an application icon.
      face.cornerRadius = side * (item.square ? 0.15 : 0.08)
      image.frame = bounds.insetBy(dx: pad, dy: pad)
      image.contentsGravity = item.web == nil || fill ? .resizeAspectFill : .resizeAspect
      // Large site pictures are reduced on the GPU with mipmaps, so a 512
      // pixel icon stays sharp at any tile size and display scale.
      image.minificationFilter = .trilinear
      image.magnificationFilter = .linear
      image.contentsScale = scale
      if let app = item.web, app == .browser {
        if symbol != app.symbol.rawValue { image.contents = LibraryScene.icon(app.symbol.rawValue) }
        symbol = app.symbol.rawValue
      } else {
        image.contents = cover
        symbol = nil
      }
      let tint = site.map { icon -> NSColor in
        let (r, g, b) = icon.background
        return NSColor(srgbRed: r, green: g, blue: b, alpha: 0.97)
      }
      face.backgroundColor = (item.web != nil
        ? tint ?? NSColor(srgbRed: 0.18, green: 0.25, blue: 0.44, alpha: 0.97)
        : NSColor(white: 0.072, alpha: 0.94)).cgColor
      face.borderWidth = 1
      face.borderColor = NSColor(white: 1, alpha: 0.14).cgColor
      initials.isHidden = image.contents != nil
      if !initials.isHidden {
        LibraryScene.label(initials, text: item.initials, frame: bounds, size: side * 0.31, weight: .semibold, scale: scale)
      }
      ring.frame = bounds.insetBy(dx: -4, dy: -4)
      ring.cornerRadius = face.cornerRadius + 4
      ring.opacity = selected ? 0.96 : hovered ? 0.5 : 0
      active.isHidden = !item.active
      active.frame = CGRect(x: side * 0.35, y: height+9, width: side * 0.3, height: 3)
      shadow.isHidden = !item.loading
      spinner.isHidden = !item.loading
      if item.loading {
        spinner.bounds = CGRect(x: 0, y: 0, width: 36, height: 36)
        spinner.position = CGPoint(x: side/2, y: height/2)
        spinner.path = CGPath(ellipseIn: CGRect(x: 2, y: 2, width: 32, height: 32), transform: nil)
        spinner.strokeEnd = 0.72
        if !reduceMotion && spinner.animation(forKey: "spin") == nil {
          let spin = CABasicAnimation(keyPath: "transform.rotation")
          spin.fromValue = 0; spin.toValue = Double.pi * 2; spin.duration = 0.9; spin.repeatCount = .infinity
          spinner.add(spin, forKey: "spin")
        }
      } else { spinner.removeAllAnimations() }
    }
  }

  /// Home takes over from a web page. The next update shows this picture
  /// at once and blurs it into the page's backdrop.
  func returnFromWeb(_ picture: CGImage) { pendingVeil = picture }

  private func dissolveVeil(_ picture: CGImage) {
    let length = MetalCanvas.webTransition * 1.15
    veil.removeAllAnimations()
    veil.contents = picture
    veil.opacity = 0
    veil.isHidden = false
    if let filter = CIFilter(name: "CIGaussianBlur") {
      filter.name = "web"
      filter.setValue(0, forKey: kCIInputRadiusKey)
      veil.filters = [filter]
      let soften = CABasicAnimation(keyPath: "filters.web.inputRadius")
      soften.fromValue = 0; soften.toValue = 30; soften.duration = length
      soften.timingFunction = CAMediaTimingFunction(name: .easeOut)
      veil.add(soften, forKey: "blur")
    }
    let fade = CAKeyframeAnimation(keyPath: "opacity")
    fade.values = [1, 1, 0]; fade.keyTimes = [0, 0.3, 1]; fade.duration = length
    fade.timingFunctions = [.init(name: .linear), .init(name: .easeInEaseOut)]
    CATransaction.begin()
    CATransaction.setCompletionBlock { [weak self] in
      DispatchQueue.main.async {
        guard let self, self.veil.animation(forKey: "fade") == nil else { return }
        self.veil.isHidden = true; self.veil.contents = nil; self.veil.filters = nil
      }
    }
    veil.add(fade, forKey: "fade")
    CATransaction.commit()
    // The gradients arrive with the blur instead of darkening the page.
    for layer in [shade, edge] {
      let arrive = CABasicAnimation(keyPath: "opacity")
      arrive.fromValue = 0; arrive.toValue = layer.opacity; arrive.duration = length
      layer.add(arrive, forKey: "arrive")
    }
  }

  private func changeArt(_ next: LibraryBackdrop, session: Bool, animate: Bool) {
    let page = next.image == nil || session ? nil : pendingVeil
    pendingVeil = nil
    if let page, !NSWorkspace.shared.accessibilityDisplayShouldReduceMotion { dissolveVeil(page) }
    let animate = animate && !session && !sessionBackdrop && page == nil
    if next.waiting, !session, !sessionBackdrop { holdArt(); return }
    held = nil
    let other = sessionBackdrop != session
    sessionBackdrop = session
    if session {
      guard other || showsArt else { return }
      leave(animate: false)
      // The gradients stay for the contrast of the live game's frame.
      artwork.opacity = 1
      return
    }
    guard let image = next.image else {
      if showsArt || other { leave(animate: animate) }
      return
    }
    let same = next.shows(pictures.image, key: pictures.key)
    if showsArt {
      guard !same else { return }
      pictures.show(image, key: next.key, fade: animate ? LibraryBackdrop.fade : 0)
      if !animate { artwork.removeAnimation(forKey: "fade"); fadeID &+= 1; coversBackdrop = true }
      return
    }
    // The shader is visible, alone or through artwork that was leaving.
    let from = artwork.presentation()?.opacity ?? artwork.opacity
    if !same {
      if from < 0.02 { pictures.clear() }
      pictures.show(image, key: next.key, fade: animate ? LibraryBackdrop.fade : 0)
    }
    showsArt = true
    fadeArt(from: animate ? from : 1, to: 1, duration: LibraryBackdrop.fade) { [weak self] in
      guard let self, self.showsArt else { return }
      self.coversBackdrop = true
      self.onArtworkTransitionFinished?()
    }
    if !animate { coversBackdrop = true }
  }

  /// A picture that arrives in time replaces the last one directly. The
  /// last one does not stay any longer behind a title it does not belong to.
  private func holdArt() {
    guard showsArt, held == nil else { return }
    let token = UUID()
    held = token
    DispatchQueue.main.asyncAfter(deadline: .now() + LibraryBackdrop.patience) { [weak self] in
      guard let self, self.held == token else { return }
      self.held = nil
      self.leave(animate: !NSWorkspace.shared.accessibilityDisplayShouldReduceMotion)
      self.onArtworkTransitionFinished?()
    }
  }

  private func leave(animate: Bool) {
    let from = artwork.presentation()?.opacity ?? artwork.opacity
    showsArt = false
    coversBackdrop = false
    guard animate, pictures.image != nil else {
      artwork.removeAnimation(forKey: "fade")
      fadeID &+= 1
      artwork.opacity = 0
      pictures.clear()
      return
    }
    fadeArt(from: from, to: 0, duration: 0.28) { [weak self] in
      guard let self, !self.showsArt else { return }
      self.pictures.clear()
    }
  }

  private func fadeArt(from: Float, to: Float, duration: Double, then done: @escaping () -> Void) {
    CATransaction.begin(); CATransaction.setDisableActions(true)
    defer { CATransaction.commit() }
    artwork.removeAnimation(forKey: "fade")
    artwork.opacity = to
    fadeID &+= 1
    let token = fadeID
    guard from != to else { done(); return }
    let fade = CABasicAnimation(keyPath: "opacity")
    fade.fromValue = from; fade.toValue = to; fade.duration = duration
    fade.timingFunction = CAMediaTimingFunction(name: .easeInEaseOut)
    CATransaction.setCompletionBlock { [weak self] in
      DispatchQueue.main.async { if self?.fadeID == token { done() } }
    }
    artwork.add(fade, forKey: "fade")
  }

  func reset() {
    held = nil
    fadeID &+= 1
    root.removeFromSuperlayer()
    root.removeAllAnimations()
    pictures.clear(); showsArt = false; coversBackdrop = false
    rows.reset()
    alphabet.reset()
    sessionBackdrop = false; artwork.opacity = 0
    artwork.removeAllAnimations()
    pendingVeil = nil
    veil.removeAllAnimations(); veil.contents = nil; veil.filters = nil; veil.isHidden = true
    lastSelection = nil
    wasVisible = false
  }

  /// The row leaves upwards and the texts downwards, both dissolving into
  /// a Gaussian blur. `top` and `bottom` are the distances at progress 0.
  func motion(_ progress: CGFloat, top: CGFloat, bottom: CGFloat = 84) {
    guard lastMotion != progress else { return }
    lastMotion = progress
    CATransaction.begin(); CATransaction.setDisableActions(true)
    let moving = progress > 0.01 && progress < 0.99 && !NSWorkspace.shared.accessibilityDisplayShouldReduceMotion
    for (layer, distance) in [(rows.layer, -top), (details, bottom)] {
      layer.opacity = Float(progress)
      layer.setAffineTransform(CGAffineTransform(translationX: 0, y: (1-progress) * distance))
      layer.setGaussianBlur(moving ? 16 * (1-progress) : 0)
    }
    CATransaction.commit()
  }

  func setSectionOpacity(_ levels:LibrarySectionBlend) {
    let value = Float(levels.homeOpacity)
    guard root.opacity != value || foreground.opacity != Float(levels.homeContent) else { return }
    CATransaction.begin()
    CATransaction.setDisableActions(true)
    root.opacity = value
    foreground.opacity = Float(levels.homeContent)
    CATransaction.commit()
  }

  var artworkLayer: CALayer { artwork }
  func render(in context: CGContext) { root.render(in: context) }

  func update(parent: CALayer?, canvas: MetalCanvas, animate: Bool) {
    if parent != nil, canvas.hasPageToolbar, canvas.sectionPresentation.moving, root.opacity > 0 {
      // Leave the committed rail and artwork intact. A reversal can reuse
      // the same artwork, including its coverage state, without reloading.
      return
    }
    let layout = canvas.libraryGeometry
    let items = canvas.libraryItems
    let index = canvas.librarySelection
    let item = items.indices.contains(index) ? items[index] : nil
    let visible = canvas.section == .library
    let session = visible && canvas.showingSessionWidgets
    let scale = canvas.pixelScale ?? 2
    let reduce = NSWorkspace.shared.accessibilityDisplayShouldReduceMotion
    let animate = animate && wasVisible && !reduce && previousSize == layout.size
    let changed = item?.id != lastSelection
    let newArt = visible && !session ? canvas.libraryBackdrop() : LibraryBackdrop()
    CATransaction.begin(); CATransaction.setDisableActions(true)
    defer { CATransaction.commit() }
    // AppKit already flips the backing layer of MetalCanvas. A standalone
    // snapshot rendered into a flipped drawing context needs its own flip.
    root.isGeometryFlipped = parent == nil
    if let parent, root.superlayer !== parent { parent.addSublayer(root) }
    root.frame = canvas.bounds
    foreground.frame = root.bounds
    root.isHidden = !visible
    for container in [rows.layer, details] {
      container.bounds = root.bounds
      container.position = CGPoint(x:root.bounds.midX, y:root.bounds.midY)
    }
    artwork.frame = root.bounds
    pictures.fit(artwork.bounds)
    edge.frame = artwork.bounds
    shade.frame = artwork.bounds
    veil.frame = artwork.bounds
    shade.opacity = session ? 0.38 : 1
    edge.opacity = session ? 0.65 : 1
    changeArt(newArt, session:session, animate:visible && animate)
    // Another catalogue takes the place of the row. Only a change of letter
    // within the same one moves it.
    let catalogue = canvas.libraryTab.rawValue + "|" + canvas.query
    rows.show(canvas.libraryLetter ?? "", forward: index > lastPlace, travel: layout.snap,
              animate: animate && visible && !items.isEmpty && catalogue == lastCatalogue)
    (lastPlace, lastCatalogue) = (index, catalogue)
    let wanted = visible ? canvas.shelfRange : 0..<0
    rows.keep(Set(items[wanted].map(\.id)))
    for i in wanted {
      let entry = items[i]
      let (tile, isNew) = rows.tile(entry.id) { Tile() }
      let rect = layout.tile(i, selected: index, square: entry.square)
      let old = tile.presentation()?.frame ?? tile.frame
      tile.frame = rect
      tile.zPosition = i == index ? 1 : 0
      let site = entry.web?.saved.flatMap { canvas.webAppIcons[$0.id] }
      let cover = site.flatMap { $0.displayable ? $0.image : nil } ??
        entry.gameIndex.map { canvas.visibleGames[$0] }.flatMap { game in
        canvas.artworkCache.image(for: game, role: .card) { [weak canvas] in canvas?.redraw() }
      }
      tile.display(entry, cover, site: site, selected: i==index, hovered: canvas.interactionSnapshot.hover==entry.id,
                   scale: scale, animate: animate,
                   reduceMotion: reduce)
      if animate && changed && !isNew && rect != old && !old.isEmpty {
        let move = CABasicAnimation(keyPath: "transform")
        move.fromValue = CATransform3DConcat(CATransform3DMakeScale(old.width/rect.width, old.height/rect.height, 1),
          CATransform3DMakeTranslation(old.midX-rect.midX,old.midY-rect.midY,0))
        move.toValue = CATransform3DIdentity
        move.duration = 0.185
        move.timingFunction = CAMediaTimingFunction(name: .easeOut)
        tile.add(move, forKey:"focus")
      }
    }
    details.isHidden = session
    let offer = canvas.installChoice?.content(on: .shelf)
    let asked = (offer != nil) != choosing
    choosing = offer != nil
    for layer in [words, choice.root] {
      layer.bounds = root.bounds
      layer.position = CGPoint(x: root.bounds.midX, y: root.bounds.midY)
    }
    let unit = layout.unit
    let gameTitle = item?.title ?? (canvas.query.isEmpty ? loc("La tua libreria comincia qui") : loc("Nessun risultato"))
    let desiredSize = 60 * unit
    // Letter spacing grows at smaller sizes. Measure the reduced font too.
    var titleSize = desiredSize
    for _ in 0..<2 {
      let width = (gameTitle as NSString).size(withAttributes: [.font: NSFont.systemFont(ofSize: titleSize, weight: .bold)]).width
      titleSize = max(28 * unit, titleSize * min(1, layout.heroTextWidth / max(1, width)))
    }
    let line = CGRect(x: layout.margin, y: layout.titleY, width: layout.heroTextWidth+6, height: layout.titleHeight)
    Self.label(name, text: gameTitle, frame: line, size: titleSize, weight: .bold, scale: scale)
    // A long title uses a smaller font on the same baseline. Centering it
    // would make the text jump while the selection moves.
    name.frame.origin.y = (line.midY + Self.baseline(desiredSize) - NSFont.systemFont(ofSize: titleSize, weight: .bold).ascender).rounded()
    let meta = item?.subtitle ?? (canvas.query.isEmpty ? loc("Collega uno store o importa un gioco.") : loc("Prova un titolo o un ID differente."))
    Self.label(subtitle, text: meta, frame: CGRect(x: layout.margin, y: layout.labelY, width: layout.heroTextWidth, height: 30*unit),
               size: max(14, 18*unit), gray: 0.87, scale: scale)
    let focused = canvas.interactionSnapshot.focus
    let hover = canvas.interactionSnapshot.hover
    let picked = focused=="hub.primary" || hover=="hub.primary"
    primary.frame = layout.primary
    primary.cornerRadius = primary.bounds.height/2
    let failure = item?.failure
    primary.backgroundColor = failure == nil ? NSColor(white: 1, alpha: picked ? 1:0.91).cgColor
      : (picked ? GameLaunchFailure.picked : GameLaunchFailure.ground).cgColor
    primaryText.isHidden = failure != nil
    failureText.isHidden = failure == nil
    failureIcon.isHidden = failure == nil
    if let failure {
      let parts = GameLaunchFailure.layout(primary.bounds.size)
      failureIcon.frame = parts.sign
      failureText.frame = parts.words
      failureText.show(failure, size: max(14, 17*unit), scale: scale, still: reduce || parent == nil)
    } else { failureText.clear() }
    primary.opacity = offer?.enabled == false ? 0.45 : 1
    Self.label(primaryText, text: offer?.primary ?? item?.primary ?? (canvas.query.isEmpty ? loc("Importa gioco") : loc("Cerca")),
               frame: primary.bounds, size: max(15, 19*unit), weight: .semibold, gray: 0.07, scale: scale)
    secondary.isHidden = item?.secondaryAction == nil
    secondary.frame = layout.secondary
    secondary.cornerRadius = secondary.bounds.height/2
    secondary.backgroundColor = NSColor(white: 1, alpha: focused=="hub.more" || hover=="hub.more" ? 0.34 : 0.19).cgColor
    let close = item?.web != nil
    let action = choosing ? "arrow.left" : close ? (item?.active == true ? "xmark" : "trash") : "ellipsis"
    if secondaryIcon.name != action { secondaryIcon.name = action; secondaryIcon.contents = Self.icon(action) }
    secondaryIcon.frame = secondary.bounds.insetBy(dx: secondary.bounds.width*0.26, dy: secondary.bounds.height*0.26)
    if changed && animate && !session {
      // Only the words change. The buttons and every line stay in place.
      for layer in [name, subtitle, primaryText, secondaryIcon] {
        let fade = CATransition()
        fade.type = .fade; fade.duration = 0.16
        layer.add(fade, forKey: "text")
      }
    }
    alphabet.update(canvas, page: layout, scale: scale, animate: animate)
    let still = canvas.installChoice?.stillProgress
    choice.update(offer, geometry: InstallChoiceGeometry(shelf: layout),
                  hovered: hover.flatMap(CanvasHit.place), scale: scale, animate: animate, still: still)
    if asked || still != nil {
      InstallChoiceScene.turn(words, visible: !choosing, shift: -InstallChoiceGeometry(shelf: layout).rise,
                              animate: animate, still: choosing ? still : nil, entering: choosing)
      if animate {
        for layer in [primaryText, secondaryIcon] {
          let swap = CATransition()
          swap.type = .fade; swap.duration = 0.16
          layer.add(swap, forKey: "text")
        }
      }
    }
    lastSelection = item?.id
    previousSize = layout.size
    wasVisible = visible
  }
}

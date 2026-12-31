// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore
import QuartzCore

/// What the shelf and the game page show in place of the title while the
/// player decides where a game goes. The external display receives the same.
struct InstallChoiceContent: Equatable, Encodable {
  struct Place: Equatable, Encodable {
    let id: String
    let title: String
    let subtitle: String
    let symbol: String
    let note: String
    /// The occupied part of the disk. Nil for an edition and for a disk
    /// that cannot be read.
    let used: Double?
    let mark: String?
    let enabled: Bool

    var spoken: String {
      [title, subtitle, mark, note].compactMap { $0 }.filter { !$0.isEmpty }.joined(separator: ", ")
    }
  }

  /// A new one for every question, so that a renderer can tell them apart.
  let id: Int
  let heading: String
  let size: String
  let places: [Place]
  /// The place that the button applies to, or -1.
  let focused: Int
  let stop: InstallChoice.Stop
  let primary: String
  var enabled: Bool { places.indices.contains(focused) }
}

/// Mirrored in ReadyInstallChoice.qml. The places stand on `bottom`, from
/// `left`, and run off the edge of the window like the covers do.
struct InstallChoiceGeometry: Equatable {
  let left: CGFloat
  let right: CGFloat
  let bottom: CGFloat
  /// The width of the window or of the page: what is beyond `right` but
  /// inside it belongs to the buttons.
  let edge: CGFloat
  var scale: CGFloat = 1

  /// Above the two buttons of the shelf, where title and subtitle were.
  init(shelf: LibraryGeometry) {
    left = shelf.margin
    right = shelf.width - shelf.margin
    bottom = shelf.primary.minY - max(16, (20 * shelf.unit).rounded())
    edge = shelf.width
    // Small windows shrink the covers further than words can be read, as
    // long as the places stay below the covers.
    let room = bottom - shelf.rowY - shelf.rowHeight - 8
    scale = min(max(0.86, shelf.unit), room / Self.height)
  }

  /// Beside the buttons of a page, or above them where it is narrow.
  init(page size: CGSize, buttons: CGRect) {
    let narrow = size.width < 840
    left = 32
    right = narrow ? size.width - 32 : buttons.minX - 24
    bottom = narrow ? buttons.minY - 20 : buttons.maxY
    edge = size.width
  }

  /// A place with the line above it, before scaling.
  private static let height: CGFloat = 92 + 35

  var card: CGSize {
    CGSize(width: min(round(300 * scale), max(120, right - left)), height: round(92 * scale))
  }
  var gap: CGFloat { round(14 * scale) }
  var top: CGFloat { bottom - card.height }
  var heading: CGRect {
    CGRect(x: left, y: top - round(35 * scale), width: max(0, right - left), height: round(26 * scale))
  }
  /// Rounded ring of the focused place included.
  static let bleed: CGFloat = 6
  var fades: Bool { right < edge - left - 1 }
  var strip: CGRect {
    CGRect(x: 0, y: top - Self.bleed, width: fades ? right + Self.bleed : edge, height: card.height + 2 * Self.bleed)
  }

  /// The focused place stays in the middle, so both neighbours are in view,
  /// including those that cannot be chosen.
  func offset(_ focused: Int, count: Int) -> CGFloat {
    let content = CGFloat(count) * (card.width + gap) - gap, room = right - left
    guard content > room, focused >= 0 else { return 0 }
    let centered = CGFloat(focused) * (card.width + gap) - (room - card.width) / 2
    return round(max(0, min(centered, content - room)))
  }

  func place(_ index: Int, offset: CGFloat) -> CGRect {
    CGRect(origin: CGPoint(x: left + CGFloat(index) * (card.width + gap) - offset, y: top), size: card)
  }

  /// Entrance: 220 ms in all, one place after the other.
  static let duration = 0.22
  static let reach = 0.148
  static func delay(_ index: Int) -> Double { Double(min(max(0, index), 4)) * 0.018 }
  /// The way out is the way in backwards: the last place leaves first.
  static func wait(_ delay: Double, visible: Bool) -> Double { visible ? delay : duration - reach - delay }
  /// Places rise into the line, the title leaves the same way upwards.
  var rise: CGFloat { round(14 * scale) }
  /// The part of one element's entrance at `progress` of the whole.
  static func phase(_ progress: Double, delay: Double) -> CGFloat {
    let t = max(0, min(1, (progress * duration - delay) / reach))
    return CGFloat(1 - (1 - t) * (1 - t))
  }
}

/// The question "where does it go", asked where the game was: on the shelf
/// or on its page. One state for both renderers and every input device. It
/// ends without an answer as soon as what it was asked for is gone.
@MainActor
final class InstallChoice {
  enum Surface { case shelf, page }
  enum Stop: String, Encodable { case places, here, back }

  struct Question {
    let surface: Surface
    /// The game as the shelf or the page names it.
    let gameID: String
    var heading = ""
    var primary = ""
    /// Another question follows the answer in the same place.
    var continues = false
    let current: () -> Bool
    let answer: (InstallPlace) -> Void
  }

  enum Size: Equatable { case none, asking, bytes(UInt64), unknown }

  private(set) var content: InstallChoiceContent?
  private(set) var question: Question?
  /// Both renderers draw again. The flag says that the choice ended and the
  /// focus belongs to the button that opened it.
  var onChange: ((_ returning: Bool) -> Void)?
  /// Pictures of a moment of the transition. Never set in the app.
  var stillProgress: Double?
  var clock: () -> Double = CACurrentMediaTime

  private var serial = 0
  private var openedAt = 0.0
  private var places = [InstallPlace]()
  private var size = Size.none
  private var focusedID: String?
  /// The player moved: what arrives later no longer changes the choice.
  private var touched = false
  private var stop = Stop.places
  private var complete = false

  func content(on surface: Surface) -> InstallChoiceContent? { question?.surface == surface ? content : nil }
  func isOpen(on surface: Surface) -> Bool { content(on: surface) != nil }

  /// Opens the choice, or asks the next question in the one that is open.
  @discardableResult
  func ask(_ question: Question, places: [InstallPlace] = [], size: Size = .none, complete: Bool = false) -> Int {
    if self.question != nil, self.question?.surface != question.surface { close() }
    serial += 1
    openedAt = clock()
    self.question = question
    self.places = places
    self.size = size
    self.complete = complete
    focusedID = nil
    touched = false
    stop = .places
    publish()
    announce()
    return serial
  }

  func update(_ token: Int, places: [InstallPlace]? = nil, size: Size? = nil, complete: Bool = false) {
    guard answers(token) else { return }
    if let places { self.places = places }
    if let size { self.size = size }
    if complete { self.complete = true }
    publish()
  }

  func answers(_ token: Int) -> Bool { token == serial && question != nil }

  /// Without an answer. The focus goes back to the button on request.
  func close(returning: Bool = false) {
    guard question != nil else { return }
    question = nil
    content = nil
    places = []
    onChange?(returning)
  }

  /// Whatever the choice was about may have changed under it.
  func validate() {
    if let question, !question.current() { close() }
  }

  private var needed: UInt64? { if case .bytes(let value) = size { return value } else { return nil } }

  private func publish() {
    guard let question else { return }
    let usable = places.filter { $0.accepts(needed) }
    if !touched || !usable.contains(where: { $0.id == focusedID }) {
      // The nearest one, when the chosen place turns out to be too small.
      let old = places.firstIndex { $0.id == focusedID } ?? 0
      let index = places.indices.filter { places[$0].accepts(needed) }.min { abs($0 - old) < abs($1 - old) }
      focusedID = touched ? index.map { places[$0].id } : usable.first?.id
    }
    if focusedID == nil { if stop != .back, complete { stop = .back } }
    else if !touched { stop = .places }
    let text: String
    switch size {
    case .none: text = ""
    case .asking: text = loc("Calcolo dello spazio…")
    case .bytes(let value): text = loc("Richiede %1$@", InstallPlace.bytes(value))
    case .unknown: text = loc("Dimensione non ancora nota")
    }
    let next = InstallChoiceContent(id: serial, heading: question.heading, size: text,
      places: places.map { place in
        let known = !place.isEdition && place.totalBytes > 0
        let room = InstallPlace.bytes(place.freeBytes)
        let note = place.note ?? place.obstacle?.text ?? (!place.accepts(needed)
          ? loc("Spazio insufficiente: %1$@ liberi", room)
          : loc("%1$@ liberi di %2$@", room, InstallPlace.bytes(place.totalBytes)))
        return .init(id: place.id, title: place.title, subtitle: place.subtitle, symbol: place.symbol, note: note,
          used: known ? (1000 - 1000 * Double(min(place.freeBytes, place.totalBytes)) / Double(place.totalBytes)).rounded() / 1000 : nil,
          mark: place.isDefault ? loc("Predefinita") : nil, enabled: place.accepts(needed))
      }, focused: places.firstIndex { $0.id == focusedID } ?? -1, stop: stop, primary: question.primary)
    guard next != content else { return }
    content = next
    onChange?(false)
  }

  func focus(_ id: String) {
    guard question != nil, let place = places.first(where: { $0.id == id }), place.accepts(needed) else { return }
    let moved = focusedID != id || stop != .places
    touched = true
    focusedID = id
    stop = .places
    publish()
    if moved { announce() }
  }

  /// Places that cannot be chosen are passed over. The ends do not wrap.
  func move(_ step: Int) {
    let usable = places.filter { $0.accepts(needed) }
    guard let index = usable.firstIndex(where: { $0.id == focusedID }) else { return }
    focus(usable[max(0, min(usable.count - 1, index + step))].id)
  }

  func stand(at next: Stop) {
    guard question != nil, next == .back || focusedID != nil, next != stop else { return }
    touched = true
    stop = next
    publish()
    announce()
  }

  func pickFocused() { if let focusedID { pick(focusedID) } }

  /// The click that opened the choice may be a double one. Nothing is
  /// installed before the places have arrived where the eye finds them.
  func pick(_ id: String) {
    guard let question, clock() - openedAt >= InstallChoiceGeometry.duration,
          let place = places.first(where: { $0.id == id }), place.accepts(needed) else { return }
    guard question.current() else { close(); return }
    touched = true
    focusedID = id
    let token = serial
    if !question.continues { close(returning: true) }
    question.answer(place)
    if question.continues, serial == token { close(returning: true) }
  }

  // MARK: Input

  /// Returns false for what still belongs to the surface below.
  @discardableResult
  func handle(_ action: ControllerNavigation.Action) -> Bool {
    guard let question else { return false }
    let before = (focusedID, stop)
    switch action {
    case .move(let direction):
      switch direction {
      case .left, .right:
        let step = direction == .right ? 1 : -1
        if stop == .places { move(step) }
        else { stand(at: (step > 0) == (question.surface == .shelf) ? .back : .here) }
      case .down: if stop == .places { stand(at: focusedID == nil ? .back : .here) }
      case .up: stand(at: .places)
      }
    case .activate:
      if stop == .back { ReadyInterfaceSounds.play(.back); close(returning: true) } else { pickFocused() }
      return true
    case .cancel:
      ReadyInterfaceSounds.play(.back)
      close(returning: true)
      return true
    case .previousStore, .nextStore:
      // On the shelf these walk the header, which ends the choice.
      guard question.surface == .page else { return false }
      move(action == .nextStore ? 1 : -1)
    case .profiles: return false
    }
    if before.0 != focusedID || before.1 != stop { ReadyInterfaceSounds.play(.movement) }
    return true
  }

  /// Every key of the shelf and of the page that has a meaning here.
  func handleKey(_ event: NSEvent) -> Bool {
    guard question != nil else { return false }
    switch event.keyCode {
    case 123: return handle(.move(.left))
    case 124: return handle(.move(.right))
    case 125: return handle(.move(.down))
    case 126: return handle(.move(.up))
    case 36, 76, 49: return event.isARepeat || handle(.activate)
    case 53: return event.isARepeat || handle(.cancel)
    case 115: move(-places.count); return true
    case 119: move(places.count); return true
    case 48:
      let order: [Stop] = focusedID == nil ? [.back] : [.places, .here, .back]
      let step = event.modifierFlags.contains(.shift) ? -1 : 1
      stand(at: order[((order.firstIndex(of: stop) ?? 0) + step + order.count) % order.count])
      ReadyInterfaceSounds.play(.movement)
      return true
    default: return false
    }
  }

  /// The covers are layers without an accessibility element of their own.
  private func announce() {
    guard NSWorkspace.shared.isVoiceOverEnabled, let content, let window = NSApp.mainWindow else { return }
    let text: String
    switch content.stop {
    case .places:
      text = content.enabled ? [content.heading, content.places[content.focused].spoken].joined(separator: " ") : content.heading
    case .here: text = content.primary
    case .back: text = loc("Indietro")
    }
    NSAccessibility.post(element: window, notification: .announcementRequested,
                         userInfo: [.announcement: text, .priority: NSAccessibilityPriorityLevel.high.rawValue])
  }
}

// MARK: - Drawing

/// The places as layers, for the shelf and for the page. They stay until
/// they have left, and turn around when the choice opens again meanwhile.
@MainActor
final class InstallChoiceScene {
  let root = CALayer()
  private let heading = SceneText()
  private let size = SceneText()
  private let strip = CALayer()
  private let fade = CAGradientLayer()
  private var cards = [String: Card]()
  private var shown = false
  private var serial = 0
  private var epoch = 0
  var visible: Bool { !root.isHidden }

  init() {
    root.name = "Ready.installChoice"
    root.isHidden = true
    strip.masksToBounds = true
    fade.startPoint = CGPoint(x: 0, y: 0.5)
    fade.endPoint = CGPoint(x: 1, y: 0.5)
    fade.colors = [NSColor.black.cgColor, NSColor.black.cgColor, NSColor.clear.cgColor]
    for layer in [heading, size] {
      layer.opacity = 0
      layer.shadowColor = NSColor.black.cgColor
      layer.shadowRadius = 9
      layer.shadowOffset = CGSize(width: 0, height: 2)
      layer.shadowOpacity = 0.45
      root.addSublayer(layer)
    }
    root.addSublayer(strip)
  }

  private final class Card: CALayer {
    let ground = CALayer(), ring = CALayer(), symbol = CALayer()
    let title = SceneText(), subtitle = SceneText(), note = SceneText()
    let mark = SceneText(), pill = CALayer(), track = CALayer(), used = CALayer()
    var leaving = false
    var order = 0
    private var picture: String?

    override init() {
      super.init()
      opacity = 0
      ground.cornerCurve = .continuous
      ground.borderWidth = 1
      ring.cornerCurve = .continuous
      ring.borderWidth = 2
      ring.borderColor = NSColor.white.cgColor
      symbol.contentsGravity = .resizeAspect
      pill.backgroundColor = NSColor(white: 1, alpha: 0.18).cgColor
      mark.alignmentMode = .center
      track.backgroundColor = NSColor(white: 1, alpha: 0.2).cgColor
      used.backgroundColor = NSColor(white: 1, alpha: 0.88).cgColor
      for layer in [ground, ring, symbol, title, subtitle, pill, mark, track, used, note] { addSublayer(layer) }
    }
    override init(layer: Any) { super.init(layer: layer) }
    required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }

    @MainActor func display(_ place: InstallChoiceContent.Place, focused: Bool, hovered: Bool, unit: CGFloat, scale: CGFloat) {
      let w = bounds.width, h = bounds.height, pad = round(16 * unit)
      let dim: Float = place.enabled ? 1 : 0.5
      ground.frame = bounds
      ground.cornerRadius = round(16 * unit)
      ground.backgroundColor = NSColor(white: focused || hovered && place.enabled ? 0.17 : 0.09, alpha: 0.86).cgColor
      ground.borderColor = NSColor(white: 1, alpha: place.enabled ? 0.16 : 0.09).cgColor
      ring.frame = bounds.insetBy(dx: -4, dy: -4)
      ring.cornerRadius = ground.cornerRadius + 4
      ring.opacity = focused ? 0.96 : hovered && place.enabled ? 0.5 : 0
      if picture != place.symbol { picture = place.symbol; symbol.contents = LibraryScene.icon(place.symbol) }
      let side = round(20 * unit), left = pad + side + round(9 * unit)
      symbol.frame = CGRect(x: pad, y: round(15 * unit), width: side, height: side)
      var room = w - left - pad
      pill.isHidden = place.mark == nil
      mark.isHidden = pill.isHidden
      if let text = place.mark {
        let size = max(10, 11 * unit), width = ceil((text as NSString).size(withAttributes: [.font: NSFont.systemFont(ofSize: size, weight: .semibold)]).width)
        pill.frame = CGRect(x: w - pad - width - round(14 * unit), y: round(16 * unit), width: width + round(14 * unit), height: round(19 * unit))
        pill.cornerRadius = pill.bounds.height / 2
        LibraryScene.label(mark, text: text, frame: pill.frame, size: size, weight: .semibold, scale: scale)
        room -= pill.bounds.width + round(8 * unit)
      }
      let font = LibraryScene.fitted(place.title, size: 17 * unit, weight: .semibold, width: room)
      LibraryScene.label(title, text: InstallChoiceScene.shortened(place.title, size: font, weight: .semibold, width: room),
                         frame: CGRect(x: left, y: round(14 * unit), width: room, height: 22 * unit), size: font, weight: .semibold, scale: scale)
      let small = max(11, 13 * unit)
      LibraryScene.label(subtitle, text: InstallChoiceScene.shortened(place.subtitle, size: small, width: w - left - pad),
                         frame: CGRect(x: left, y: round(38 * unit), width: w - left - pad, height: 18 * unit), size: small, gray: 0.78, scale: scale)
      let line = CGRect(x: pad, y: h - round(43 * unit), width: w - 2 * pad, height: max(3, round(4 * unit)))
      track.isHidden = place.used == nil
      used.isHidden = track.isHidden
      track.frame = line
      track.cornerRadius = line.height / 2
      used.frame = CGRect(x: line.minX, y: line.minY, width: max(line.height, line.width * CGFloat(place.used ?? 0)), height: line.height)
      used.cornerRadius = track.cornerRadius
      // The reason must stay readable on a place that cannot be chosen.
      LibraryScene.label(note, text: InstallChoiceScene.shortened(place.note, size: small, width: w - 2 * pad, middle: false),
                         frame: CGRect(x: pad, y: h - round(32 * unit), width: w - 2 * pad, height: 18 * unit), size: small, gray: place.enabled ? 0.92 : 0.82, scale: scale)
      for layer in [symbol, title, subtitle, pill, mark, track, used] { layer.opacity = dim }
    }
  }

  /// `still` freezes the entrance at that part of it.
  func update(_ content: InstallChoiceContent?, geometry: InstallChoiceGeometry, hovered: String? = nil,
              scale: CGFloat, animate: Bool, still: Double? = nil) {
    guard content != nil || shown else { return }
    let arriving = content != nil && !shown
    let step = geometry.rise
    if arriving { epoch &+= 1; root.isHidden = false }
    shown = content != nil
    guard let content else {
      epoch &+= 1
      let token = epoch
      for layer in [heading, size] { Self.turn(layer, visible: false, shift: step, animate: animate) }
      for card in cards.values {
        card.leaving = true
        Self.turn(card, visible: false, shift: step, delay: InstallChoiceGeometry.delay(card.order), animate: animate)
      }
      if animate {
        DispatchQueue.main.asyncAfter(deadline: .now() + InstallChoiceGeometry.duration) { [weak self] in
          guard let self, self.epoch == token else { return }
          self.clear()
        }
      } else { clear() }
      return
    }

    // Before the frames: a moved layer has no frame of its own to set.
    let other = serial != content.id
    serial = content.id
    let words = geometry.heading, unit = geometry.scale
    let large = round(20 * unit)
    let width = min(words.width, ceil((content.heading as NSString)
      .size(withAttributes: [.font: NSFont.systemFont(ofSize: large, weight: .semibold)]).width) + 4)
    for (layer, text, frame, points, weight, gray) in [
      (heading, content.heading, CGRect(x: words.minX, y: words.minY, width: width, height: words.height), large, NSFont.Weight.semibold, CGFloat(1)),
      (size, content.size, CGRect(x: words.minX + width + round(14 * unit), y: words.minY + round(1.5 * unit),
        width: max(0, words.width - width - round(14 * unit)), height: words.height), max(13, round(15 * unit)), .medium, 0.82),
    ] {
      let shift = layer.transform
      layer.transform = CATransform3DIdentity
      if animate, !arriving, (layer.string as? NSAttributedString)?.string != text {
        let change = CATransition()
        change.type = .fade; change.duration = 0.16
        layer.add(change, forKey: "text")
      }
      LibraryScene.label(layer, text: Self.shortened(text, size: points, weight: weight, width: frame.width, middle: false),
                         frame: frame, size: points, weight: weight, gray: gray, scale: scale)
      layer.transform = shift
      if arriving || still != nil { Self.turn(layer, visible: true, shift: step, animate: animate, still: still) }
    }

    strip.frame = geometry.strip
    strip.mask = geometry.fades ? fade : nil
    fade.frame = strip.bounds
    let edge = strip.bounds.width
    let offset = geometry.offset(content.focused, count: content.places.count)
    let last = geometry.place(content.places.count - 1, offset: offset)
    fade.locations = [0, NSNumber(value: Double(last.maxX > geometry.right + 1 ? 1 - 44 / max(44, edge) : 1)), 1]
    let present = Set(content.places.map(\.id))
    for (id, card) in cards where !present.contains(id) && !card.leaving {
      card.leaving = true
      Self.turn(card, visible: false, shift: step, delay: InstallChoiceGeometry.delay(card.order), animate: animate)
      // A new question takes the same places at once.
      card.zPosition = -1
      DispatchQueue.main.asyncAfter(deadline: .now() + (animate ? InstallChoiceGeometry.duration : 0)) { [weak self, weak card] in
        guard let self, let card, card.leaving, self.cards[id] === card else { return }
        card.removeFromSuperlayer()
        self.cards[id] = nil
      }
    }
    for (index, place) in content.places.enumerated() {
      let existing = cards[place.id], card = existing ?? Card()
      if existing == nil { cards[place.id] = card; strip.addSublayer(card) }
      let rect = geometry.place(index, offset: offset).offsetBy(dx: -strip.frame.minX, dy: -strip.frame.minY)
      card.order = index
      let old = card.presentation()?.position ?? card.position
      card.bounds = CGRect(origin: .zero, size: rect.size)
      card.position = CGPoint(x: rect.midX, y: rect.midY)
      card.zPosition = index == content.focused ? 1 : 0
      card.display(place, focused: index == content.focused, hovered: hovered == place.id, unit: unit, scale: scale)
      if arriving || existing == nil || card.leaving || still != nil {
        card.leaving = false
        Self.turn(card, visible: true, shift: step, delay: InstallChoiceGeometry.delay(index), animate: animate, still: still)
      } else if animate, !other, old.x != card.position.x {
        let slide = CABasicAnimation(keyPath: "position.x")
        slide.fromValue = old.x; slide.toValue = card.position.x
        slide.duration = 0.185
        slide.timingFunction = CAMediaTimingFunction(name: .easeOut)
        card.add(slide, forKey: "slide")
      }
    }
  }

  /// A text layer places a line that it has to cut a little off, so it is
  /// cut before. In the middle, the end of a path or of a disk's name stays.
  static func shortened(_ text: String, size: CGFloat, weight: NSFont.Weight = .regular, width: CGFloat, middle: Bool = true) -> String {
    let font = [NSAttributedString.Key.font: NSFont.systemFont(ofSize: size, weight: weight)]
    func fits(_ text: String) -> Bool { ceil((text as NSString).size(withAttributes: font).width) <= width }
    if fits(text) { return text }
    let letters = Array(text)
    var low = 0, high = letters.count - 1, best = "…"
    while low <= high {
      let keep = (low + high) / 2, tail = middle ? keep / 2 : 0
      let candidate = String(letters.prefix(keep - tail)) + "…" + String(letters.suffix(tail))
      if fits(candidate) { best = candidate; low = keep + 1 } else { high = keep - 1 }
    }
    return best
  }

  private func clear() {
    cards.values.forEach { $0.removeFromSuperlayer() }
    cards.removeAll()
    root.isHidden = true
  }

  /// From wherever the layer is now, also in the middle of the other way.
  /// The title of the shelf goes when the places come, so its way out is
  /// the entrance: `entering` says which one this is.
  static func turn(_ layer: CALayer, visible: Bool, shift: CGFloat, delay: Double = 0, animate: Bool,
                   still: Double? = nil, entering: Bool? = nil) {
    let leaves = !(entering ?? visible), wait = InstallChoiceGeometry.wait(delay, visible: !leaves)
    if let still {
      let phase = InstallChoiceGeometry.phase(still, delay: delay)
      let amount = visible ? phase : 1 - phase
      layer.opacity = Float(amount)
      layer.transform = CATransform3DMakeTranslation(0, (1 - amount) * shift, 0)
      return
    }
    let live = layer.animation(forKey: "choice") == nil ? nil : layer.presentation()
    let opacity = live?.opacity ?? layer.opacity, travel = live?.transform.m42 ?? (layer.opacity == 0 ? shift : layer.transform.m42)
    layer.removeAnimation(forKey: "choice")
    layer.opacity = visible ? 1 : 0
    layer.transform = CATransform3DMakeTranslation(0, visible ? 0 : shift, 0)
    guard animate else { return }
    let fade = CABasicAnimation(keyPath: "opacity"), rise = CABasicAnimation(keyPath: "transform.translation.y")
    fade.fromValue = opacity; fade.toValue = layer.opacity
    rise.fromValue = travel; rise.toValue = visible ? 0 : shift
    let both = CAAnimationGroup()
    both.animations = [fade, rise]
    both.duration = InstallChoiceGeometry.reach
    both.beginTime = layer.convertTime(CACurrentMediaTime(), from: nil) + wait
    both.fillMode = .backwards
    both.timingFunction = CAMediaTimingFunction(name: leaves ? .easeIn : .easeOut)
    layer.add(both, forKey: "choice")
  }
}

/// The places on a game's page, above its picture and below its buttons.
@MainActor
final class InstallChoiceView: NSView {
  private let scene = InstallChoiceScene()
  weak var choice: InstallChoice?
  var onKey: ((NSEvent) -> Bool)?
  var geometry: InstallChoiceGeometry? { didSet { if geometry != oldValue { refresh(animate: false) } } }
  private var hovered: String? { didSet { if hovered != oldValue { refresh(animate: true); window?.invalidateCursorRects(for: self) } } }
  private var pressed: String?
  private var elements = [InstallPlaceElement]()

  override var isFlipped: Bool { true }
  override var acceptsFirstResponder: Bool { content != nil }
  private var content: InstallChoiceContent? { choice?.content(on: .page) }

  override init(frame: NSRect) {
    super.init(frame: frame)
    wantsLayer = true
    layer?.addSublayer(scene.root)
    identifier = NSUserInterfaceItemIdentifier("detail.install-choice")
    setAccessibilityElement(false)
    setAccessibilityRole(.group)
    setAccessibilityLabel(loc("Dove vuoi installarlo?"))
  }
  required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }

  func refresh(animate: Bool) {
    guard let geometry, let layer else { return }
    CATransaction.begin(); CATransaction.setDisableActions(true)
    if scene.root.superlayer !== layer { layer.addSublayer(scene.root) }
    scene.root.isGeometryFlipped = !layer.contentsAreFlipped()
    scene.root.frame = layer.bounds
    scene.update(content, geometry: geometry, hovered: hovered, scale: window?.backingScaleFactor ?? 2,
      animate: animate && window?.isVisible == true && !NSWorkspace.shared.accessibilityDisplayShouldReduceMotion,
      still: choice?.stillProgress)
    CATransaction.commit()
    if content == nil { hovered = nil; pressed = nil }
    describe()
  }

  private func place(at point: CGPoint) -> String? {
    guard let content, let geometry, geometry.strip.contains(point) else { return nil }
    let offset = geometry.offset(content.focused, count: content.places.count)
    return content.places.indices.first {
      content.places[$0].enabled && geometry.place($0, offset: offset).contains(point)
    }.map { content.places[$0].id }
  }

  // Everything between the places still belongs to the page.
  override func hitTest(_ point: NSPoint) -> NSView? {
    place(at: convert(point, from: superview)) == nil ? nil : self
  }
  override func updateTrackingAreas() {
    trackingAreas.forEach(removeTrackingArea)
    addTrackingArea(NSTrackingArea(rect: .zero, options: [.mouseMoved, .mouseEnteredAndExited, .activeInKeyWindow, .inVisibleRect], owner: self))
    super.updateTrackingAreas()
  }
  override func mouseMoved(with event: NSEvent) { hovered = place(at: convert(event.locationInWindow, from: nil)) }
  override func mouseExited(with event: NSEvent) { hovered = nil }
  override func resetCursorRects() {
    guard let content, let geometry else { return }
    let offset = geometry.offset(content.focused, count: content.places.count)
    for index in content.places.indices where content.places[index].enabled {
      addCursorRect(geometry.place(index, offset: offset).intersection(geometry.strip), cursor: .pointingHand)
    }
  }
  override func mouseDown(with event: NSEvent) { pressed = place(at: convert(event.locationInWindow, from: nil)) }
  override func mouseUp(with event: NSEvent) {
    let id = place(at: convert(event.locationInWindow, from: nil))
    if let id, id == pressed { choice?.pick(id) }
    pressed = nil
  }
  override func scrollWheel(with event: NSEvent) {
    // A page scrolls vertically, the places only sideways.
    guard content != nil, abs(event.scrollingDeltaX) > abs(event.scrollingDeltaY), event.phase == .began || event.phase == [] else {
      super.scrollWheel(with: event)
      return
    }
    choice?.move(event.scrollingDeltaX < 0 ? 1 : -1)
  }
  override func keyDown(with event: NSEvent) { if onKey?(event) != true { super.keyDown(with: event) } }

  private func describe() {
    guard let content, let geometry else {
      if !elements.isEmpty { elements = []; setAccessibilityChildren(nil) }
      return
    }
    let offset = geometry.offset(content.focused, count: content.places.count)
    elements = content.places.enumerated().map { index, place in
      let element = InstallPlaceElement()
      element.press = { [weak self] in self?.choice?.pick(place.id) }
      element.setAccessibilityRole(.button)
      element.setAccessibilityLabel(place.spoken)
      element.setAccessibilityEnabled(place.enabled)
      element.setAccessibilityFocused(index == content.focused && content.stop == .places)
      element.setAccessibilityParent(self)
      element.setAccessibilityFrameInParentSpace(geometry.place(index, offset: offset))
      return element
    }
    setAccessibilityChildren(elements)
  }
}

private final class InstallPlaceElement: NSAccessibilityElement {
  var press: (() -> Void)?
  override func accessibilityPerformPress() -> Bool { press?(); return press != nil }
}

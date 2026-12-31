// SPDX-License-Identifier: GPL-3.0-only
import AppKit

/// Ready's DPI standard. Docs/INTERFACE_SCALE.md explains every number.
///
/// Layout constants are Ready points. `density` says how many pixels of a
/// monitor (or macOS points of a window) one of them takes on that screen.
/// `factor` is the size the user chose, and multiplies any density.
struct InterfaceScale: Equatable {
  var density = 1.0
  var factor = 1.0
  var effective: Double { density * factor }

  static let steps = [0.8, 0.9, 1, 1.1, 1.25, 1.5, 1.75, 2]
  static let factors = 0.8...2.0
  static let densities = 0.5...8.0
  /// The smallest page that still holds the header, a dialog and Settings.
  static let minimumPage = CGSize(width: 760, height: 480)

  /// The factor that `size` can hold, in steps of 5 % so that a window being
  /// resized does not redraw at every point. A small screen never shrinks
  /// Ready below its automatic size.
  static func fitting(_ requested: Double, density: Double = 1, in size: CGSize) -> Double {
    guard requested.isFinite else { return 1 }
    let wanted = min(factors.upperBound, max(factors.lowerBound, requested))
    let room = min(size.width / minimumPage.width, size.height / minimumPage.height) / density
    guard wanted > 1, wanted > room else { return wanted }
    return max(1, (room * 20 + 1e-6).rounded(.down) / 20)
  }

  /// Pixels per Ready point of a monitor, from its EDID size.
  static func density(pixels: CGSize, millimeters: CGSize?) -> Double {
    let lines = min(pixels.width, pixels.height)
    guard lines > 0, max(pixels.width, pixels.height).isFinite else { return 1 }
    // A television is seen from the sofa: always 1080 points tall.
    let television = snap(lines / 1080)
    guard let size = physical(millimeters) else { return min(2, television) }
    if min(size.width, size.height) >= 520 { return min(8, television) }
    let inches = hypot(size.width, size.height) / 25.4
    return min(4, snap(hypot(pixels.width, pixels.height) / inches / 110))
  }

  /// Nil for a missing size and for the aspect ratios (16 x 9 cm) that some
  /// televisions and adapters write in its place.
  static func physical(_ millimeters: CGSize?) -> CGSize? {
    guard let millimeters, millimeters.width > 0, millimeters.height > 0,
          (10.0...200).contains(hypot(millimeters.width, millimeters.height) / 25.4) else { return nil }
    let shape = max(millimeters.width, millimeters.height) / min(millimeters.width, millimeters.height)
    return shape <= 4 ? millimeters : nil
  }

  /// Quarter steps keep thin lines even. A point is never less than a pixel.
  private static func snap(_ value: Double) -> Double { max(1, (value * 4).rounded() / 4) }
}

/// A monitor as the GPU's driver describes it.
struct InterfaceMonitor: Codable, Equatable {
  var connector: String
  var pixels: CGSize
  var millimeters: CGSize?
  var density: Double { InterfaceScale.density(pixels: pixels, millimeters: millimeters) }

  init(connector: String, pixels: CGSize, millimeters: CGSize? = nil) {
    self.connector = connector
    self.pixels = pixels
    self.millimeters = InterfaceScale.physical(millimeters)
  }
}

/// The one choice of the user, and what is needed to start at the right size
/// on the monitor used last.
struct InterfaceScaleSettings: Codable, Equatable {
  /// A monitor's size from before this setting existed. It stays exactly as
  /// it was until the user chooses a size. The monitor is unknown until the
  /// first report of the driver.
  struct Kept: Codable, Equatable {
    var density: Double
    var monitor: InterfaceMonitor?
  }
  /// Nil is Automatic.
  var factor: Double?
  var kept: Kept?
  var monitor: InterfaceMonitor?

  static let key = "ready.interface.scale"
  static let changed = Notification.Name("ready.interface.scale.changed")

  static var preferences: UserDefaults {
    if let suite = ProcessInfo.processInfo.environment["READY_DISPLAY_LIBRARY_TEST_PREFERENCES"],
      let isolated = UserDefaults(suiteName: suite) { return isolated }
    return .standard
  }

  static func load(_ defaults: UserDefaults = preferences) -> Self {
    guard let data = defaults.data(forKey: key), var saved = try? JSONDecoder().decode(Self.self, from: data) else {
      // Up to December 2026 each monitor's size was part of its output
      // settings. Look there only once: a later choice of output is no size.
      let first = Self(kept: DisplayOutputConfiguration.previousScale(defaults).map { Kept(density: $0) })
      first.save(defaults)
      return first
    }
    if let factor = saved.factor, !InterfaceScale.factors.contains(factor) { saved.factor = nil }
    if let kept = saved.kept, !InterfaceScale.densities.contains(kept.density) { saved.kept = nil }
    return saved
  }

  func save(_ defaults: UserDefaults = preferences) {
    if let data = try? JSONEncoder().encode(self) { defaults.set(data, forKey: Self.key) }
  }

  /// The user's choice covers every screen, also a monitor that had its own.
  mutating func choose(_ factor: Double?) {
    self.factor = factor
    kept = nil
  }

  /// The driver has described the monitor in use.
  mutating func see(_ monitor: InterfaceMonitor) {
    self.monitor = monitor
    if kept?.monitor == nil { kept?.monitor = monitor }
    // Nothing to keep where the automatic size is the same.
    if let kept, kept.monitor == monitor, kept.density == monitor.density { self.kept = nil }
  }

  func scale(on monitor: InterfaceMonitor?) -> InterfaceScale {
    guard let monitor else { return InterfaceScale(density: kept?.density ?? 1, factor: kept == nil ? factor ?? 1 : 1) }
    if let kept, kept.monitor == nil || kept.monitor == monitor { return InterfaceScale(density: kept.density) }
    return InterfaceScale(density: monitor.density,
      factor: InterfaceScale.fitting(factor ?? 1, density: monitor.density, in: monitor.pixels))
  }

  /// The same monitor while a game draws in another mode.
  func scale(width: Int, height: Int) -> InterfaceScale {
    guard var output = monitor, width > 0, height > 0 else { return scale(on: monitor) }
    output.pixels = CGSize(width: width, height: height)
    return scale(on: output)
  }

  /// What `monitor` shows compared with its automatic size, when that is a
  /// size kept from before.
  func keptFactor(on monitor: InterfaceMonitor?) -> Double? {
    guard let monitor, let kept, kept.monitor == nil || kept.monitor == monitor else { return nil }
    return kept.density / monitor.density
  }
}

/// A view with Ready points inside and the window's points outside. Text,
/// drawings and hits of its subviews follow without knowing about it.
@MainActor protocol InterfaceRoot: NSView {
  var interfaceScale: CGFloat { get }
}

extension InterfaceRoot {
  /// Bounds stay in proportion while AppKit resizes the frame, but every new
  /// frame can hold another factor.
  func setInterfaceBounds(_ scale: CGFloat) {
    let old = bounds.size, page = CGSize(width: frame.width / scale, height: frame.height / scale)
    guard frame.width > 0, frame.height > 0, old != page else { return }
    setBoundsSize(page)
    resizeSubviews(withOldSize: old)
    needsLayout = true
    window?.invalidateCursorRects(for: self)
  }
}

/// Holds a dialog or a cover above a game. The game's own view keeps its size
/// and pixels: only what Ready draws over it is scaled.
@MainActor final class InterfaceStage: NSView, InterfaceRoot {
  private(set) var interfaceScale: CGFloat = 1
  private var observer: NSObjectProtocol?
  override var isFlipped: Bool { true }

  fileprivate init(over host: NSView) {
    super.init(frame: host.bounds)
    autoresizingMask = [.width, .height]
    wantsLayer = true
    observer = NotificationCenter.default.addObserver(forName: InterfaceScaleSettings.changed, object: nil, queue: .main) {
      [weak self] _ in MainActor.assumeIsolated { self?.fit() }
    }
    fit()
  }
  required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }
  deinit { if let observer { NotificationCenter.default.removeObserver(observer) } }

  private func fit() {
    interfaceScale = InterfaceScale.fitting(InterfaceScaleSettings.load().factor ?? 1, in: frame.size)
    setInterfaceBounds(interfaceScale)
  }
  override func setFrameSize(_ size: NSSize) {
    super.setFrameSize(size)
    fit()
  }
  override func hitTest(_ point: NSPoint) -> NSView? {
    let hit = super.hitTest(point)
    return hit === self ? nil : hit
  }
  /// Nothing remains above the game once the last cover has gone.
  override func willRemoveSubview(_ view: NSView) {
    super.willRemoveSubview(view)
    DispatchQueue.main.async { [weak self] in
      if let self, self.subviews.isEmpty { self.removeFromSuperview() }
    }
  }
}

extension NSView {
  /// Device pixels per point of this view, whatever scales it. Nil without a
  /// window. A layer made by hand takes it as its contentsScale.
  var pixelScale: CGFloat? { window.map { $0.backingScaleFactor * interfaceMagnification } }

  /// Points of the window per point of this view.
  var interfaceMagnification: CGFloat {
    var scale: CGFloat = 1, view: NSView? = self
    while let next = view {
      if let root = next as? InterfaceRoot { scale *= root.interfaceScale }
      view = next.superview
    }
    return scale
  }

  /// Where a full-size cover of this view belongs: in the view itself inside
  /// the canvas or at 100 %, otherwise in a stage of its own.
  func interfaceStage(zPosition: CGFloat = 1000) -> NSView {
    guard interfaceRoot == nil,
          InterfaceScale.fitting(InterfaceScaleSettings.load().factor ?? 1, in: bounds.size) != 1 else { return self }
    let stage = InterfaceStage(over: self)
    stage.layer?.zPosition = zPosition
    addSubview(stage, positioned: .above, relativeTo: nil)
    return stage
  }

  var enclosingCanvas: MetalCanvas? { interfaceRoot as? MetalCanvas }

  /// The nearest view that turns Ready points into the window's points.
  var interfaceRoot: InterfaceRoot? {
    var view: NSView? = self
    while let next = view {
      if let root = next as? InterfaceRoot { return root }
      view = next.superview
    }
    return nil
  }
}

extension NSTextField {
  /// A label draws its text two points inside each side of its frame.
  static let sideInsets: CGFloat = 4

  /// The height of every line in a label of this width. Measuring the whole
  /// width instead loses the last line at some widths, which are rare in whole
  /// points and common in scaled ones.
  func wrappedHeight(_ width: CGFloat) -> CGFloat {
    ceil(attributedStringValue.boundingRect(with: NSSize(width: max(1, width - Self.sideInsets), height: 100_000),
                                            options: [.usesLineFragmentOrigin, .usesFontLeading]).height)
  }
}

// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore

/// Shared card header. Its ordinary AppKit controls are also projected to Qt.
@MainActor class SessionWidgetCard: NSView {
  private let heading: NSTextField
  let action: PerformancePillButton
  override var isFlipped: Bool { true }

  init(title: String, action text: String) {
    heading = NSTextField(labelWithString: title)
    action = PerformancePillButton(text)
    super.init(frame: .zero)
    wantsLayer = true
    layer?.cornerRadius = 16
    layer?.backgroundColor = CGColor(gray: 0.06, alpha: 0.56)
    layer?.borderColor = CGColor(gray: 1, alpha: 0.12)
    layer?.borderWidth = 1
    heading.textColor = .white
    heading.font = .systemFont(ofSize: 16, weight: .semibold)
    heading.lineBreakMode = .byTruncatingTail
    addSubview(heading)
    addSubview(action)
  }
  required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }

  override func layout() {
    super.layout()
    let width = min(max(0, bounds.width - 32), max(78, action.preferredWidth))
    action.frame = CGRect(x: bounds.width - width - 16, y: 12, width: width, height: 30)
    let right = action.isHidden ? bounds.width - 16 : action.frame.minX - 10
    heading.frame = CGRect(x: 16, y: 16, width: max(0, right - 16), height: 22)
  }
}

/// One compact set of labels and utilization bars for the two renderers.
/// The user-selected HUD and full performance panel remain independent.
struct SessionMetrics {
  struct Label {
    let title: String
    let frame: CGRect
    let style: PerformanceText.Style
    let color: CGColor
  }
  struct Bar {
    let frame: CGRect
    let color: CGColor
  }
  let labels: [Label]
  let bars: [Bar]

  private static let small = PerformanceText.Style(12, weight: .semibold)
  private static let primary = PerformanceText.Style(25, weight: .semibold, digits: true)
  private static let compact = PerformanceText.Style(19, weight: .semibold, digits: true)
  private static let white = CGColor(gray: 1, alpha: 1)
  private static let secondary = CGColor(gray: 1, alpha: 0.68)

  static func duration(_ seconds: UInt64) -> String {
    let clock = String(format: "%02llu:%02llu", seconds / 60 % 60, seconds % 60)
    return seconds < 3600 ? clock : "\(seconds / 3600):" + clock
  }

  init(_ snapshot: PerformanceSnapshot, width: CGFloat) {
    let w = max(0, width)
    var words = [Label](), tracks = [Bar]()
    func field(_ title: String, _ reading: String, x: CGFloat, y: CGFloat, width: CGFloat, prominent: Bool) {
      words.append(Label(title: title, frame: CGRect(x: x, y: y, width: width, height: 17),
                         style: Self.small, color: Self.secondary))
      let style = prominent && w >= 250 ? Self.primary : Self.compact
      words.append(Label(title: reading, frame: CGRect(x: x, y: y + 18, width: width, height: prominent ? 32 : 25),
                         style: style, color: Self.white))
    }
    func number(_ key: String) -> Double? {
      guard let value = snapshot.values[key], value.isFinite && value >= 0 else { return nil }
      return value
    }
    let split = floor(w * 0.42)
    let fps = number("fps").map { PerformanceSensor.number($0, decimals: 0) } ?? "—"
    field(loc("FPS"), fps, x: 0, y: 0, width: max(0, split - 6), prominent: true)
    field(loc("Tempo di gioco"), snapshot.sessionSeconds.map(Self.duration) ?? "—",
          x: split, y: 0, width: w - split, prominent: true)

    // Never label the Mac GPU's activity as that of an external driver
    // while its first load sample is pending.
    let external = snapshot.streamInfo.transport != .apple &&
      (snapshot.hasGPU || snapshot.gpuProfile != nil || snapshot.usesGPUService ||
       [.display, .pyrowave, .framebuffer].contains(snapshot.streamInfo.transport))
    let values = [(loc("CPU"), number("system.cpu")),
                  (loc("GPU"), number(external ? "gpu.load" : "system.gpu")),
                  (loc("RAM"), number("system.memory_percent"))]
    let gap: CGFloat = 16
    let column = max(0, (w - 2 * gap) / 3)
    for (index, metric) in values.enumerated() {
      let x = CGFloat(index) * (column + gap)
      let value = metric.1.map { PerformanceSensor.number($0, decimals: 0) + "%" } ?? "—"
      field(metric.0, value, x: x, y: 72, width: column, prominent: false)
      let track = CGRect(x: x, y: 123, width: column, height: 3)
      tracks.append(Bar(frame: track, color: CGColor(gray: 1, alpha: 0.15)))
      if let percent = metric.1, percent > 0 {
        tracks.append(Bar(frame: CGRect(x: x, y: track.minY, width: column * min(100, percent) / 100, height: 3),
                          color: ReadySettingsDrawing.accent))
      }
    }
    labels = words
    bars = tracks
  }
}

@MainActor final class SessionMetricsView: NSView {
  private var observation: PerformanceObservation?
  private var snapshot = PerformanceSnapshot()
  override var isFlipped: Bool { true }

  override func viewDidMoveToWindow() {
    super.viewDidMoveToWindow()
    observe(window != nil)
  }

  func observe(_ enabled: Bool) {
    if !enabled {
      observation?.invalidate()
      observation = nil
    } else if observation == nil, window != nil {
      observation = PerformanceMonitor.shared.observe(.summary) { [weak self] value in
        MainActor.assumeIsolated { self?.show(value) }
      }
    }
  }

  func show(_ snapshot: PerformanceSnapshot) {
    self.snapshot = snapshot
    needsDisplay = true
  }

  override func draw(_ dirtyRect: NSRect) {
    guard let context = NSGraphicsContext.current?.cgContext else { return }
    let model = SessionMetrics(snapshot, width: bounds.width)
    for bar in model.bars {
      context.setFillColor(bar.color)
      context.fill(bar.frame)
    }
    for label in model.labels {
      PerformanceText(label.title, style: label.style, color: label.color).draw(in: label.frame, context: context)
    }
  }
}

@MainActor final class SessionSensorCard: SessionWidgetCard {
  static let height: CGFloat = 200
  let metrics = SessionMetricsView()
  init() {
    super.init(title: loc("Prestazioni"), action: loc("Dettagli"))
    identifier = NSUserInterfaceItemIdentifier("game.session.sensors")
    action.identifier = NSUserInterfaceItemIdentifier("game.session.sensors.details")
    addSubview(metrics)
  }
  required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }
  override func layout() {
    super.layout()
    metrics.frame = CGRect(x: 16, y: 55, width: max(0, bounds.width - 32), height: 130)
  }
}

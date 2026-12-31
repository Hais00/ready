// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore

/// Profile actions and the pad selector share the settings renderer.
final class PerformancePillButton: ReadyActionView {
  var invoke: (() -> Void)? {
    get { onActivate }
    set { onActivate = newValue }
  }
  var onKey: ((NSEvent) -> Bool)?
  var selectedLook = false {
    didSet { setAccessibilitySelected(selectedLook); needsDisplay = true }
  }

  init(_ title: String) { super.init(title: title) }
  required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }

  var preferredWidth: CGFloat { ReadySettingsDrawing.textWidth(title) + 28 }
  override var role: ReadyDialogRole { selectedLook ? .primary : .normal }

  override func keyDown(with event: NSEvent) {
    if onKey?(event) != true { super.keyDown(with: event) }
  }
}

/// The overlay's quick view of the counters: every chosen counter as a tile,
/// the frame-time graph, and the on-screen display's switch.
final class PerformanceWidgetView:NSView {
  var onHeightChange:(()->Void)?
  var onKey: ((NSEvent) -> Bool)? {
    didSet {
      buttons.forEach { $0.onKey = onKey }
      customize?.onKey = onKey
    }
  }
  private var settings=PerformanceOverlaySettings()
  private var snapshot=PerformanceSnapshot()
  private var observation:PerformanceObservation?
  private var settingsObserver:NSObjectProtocol?
  private var sections = [PerformanceSensorSection]()
  private var channels: PerformanceChannels?
  private static let titleStyle = PerformanceText.Style(16, weight: .semibold)
  private static let subtitleStyle = PerformanceText.Style(12)
  private static let headingStyle = PerformanceText.Style(13, weight: .bold)
  private static let labelStyle = PerformanceText.Style(11)
  private static let valueStyle = PerformanceText.Style(20, weight: .semibold, digits: true)
  private static let actionStyle = PerformanceText.Style(13, weight: .semibold)
  private static let white = CGColor(gray: 1, alpha: 1)
  private let osdButton = PerformancePickerButton(loc("Sopra il gioco"), id: "widget.osd")
  private let resetButton = PerformancePickerButton(loc("Azzera statistiche"), id: "widget.reset")
  private let customizeButton = PerformancePickerButton(loc("Personalizza"), id: "widget.customize")
  private let tuningButton = PerformancePickerButton(loc("Performance"), id: "widget.tuning")
  private var customize:PerformanceCustomizeView?
  private var tuning:GPUTuningView?
  private var buttons:[PerformancePickerButton]{[osdButton,resetButton,customizeButton,tuningButton]}
  override var isFlipped:Bool{true}

  private let fixedSettings:PerformanceOverlaySettings?
  init(settings:PerformanceOverlaySettings?=nil) {
    fixedSettings=settings
    super.init(frame:NSRect(x:0,y:0,width:900,height:200))
    wantsLayer=true
    osdButton.invoke={PerformanceOverlaySettings.update{$0.showOnGame.toggle()}}
    resetButton.invoke={PerformanceMonitor.shared.resetFrameStatistics()}
    customizeButton.invoke={[weak self] in self?.toggleCustomize()}
    tuningButton.invoke={[weak self] in self?.toggleTuning()}
    for button in buttons {
      button.centered = true
      addSubview(button)
    }
    setAccessibilityIdentifier("game.session.performance")
    settingsObserver=NotificationCenter.default.addObserver(forName:PerformanceOverlaySettings.changed,object:nil,queue:.main){[weak self]_ in
      MainActor.assumeIsolated{self?.settingsChanged()}
    }
    settingsChanged()
  }
  required init?(coder:NSCoder){fatalError("init(coder:) is not used")}
  deinit {
    if let settingsObserver{NotificationCenter.default.removeObserver(settingsObserver)}
    observation?.invalidate()
  }

  var focusableControls:[NSView]{buttons+(tuning?.focusableControls ?? [])+(customize?.focusableControls ?? [])}
  /// Shows SNAPSHOT now (previews; live views follow PerformanceMonitor).
  func show(_ snapshot: PerformanceSnapshot) {
    self.snapshot = snapshot
    customize?.refreshChannels(snapshot)
    let current = snapshot.availableChannels
    if current != channels {
      let counts = sections.map { $0.sensors.count }
      channels = current
      sections = snapshot.selectedSensorSections(settings)
      if counts != sections.map({ $0.sensors.count }) {
        needsLayout = true
        onHeightChange?()
      }
    }
    needsDisplay = true
  }

  override func viewDidMoveToWindow() {
    super.viewDidMoveToWindow()
    if window != nil, fixedSettings == nil, observation == nil {
      observation=PerformanceMonitor.shared.observe{[weak self] snapshot in
        MainActor.assumeIsolated{self?.show(snapshot)}
      }
    } else if window==nil {
      observation?.invalidate();observation=nil
    }
  }

  private func settingsChanged() {
    settings = fixedSettings ?? PerformanceOverlaySettings.load()
    sections = snapshot.selectedSensorSections(settings)
    osdButton.title = settings.showOnGame ? loc("Sopra il gioco: attivo") : loc("Sopra il gioco: spento")
    osdButton.emphasized = settings.showOnGame
    needsLayout = true
    needsDisplay = true
    onHeightChange?()
  }

  private func toggleCustomize() {
    if let customize{customize.removeFromSuperview();self.customize=nil;customizeButton.title=loc("Personalizza")}
    else {
      let view=PerformanceCustomizeView(settings: fixedSettings);addSubview(view);customize=view;customizeButton.title=loc("Chiudi personalizzazione")
      view.onHeightChange = { [weak self] in self?.needsLayout = true; self?.onHeightChange?() }
      view.refreshChannels(snapshot)
      view.onKey = onKey
    }
    customizeButton.emphasized = customize != nil
    onHeightChange?()
    needsLayout=true
  }

  /// The card's settings (fans, clocks, limits, LED) and profiles.
  private func toggleTuning() {
    if let tuning{tuning.removeFromSuperview();self.tuning=nil;tuningButton.title=loc("Performance");tuningButton.emphasized=false}
    else {
      let view=GPUTuningView(place:.overlay)
      view.onHeightChange={[weak self] in self?.onHeightChange?();self?.needsLayout=true}
      view.onKey=onKey
      addSubview(view);tuning=view;tuningButton.title=loc("Chiudi Performance");tuningButton.emphasized=true
    }
    onHeightChange?()
    needsLayout=true
  }

  private func widgetLayout(width: CGFloat) -> PerformanceWidgetLayout {
    PerformanceWidgetLayout(width: width, sections: sections, showGraph: settings.showGraph)
  }

  private func buttonFrames(width: CGFloat, top: CGFloat) -> [CGRect] {
    var x: CGFloat = 0, y = top
    return buttons.map { button in
      let textWidth = PerformanceText(button.title, style: Self.actionStyle, color: button.tint).size.width
      let padded = min(width, max(150, textWidth + 28))
      if x > 0 && x + padded > width {
        x = 0
        y += 46
      }
      let frame = CGRect(x: x, y: y, width: padded, height: 36)
      x += padded + 10
      return frame
    }
  }

  func preferredHeight(for width: CGFloat) -> CGFloat {
    let top = widgetLayout(width: width).bottom + 16
    var height = (buttonFrames(width: width, top: top).last?.maxY ?? top) + 8
    if let tuning { height += 16 + tuning.preferredHeight(for: width) }
    if let customize { height += 16 + customize.preferredHeight(for: width) }
    return height
  }

  override func layout() {
    super.layout()
    let width = bounds.width
    let top = widgetLayout(width: width).bottom + 16
    let frames = buttonFrames(width: width, top: top)
    for (button, frame) in zip(buttons, frames) { button.frame = frame }
    var y = (frames.last?.maxY ?? top) + 24
    if let tuning {
      let height = tuning.preferredHeight(for: width)
      tuning.frame = CGRect(x: 0, y: y, width: width, height: height)
      y += height + 16
    }
    if let customize {
      customize.frame = CGRect(x: 0, y: y, width: width, height: customize.preferredHeight(for: width))
    }
  }

  override func draw(_ dirtyRect: NSRect) {
    guard let context = NSGraphicsContext.current?.cgContext else { return }
    let width = bounds.width
    let layout = widgetLayout(width: width)
    var title = PerformanceWidgetLayout.titleRect, subtitle = PerformanceWidgetLayout.subtitleRect
    title.size.width = width
    subtitle.size.width = width
    PerformanceText(loc("Prestazioni"), style: Self.titleStyle, color: Self.white).draw(in: title, context: context)
    PerformanceText(PerformanceWidgetLayout.subtitle(snapshot), style: Self.subtitleStyle,
      color: PerformanceWidgetLayout.subtitleColor).draw(in: subtitle, context: context)
    for group in layout.groups {
      PerformanceText(group.title, style: Self.headingStyle, color: group.color).draw(in: group.header, context: context)
      context.setFillColor(group.color.copy(alpha: 0.3) ?? group.color)
      context.fill(group.rule)
      for tile in group.tiles where dirtyRect.intersects(tile.frame) {
        fillPerformanceRect(tile.frame, color: CGColor(gray: 1, alpha: 0.07), radius: 8, context: context)
        PerformanceText(tile.sensor.title, style: Self.labelStyle, color: CGColor(gray: 1, alpha: 0.72))
          .drawWrapped(in: tile.label, context: context)
        PerformanceText(tile.sensor.format(snapshot), style: Self.valueStyle, color: Self.white).draw(in: tile.value, context: context)
      }
    }
    if let graph = layout.graph, dirtyRect.intersects(graph) {
      let source = settings.visible(in: snapshot).graphSource
      let series = FrameTimeGraph.series(snapshot, source: source)
      if FrameTimeGraph.hasData(series) {
        FrameTimeGraph.draw(series, in: graph, context: context, lineWidth: 1.5)
      } else {
        fillPerformanceRect(graph, color: CGColor(gray: 1, alpha: 0.05), radius: 6, context: context)
        PerformanceText(PerformanceWidgetLayout.emptyGraphCaption, style: Self.subtitleStyle,
          color: CGColor(gray: 0.5, alpha: 1)).draw(in: graph.insetBy(dx: 12, dy: 0), context: context)
      }
    }
  }
}

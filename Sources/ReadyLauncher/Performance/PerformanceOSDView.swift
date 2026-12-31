// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import CoreText
import LauncherCore

/// Shared by Core Graphics, the native scanout painter and the Qt projection.
/// Each point is placed at its timestamp on the same one-second axis.
enum FrameTimeGraph {
  struct Series {
    let name: String
    let color: NSColor
    let samples: [FrameSample]
    let end: UInt64
  }
  struct Plot {
    let ceiling: Double
    let series: [(heights: [Double], positions: [Double], color: NSColor)]
    let caption: String
  }

  static func series(_ snapshot: PerformanceSnapshot, source: PerformanceOverlaySettings.GraphSource) -> [Series] {
    let end = snapshot.graphEnd
    let game = Series(name: loc("GAME"), color: PerformanceSensorGroup.frames.tint, samples: snapshot.frameTimes, end: end)
    let stream = Series(name: loc("OUT"), color: PerformanceSensorGroup.stream.tint, samples: snapshot.streamFrameTimes, end: end)
    let gpu = Series(name: loc("GPU"), color: PerformanceSensorGroup.gpu.tint, samples: snapshot.gpuFrameTimes, end: end)
    switch source {
    case .game: return [game]
    case .stream: return [stream]
    case .both: return [game, stream]
    case .gpu: return [gpu]
    }
  }

  static func hasData(_ series: [Series]) -> Bool { series.contains { !$0.samples.isEmpty } }

  static func plot(_ series: [Series], width: CGFloat) -> Plot? {
    guard width > 4, width.isFinite else { return nil }
    let visible = series.filter { !$0.samples.isEmpty }
    guard !visible.isEmpty else { return nil }
    // Preserve the extrema per pair of pixels, in chronological order, and
    // always retain the last raw value. A peak never changes the caption.
    let bins = max(1, Int(min(4096, width / 2)))
    var ceiling = 8.0
    var traces = [(heights: [Double], positions: [Double], color: NSColor)]()
    var labels = [String]()
    for row in visible {
      var values = [Double](), positions = [Double]()
      var low = 0, high = 0, group = -1, last = -1
      func x(_ sample: FrameSample) -> Double {
        1 - min(1, Double(max(row.end, sample.end) - sample.end) / 1e9)
      }
      func append(_ index: Int) {
        guard index > last else { return }
        let point = row.samples[index]
        values.append(point.ms)
        positions.append(x(point))
        last = index
      }
      for (i, sample) in row.samples.enumerated() {
        let bin = Int(x(sample) * Double(bins))
        if bin != group {
          if group >= 0 { append(min(low, high)); append(max(low, high)) }
          group = bin
          low = i
          high = i
        }
        if sample.ms < row.samples[low].ms { low = i }
        if sample.ms > row.samples[high].ms { high = i }
        ceiling = max(ceiling, sample.ms * 1.06)
      }
      append(min(low, high)); append(max(low, high))
      append(row.samples.count - 1)
      labels.append(row.name + " " + PerformanceSensor.number(values.last!, decimals: 2))
      traces.append((values, positions, row.color))
    }
    for i in traces.indices {
      traces[i].heights = traces[i].heights.map { $0 / ceiling }
    }
    return Plot(ceiling: ceiling, series: traces, caption: "1 s · " + labels.joined(separator: " · ") + " ms")
  }

  static func draw(_ series: [Series], in rect: CGRect, context: CGContext, lineWidth: CGFloat = 1.2) {
    guard rect.height > 4, let plot = plot(series, width: rect.width) else { return }
    fillPerformanceRect(rect, color: CGColor(gray: 1, alpha: 0.08), radius: 3, context: context)
    context.saveGState()
    context.setLineWidth(lineWidth)
    context.setLineJoin(.round)
    for line in plot.series {
      var end = CGPoint.zero
      for (i, value) in line.heights.enumerated() {
        end = CGPoint(x: rect.minX + line.positions[i] * rect.width,
                      y: rect.maxY - value * max(1, rect.height - 12))
        if i == 0 { context.move(to: end) } else { context.addLine(to: end) }
      }
      let color = line.color.cgColor
      context.setStrokeColor(color)
      context.strokePath()
      context.setFillColor(color)
      context.fillEllipse(in: CGRect(x: end.x - 1.5, y: end.y - 1.5, width: 3, height: 3))
    }
    context.restoreGState()
    // A dense preview can shrink the whole graph. Fit the actual Core Text
    // run instead of estimating its width from a fixed number of characters.
    guard rect.width > 6 else { return }
    let caption = PerformanceText(plot.caption, style: .init(9, digits: true), color: CGColor(gray: 1, alpha: 0.9))
    let scale = min(1, (rect.width - 6) / caption.size.width, (rect.height / 2) / caption.size.height)
    let width = caption.size.width * scale
    caption.draw(in: CGRect(x: rect.maxX - width - 3, y: rect.minY, width: width,
                            height: caption.size.height * scale), scale: scale, context: context)
  }
}

func fillPerformanceRect(_ rect: CGRect, color: CGColor, radius: CGFloat, context: CGContext) {
  context.setFillColor(color)
  context.addPath(CGPath(roundedRect: rect, cornerWidth: radius, cornerHeight: radius, transform: nil))
  context.fillPath()
}

private let performanceSRGB = CGColorSpace(name: CGColorSpace.sRGB)!

func performanceARGB(_ color: CGColor) -> UInt32 {
  guard let rgb = color.converted(to: performanceSRGB, intent: .defaultIntent, options: nil)?.components,
        rgb.count == 4 else { return 0xffffffff }
  func byte(_ value: CGFloat) -> UInt32 { UInt32((min(1, max(0, value)) * 255).rounded()) }
  return byte(rgb[3]) << 24 | byte(rgb[0]) << 16 | byte(rgb[1]) << 8 | byte(rgb[2])
}

/// The same style and text measurements drive the Mac drawing and native packets.
struct PerformanceText {
  struct Style {
    enum Weight: String {
      case normal, bold, semibold
      var native: UInt32 {
        switch self {
        case .normal: 0
        case .bold: 1
        case .semibold: 2
        }
      }
    }

    let size: CGFloat
    let weight: Weight
    let digits: Bool
    let font: CTFont

    init(_ size: CGFloat, weight: Weight = .normal, digits: Bool = false) {
      self.size = size
      self.weight = weight
      self.digits = digits
      let system = CTFontCreateUIFontForLanguage(weight == .normal ? .system : .emphasizedSystem, size, nil)
        ?? CTFontCreateWithName("Helvetica" as CFString, size, nil)
      if digits {
        let attributes = [kCTFontFeatureSettingsAttribute as String: [
          [kCTFontFeatureTypeIdentifierKey as String: kNumberSpacingType,
           kCTFontFeatureSelectorIdentifierKey as String: kMonospacedNumbersSelector]
        ]]
        font = CTFontCreateCopyWithAttributes(system, size, nil, CTFontDescriptorCreateWithAttributes(attributes as CFDictionary))
      } else {
        font = system
      }
    }
  }

  let string: String
  let color: CGColor
  let argb: UInt32
  let style: Style
  let size: CGSize
  private let line: CTLine
  private let centerToBaseline: CGFloat

  init(_ string: String, style: Style, color: CGColor) {
    self.string = string
    self.style = style
    self.color = color
    argb = performanceARGB(color)
    line = CTLineCreateWithAttributedString(NSAttributedString(string: string, attributes: [
      .init(kCTFontAttributeName as String): style.font,
      .init(kCTForegroundColorAttributeName as String): color
    ]))
    var ascent: CGFloat = 0, descent: CGFloat = 0, leading: CGFloat = 0
    let width = CTLineGetTypographicBounds(line, &ascent, &descent, &leading)
    size = CGSize(width: ceil(width), height: ceil(ascent + descent + max(0, leading)))
    centerToBaseline = (ascent - descent) / 2
  }

  func drawWrapped(in rect: CGRect, context: CGContext) {
    let row = rect.height / 2
    var first = CGRect(x: rect.minX, y: rect.minY, width: rect.width, height: row)
    guard rect.width > 0, row > 0 else { return }
    if size.width <= rect.width {
      draw(in: first, context: context)
      return
    }
    let attributed = NSAttributedString(string: string, attributes: [.init(kCTFontAttributeName as String): style.font])
    let typesetter = CTTypesetterCreateWithAttributedString(attributed)
    let offset = CTTypesetterSuggestLineBreak(typesetter, 0, rect.width)
    let text = string as NSString
    guard offset > 0, offset < text.length else {
      draw(in: first, context: context)
      return
    }
    PerformanceText(text.substring(to: offset).trimmingCharacters(in: .whitespaces), style: style, color: color)
      .draw(in: first, context: context)
    first.origin.y += row
    PerformanceText(text.substring(from: offset), style: style, color: color).draw(in: first, context: context)
  }

  func draw(in rect: CGRect, scale: CGFloat = 1, context: CGContext) {
    guard rect.width > 0, rect.height > 0, !string.isEmpty else { return }
    var rendered = line
    if size.width * scale > rect.width {
      let ellipsis = PerformanceText("…", style: style, color: color)
      guard let truncated = CTLineCreateTruncatedLine(line, rect.width / scale, .end, ellipsis.line) else { return }
      rendered = truncated
    }
    context.saveGState()
    context.translateBy(x: rect.minX, y: rect.midY + centerToBaseline * scale)
    context.scaleBy(x: scale, y: -scale)
    context.textMatrix = .identity
    context.textPosition = .zero
    CTLineDraw(rendered, context)
    context.restoreGState()
  }
}

struct PerformanceOSDLayout {
  static let margin: CGFloat = 14
  private static let padding: CGFloat = 8
  private static let sectionGap: CGFloat = 8
  private static let ink = CGColor(gray: 1, alpha: 1)
  private static let muted = CGColor(gray: 0.78, alpha: 1)

  struct Limits: Equatable {
    var size: CGSize
    var pixelScale: CGFloat? = nil
    static let maxPixelArea: CGFloat = 1024 * 1024

    static let unconstrained = Limits(size: CGSize(width: 1360, height: 900))

    static func output(width: Int, height: Int, scale: CGFloat) -> Limits {
      guard width > 0, height > 0, InterfaceScale.densities.contains(scale) else { return .unconstrained }
      let margin = (PerformanceOSDLayout.margin * scale).rounded()
      return Limits(size: CGSize(width: max(1, floor(min(2048, CGFloat(width) - 2 * margin) / scale)),
                                 height: max(1, floor(min(2048, CGFloat(height) - 2 * margin) / scale))),
                    pixelScale: scale)
    }
  }

  struct Label {
    let text: PerformanceText
    let rect: CGRect
    let scale: CGFloat
    var fontSize: CGFloat { text.style.size * scale }
  }

  final class TextCache {
    private struct Field {
      let sensor: PerformanceSensor
      let label: PerformanceText
      var previous: (value: Double?, string: String?, text: PerformanceText)?
    }
    private struct Group {
      let heading: PerformanceText
      var fields: [Field]
    }

    private let requested: PerformanceOverlaySettings
    private let headingStyle: PerformanceText.Style
    private let labelStyle: PerformanceText.Style
    private let valueStyle: PerformanceText.Style
    private var channels: PerformanceChannels?
    private var values = [String: PerformanceText]()
    private var groups = [Group]()
    private(set) var settings: PerformanceOverlaySettings

    init(_ settings: PerformanceOverlaySettings) {
      requested = settings
      self.settings = settings
      let size = 13 * settings.size.scale
      headingStyle = .init(size * 0.93, weight: .bold)
      labelStyle = .init(size * 0.78, weight: .bold)
      valueStyle = .init(size, weight: .semibold, digits: true)
    }

    func hasContent(_ snapshot: PerformanceSnapshot) -> Bool {
      let current = snapshot.availableChannels
      if current != channels {
        channels = current
        settings = requested.visible(in: snapshot)
        groups = snapshot.selectedSensorSections(requested).map { section in
          Group(heading: PerformanceText(section.title, style: headingStyle, color: section.group.tint.cgColor),
                fields: section.sensors.map { sensor in
                  Field(sensor: sensor, label: PerformanceText(sensor.label, style: labelStyle, color: muted))
                })
        }
      }
      return !groups.isEmpty
    }

    fileprivate func measure(_ snapshot: PerformanceSnapshot) -> [Section] {
      guard hasContent(snapshot) else { return [] }
      return groups.indices.map { group in
        let fields = groups[group].fields.indices.map { index in
          let field = groups[group].fields[index]
          let sensor = field.sensor
          let value = snapshot.values[sensor.id], string = snapshot.texts[sensor.id]
          if let old = field.previous, old.value?.bitPattern == value?.bitPattern, old.string == string {
            return (field.label, old.text)
          }
          let title = sensor.format(snapshot)
          let text: PerformanceText
          if let cached = values[title] {
            text = cached
          } else {
            text = PerformanceText(title, style: valueStyle, color: ink)
            if values.count >= 128 { values.removeAll(keepingCapacity: true) }
            values[title] = text
          }
          groups[group].fields[index].previous = (value, string, text)
          return (field.label, text)
        }
        return Section(heading: groups[group].heading, fields: fields)
      }
    }
  }

  fileprivate struct Section {
    let heading: PerformanceText
    let fields: [(name: PerformanceText, value: PerformanceText)]
  }

  private struct Geometry {
    var size = CGSize.zero
    var labels = [(PerformanceText, CGRect)]()
    var graph: CGRect?
  }

  private let sections: [Section]
  private let limits: Limits
  private let geometry: Geometry
  private let fit: CGFloat
  let settings: PerformanceOverlaySettings

  init(_ snapshot: PerformanceSnapshot, settings: PerformanceOverlaySettings, limits: Limits = .unconstrained) {
    self.init(snapshot, cache: TextCache(settings), limits: limits)
  }

  init(_ snapshot: PerformanceSnapshot, cache: TextCache, limits: Limits = .unconstrained) {
    let sections = cache.measure(snapshot)
    self.init(sections, settings: cache.settings, limits: limits)
  }

  private init(_ sections: [Section], settings: PerformanceOverlaySettings, limits: Limits) {
    self.sections = sections
    self.settings = settings
    self.limits = limits
    let geometry = Self.arrange(sections, settings: settings, limits: limits)
    self.geometry = geometry
    let size = geometry.size
    if size == .zero {
      fit = 1
    } else {
      let viewportFit = min(1, limits.size.width / size.width, limits.size.height / size.height)
      if let pixelScale = limits.pixelScale,
         ceil(ceil(size.width * viewportFit) * pixelScale) * ceil(ceil(size.height * viewportFit) * pixelScale) > Limits.maxPixelArea {
        // The frame rounds up once in points and again in physical pixels.
        let areaFit = sqrt(Limits.maxPixelArea / (size.width * size.height)) / pixelScale
        let integralSlack = (1 + 1 / pixelScale) / min(size.width, size.height)
        fit = min(viewportFit, max(0, areaFit - integralSlack))
      } else {
        fit = viewportFit
      }
    }
  }

  private static func arrange(_ sections: [Section], settings: PerformanceOverlaySettings, limits: Limits) -> Geometry {
    guard !sections.isEmpty else { return Geometry() }
    let graphHeight: CGFloat = settings.showGraph ? 44 * settings.size.scale : 0
    let graphWidth = (settings.graphSource == .both ? 200 : 154) * settings.size.scale
    let allFields = sections.flatMap(\.fields)
    let rowHeight = allFields.reduce(CGFloat(0)) { max($0, $1.name.size.height, $1.value.size.height) } + 1
    let widthLimit = max(graphWidth, limits.size.width - 2 * padding)
    var result = Geometry()

    func place(_ text: PerformanceText, x: CGFloat, y: CGFloat, height: CGFloat) {
      result.labels.append((text, CGRect(x: x, y: y, width: text.size.width + 3, height: height)))
    }

    if settings.layout == .column {
      let keyWidth = allFields.reduce(CGFloat(0)) { max($0, $1.name.size.width) }
      let valueWidth = allFields.reduce(68 * settings.size.scale) { max($0, $1.value.size.width) }
      let columnWidth = keyWidth + 10 + valueWidth + 3
      let gaps: CGFloat = 15
      let fixedHeight = sections.reduce(CGFloat(2 * padding + graphHeight + (graphHeight > 0 ? 6 : 0))) {
        $0 + $1.heading.size.height + 3 + sectionGap
      } - sectionGap
      let laneLimit = max(1, min(allFields.count, Int((widthLimit + gaps) / (columnWidth + gaps))))
      var lanes = 1
      while lanes < laneLimit {
        let rows = sections.reduce(0) { $0 + ($1.fields.count + lanes - 1) / lanes }
        if fixedHeight + CGFloat(rows) * rowHeight <= limits.size.height { break }
        lanes += 1
      }
      var y = padding
      var contentWidth: CGFloat = 0
      for section in sections {
        let headingHeight = section.heading.size.height + 3
        place(section.heading, x: padding, y: y, height: headingHeight)
        y += headingHeight
        let rows = (section.fields.count + lanes - 1) / lanes
        let columns = (section.fields.count + rows - 1) / rows
        for (index, field) in section.fields.enumerated() {
          let x = padding + CGFloat(index / rows) * (columnWidth + gaps)
          let line = y + CGFloat(index % rows) * rowHeight
          place(field.name, x: x, y: line, height: rowHeight)
          place(field.value, x: x + keyWidth + 10, y: line, height: rowHeight)
        }
        contentWidth = max(contentWidth, section.heading.size.width + 3,
                           CGFloat(columns) * (columnWidth + gaps) - gaps)
        y += CGFloat(rows) * rowHeight + sectionGap
      }
      y -= sectionGap
      if graphHeight > 0 {
        contentWidth = max(contentWidth, graphWidth)
        result.graph = CGRect(x: padding, y: y + 6, width: contentWidth, height: graphHeight)
        y += graphHeight + 6
      }
      result.size = CGSize(width: contentWidth + 2 * padding, height: y + padding)
    } else {
      // Keep short groups side by side. A wide group wraps its own fields
      // before advancing to the next group, so labels never intermingle.
      var x = padding, y = padding, rowBottom = padding, maxX = padding
      let right = padding + widthLimit
      let groupGap: CGFloat = 18, fieldGap: CGFloat = 14
      for section in sections {
        let headingHeight = section.heading.size.height + 3
        let headingWidth = section.heading.size.width + 3
        let widths = section.fields.map { $0.name.size.width + 6 + $0.value.size.width + 3 }
        let desiredWidth = max(headingWidth, widths.reduce(0, +) + fieldGap * CGFloat(widths.count - 1))
        if x > padding && x + desiredWidth > right {
          x = padding
          y = rowBottom + sectionGap
        }
        place(section.heading, x: x, y: y, height: headingHeight)
        var lineX = x, lineY = y + headingHeight
        var groupRight = x + headingWidth
        for (field, width) in zip(section.fields, widths) {
          if lineX > x && lineX + width > right {
            lineX = x
            lineY += rowHeight
          }
          place(field.name, x: lineX, y: lineY, height: rowHeight)
          place(field.value, x: lineX + field.name.size.width + 6, y: lineY, height: rowHeight)
          groupRight = max(groupRight, lineX + width)
          lineX += width + fieldGap
        }
        rowBottom = max(rowBottom, lineY + rowHeight)
        maxX = max(maxX, groupRight)
        x = groupRight + groupGap
      }
      if graphHeight > 0 {
        if x + graphWidth > right {
          x = padding
          y = rowBottom + sectionGap
        }
        result.graph = CGRect(x: x, y: y, width: graphWidth, height: graphHeight)
        maxX = max(maxX, x + graphWidth)
        rowBottom = max(rowBottom, y + graphHeight)
      }
      result.size = CGSize(width: maxX + padding, height: rowBottom + padding)
    }
    return result
  }

  var left: Bool { settings.corner == .topLeft || settings.corner == .bottomLeft }
  var top: Bool { settings.corner == .topLeft || settings.corner == .topRight }
  var size: CGSize {
    CGSize(width: min(limits.size.width, ceil(geometry.size.width * fit)),
           height: min(limits.size.height, ceil(geometry.size.height * fit)))
  }
  var labels: [Label] {
    let transform = CGAffineTransform(scaleX: fit, y: fit)
    return geometry.labels.map { Label(text: $0.0, rect: $0.1.applying(transform), scale: fit) }
  }
  var graphRect: CGRect? { geometry.graph?.applying(CGAffineTransform(scaleX: fit, y: fit)) }

  func draw(_ snapshot: PerformanceSnapshot, in bounds: CGRect, context: CGContext) {
    fillPerformanceRect(bounds, color: CGColor(gray: 0, alpha: settings.backgroundOpacity), radius: 6, context: context)
    for label in labels { label.text.draw(in: label.rect, scale: label.scale, context: context) }
    if let rect = graphRect {
      FrameTimeGraph.draw(FrameTimeGraph.series(snapshot, source: settings.graphSource), in: rect, context: context)
    }
  }

  @MainActor
  func presentLayer(_ snapshot: PerformanceSnapshot, outputWidth: Int, outputHeight: Int,
                    scale: CGFloat) -> PresentLayerPublisher.Layer? {
    guard InterfaceScale.densities.contains(scale) else { return nil }
    let limits = Limits.output(width: outputWidth, height: outputHeight, scale: scale)
    let panel = limits == self.limits ? self : PerformanceOSDLayout(sections, settings: settings, limits: limits)
    let width = Int(ceil(panel.size.width * scale)), height = Int(ceil(panel.size.height * scale))
    guard width <= 2048, height <= 2048, width * height <= 1024 * 1024,
      let raster = CanvasRaster(width: width, height: height) else { return nil }
    let bounds = CGRect(x: 0, y: 0, width: CGFloat(width) / scale, height: CGFloat(height) / scale)
    let context = raster.context
    context.translateBy(x: 0, y: CGFloat(height))
    context.scaleBy(x: scale, y: -scale)
    context.clear(bounds)
    panel.draw(snapshot, in: bounds, context: context)
    let margin = Int((Self.margin * scale).rounded())
    return .init(x: Int32(left ? margin : outputWidth - width - margin),
      y: Int32(top ? margin : outputHeight - height - margin),
      width: UInt32(width), height: UInt32(height),
      pixels: Data(bytes: raster.data, count: raster.bytesPerRow * raster.height))
  }
}

/// RivaTuner-style counters drawn above the game, inside Ready's window. It
/// never takes events: clicks and the pointer go to the game below.
final class PerformanceOSDView:NSView {
  private var settings=PerformanceOverlaySettings()
  private var snapshot=PerformanceSnapshot()
  private var observation:PerformanceObservation?
  private var settingsObserver:NSObjectProtocol?
  private var scaleObserver:NSObjectProtocol?
  /// The game's view has the window's points, so the counters scale here.
  /// A preview is part of Ready's page and already follows it.
  private var scale: CGFloat {
    guard fixedSettings == nil, let superview, superview.interfaceRoot == nil else { return 1 }
    return InterfaceScale.fitting(InterfaceScaleSettings.load().factor ?? 1, in: superview.bounds.size)
  }
  private var content: PerformanceOSDLayout?
  private var textCache: PerformanceOSDLayout.TextCache?
  private var verifyDrawing = ProcessInfo.processInfo.environment["READY_HUD_VERIFY"] == "1"

  override var isFlipped:Bool{true}
  override func hitTest(_ point:NSPoint)->NSView?{nil}
  override var acceptsFirstResponder:Bool{false}

  /// Fixed settings (previews); nil follows the saved ones.
  private let fixedSettings:PerformanceOverlaySettings?
  private let monitor:PerformanceMonitor
  init(settings:PerformanceOverlaySettings?=nil,monitor:PerformanceMonitor = .shared) {
    fixedSettings=settings
    self.monitor=monitor
    super.init(frame:.zero)
    wantsLayer=true;layer?.zPosition=10_000
    layerContentsRedrawPolicy = .onSetNeedsDisplay
    setAccessibilityElement(false)
    settingsObserver=NotificationCenter.default.addObserver(forName:PerformanceOverlaySettings.changed,object:nil,queue:.main){[weak self]_ in
      MainActor.assumeIsolated{self?.settingsChanged()}
    }
    scaleObserver=NotificationCenter.default.addObserver(forName:InterfaceScaleSettings.changed,object:nil,queue:.main){[weak self]_ in
      MainActor.assumeIsolated{self?.rebuild()}
    }
    settingsChanged()
  }
  required init?(coder:NSCoder){fatalError("init(coder:) is not used")}
  deinit {
    if let scaleObserver{NotificationCenter.default.removeObserver(scaleObserver)}
    if let settingsObserver{NotificationCenter.default.removeObserver(settingsObserver)}
    observation?.invalidate()
  }

  /// Shows SNAPSHOT now (previews; live views follow PerformanceMonitor).
  func show(_ snapshot:PerformanceSnapshot){self.snapshot=snapshot;rebuild()}

  /// Hidden while Ready's own overlay is open (its widget shows the same values).
  var suspended=false{didSet{updateVisibility()}}

  private func settingsChanged() {
    settings=fixedSettings ?? PerformanceOverlaySettings.load()
    textCache = PerformanceOSDLayout.TextCache(settings)
    updateVisibility()
  }
  private func updateVisibility() {
    let wanted=settings.showOnGame && !settings.sensors.isEmpty
    isHidden = !wanted || suspended
    // The readings go on behind Ready's overlay: a counter nobody asks for is
    // dropped by the engine, and it would come back seconds after the game does.
    if wanted, fixedSettings == nil, observation == nil {
      observation=monitor.observe{[weak self] snapshot in
        MainActor.assumeIsolated{self?.snapshot=snapshot;self?.rebuild()}
      }
    } else if !wanted {
      observation?.invalidate();observation=nil
    }
    rebuild()
  }

  override func viewDidMoveToSuperview(){super.viewDidMoveToSuperview();rebuild()}

  override func resize(withOldSuperviewSize oldSize: NSSize) {
    super.resize(withOldSuperviewSize: oldSize)
    rebuild()
  }

  private func rebuild() {
    guard !isHidden, let textCache else { return }
    let scale = scale
    let limits = superview.map { host in
      PerformanceOSDLayout.Limits(size: CGSize(width: max(1, floor(host.bounds.width / scale - 2 * PerformanceOSDLayout.margin)),
                                                height: max(1, floor(host.bounds.height / scale - 2 * PerformanceOSDLayout.margin))))
    } ?? .unconstrained
    content = PerformanceOSDLayout(snapshot, cache: textCache, limits: limits)
    place()
    needsDisplay = true
  }

  private func place() {
    guard let superview, let content else { return }
    let scale = scale
    let size = CGSize(width: content.size.width * scale, height: content.size.height * scale)
    let margin = PerformanceOSDLayout.margin * scale
    let bounds=superview.bounds
    let flipped=superview.isFlipped
    var origin=NSPoint.zero
    let left = content.left
    let top = content.top
    origin.x=left ? margin:bounds.width-size.width-margin
    let fromTop=margin,fromBottom=bounds.height-size.height-margin
    origin.y=top ? (flipped ? fromTop:fromBottom):(flipped ? fromBottom:fromTop)
    let frame=NSRect(origin:origin,size:size).integral
    if frame != self.frame{self.frame=frame}
    let points = CGSize(width: frame.width / scale, height: frame.height / scale)
    if points != self.bounds.size { setBoundsSize(points) }
    var mask:NSView.AutoresizingMask=[]
    mask.insert(left ? .maxXMargin:.minXMargin)
    mask.insert(top == flipped ? .maxYMargin:.minYMargin)
    autoresizingMask=mask
  }

  override func draw(_ dirtyRect: NSRect) {
    if let context = NSGraphicsContext.current?.cgContext {
      content?.draw(snapshot, in: bounds, context: context)
    }
    if verifyDrawing, !isHidden, window != nil, let fps = snapshot.values["fps"], fps > 0,
       let total = snapshot.values["frames"], total >= 120 {
      let shown = snapshot.values["stream.fps"].map { String(format:"%.1f", $0) } ?? "n/a"
      let gpu = snapshot.values["gpu.load"].map { String(format:"%.0f", $0) } ?? "n/a"
      let encode = snapshot.values["stream.encode"].map { String(format:"%.3f", $0) } ?? "n/a"
      let missed = snapshot.values["stream.unshown"].map { String(Int($0)) } ?? "n/a"
      let paired = content?.settings.sensors.contains("stream.fps") == true
      verifyDrawing = false
      FileHandle.standardError.write(Data("READY_HUD drawn=1 frames=\(Int(total)) fps=\(Int(fps)) display_fps=\(shown) gpu=\(gpu) encode_ms=\(encode) unshown=\(missed) paired=\(paired)\n".utf8))
    }
  }
}

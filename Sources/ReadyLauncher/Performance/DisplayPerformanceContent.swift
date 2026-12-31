// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore

struct PerformanceWidgetLayout {
  static let graphHeight: CGFloat = 64
  static let titleRect = CGRect(x: 0, y: 0, width: 0, height: 22)
  static let subtitleRect = CGRect(x: 0, y: 24, width: 0, height: 18)
  static let emptyGraphCaption = loc("Grafico del frametime: nessun frame ancora")
  static let subtitleColor = CGColor(gray: 0.65, alpha: 1)

  struct Tile {
    let sensor: PerformanceSensor
    let frame: CGRect
    var label: CGRect { CGRect(x: frame.minX + 10, y: frame.minY + 6, width: frame.width - 20, height: 26) }
    var value: CGRect { CGRect(x: frame.minX + 10, y: frame.minY + 33, width: frame.width - 20, height: 24) }
  }

  struct Section {
    let title: String
    let color: CGColor
    let header: CGRect
    let rule: CGRect
    let tiles: [Tile]
  }

  let groups: [Section]
  let graph: CGRect?
  let bottom: CGFloat

  init(width: CGFloat, sections: [PerformanceSensorSection], showGraph: Bool) {
    let available = max(0, width)
    let gap: CGFloat = 10
    let tileHeight: CGFloat = 62
    let columns = max(1, Int((available + gap) / (180 + gap)))
    let tileWidth = min(235, (available - CGFloat(columns - 1) * gap) / CGFloat(columns))
    let gridWidth = tileWidth * CGFloat(columns) + CGFloat(columns - 1) * gap
    var y: CGFloat = 50
    groups = sections.map { section in
      let header = CGRect(x: 0, y: y, width: gridWidth, height: 19)
      let rule = CGRect(x: 0, y: header.maxY + 2, width: gridWidth, height: 1)
      let top = rule.maxY + 7
      let tiles = section.sensors.enumerated().map { index, sensor in
        Tile(sensor: sensor, frame: CGRect(x: CGFloat(index % columns) * (tileWidth + gap),
          y: top + CGFloat(index / columns) * (tileHeight + gap), width: tileWidth, height: tileHeight))
      }
      y = (tiles.last?.frame.maxY ?? top) + 13
      return Section(title: section.title, color: section.group.tint.cgColor, header: header, rule: rule, tiles: tiles)
    }
    graph = showGraph ? CGRect(x: 0, y: y, width: gridWidth, height: Self.graphHeight) : nil
    bottom = graph?.maxY ?? y
  }

  static func subtitle(_ snapshot: PerformanceSnapshot) -> String {
    var parts = [String]()
    if let profile = snapshot.gpuProfile, !profile.driver.isEmpty { parts.append(loc("Driver %1$@", profile.driver)) }
    if snapshot.outputTimeMissing { parts.append(loc("Tempi di uscita Metal non disponibili")) }
    if let frames = snapshot.values["frames"], frames > 0 { parts.append(loc("%1$@ frame", "\(Int(frames))")) }
    return parts.isEmpty ? loc("In attesa dei dati del motore…") : parts.joined(separator: " · ")
  }
}

/// Geometry and formatted telemetry for Qt's native scene graph. The Mac
/// renderer uses the same graph scaling, sensor groups and panel geometry.
struct DisplayPerformanceContent: Encodable {
  struct Rect: Encodable {
    let x: CGFloat, y: CGFloat, width: CGFloat, height: CGFloat
    init(_ rect: CGRect) {
      x = rect.minX; y = rect.minY; width = rect.width; height = rect.height
    }
  }

  struct Text: Encodable {
    let title: String
    let rect: Rect
    let fontSize: CGFloat
    let color: String
    let weight: String
    let digits: Bool

    init(_ title: String, _ rect: CGRect, size: CGFloat, color: CGColor,
         weight: String = "normal", digits: Bool = false) {
      self.title = title
      self.rect = Rect(rect)
      fontSize = size
      self.color = DisplayPerformanceContent.color(color)
      self.weight = weight
      self.digits = digits
    }
  }

  struct Tile: Encodable {
    let rect: Rect
    let label: Text
    let value: Text
  }

  struct Rule: Encodable {
    let rect: Rect
    let color: String
  }

  struct Graph: Encodable {
    struct Series: Encodable {
      let heights: [Double]
      let positions: [Double]
      let color: String
    }
    let rect: Rect
    let lines: [Series]
    let label: String
    let lineWidth: CGFloat
    let empty: Bool

    init(_ data: [FrameTimeGraph.Series], rect: CGRect, lineWidth: CGFloat, showEmpty: Bool) {
      self.rect = Rect(rect)
      let plot = FrameTimeGraph.plot(data, width: rect.width)
      label = plot?.caption ?? ""
      lines = plot?.series.map { Series(heights: $0.heights, positions: $0.positions,
                                       color: DisplayPerformanceContent.color($0.color.cgColor)) } ?? []
      empty = showEmpty && plot == nil
      self.lineWidth = lineWidth
    }
  }

  struct Widget: Encodable {
    let title: Text
    let subtitle: Text
    let headings: [Text]
    let rules: [Rule]
    let tiles: [Tile]
    let graph: Graph?
  }

  struct OSD: Encodable {
    let width: CGFloat
    let height: CGFloat
    let margin: CGFloat
    let left: Bool
    let top: Bool
    let opacity: Double
    let labels: [Text]
    let graph: Graph?
  }

  let schema = 1
  let widget: Widget?
  let osd: OSD?

  init(_ snapshot: PerformanceSnapshot, settings: PerformanceOverlaySettings, widgetWidth: CGFloat?,
       hudScale: CGFloat = 1, compact: Bool = false) {
    let visible = settings.visible(in: snapshot)
    let data = FrameTimeGraph.series(snapshot, source: visible.graphSource)
    let white = CGColor(gray: 1, alpha: 1)
    widget = widgetWidth.map { width in
      if compact {
        let metrics = SessionMetrics(snapshot, width: width)
        let labels = metrics.labels.map { label in
          Text(label.title, label.frame, size: label.style.size, color: label.color,
               weight: label.style.weight.rawValue, digits: label.style.digits)
        }
        return Widget(title: labels[0], subtitle: labels[1], headings: Array(labels.dropFirst(2)),
                      rules: metrics.bars.map { Rule(rect: Rect($0.frame), color: Self.color($0.color)) },
                      tiles: [], graph: nil)
      }
      let layout = PerformanceWidgetLayout(width: width, sections: snapshot.selectedSensorSections(settings), showGraph: visible.showGraph)
      let groups = layout.groups
      var title = PerformanceWidgetLayout.titleRect, subtitle = PerformanceWidgetLayout.subtitleRect
      title.size.width = width
      subtitle.size.width = width
      return Widget(title: Text(loc("Prestazioni"), title, size: 16, color: white, weight: "semibold"),
        subtitle: Text(PerformanceWidgetLayout.subtitle(snapshot), subtitle, size: 12, color: PerformanceWidgetLayout.subtitleColor),
        headings: groups.map { Text($0.title, $0.header, size: 13, color: $0.color, weight: "bold") },
        rules: groups.map { Rule(rect: Rect($0.rule), color: Self.color($0.color.copy(alpha: 0.3) ?? $0.color)) },
        tiles: groups.flatMap { group in group.tiles.map { tile in
          Tile(rect: Rect(tile.frame), label: Text(tile.sensor.title, tile.label, size: 11, color: white.copy(alpha: 0.72) ?? white),
            value: Text(tile.sensor.format(snapshot), tile.value, size: 20, color: white, weight: "semibold", digits: true))
        } }, graph: layout.graph.map { Graph(data, rect: $0, lineWidth: 1.5, showEmpty: true) })
    }
    if settings.showOnGame, !visible.sensors.isEmpty {
      let limits = PerformanceOSDLayout.Limits.output(width: Int(snapshot.streamInfo.outputWidth),
        height: Int(snapshot.streamInfo.outputHeight), scale: hudScale)
      let layout = PerformanceOSDLayout(snapshot, settings: settings, limits: limits)
      let labels = layout.labels.map { element in
        Text(element.text.string, element.rect, size: element.fontSize, color: element.text.color,
             weight: element.text.style.weight.rawValue, digits: element.text.style.digits)
      }
      osd = labels.isEmpty ? nil : OSD(width: layout.size.width, height: layout.size.height, margin: PerformanceOSDLayout.margin,
        left: layout.left, top: layout.top, opacity: settings.backgroundOpacity, labels: labels,
        graph: layout.graphRect.map { Graph(data, rect: $0, lineWidth: 1.2, showEmpty: false) })
    } else {
      osd = nil
    }
  }

  private static func color(_ color: CGColor) -> String {
    String(format: "#%08x", performanceARGB(color))
  }
}

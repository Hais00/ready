// SPDX-License-Identifier: GPL-3.0-only
import CoreGraphics
import ReadyHostedView

/// One panel per observation on the serial telemetry queue. The native
/// consumer must finish reading the borrowed spans before the call returns.
final class ResidentHUDPanel {
  private let cache: PerformanceOSDLayout.TextCache
  private var labels = [ReadyHUDLabel]()
  private var pool = [UInt8]()
  private var points = [ReadyHUDPoint]()

  init(_ settings: PerformanceOverlaySettings) {
    cache = PerformanceOSDLayout.TextCache(settings)
    labels.reserveCapacity(settings.sensors.count * 2 + PerformanceSensorGroup.allCases.count)
    pool.reserveCapacity(512)
    points.reserveCapacity(512)
  }

  private func box(_ rect: CGRect) -> ReadyHUDBox {
    ReadyHUDBox(x: rect.minX, y: rect.minY, width: rect.width, height: rect.height)
  }

  func hasContent(_ snapshot: PerformanceSnapshot) -> Bool {
    cache.hasContent(snapshot)
  }

  func withModel(_ snapshot: PerformanceSnapshot, scale: CGFloat = 1,
                 _ submit: (UnsafePointer<ReadyHUDModel>) -> Bool) -> Bool {
    guard hasContent(snapshot), cache.settings.showOnGame else { return false }
    let settings = cache.settings
    labels.removeAll(keepingCapacity: true)
    pool.removeAll(keepingCapacity: true)
    points.removeAll(keepingCapacity: true)
    let limits = PerformanceOSDLayout.Limits.output(width: Int(snapshot.streamInfo.outputWidth),
      height: Int(snapshot.streamInfo.outputHeight), scale: scale)
    let layout = PerformanceOSDLayout(snapshot, cache: cache, limits: limits)
    var m = ReadyHUDModel()
    m.size = UInt32(MemoryLayout<ReadyHUDModel>.size)
    m.width = layout.size.width
    m.height = layout.size.height
    m.left = layout.left ? 1 : 0
    m.top = layout.top ? 1 : 0
    m.margin = PerformanceOSDLayout.margin
    m.opacity = settings.backgroundOpacity
    let fields = layout.labels
    guard fields.count <= 512 else { return false }
    for label in fields {
      let start = pool.count
      pool.append(contentsOf: label.text.string.utf8)
      guard pool.count <= 256 * 1024 else { return false }
      let style = label.text.style
      labels.append(ReadyHUDLabel(box: box(label.rect), fontSize: label.fontSize,
        offset: UInt32(start), length: UInt32(pool.count - start), color: label.text.argb,
        digits: style.digits ? 1 : 0, weight: style.weight.native))
    }
    if let rect = layout.graphRect,
       let plot = FrameTimeGraph.plot(FrameTimeGraph.series(snapshot, source: settings.graphSource), width: rect.width) {
      m.graph = box(rect)
      m.lineWidth = 1.2
      m.caption = UInt32(pool.count)
      pool.append(contentsOf: plot.caption.utf8)
      guard pool.count <= 256 * 1024, plot.series.count <= 2 else { return false }
      m.captionBytes = UInt32(pool.count) - m.caption
      for (i, line) in plot.series.enumerated() {
        guard line.heights.count == line.positions.count, line.heights.count <= 4096 else { return false }
        let color = performanceARGB(line.color.cgColor)
        if i == 0 { m.firstColor = color; m.firstCount = UInt32(line.heights.count) }
        else { m.secondColor = color; m.secondCount = UInt32(line.heights.count) }
        for j in line.positions.indices {
          points.append(ReadyHUDPoint(position: line.positions[j], height: line.heights[j]))
        }
      }
    }
    return labels.withUnsafeBufferPointer { fields in
      pool.withUnsafeBufferPointer { bytes in
        points.withUnsafeBufferPointer { trace in
          m.labels = fields.baseAddress
          m.labelCount = UInt32(fields.count)
          m.text = bytes.baseAddress
          m.textBytes = UInt32(bytes.count)
          m.points = trace.baseAddress
          return submit(&m)
        }
      }
    }
  }
}

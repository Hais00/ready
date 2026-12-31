// SPDX-License-Identifier: GPL-3.0-only
import Foundation

/// Same units and series as the standalone diagnostic workbook. Only the current
/// seconds retain frame-level data in memory. Long runs keep one row per second.
struct FrameMeasurementReport {
  private struct Bucket {
    var intervals = [Double]()
    var latency = [Double]()
    var samples = [MeasurementSample]()
    var interrupted = false
  }

  private struct Peak: Encodable {
    let t, start, ms: Double
  }

  private struct Record: Encodable {
    let t: Int
    let fps, output: Int?
    let ms, max: Double?
    let stutter: Int
    let flip, cpu, hot, gpu, clock, temp, power, vram, mem, pageins, reads, writes: Double?
    let dx, nv, pressure: Double?
    static let header = "t,fps,output,ms,max,stutter,flip,cpu,hot,gpu,clock,temp,power,vram,mem,pageins,reads,writes,dx,nv,pressure\n"
    var csv: String {
      let counters = [flip, cpu, hot, gpu, clock, temp, power, vram, mem, pageins, reads, writes, dx, nv, pressure]
      let remaining = counters.map { $0.map { String($0) } ?? "" }
      let first = [String(t), fps.map(String.init) ?? "", output.map(String.init) ?? "",
                   ms.map { String($0) } ?? "", max.map { String($0) } ?? "", String(stutter)]
      return (first + remaining).joined(separator: ",") + "\n"
    }
  }

  private struct Period: Encodable {
    let start, end: Int
    let base: Double
    let floor: Int
    let med, max, hot, gpu: Double?
    let changed: Bool
  }

  private struct Summary: Encodable {
    var frame_count = 0, display_count = 0, spikes = 0, hitches = 0, changes = 0, late = 0
    var seconds = 0.0, hz = 0.0
    var baseline: Double?
    var gpu = false, threads = false
    var missed: UInt64 = 0, missed_flips: UInt64 = 0
    var w: UInt32 = 0, h: UInt32 = 0, transport: UInt32 = 0
  }

  private struct Payload: Encodable {
    let summary: Summary
    let records: [Record]
    let periods: [Period]
    let peaks: [Peak]
  }

  private var pending = [Int: Bucket]()
  private var rows = [Record]()
  private var summary = Summary()
  private var peaks = [Peak]()
  private var last: UInt64?
  private var segment = 0
  private static func median(_ values: [Double]) -> Double? {
    guard !values.isEmpty else { return nil }
    let a = values.sorted()
    return (a[(a.count - 1) / 2] + a[a.count / 2]) / 2
  }

  mutating func add(_ sample: MeasurementSample, frames: [UInt64], screen: [UInt64]) {
    let sec = Int(sample.time / 1000)
    let mid = max(rows.count, Int((sample.time - sample.window / 2) / 1000))
    let changed = segment != 0 && sample.segment != segment
    if changed || sample.missed != summary.missed || sample.missedFlips != summary.missed_flips {
      last = nil
      for i in rows.count...max(sec, rows.count) { pending[i, default: Bucket()].interrupted = true }
    }
    if changed { summary.changes += 1 }
    segment = sample.segment
    summary.seconds = sample.time / 1000
    summary.frame_count += frames.count
    summary.display_count += screen.count / 2
    summary.missed = sample.missed
    summary.missed_flips = sample.missedFlips
    summary.w = max(summary.w, sample.info.source_width)
    summary.h = max(summary.h, sample.info.source_height)
    summary.transport = max(summary.transport, sample.info.transport)
    if sample.info.refresh_hz.isFinite { summary.hz = max(summary.hz, sample.info.refresh_hz) }
    summary.gpu = summary.gpu || sample.gpu[0] >= 0
    summary.threads = summary.threads || sample.cpu[1] >= 0
    for frame in frames {
      defer { last = frame }
      guard let previous = last, frame > previous else { continue }
      let ms = Double(frame - previous) / 1000
      let index = max(rows.count, Int(frame / 1_000_000))
      pending[index, default: Bucket()].intervals.append(ms)
      if ms >= 100 { summary.hitches += 1 }
      if ms >= 12 {
        summary.spikes += 1
        if peaks.count < 100 || ms > (peaks.last?.ms ?? 0) {
          peaks.append(Peak(t: Double(frame) / 1e6, start: Double(previous) / 1e6, ms: ms))
          peaks.sort { $0.ms > $1.ms }
          if peaks.count > 100 { peaks.removeLast() }
        }
      }
    }
    for i in stride(from: 0, to: screen.count, by: 2) {
      let index = max(rows.count, Int(screen[i] / 1_000_000))
      pending[index, default: Bucket()].latency.append(Double(screen[i + 1]) / 1000)
    }
    pending[mid, default: Bucket()].samples.append(sample)
    // A display completion can arrive after the second it belongs to.
    while rows.count + 1 < sec { seal() }
  }

  private mutating func seal() {
    let index = rows.count
    let bucket = pending.removeValue(forKey: index) ?? Bucket()
    let complete = index != 0 && Double(index + 1) <= summary.seconds && !bucket.interrupted
    if bucket.samples.contains(where: { $0.window > 400 }) { summary.late += 1 }
    func values(_ get: (MeasurementSample) -> Double) -> [Double] {
      bucket.samples.map(get).filter { $0.isFinite && $0 >= 0 }
    }
    func sum(_ get: (MeasurementSample) -> Double) -> Double? {
      let series = values(get)
      return series.isEmpty ? nil : series.reduce(0, +)
    }
    let intervals = bucket.intervals
    let record = Record(t: index, fps: complete ? intervals.count : nil,
      output: complete && summary.display_count > 0 ? bucket.latency.count : nil,
      ms: Self.median(intervals), max: intervals.max(), stutter: intervals.filter { $0 >= 12 }.count,
      flip: Self.median(bucket.latency.filter { $0 > 0 }), cpu: Self.median(values { $0.cpu[0] }),
      hot: values { $0.cpu[1] }.max(), gpu: Self.median(values { $0.gpu[0] }),
      clock: Self.median(values { $0.gpu[1] }), temp: Self.median(values { $0.gpu[2] }),
      power: Self.median(values { $0.gpu[3] }), vram: Self.median(values { $0.gpu[4] }),
      mem: Self.median(values { $0.cpu[3] }), pageins: sum { $0.cpu[4] },
      reads: sum { $0.cpu[5] }, writes: sum { $0.cpu[6] }, dx: values { Double($0.dxvk) }.max(),
      nv: values { Double($0.nvidia) }.max(), pressure: values { Double($0.pressure) }.max())
    rows.append(record)
  }

  private func periods() -> [Period] {
    var result = [Period](), recent = [Double](), low = [Record]()
    var reference = 0.0
    func finish() {
      if low.count >= 2, let first = low.first, let last = low.last, let floor = low.compactMap(\.fps).min() {
        result.append(Period(start: first.t, end: last.t + 1, base: reference, floor: floor,
          med: Self.median(low.compactMap(\.ms)), max: low.compactMap(\.max).max(),
          hot: low.compactMap(\.hot).max(), gpu: Self.median(low.compactMap(\.gpu)),
          changed: low.contains { $0.dx == 1 || $0.nv == 1 }))
      }
      low.removeAll(keepingCapacity: true)
    }
    for row in rows {
      guard let fps = row.fps else { finish(); recent.removeAll(); continue }
      if low.isEmpty { reference = recent.count >= 3 ? Self.median(recent) ?? 0 : 0 }
      if reference >= 60 && Double(fps) <= 0.75 * reference { low.append(row) }
      else { finish() }
      recent.append(Double(fps))
      if recent.count > 12 { recent.removeFirst() }
    }
    finish()
    return result
  }

  mutating func save(at folder: URL, template: URL) throws {
    while rows.count < max(1, Int(ceil(summary.seconds))) { seal() }
    var csv = Record.header
    for row in rows { csv += row.csv }
    try Data(csv.utf8).write(to: folder.appendingPathComponent("secondi.csv"), options: .atomic)
    // The local workbook supplies the view. Ready neither executes it nor opens a browser.
    let marker = "/*DATA*/null"
    let attributes = try template.resourceValues(forKeys: [.isRegularFileKey, .fileSizeKey])
    guard attributes.isRegularFile == true, (attributes.fileSize ?? Int.max) < 1_048_576,
          template.resolvingSymlinksInPath().path == template.path else { throw CocoaError(.fileReadUnknown) }
    var page = try String(contentsOf: template, encoding: .utf8)
    guard let range = page.range(of: marker) else { throw CocoaError(.fileReadCorruptFile) }
    summary.baseline = Self.median(rows.compactMap { $0.fps.map(Double.init) })
    let payload = Payload(summary: summary, records: rows, periods: periods(), peaks: peaks)
    page.replaceSubrange(range, with: String(decoding: try JSONEncoder().encode(payload), as: UTF8.self))
    try Data(page.utf8).write(to: folder.appendingPathComponent("Rapporto.html"), options: .atomic)
  }
}

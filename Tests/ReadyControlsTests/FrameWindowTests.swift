// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import Darwin
import ReadyTelemetry
import XCTest
@testable import ReadyLauncher

final class FrameWindowTests: XCTestCase {
  func testExpiryAndSessionAreIndependent() throws {
    var stats = FrameStatistics()
    var time: UInt64 = 10
    stats.add(time)
    for i in 1...1200 {
      time += i == 50 ? 100_000_000 : 10_000_000
      stats.add(time)
    }
    XCTAssertEqual(stats.liveLow(at: time), 100)
    XCTAssertEqual(try XCTUnwrap(stats.low(0.01)), 12000 / 210, accuracy: 0.0001)
    XCTAssertLessThan(try XCTUnwrap(stats.low(0.001)), 20)
    XCTAssertEqual(stats.minimumFPS, 91)
    XCTAssertEqual(stats.maximumFPS, 100)
    XCTAssertEqual(stats.stutters, 1)
    XCTAssertEqual(stats.graph(at: time).count, 100)
    XCTAssertNil(stats.liveLow(at: time + 1_000_000_000))
    XCTAssertTrue(stats.graph(at: time + 1_000_000_000).isEmpty)
    stats.reset()
    XCTAssertNil(stats.liveLow(at: time))
    XCTAssertEqual(stats.stutters, 0)
    XCTAssertTrue(stats.minimumFPS.isNaN)
  }

  func testLiveTailUsesElapsedTimeAndRoundsUp() throws {
    var stats = FrameStatistics()
    var time: UInt64 = 1
    stats.add(time)
    for i in 0..<101 {
      time += i == 0 ? 50_000_000 : (i == 1 ? 40_000_000 : 10_000_000)
      stats.add(time)
    }
    XCTAssertEqual(try XCTUnwrap(stats.liveLow(at: time)), 1000 / 45, accuracy: 0.0001)
    stats.add(time + 1, gap: true)
    XCTAssertNil(stats.liveLow(at: time + 1))
    stats.add(time + 5_000_001)
    XCTAssertEqual(stats.liveLow(at: time + 5_000_001), 200)
  }

  func testLiveLowMatchesFullSortAtWindowAndHeapBoundaries() throws {
    var stats = FrameStatistics()
    var t: UInt64 = 10
    var seq: UInt64 = 123
    var inputs = [(end: UInt64, ms: Double)]()
    stats.add(t)
    for i in 1...12600 {
      seq = seq &* 6364136223846793005 &+ 1442695040888963407
      let ns: UInt64
      switch i {
      case 1...200: ns = 3_000_000  // All ties, including the 100 -> 101 boundary.
      case 201...900: ns = UInt64(i * 5000) // Monotonic, worst case for root replacements.
      case 901...1600: ns = UInt64((1800 - i) * 5000)
      default: ns = i.isMultiple(of: 97) ? 41_500_000 : 2_500_000 + ((seq >> 32) % 530_000)
      }
      t += ns
      stats.add(t)
      inputs.append((t, Double(ns) * 1e-6))
      if [1, 99, 100, 101, 200, 201, 299, 300, 301, 900, 1600].contains(i) || i.isMultiple(of: 137) {
        for now in [t, t + 450_000_000] {
          let sorted = inputs.filter { now - $0.end < 10 * FrameStatistics.second }.map(\.ms).sorted(by: >)
          let k = (sorted.count + 99) / 100
          let expected = 1000 * Double(k) / sorted.prefix(k).reduce(0, +)
          XCTAssertEqual(try XCTUnwrap(stats.liveLow(at: now)).bitPattern, expected.bitPattern,
                         "interval \(i), retained \(k)")
        }
      }
    }
    XCTAssertNil(stats.liveLow(at: t + FrameStatistics.second))
    stats.add(t + 1, gap: true)
    XCTAssertNil(stats.liveLow(at: t + 1))
  }

  func testGraphHasOneClockAndPreservesPeakAndLatest() throws {
    let end: UInt64 = 11_000_000_000
    var game = FrameStatistics(), out = FrameStatistics()
    for i in 0...500 { game.add(end - UInt64(500 - i) * 2_000_000) }
    for i in 0...100 { out.add(end - UInt64(100 - i) * 10_000_000 - 2_000_000) }
    var snap = PerformanceSnapshot()
    snap.graphEnd = end
    snap.frameTimes = game.graph(at: end)
    snap.streamFrameTimes = out.graph(at: end)
    snap.values["frametime"] = game.lastFrameTime
    snap.values["stream.frametime"] = out.lastFrameTime
    let traces = FrameTimeGraph.series(snap, source: .both)
    for width: CGFloat in [100, 400] {
      let plot = try XCTUnwrap(FrameTimeGraph.plot(traces, width: width))
      XCTAssertEqual(plot.series.count, 2)
      XCTAssertEqual(try XCTUnwrap(plot.series[0].positions.last), 1)
      XCTAssertEqual(try XCTUnwrap(plot.series[1].positions.last), 0.998, accuracy: 0.00001)
      for (i,key) in ["frametime","stream.frametime"].enumerated() {
        let value = try XCTUnwrap(snap.values[key])
        XCTAssertEqual(try XCTUnwrap(plot.series[i].heights.last) * plot.ceiling, value, accuracy: 1e-8)
        XCTAssertTrue(plot.caption.contains(PerformanceSensor.number(value, decimals: 2)))
      }
      let qt = DisplayPerformanceContent.Graph(traces, rect: NSRect(x:0,y:0,width:width,height:42),
                                               lineWidth: 1.2, showEmpty: true)
      XCTAssertEqual(qt.label, plot.caption)
      XCTAssertEqual(qt.lines.last?.positions, plot.series.last?.positions)
      XCTAssertEqual(qt.lines.first?.heights, plot.series.first?.heights)
    }
    snap.frameTimes[250] = FrameSample(end: snap.frameTimes[250].end, ms: 73)
    let plot = try XCTUnwrap(FrameTimeGraph.plot(FrameTimeGraph.series(snap, source: .game), width: 70))
    XCTAssertEqual(try XCTUnwrap(plot.series[0].heights.max()) * plot.ceiling, 73, accuracy: 1e-8)
    XCTAssertGreaterThan(plot.ceiling, 73)
    XCTAssertEqual(try XCTUnwrap(plot.series[0].heights.last) * plot.ceiling, 2, accuracy: 1e-8)
  }

  func testDualTraceLegendFitsNarrowPreview() throws {
    let raster = try XCTUnwrap(CanvasRaster(width: 720, height: 200))
    let trace = [FrameSample(end: 1_000_000_000, ms: 123.45)]
    var snapshot = PerformanceSnapshot()
    snapshot.frameTimes = trace
    snapshot.streamFrameTimes = trace
    snapshot.graphEnd = trace[0].end
    let series = FrameTimeGraph.series(snapshot, source: .both)
    for width: CGFloat in [86, 102, 200] {
      let rect = CGRect(x: 86, y: 12, width: width, height: 24)
      raster.draw(logicalSize: CGSize(width: 360, height: 100), scale: 2) { context in
        context.clear(CGRect(x: 0, y: 0, width: 360, height: 100))
        FrameTimeGraph.draw(series, in: rect, context: context)
      }
      // Inspect the upper band away from the single marker at the right edge.
      let pixels = raster.data.assumingMemoryBound(to: UInt8.self)
      var left = raster.width, right = -1
      for y in 24..<44 {
        for x in 0..<raster.width where pixels[y * raster.bytesPerRow + x * 4 + 3] > 48 {
          left = min(left, x)
          right = max(right, x)
        }
      }
      XCTAssertGreaterThanOrEqual(left, Int(rect.minX * 2))
      XCTAssertLessThan(left, Int(rect.midX * 2))
      XCTAssertGreaterThan(right, Int(rect.midX * 2))
      XCTAssertLessThan(right, Int(rect.maxX * 2))
    }
  }

  func testMetalOrderingAndIndependentGPUClock() throws {
    let session = try XCTUnwrap(GameTelemetrySession(sessionID: UUID()))
    defer { session.close() }
    session.useResidentCounters()
    let writer = try XCTUnwrap(ready_telemetry_writer_open(session.path))
    defer { ready_telemetry_writer_close(writer) }
    var settings = PerformanceOverlaySettings()
    settings.sensors = ["fps", "frametime.gpu"]
    session.updateSensors(settings)
    XCTAssertEqual(writer.pointee.gpu_frame_enabled, 1)
    XCTAssertEqual(writer.pointee.sensor_mode, 1)
    let now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW)
    var info = ReadyTelemetryStreamInfo()
    info.transport = READY_STREAM_PYROWAVE.rawValue
    ready_telemetry_publish_stream_info(writer, &info)
    for i in 0...3 { ready_telemetry_record_frame(writer, now - UInt64(3 - i) * 4_000_000) }
    for i in [3, 1, 2, 0] {
      var frame = ReadyTelemetryStreamFrame()
      frame.shown_ns = now - UInt64(i) * 7_000_000
      ready_telemetry_metal_result(writer, &frame)
    }
    ready_telemetry_record_gpu_frame(writer, now, 3_750_000)
    var result = PerformanceSnapshot()
    session.update(&result)
    XCTAssertEqual(result.values["frametime"], 4)
    XCTAssertEqual(result.values["stream.frametime"], 7)
    XCTAssertEqual(result.values["stream.liveLow1"] ?? 0, 1000 / 7, accuracy: 0.001)
    XCTAssertEqual(result.values["frametime.gpu"], 3.75)
    XCTAssertEqual(result.streamFrameTimes.map(\.ms), [7,7,7])
    XCTAssertEqual(result.values["stream.late"], 0)
    var delayed = ReadyTelemetryStreamFrame()
    delayed.shown_ns = now - 1
    ready_telemetry_metal_result(writer, &delayed)
    session.update(&result)
    XCTAssertEqual(result.values["stream.late"], 1)
    XCTAssertEqual(result.values["stream.unshown"], 0)
    session.resetStatistics()
    ready_telemetry_record_gpu_frame(writer, now, 100_000_000)
    var fresh = PerformanceSnapshot()
    session.update(&fresh)
    XCTAssertNil(fresh.values["frametime.gpu"])
    XCTAssertNil(fresh.values["fps.liveLow1"])
  }
}

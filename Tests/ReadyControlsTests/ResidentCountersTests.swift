// SPDX-License-Identifier: GPL-3.0-only
import Darwin
import Foundation
import ReadyTelemetry
import XCTest
@testable import ReadyLauncher

final class ResidentCountersTests: XCTestCase {
  func testSeparateProducerAndWindowRings() throws {
    let session = try XCTUnwrap(GameTelemetrySession(sessionID: UUID()))
    defer { session.close() }
    session.useResidentCounters()
    let writer = try XCTUnwrap(ready_telemetry_writer_open(session.path))
    defer { ready_telemetry_writer_close(writer) }
    var info = ReadyTelemetryStreamInfo()
    info.transport = READY_STREAM_PYROWAVE.rawValue
    info.output_width = 3840
    info.output_height = 2160
    info.chroma = 444
    info.refresh_hz = 144
    ready_telemetry_publish_stream_info(writer, &info)
    let start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - 5_000_000_000
    for i in 0...1000 {
      let stamp = start + UInt64(i) * 5_000_000
      ready_telemetry_record_frame(writer, stamp)
      if i.isMultiple(of: 2) {
        var stream = ReadyTelemetryStreamFrame()
        stream.shown_ns = stamp
        stream.bytes = 100000
        ready_telemetry_record_stream(writer, &stream)
      }
      if i == 600 { session.collectFrames() } // The HUD was hidden.
    }
    var result = PerformanceSnapshot()
    session.update(&result)
    XCTAssertEqual(result.values["frames"], 1001)
    XCTAssertEqual(result.values["fps"], 200)
    XCTAssertEqual(result.values["stream.fps"], 100)
    XCTAssertEqual(result.values["stream.bitrate"], 80)
    XCTAssertEqual(result.texts["stream.resolution"], "3840×2160 4:4:4")
    XCTAssertEqual(result.values["fps.low1"] ?? 0, 200, accuracy: 1.1)
    XCTAssertEqual(result.values["frametime.p99"] ?? 0, 5, accuracy: 0.05)
    session.resetStatistics()
    var reset = PerformanceSnapshot()
    session.update(&reset)
    XCTAssertEqual(reset.values["frames"], 0)
    XCTAssertNil(reset.values["fps"])
    XCTAssertNil(reset.values["stream.fps"])
  }

  func testExplicitDropAndPendingAreDistinct() throws {
    let session = try XCTUnwrap(GameTelemetrySession(sessionID: UUID()))
    defer { session.close() }
    let writer = try XCTUnwrap(LinuxAppleFrameWriter(path: session.path))
    let start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - 100_000_000
    for i in 0..<4 { writer.accept(start + UInt64(i) * 5_000_000) }
    writer.display(start + 10_000_000)
    writer.display(0)
    writer.display(start + 20_000_000)
    var result = PerformanceSnapshot()
    session.update(&result)
    XCTAssertEqual(result.values["frames"], 4)
    XCTAssertEqual(session.streamFrameCount(), 2)
    XCTAssertEqual(session.drawnFrameCount(), 3)
    XCTAssertEqual(result.values["stream.unshown"], 1)
    session.resetStatistics()
    session.update(&result)
    XCTAssertEqual(result.values["stream.unshown"], 0)
  }

  /// A virtual or remote display never says when a frame was shown. The drawn
  /// frames still count, or Ready would cover a running game for ever.
  func testFramesWithoutAPresentationTimeAreDrawn() throws {
    let session = try XCTUnwrap(GameTelemetrySession(sessionID: UUID()))
    defer { session.close() }
    let writer = try XCTUnwrap(LinuxAppleFrameWriter(path: session.path))
    XCTAssertEqual(session.drawnFrameCount(), 0)
    let start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - 1_000_000_000
    for i in 0..<30 {
      writer.accept(start + UInt64(i) * 16_000_000)
      writer.display(0)
    }
    XCTAssertEqual(session.streamFrameCount(), 0)
    XCTAssertEqual(session.drawnFrameCount(), 30)
  }

  func testPairedClocksRespectOptOut() throws {
    let decoder = JSONDecoder()
    var settings = try decoder.decode(PerformanceOverlaySettings.self, from: Data(#"{"sensors":["fps"]}"#.utf8))
    XCTAssertEqual(settings.sensors, ["fps", "stream.fps"])
    settings.toggle("stream.fps")
    let saved = try JSONEncoder().encode(settings)
    XCTAssertEqual(try decoder.decode(PerformanceOverlaySettings.self, from: saved).sensors, ["fps"])
  }

  func testPauseGapAndResumption() {
    var stats = FrameStatistics()
    stats.add(10)
    stats.add(10_000_010)
    XCTAssertEqual(stats.currentFPS, 100)
    XCTAssertTrue(stats.isStale(at: 1_010_000_010))
    stats.add(2_000_000_010)
    XCTAssertNil(stats.currentFPS)
    stats.add(2_020_000_010)
    XCTAssertEqual(stats.currentFPS, 50)
    stats.add(2_040_000_010, gap: true)
    XCTAssertNil(stats.currentFPS)
    stats.reset()
    stats.add(2_045_000_010)
    XCTAssertNil(stats.currentFPS)
    XCTAssertEqual(stats.presented, 1)
  }

  func testLateCallbackCannotReachNewSession() throws {
    let old = try XCTUnwrap(GameTelemetrySession(sessionID: UUID()))
    let retained = try XCTUnwrap(LinuxAppleFrameWriter(path: old.path))
    old.close()
    let current = try XCTUnwrap(GameTelemetrySession(sessionID: UUID()))
    defer { current.close() }
    let next = try XCTUnwrap(LinuxAppleFrameWriter(path: current.path))
    let time = clock_gettime_nsec_np(CLOCK_UPTIME_RAW)
    retained.accept(time)
    retained.display(time)
    next.accept(time)
    next.display(time)
    next.display(time - 1)
    var result = PerformanceSnapshot()
    current.update(&result)
    XCTAssertEqual(result.values["frames"], 1)
    XCTAssertEqual(current.streamFrameCount(), 1)
    XCTAssertEqual(result.streamInfo.transport, .apple)
  }

  func testSensorModesFollowSelection() throws {
    let session = try XCTUnwrap(GameTelemetrySession(sessionID: UUID()))
    defer { session.close() }
    session.useResidentCounters()
    let mapping = try XCTUnwrap(ready_telemetry_writer_open(session.path))
    defer { ready_telemetry_writer_close(mapping) }
    var settings = PerformanceOverlaySettings()
    settings.sensors = ["fps", "frametime"]
    session.updateSensors(settings)
    XCTAssertEqual(mapping.pointee.sensor_mode, 1)
    settings.sensors += ["gpu.load", "gpu.temperature"]
    session.updateSensors(settings)
    XCTAssertEqual(mapping.pointee.sensor_mode, 2)
    settings.sensors.append("gpu.pcie_rx")
    session.updateSensors(settings)
    XCTAssertEqual(mapping.pointee.sensor_mode, 0)
  }
}

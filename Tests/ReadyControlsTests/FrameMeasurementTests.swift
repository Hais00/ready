// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import Darwin
import Foundation
import LauncherCore
import ReadyTelemetry
import XCTest
@testable import ReadyLauncher

final class FrameMeasurementTests: XCTestCase {
  private var root: URL!
  private var output: URL!
  private var defaults: UserDefaults!
  private let suite = "test.ready.measurement." + UUID().uuidString
  private let profile = UUID()

  override func setUpWithError() throws {
    let tmp = ProcessInfo.processInfo.environment["TMPDIR"].map { URL(fileURLWithPath: $0) }
      ?? FileManager.default.temporaryDirectory
    root = tmp.resolvingSymlinksInPath().appendingPathComponent("ready-session-" + UUID().uuidString)
    output = root.appendingPathComponent("Misure")
    defaults = UserDefaults(suiteName: suite)
    try FileManager.default.createDirectory(at: output, withIntermediateDirectories: true,
                                            attributes: [.posixPermissions: 0o700])
    let tools = root.appendingPathComponent("Strumenti")
    try FileManager.default.createDirectory(at: tools, withIntermediateDirectories: false)
    try Data("/*DATA*/null".utf8).write(to: tools.appendingPathComponent("modello.html"))
    defaults.set(root.path, forKey: FrameMeasurementPlan.rootKey)
  }

  override func tearDownWithError() throws {
    defaults.removePersistentDomain(forName: suite)
    try FileManager.default.removeItem(at: root)
  }

  private func plan(store: Store = .epic, id: String = "Sugar") -> FrameMeasurementPlan? {
    let game = Game(id: "fixture", store: store, storeID: id, title: "Rocket League")
    return .make(game: game, profile: profile, prefix: .vulkan, paths: LauncherPaths(root: root),
                 nvidia: nil, defaults: defaults)
  }

  private func folders() throws -> [URL] {
    try FileManager.default.contentsOfDirectory(at: output, includingPropertiesForKeys: nil)
  }

  func testOnlyConfiguredRocketLeagueSessionsStartByDefault() throws {
    let selected = try XCTUnwrap(plan())
    let drive = LinuxWinePrefix.vulkan.drive(profile: profile, store: .epic, appID: "Sugar")
    XCTAssertEqual(selected.dxvk, root.appendingPathComponent(drive + "/users/user/AppData/Local/dxvk"))
    XCTAssertNotNil(plan(store: .steam, id: "252950"))
    XCTAssertNil(plan(store: .local, id: "Sugar"))
    XCTAssertNil(plan(store: .epic, id: "252950"))
    XCTAssertNil(plan(store: .steam, id: "123"))
    XCTAssertNil(plan(store: .epic, id: "SugarTest"))
    defaults.set(false, forKey: FrameMeasurementPlan.enabledKey)
    XCTAssertNil(plan())
    defaults.set(true, forKey: FrameMeasurementPlan.enabledKey)
    XCTAssertNotNil(plan())
    defaults.removeObject(forKey: FrameMeasurementPlan.rootKey)
    XCTAssertNil(plan())
    XCTAssertTrue(try folders().isEmpty)
  }

  @MainActor func testSwitchIsIndependentOfExistingRecorder() throws {
    _ = NSApplication.shared
    let widget = PerformanceCustomizeView(settings: PerformanceOverlaySettings(), showsStreamControls: false)
    let view = ReadyHUDSettingsView(recordingEnabled: false, customize: widget, defaults: defaults)
    let rows = view.subviews.compactMap { $0 as? MetalCard }.flatMap(\.subviews).compactMap { $0 as? MetalSettingRow }
    XCTAssertEqual(rows.count, 2)
    let diagnostic = try XCTUnwrap(rows.last)
    XCTAssertTrue(diagnostic.toggle.isOn)
    XCTAssertFalse(try XCTUnwrap(rows.first).toggle.isOn)
    diagnostic.toggle.isOn = false
    XCTAssertFalse(FrameMeasurementPlan.enabled(in: defaults))
    diagnostic.toggle.isOn = true
    XCTAssertTrue(FrameMeasurementPlan.enabled(in: defaults))
    defaults.removeObject(forKey: FrameMeasurementPlan.rootKey)
    let generic = ReadyHUDSettingsView(recordingEnabled: false, customize: widget, defaults: defaults)
    let other = generic.subviews.compactMap { $0 as? MetalCard }.flatMap(\.subviews).compactMap { $0 as? MetalSettingRow }
    XCTAssertEqual(other.count, 1)
  }

  func testNoFrameNoRecordingAndNoRedirectionThroughSymlinks() throws {
    let telemetry = try XCTUnwrap(GameTelemetrySession(sessionID: UUID()))
    let monitor = PerformanceMonitor()
    monitor.remembersCards = false
    monitor.begin(telemetry, measurement: try XCTUnwrap(plan()))
    monitor.end(telemetry)
    XCTAssertTrue(monitor.finishMeasurements())
    XCTAssertTrue(try folders().isEmpty)
    let elsewhere = root.appendingPathComponent("elsewhere")
    try FileManager.default.moveItem(at: output, to: elsewhere)
    try FileManager.default.createSymbolicLink(at: output, withDestinationURL: elsewhere)
    XCTAssertThrowsError(try MeasurementFiles(root: root))
    XCTAssertTrue(try FileManager.default.contentsOfDirectory(atPath: elsewhere.path).isEmpty)
    XCTAssertThrowsError(try MeasurementFiles(root: root.appendingPathComponent("missing")))
  }

  func testBackToBackSessionsRemainSeparateAndSurviveMissingTemplate() throws {
    let template = root.appendingPathComponent("Strumenti/modello.html")
    try FileManager.default.removeItem(at: template)
    let monitor = PerformanceMonitor()
    monitor.remembersCards = false
    for count in [120, 310] {
      let session = try XCTUnwrap(GameTelemetrySession(sessionID: UUID()))
      let writer = try XCTUnwrap(ready_telemetry_writer_open(session.path))
      monitor.begin(session, measurement: try XCTUnwrap(plan()))
      XCTAssertTrue(monitor.hasSession)
      let end = clock_gettime_nsec_np(CLOCK_UPTIME_RAW)
      for i in 0..<count {
        ready_telemetry_record_frame(writer, end - UInt64(count - i) * 4_000_000)
      }
      monitor.end(session)
      ready_telemetry_writer_close(writer)
    }
    XCTAssertTrue(monitor.finishMeasurements(timeout: .now() + 5))
    let dirs = try folders()
    XCTAssertEqual(dirs.count, 2)
    let counts = try dirs.map { try Data(contentsOf: $0.appendingPathComponent("frame.us")).count / 8 }
    XCTAssertEqual(counts.sorted(), [120, 310])
    for dir in dirs {
      XCTAssertTrue(FileManager.default.fileExists(atPath: dir.appendingPathComponent("secondi.csv").path))
      XCTAssertFalse(FileManager.default.fileExists(atPath: dir.appendingPathComponent("Rapporto.html").path))
    }
  }

  func testStallLogsJoinTheMeasurementAndNeverStayBehind() throws {
    let monitor = PerformanceMonitor()
    monitor.remembersCards = false
    for shown in [true, false] {
      let session = try XCTUnwrap(GameTelemetrySession(sessionID: UUID()))
      let writer = try XCTUnwrap(ready_telemetry_writer_open(session.path))
      var plan = try XCTUnwrap(plan())
      let stalls = try XCTUnwrap(StallLogFiles(counters: session.path))
      XCTAssertNil(StallLogFiles(counters: session.path))
      plan.stalls = stalls
      var st = stat()
      XCTAssertEqual(lstat(stalls.directory.path, &st), 0)
      XCTAssertEqual(st.st_mode & 0o777, 0o700)
      try Data("stop 1\n".utf8).write(to: URL(fileURLWithPath: stalls.prefix + ".42.txt"))
      try Data().write(to: URL(fileURLWithPath: stalls.prefix + ".43.txt"))
      try Data(count: 64).write(to: URL(fileURLWithPath: stalls.prefix + ".page"))
      monitor.begin(session, measurement: plan)
      if shown { ready_telemetry_record_frame(writer, clock_gettime_nsec_np(CLOCK_UPTIME_RAW)) }
      monitor.end(session)
      ready_telemetry_writer_close(writer)
      XCTAssertTrue(monitor.finishMeasurements(timeout: .now() + 5))
      XCTAssertFalse(FileManager.default.fileExists(atPath: stalls.directory.path))
    }
    let folder = try XCTUnwrap(try folders().first)
    XCTAssertEqual(try folders().count, 1)
    let logs = try FileManager.default.contentsOfDirectory(atPath: folder.path).filter { $0.hasPrefix("attese") }
    XCTAssertEqual(logs, ["attese.42.txt"])
  }

  func testUnlinkedInputIsStillDrainedAndHiddenHUDDoesNotDropFrames() throws {
    let owner = try XCTUnwrap(TelemetryFile(path: root.appendingPathComponent("gpu.bin").path))
    let card = try XCTUnwrap(ready_telemetry_writer_open(owner.path))
    defer { ready_telemetry_writer_close(card) }
    let monitor = PerformanceMonitor()
    monitor.remembersCards = false
    monitor.attachService(owner, socket: "test")
    let game = try XCTUnwrap(GameTelemetrySession(sessionID: UUID(), gpuService: "test"))
    let input = try XCTUnwrap(ready_telemetry_writer_open(game.path))
    defer { ready_telemetry_writer_close(input) }
    monitor.begin(game, measurement: try XCTUnwrap(plan()))
    XCTAssertTrue(monitor.hasSession)
    XCTAssertTrue(try folders().isEmpty)
    XCTAssertEqual(card.pointee.gpu_block.request, READY_GPU_REQUEST_V1 | GPUCounters.requested(FrameMeasurementPlan.sensors))
    XCTAssertEqual(input.pointee.gpu_block.request, READY_GPU_REQUEST_V1)
    let start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - 13_500_000_000
    ready_telemetry_gpu_begin(card)
    card.pointee.gpu_block.schema = READY_GPU_CATALOG_V1
    card.pointee.gpu_block.valid = GPUCounters.bit(READY_GPU_LOAD_PERCENT)
    card.pointee.gpu_block.supported = card.pointee.gpu_block.valid
    withUnsafeMutableBytes(of: &card.pointee.gpu) { $0.bindMemory(to: Double.self)[5] = 50 }
    ready_telemetry_gpu_end(card, clock_gettime_nsec_np(CLOCK_UPTIME_RAW))
    var display = ReadyTelemetryStreamInfo()
    display.transport = 3
    display.source_width = 3840
    display.source_height = 2160
    display.refresh_hz = 143.982
    ready_telemetry_publish_stream_info(input, &display)
    var elapsed: UInt64 = 0, expected = 0, flips = 0
    while elapsed < 13_500_000_000 {
      let t = start + elapsed
      ready_telemetry_record_frame(input, t)
      if expected % 2 == 0 {
        ready_telemetry_kms_flip(input, t - 1_000_000, t)
        flips += 1
      }
      expected += 1
      let dt: UInt64 = (7_000_000_000..<10_500_000_000).contains(elapsed) ? 6_250_000 : 3_333_333
      elapsed += expected == 1500 ? 150_000_000 : dt
    }
    monitor.resetFrameStatistics()
    monitor.end(game)
    XCTAssertTrue(monitor.finishMeasurements(timeout: .now() + 5))
    XCTAssertFalse(monitor.hasSession)
    XCTAssertEqual(card.pointee.gpu_block.request, READY_GPU_REQUEST_V1)
    XCTAssertEqual(try folders().count, 1)
    let dir = try XCTUnwrap(folders().first)
    func data(_ name: String) throws -> Data { try Data(contentsOf: dir.appendingPathComponent(name)) }
    XCTAssertEqual(try data("frame.us").count, expected * 8)
    XCTAssertEqual(try data("monitor.us").count, flips * 16)
    let raw = String(decoding: try data("campioni.csv"), as: UTF8.self)
    XCTAssertTrue(raw.hasPrefix(MeasurementSample.header))
    XCTAssertFalse(raw.contains(game.sessionID.uuidString))
    XCTAssertTrue(raw.split(separator: "\n").dropFirst().contains {
      let row = $0.split(separator: ",")
      return row.count == 30 && Double(row[12]) == 50
    })
    let json = try XCTUnwrap(try JSONSerialization.jsonObject(with: data("Rapporto.html")) as? [String: Any])
    let summary = try XCTUnwrap(json["summary"] as? [String: Any])
    XCTAssertEqual(summary["frame_count"] as? Int, expected)
    XCTAssertEqual(summary["display_count"] as? Int, flips)
    XCTAssertEqual(summary["hitches"] as? Int, 1)
    XCTAssertEqual(summary["missed"] as? Int, 0)
    XCTAssertEqual(summary["gpu"] as? Bool, true)
    let periods = try XCTUnwrap(json["periods"] as? [[String: Any]])
    XCTAssertEqual(periods.first?["floor"] as? Int, 160)
    let peaks = try XCTUnwrap(json["peaks"] as? [[String: Any]])
    XCTAssertEqual(peaks.first?["ms"] as? Double, 150)
    XCTAssertFalse(try data("secondi.csv").isEmpty)
  }
}

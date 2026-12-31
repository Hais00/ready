// SPDX-License-Identifier: GPL-3.0-only
import Darwin
import Foundation
import ReadyTelemetry
import XCTest
@testable import ReadyLauncher

final class GPUCounterTests: XCTestCase {
  private func bit(_ sensor: ReadyGPUSensor) -> UInt64 { GPUCounters.bit(sensor) }

  private func snapshot(_ values: [(ReadyGPUSensor, Double)], extra: UInt64 = 0,
                        retry: UInt64 = 0, age: UInt64 = 0) -> PerformanceSnapshot {
    var gpu = ReadyTelemetryGPU()
    gpu.vendor = 0x1002
    gpu.device = 0x0123
    gpu.updated_ns = 100
    gpu.block.schema = READY_GPU_CATALOG_V1
    gpu.block.supported = extra
    gpu.block.retry = retry
    for (key, value) in values {
      gpu.block.supported |= bit(key)
      gpu.block.valid |= bit(key)
      withUnsafeMutableBytes(of: &gpu.block.values) { $0.bindMemory(to: Double.self)[Int(key.rawValue)] = value }
    }
    var snap = PerformanceSnapshot()
    GPUCounters.apply(gpu, now: 100 + age, to: &snap)
    return snap
  }

  func testCatalogueMatchesRawDriverAndNoGuessByVendor() throws {
    let ids = GPUCounters.entries.map(\.sensor.id)
    XCTAssertEqual(Set(ids).count, ids.count)
    XCTAssertEqual(GPUCounters.requested(ids), GPUCounterProfile.known)
    XCTAssertEqual(Set(PerformanceSensors.all.map(\.id)).count, PerformanceSensors.all.count)
    for group in PerformanceSensorGroup.allCases {
      let labels = PerformanceSensors.all.filter { $0.group == group }.map(\.label)
      XCTAssertEqual(Set(labels).count, labels.count, group.rawValue)
    }
    XCTAssertEqual(GPUCounters.requested(["gpu.unknown", "fps", "system.cpu"]), 0)
    let mask = bit(READY_GPU_LOAD_PERCENT) | bit(READY_GPU_HOTSPOT_C)
    let one = try XCTUnwrap(GPUCounterProfile(wire: "v1 4098 291 amdgpu-6.17 \(mask) 0"))
    let two = try XCTUnwrap(GPUCounterProfile(wire: "v1 4098 291 amdgpu-6.18 32 0"))
    XCTAssertTrue(PerformanceChannels(gpu: one).offers("gpu.hotspot"))
    XCTAssertFalse(PerformanceChannels(gpu: two).offers("gpu.hotspot"))
    XCTAssertFalse(PerformanceChannels(gpu: two).offers("gpu.gtt"))
    XCTAssertTrue(PerformanceChannels(gpu: two).offers("gpu.load"))
    for wire in ["v2 4098 291 amdgpu 0 0", "v1 0 1 bad 0 0", "v1 1 1 bad/path 0 0",
                 "v1 4098 291 amdgpu 18446744073709551615 0", "v1 1 1 nvidia 1 -1"] {
      XCTAssertNil(GPUCounterProfile(wire: wire))
    }
  }

  func testTemporaryFailureAndZeroHaveDifferentMeanings() {
    let first = snapshot([(READY_GPU_LOAD_PERCENT, 0), (READY_GPU_FAN_RPM, 0),
                          (READY_GPU_FAN_PERCENT, 25), (READY_GPU_PERFORMANCE_STATE, 0)])
    XCTAssertEqual(first.values["gpu.load"], 0)
    XCTAssertEqual(first.texts["gpu.fan"], "0 RPM")
    XCTAssertEqual(first.values["gpu.fan_duty"], 25)
    XCTAssertEqual(first.texts["gpu.pstate"], "P0")
    XCTAssertFalse(first.availableChannels.offers("gpu.fan2"))
    let retry = snapshot([], extra: bit(READY_GPU_LOAD_PERCENT), retry: bit(READY_GPU_LOAD_PERCENT))
    XCTAssertTrue(retry.availableChannels.offers("gpu.load"))
    XCTAssertNil(retry.values["gpu.load"])
    let stale = snapshot([(READY_GPU_LOAD_PERCENT, 89)], age: 7_000_000_000)
    XCTAssertNil(stale.values["gpu.load"])
    XCTAssertTrue(stale.availableChannels.offers("gpu.load"))
    let duty = snapshot([(READY_GPU_FAN_PERCENT, 0)])
    XCTAssertEqual(duty.texts["gpu.fan"], "0 %")
    XCTAssertFalse(duty.availableChannels.offers("gpu.fan_duty"))
    let invalid = snapshot([(READY_GPU_CLOCK_LIMIT_REASONS, -1), (READY_GPU_PERFORMANCE_STATE, Double.greatestFiniteMagnitude)])
    XCTAssertNil(invalid.texts["gpu.limit"])
    XCTAssertNil(invalid.texts["gpu.pstate"])
  }

  func testDerivedChannelsAndSelectionAcrossRoutes() {
    var prefs = PerformanceOverlaySettings()
    prefs.sensors = ["fps", "gpu.vram_percent", "gpu.gtt", "gpu.bar1", "stream.encode", "system.fan", "stream.unshown"]
    var first = snapshot([(READY_GPU_VRAM_USED_MIB, 1024), (READY_GPU_VRAM_TOTAL_MIB, 4096), (READY_GPU_GTT_USED_MIB, 0)])
    first.systemChannels = ["system.cpu"]
    first.streamInfo.transport = .display
    XCTAssertEqual(first.values["gpu.vram_percent"], 25)
    XCTAssertEqual(prefs.visible(in: first).sensors, ["fps", "gpu.vram_percent", "gpu.gtt"])
    var second = snapshot([(READY_GPU_VRAM_USED_MIB, 512), (READY_GPU_BAR1_USED_MIB, 123)])
    second.systemChannels = ["system.fan"]
    second.streamInfo.transport = .pyrowave
    XCTAssertEqual(prefs.visible(in: second).sensors, ["fps", "gpu.bar1", "stream.encode", "system.fan", "stream.unshown"])
    second.streamInfo.transport = .framebuffer
    XCTAssertFalse(second.availableChannels.offers("stream.encode"))
    XCTAssertTrue(second.availableChannels.offers("stream.unshown"))
    second.streamInfo.transport = .apple
    XCTAssertFalse(second.availableChannels.offers("gpu.bar1"))
    XCTAssertFalse(second.availableChannels.offers("frametime.gpu"))
    XCTAssertTrue(second.availableChannels.offers("system.fan"))
    XCTAssertEqual(prefs.visible(in: first).sensors, ["fps", "gpu.vram_percent", "gpu.gtt"])
    XCTAssertEqual(prefs.sensors.count, 7)
  }

  func testMasksAndLegacyWriterForBothWineProfiles() throws {
    for linux in [false, true] {
      let session = try XCTUnwrap(GameTelemetrySession(sessionID: UUID()))
      defer { session.close() }
      if linux { session.useResidentCounters() }
      let writer = try XCTUnwrap(ready_telemetry_writer_open(session.path))
      defer { ready_telemetry_writer_close(writer) }
      var selection = PerformanceOverlaySettings()
      selection.sensors = ["fps", "gpu.vram_percent", "gpu.memory_temperature"]
      session.updateSensors(selection)
      let expected = bit(READY_GPU_VRAM_USED_MIB) | bit(READY_GPU_VRAM_TOTAL_MIB) | bit(READY_GPU_MEMORY_TEMPERATURE_C)
      XCTAssertEqual(writer.pointee.gpu_block.request, READY_GPU_REQUEST_V1 | expected)
      selection.sensors = ["fps"]
      session.updateSensors(selection)
      XCTAssertEqual(writer.pointee.gpu_block.request, READY_GPU_REQUEST_V1)
      ready_telemetry_gpu_begin(writer)
      writer.pointee.gpu_vendor = 0x10de
      writer.pointee.gpu_device = 0x1010
      withUnsafeMutableBytes(of: &writer.pointee.gpu) {
        $0.bindMemory(to: Double.self)[Int(READY_GPU_LOAD_PERCENT.rawValue)] = 0
      }
      ready_telemetry_gpu_end(writer, clock_gettime_nsec_np(CLOCK_UPTIME_RAW))
      var snapshot = PerformanceSnapshot()
      session.update(&snapshot)
      XCTAssertEqual(snapshot.values["gpu.load"], 0)
      XCTAssertFalse(snapshot.availableChannels.offers("gpu.power"))
      XCTAssertFalse(snapshot.availableChannels.offers("gpu.encoder"))
    }
  }

  func testDirectPanelRefiltersTheSameSelectionWithoutChangingPrefs() {
    var prefs = PerformanceOverlaySettings()
    prefs.sensors = ["gpu.gtt", "gpu.temperature"]
    prefs.showOnGame = true
    let panel = ResidentHUDPanel(prefs)
    XCTAssertFalse(panel.hasContent(PerformanceSnapshot()))
    let both = snapshot([(READY_GPU_GTT_USED_MIB, 16), (READY_GPU_TEMPERATURE_C, 65)])
    let one = snapshot([(READY_GPU_TEMPERATURE_C, 56)])
    for (snap, expected) in [(both, 2), (one, 1), (both, 2)] {
      let expectedLabels = expected * 2 + 1
      XCTAssertTrue(panel.withModel(snap) { model in Int(model.pointee.labelCount) == expectedLabels })
      let content = DisplayPerformanceContent(snap, settings: prefs, widgetWidth: 920)
      XCTAssertEqual(content.osd?.labels.count, expectedLabels)
      XCTAssertEqual(content.widget?.tiles.count, expected)
      XCTAssertEqual(content.osd?.labels.first?.title, snap.gpuProfile?.displayName)
      XCTAssertEqual(content.widget?.headings.map(\.title), content.osd?.labels.prefix(1).map(\.title))
    }
    XCTAssertFalse(panel.hasContent(PerformanceSnapshot()))
    XCTAssertEqual(prefs.sensors, ["gpu.gtt", "gpu.temperature"])
  }

  func testMissingMetalFeedbackCannotManufactureAnOutputRate() throws {
    let session = try XCTUnwrap(GameTelemetrySession(sessionID: UUID()))
    defer { session.close() }
    let writer = try XCTUnwrap(LinuxAppleFrameWriter(path: session.path))
    let start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - 300_000_000
    for i in 0..<12 {
      writer.accept(start + UInt64(i) * 10_000_000)
      writer.display(0)
    }
    var snap = PerformanceSnapshot()
    session.update(&snap)
    XCTAssertTrue(snap.outputTimeMissing)
    XCTAssertEqual(snap.values["stream.unshown"], 12)
    XCTAssertNil(snap.values["stream.fps"])
    XCTAssertTrue(snap.availableChannels.offers("fps"))
    XCTAssertFalse(snap.availableChannels.offers("stream.fps"))
    var preferences = PerformanceOverlaySettings()
    preferences.graphSource = .both
    XCTAssertEqual(preferences.visible(in: snap).graphSource, .game)
    writer.display(start + 180_000_000)
    writer.display(start + 200_000_000)
    var live = PerformanceSnapshot()
    session.update(&live)
    XCTAssertFalse(live.outputTimeMissing)
    XCTAssertTrue(live.availableChannels.offers("stream.fps"))
    XCTAssertEqual(live.values["stream.fps"], 50)
    XCTAssertEqual(preferences.visible(in: live).graphSource, .both)
  }

  func testInventoryDoesNotSurviveAnotherOwner() throws {
    let one = UUID(), two = UUID()
    let monitor = PerformanceMonitor()
    let old = try XCTUnwrap(GPUCounterProfile(wire: "v1 4318 100 nvidia 32 0"))
    let new = try XCTUnwrap(GPUCounterProfile(wire: "v1 4098 101 amdgpu 256 0"))
    monitor.acquire(old, owner: one)
    XCTAssertEqual(monitor.latest.gpuProfile, old)
    monitor.acquire(new, owner: two)
    monitor.release(owner: one)
    XCTAssertEqual(monitor.latest.gpuProfile, new)
    XCTAssertTrue(monitor.latest.values.isEmpty)
    monitor.release(owner: two)
    XCTAssertNil(monitor.latest.gpuProfile)
  }
}

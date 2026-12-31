// SPDX-License-Identifier: GPL-3.0-only
import Darwin
import Foundation
import ReadyTelemetry
import XCTest
@testable import ReadyLauncher

/// What an observer saw for each title, without repetitions.
private final class LockedPowers: @unchecked Sendable {
  private let lock = NSLock()
  private var seen = [UUID: [Double?]]()
  func note(_ session: UUID?, _ power: Double?) {
    guard let session else { return }
    lock.withLock { if !seen[session, default: []].contains(power) { seen[session, default: []].append(power) } }
  }
  func powers(_ session: UUID) -> [Double?] { lock.withLock { seen[session] ?? [] } }
}

final class GPUServiceTelemetryTests: XCTestCase {
  private func file() throws -> TelemetryFile {
    try XCTUnwrap(TelemetryFile(path: FileManager.default.temporaryDirectory
      .appendingPathComponent(UUID().uuidString).path))
  }

  private func publish(_ writer: UnsafeMutablePointer<ReadyTelemetryShared>, vendor: UInt32, load: Double) {
    ready_telemetry_gpu_begin(writer)
    writer.pointee.gpu_vendor = vendor
    writer.pointee.gpu_device = 123
    writer.pointee.gpu_block.schema = READY_GPU_CATALOG_V1
    writer.pointee.gpu_block.supported = GPUCounters.bit(READY_GPU_LOAD_PERCENT)
    writer.pointee.gpu_block.valid = GPUCounters.bit(READY_GPU_LOAD_PERCENT)
    withUnsafeMutableBytes(of: &writer.pointee.gpu) {
      $0.bindMemory(to: Double.self)[Int(READY_GPU_LOAD_PERCENT.rawValue)] = load
    }
    ready_telemetry_gpu_end(writer, clock_gettime_nsec_np(CLOCK_UPTIME_RAW))
  }

  private func request(_ writer: UnsafeMutablePointer<ReadyTelemetryShared>) -> String? {
    var seen: UInt64 = 0
    var buffer = [CChar](repeating: 0, count: Int(READY_TELEMETRY_TEXT))
    guard ready_telemetry_take_tuning(writer, &seen, &buffer, buffer.count) else { return nil }
    return String(cString: buffer)
  }

  func testLibraryAndTitleShareOnlyHardwareBlocks() throws {
    let owner = try file()
    let card = try XCTUnwrap(ready_telemetry_writer_open(owner.path))
    defer { ready_telemetry_writer_close(card) }
    var settings = PerformanceOverlaySettings()
    settings.sensors = ["fps", "gpu.load", "frametime.gpu"]
    var store = GPUTuningStore()
    var profile = GPUTuningProfile(name: "Game")
    profile.powerPercent = 85
    store.profiles.append(profile)
    store.games["game"] = profile.id
    let monitor = PerformanceMonitor(tuningStore: { store }, overlaySettings: { settings })
    monitor.attachService(owner, socket: "service")
    publish(card, vendor: 0x10de, load: 21)
    monitor.serviceReady(socket: "service")
    XCTAssertEqual(monitor.latest.gpuVendor, 0x10de)
    XCTAssertTrue(monitor.latest.usesGPUService)
    XCTAssertNil(monitor.latest.sessionID)
    XCTAssertEqual(card.pointee.gpu_block.request, READY_GPU_REQUEST_V1)
    XCTAssertEqual(request(card), store.libraryRequest)

    let game = try XCTUnwrap(GameTelemetrySession(sessionID: UUID(), gameID: "game", gpuService: "service"))
    let frames = try XCTUnwrap(ready_telemetry_writer_open(game.path))
    defer { ready_telemetry_writer_close(frames) }
    // A client cannot supply card data or receive a hardware request.
    publish(frames, vendor: 0x1002, load: 99)
    let stamp = clock_gettime_nsec_np(CLOCK_UPTIME_RAW)
    ready_telemetry_record_frame(card, stamp)
    ready_telemetry_record_frame(card, stamp + 1)
    ready_telemetry_record_frame(frames, stamp)
    let gotGame = expectation(description: "one title frame with the owner's load")
    let observation = monitor.observe { value in
      guard value.sessionID == game.sessionID, value.values["frames"] == 1,
            value.values["gpu.load"] == 21 && value.gpuVendor == 0x10de else { return }
      gotGame.fulfill()
    }
    monitor.begin(game)
    wait(for: [gotGame], timeout: 3)
    XCTAssertEqual(request(card), profile.requestText)
    XCTAssertNil(request(frames))
    XCTAssertEqual(card.pointee.gpu_block.request, READY_GPU_REQUEST_V1 | GPUCounters.bit(READY_GPU_LOAD_PERCENT))
    XCTAssertEqual(frames.pointee.gpu_block.request, READY_GPU_REQUEST_V1)
    XCTAssertEqual(frames.pointee.gpu_frame_enabled, 1)
    XCTAssertEqual(card.pointee.gpu_frame_enabled, 0)

    settings.sensors = ["gpu.vram_percent"]
    NotificationCenter.default.post(name: PerformanceOverlaySettings.changed, object: nil)
    store.profiles[1].powerPercent = 90
    NotificationCenter.default.post(name: GPUTuningStore.changed, object: nil)
    _ = monitor.latest
    XCTAssertEqual(request(card), store.profiles[1].requestText)
    XCTAssertEqual(card.pointee.gpu_block.request, READY_GPU_REQUEST_V1 | GPUCounters.requested(settings.sensors))

    monitor.end(game)
    XCTAssertNil(monitor.latest.sessionID)
    XCTAssertNil(monitor.latest.values["frames"])
    XCTAssertEqual(monitor.latest.gpuVendor, 0x10de)
    XCTAssertEqual(request(card), store.libraryRequest)
    XCTAssertFalse(FileManager.default.fileExists(atPath: game.path))
    XCTAssertTrue(FileManager.default.fileExists(atPath: owner.path))
    observation.invalidate()
    _ = monitor.latest
    XCTAssertEqual(card.pointee.gpu_block.request, READY_GPU_REQUEST_V1)
    monitor.detachService(socket: "service")
    XCTAssertNil(monitor.latest.gpuProfile)
  }

  func testLateReleaseAndOtherTitlesCannotTargetAReplacementCard() throws {
    let first = try file(), second = try file()
    let writer = try XCTUnwrap(ready_telemetry_writer_open(second.path))
    defer { ready_telemetry_writer_close(writer) }
    publish(writer, vendor: 0x1002, load: 0)
    let store = GPUTuningStore()
    let monitor = PerformanceMonitor(tuningStore: { store })
    monitor.attachService(first, socket: "one")
    monitor.attachService(second, socket: "two")
    monitor.detachService(socket: "one")
    monitor.serviceReady(socket: "two")
    XCTAssertEqual(monitor.latest.gpuVendor, 0x1002)
    XCTAssertEqual(monitor.latest.values["gpu.load"], 0)
    let observation = monitor.observe { _ in }
    for socket in ["one", nil] {
      let game = try XCTUnwrap(GameTelemetrySession(sessionID: UUID(), gpuService: socket))
      monitor.begin(game)
      XCTAssertNil(monitor.latest.gpuProfile)
      XCTAssertEqual(writer.pointee.gpu_block.request, READY_GPU_REQUEST_V1)
      XCTAssertEqual(request(writer), store.libraryRequest)
      monitor.end(game)
      XCTAssertEqual(monitor.latest.gpuVendor, 0x1002)
    }
    observation.invalidate()
    monitor.detachService(socket: "two")
    XCTAssertFalse(monitor.latest.hasGPU)
  }

  private func publish(_ writer: UnsafeMutablePointer<ReadyTelemetryShared>, at time: UInt64,
                       _ values: [ReadyGPUSensor: Double], failed: ReadyGPUSensor? = nil) {
    ready_telemetry_gpu_begin(writer)
    writer.pointee.gpu_vendor = 0x10de
    writer.pointee.gpu_device = 123
    let valid = values.keys.reduce(UInt64(0)) { $0 | GPUCounters.bit($1) }
    let retry = failed.map(GPUCounters.bit) ?? 0
    writer.pointee.gpu_block.schema = READY_GPU_CATALOG_V1
    writer.pointee.gpu_block.supported = valid | retry
    writer.pointee.gpu_block.valid = valid
    writer.pointee.gpu_block.retry = retry
    withUnsafeMutableBytes(of: &writer.pointee.gpu) { bytes in
      let slots = bytes.bindMemory(to: Double.self)
      for (key, value) in values { slots[Int(key.rawValue)] = value }
      if let failed { slots[Int(failed.rawValue)] = .nan }
    }
    ready_telemetry_gpu_end(writer, time)
  }

  func testAReadingPublishedDuringTheTurnIsNotFromTheFuture() throws {
    let owner = try file()
    let writer = try XCTUnwrap(ready_telemetry_writer_open(owner.path))
    defer { ready_telemetry_writer_close(writer) }
    let turn = clock_gettime_nsec_np(CLOCK_UPTIME_RAW)
    publish(writer, at: turn + 1, [READY_GPU_LOAD_PERCENT: 57])
    var snapshot = PerformanceSnapshot()
    owner.readGPU(into: &snapshot, now: turn)
    XCTAssertEqual(snapshot.values["gpu.load"], 57)
  }

  func testAFailedReadingLeavesTheLastOneForAWhile() throws {
    let second: UInt64 = 1_000_000_000
    let owner = try file()
    let writer = try XCTUnwrap(ready_telemetry_writer_open(owner.path))
    defer { ready_telemetry_writer_close(writer) }
    owner.requestSensors(["gpu.load", "gpu.power"])
    func read(_ now: UInt64) -> PerformanceSnapshot {
      var snapshot = PerformanceSnapshot()
      owner.readGPU(into: &snapshot, now: now)
      return snapshot
    }
    let start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + 60 * second
    publish(writer, at: start, [READY_GPU_LOAD_PERCENT: 90, READY_GPU_POWER_W: 250])
    XCTAssertEqual(read(start).values["gpu.power"], 250)
    publish(writer, at: start + second, [READY_GPU_LOAD_PERCENT: 91], failed: READY_GPU_POWER_W)
    let held = read(start + second)
    XCTAssertEqual(held.values["gpu.load"], 91)
    XCTAssertEqual(held.values["gpu.power"], 250)
    // The other counters going on do not make the old one any younger.
    publish(writer, at: start + 7 * second, [READY_GPU_LOAD_PERCENT: 92], failed: READY_GPU_POWER_W)
    let late = read(start + 7 * second)
    XCTAssertEqual(late.values["gpu.load"], 92)
    XCTAssertNil(late.values["gpu.power"])
    XCTAssertTrue(late.availableChannels.offers("gpu.power"))
    publish(writer, at: start + 8 * second, [READY_GPU_LOAD_PERCENT: 93, READY_GPU_POWER_W: 240])
    XCTAssertEqual(read(start + 8 * second).values["gpu.power"], 240)
    // A card that says nothing more shows dashes at the same age as before.
    XCTAssertEqual(read(start + 14 * second).values["gpu.power"], 240)
    XCTAssertNil(read(start + 14 * second + 1).values["gpu.power"])
    // Neither another game nor a counter the card lost gets the old value.
    publish(writer, at: start + 14 * second, [READY_GPU_LOAD_PERCENT: 94, READY_GPU_POWER_W: 235])
    XCTAssertEqual(read(start + 14 * second).values["gpu.power"], 235)
    owner.forgetReadings()
    publish(writer, at: start + 15 * second, [READY_GPU_LOAD_PERCENT: 94], failed: READY_GPU_POWER_W)
    XCTAssertNil(read(start + 15 * second).values["gpu.power"])
    publish(writer, at: start + 16 * second, [READY_GPU_LOAD_PERCENT: 94, READY_GPU_POWER_W: 230])
    XCTAssertEqual(read(start + 16 * second).values["gpu.power"], 230)
    publish(writer, at: start + 17 * second, [READY_GPU_LOAD_PERCENT: 95])
    XCTAssertNil(read(start + 17 * second).values["gpu.power"])
  }

  func testAnotherTitleDoesNotInheritTheLastReadings() throws {
    let owner = try file()
    let card = try XCTUnwrap(ready_telemetry_writer_open(owner.path))
    defer { ready_telemetry_writer_close(card) }
    var settings = PerformanceOverlaySettings()
    settings.sensors = ["gpu.load", "gpu.power"]
    let monitor = PerformanceMonitor(tuningStore: { GPUTuningStore() }, overlaySettings: { settings })
    monitor.attachService(owner, socket: "service")
    let seen = LockedPowers()
    let first = try XCTUnwrap(GameTelemetrySession(sessionID: UUID(), gpuService: "service"))
    let second = try XCTUnwrap(GameTelemetrySession(sessionID: UUID(), gpuService: "service"))
    let held = expectation(description: "the first title keeps its last power")
    let empty = expectation(description: "the second title starts without one")
    held.assertForOverFulfill = false
    empty.assertForOverFulfill = false
    let observation = monitor.observe { value in
      guard value.values["gpu.load"] == 40 else { return }
      seen.note(value.sessionID, value.values["gpu.power"])
      if value.sessionID == first.sessionID { held.fulfill() }
      if value.sessionID == second.sessionID { empty.fulfill() }
    }
    monitor.begin(first)
    publish(card, at: clock_gettime_nsec_np(CLOCK_UPTIME_RAW), [READY_GPU_LOAD_PERCENT: 39, READY_GPU_POWER_W: 200])
    RunLoop.main.run(until: Date().addingTimeInterval(0.4))
    publish(card, at: clock_gettime_nsec_np(CLOCK_UPTIME_RAW), [READY_GPU_LOAD_PERCENT: 40], failed: READY_GPU_POWER_W)
    wait(for: [held], timeout: 3)
    XCTAssertEqual(seen.powers(first.sessionID), [200])
    monitor.begin(second)
    wait(for: [empty], timeout: 3)
    XCTAssertEqual(seen.powers(second.sessionID), [nil])
    observation.invalidate()
    monitor.end(second)
    monitor.detachService(socket: "service")
  }

  func testAGapIsNamedOnceItEnds() {
    let ms: UInt64 = 1_000_000, start: UInt64 = 100_000 * ms
    let load = GPUCounters.bit(READY_GPU_LOAD_PERCENT), power = GPUCounters.bit(READY_GPU_POWER_W)
    var hold = GPUReadingHold()
    func turn(_ now: UInt64, valid: UInt64, retry: UInt64 = 0, updated: UInt64? = nil, readable: Bool = true) -> String? {
      var gpu = ReadyTelemetryGPU()
      gpu.updated_ns = updated ?? now
      gpu.block.schema = READY_GPU_CATALOG_V1
      gpu.block.supported = load | power
      gpu.block.valid = valid
      gpu.block.retry = retry
      var snapshot = PerformanceSnapshot()
      GPUCounters.apply(gpu, now: now, to: &snapshot)
      if !readable { snapshot.values.removeAll() }
      return hold.complete(&snapshot, from: readable ? gpu : nil, requested: load | power, now: now)
    }
    XCTAssertNil(turn(start, valid: load | power))
    XCTAssertNil(turn(start + 100 * ms, valid: load, retry: power))
    XCTAssertNil(turn(start + 300 * ms, valid: load | power), "too short to report")
    XCTAssertNil(turn(start + 400 * ms, valid: load, retry: power))
    XCTAssertNil(turn(start + 2_000 * ms, valid: load, retry: power))
    XCTAssertEqual(turn(start + 2_500 * ms, valid: load | power),
                   "READY_SENSORS gap ms=2100 reason=failed blank=0 counters=gpu.power")
    XCTAssertNil(turn(start + 3_000 * ms, valid: 0))
    XCTAssertEqual(turn(start + 3_500 * ms, valid: load | power),
                   "READY_SENSORS gap ms=500 reason=unread blank=0 counters=gpu.load,gpu.power")
    XCTAssertNil(turn(start + 4_000 * ms, valid: load | power, readable: false))
    XCTAssertEqual(turn(start + 4_400 * ms, valid: load | power),
                   "READY_SENSORS gap ms=400 reason=unreadable blank=0 counters=gpu.load,gpu.power")
    XCTAssertNil(turn(start + 11_000 * ms, valid: load | power, updated: start + 4_400 * ms))
    XCTAssertEqual(turn(start + 13_000 * ms, valid: load | power),
                   "READY_SENSORS gap ms=2000 reason=old blank=1 counters=gpu.load,gpu.power")
    XCTAssertNil(turn(start + 13_100 * ms, valid: load | power))
  }

  @MainActor func testCountersAboveTheGameKeepTheirReadingsBehindReadysMenu() throws {
    let key = "performanceOverlay.v1", saved = UserDefaults.standard.data(forKey: key)
    defer { UserDefaults.standard.set(saved, forKey: key) }
    var settings = PerformanceOverlaySettings()
    settings.showOnGame = true
    settings.sensors = ["fps", "gpu.temperature", "gpu.power"]
    settings.save()
    let owner = try file()
    let card = try XCTUnwrap(ready_telemetry_writer_open(owner.path))
    defer { ready_telemetry_writer_close(card) }
    let monitor = PerformanceMonitor(tuningStore: { GPUTuningStore() }, overlaySettings: { settings })
    monitor.attachService(owner, socket: "service")
    let counters = PerformanceOSDView(monitor: monitor)
    let selected = READY_GPU_REQUEST_V1 | GPUCounters.requested(settings.sensors)
    _ = monitor.latest
    XCTAssertFalse(counters.isHidden)
    XCTAssertEqual(card.pointee.gpu_block.request, selected)
    counters.suspended = true
    let menu = monitor.observe(.summary) { _ in }
    _ = monitor.latest
    XCTAssertTrue(counters.isHidden)
    XCTAssertEqual(card.pointee.gpu_block.request, selected | GPUCounters.bit(READY_GPU_LOAD_PERCENT))
    menu.invalidate()
    counters.suspended = false
    _ = monitor.latest
    XCTAssertFalse(counters.isHidden)
    XCTAssertEqual(card.pointee.gpu_block.request, selected)
    // Switched off by the user: nobody asks the card any more.
    settings.showOnGame = false
    settings.save()
    RunLoop.main.run(until: Date().addingTimeInterval(0.1))
    _ = monitor.latest
    XCTAssertTrue(counters.isHidden)
    XCTAssertEqual(card.pointee.gpu_block.request, READY_GPU_REQUEST_V1)
  }

  func testOnlyCurrentTuningReplyIsShown() throws {
    let owner = try file()
    let writer = try XCTUnwrap(ready_telemetry_writer_open(owner.path))
    defer { ready_telemetry_writer_close(writer) }
    ready_telemetry_publish_capabilities(writer, "vendor=amdgpu\nfan.control=1\n")
    owner.setTuning("power.percent=80\n")
    ready_telemetry_publish_status(writer, writer.pointee.tuning_sequence, "power=error old\n")
    owner.setTuning("power.percent=90\n")
    var pending = PerformanceSnapshot()
    owner.readGPU(into: &pending, now: 1_000_000_000)
    XCTAssertTrue(pending.tuningCapabilities.isAMD)
    XCTAssertTrue(pending.tuningPending)
    XCTAssertTrue(pending.tuningStatus.items.isEmpty)
    ready_telemetry_publish_status(writer, writer.pointee.tuning_sequence, "power=ok 198W\n")
    var applied = PerformanceSnapshot()
    owner.readGPU(into: &applied, now: 2_000_000_000)
    XCTAssertFalse(applied.tuningPending)
    XCTAssertEqual(applied.tuningStatus.items.first?.detail, "198W")
  }

  func testOverDriveAtServiceBootDoesNotInstallAnotherGamesCurve() {
    var store = GPUTuningStore()
    var game = GPUTuningProfile(name: "AMD")
    game.amdCurveEnabled = true
    XCTAssertEqual(game.requestText, "amd.overdrive=1\n")
    game.amdCore = [.init(level: 7, megahertz: 1550, millivolts: 1100)]
    store.profiles.append(game)
    XCTAssertEqual(store.libraryRequest, "library.idle=1\n")
    store.games["game"] = game.id
    XCTAssertEqual(store.libraryRequest, "library.idle=1\namd.overdrive=1\n")
    store.defaultProfile = game.id
    XCTAssertEqual(store.libraryRequest, game.requestText)
    XCTAssertTrue(store.libraryRequest.contains("amd.sclk=7:1550:1100"))
  }
}

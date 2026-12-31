// SPDX-License-Identifier: GPL-3.0-only
import Darwin
import Foundation
import ReadyTelemetry

/// One mapping per writer lifetime. A dedicated GPU owner publishes only the
/// card blocks. A title with its own driver uses the same file for frames too.
/// After launch, access is serialized by the monitor or the session's lock.
final class TelemetryFile {
  let path: String
  let reader: OpaquePointer
  private let ownsFile: Bool
  private var sensorRequest: UInt64?
  private var sensorMode: UInt32?
  private var lastGPUProfile: GPUCounterProfile?
  private var hold = GPUReadingHold()
  private var tuningRequested: UInt64 = 0
  private var tuningText: String?
  private var lastTuningRead: UInt64 = 0
  private var capabilities = GPUTuningCapabilities()
  private var status = GPUTuningStatus()
  private var statusAnswered: UInt64 = 0

  init?(path: String, create: Bool = true) {
    self.path = path
    ownsFile = create
    if create && !ready_telemetry_create(path) { return nil }
    guard let reader = ready_telemetry_reader_open(path) else {
      if create { unlink(path) }
      return nil
    }
    self.reader = reader
    // An untagged zero means "all sensors" to older writers. Start idle
    // before a new process can map the file, including during driver boot.
    if create { requestSensors([]) }
  }

  deinit {
    ready_telemetry_reader_close(reader)
    if ownsFile { unlink(path) }
  }

  func requestSensors(_ ids: [String]) {
    let request = GPUCounters.requested(ids)
    if request != sensorRequest {
      ready_telemetry_request_sensors(reader, request)
      sensorRequest = request
      if request == 0 { hold.forget() }
    }
    // Preserve the legacy hints for hosts built before the exact mask.
    let basic: Set<String> = ["gpu.load", "gpu.temperature", "gpu.core_clock", "gpu.vram",
                              "gpu.vram_percent", "gpu.power", "gpu.memory_controller"]
    let mode: UInt32 = request == 0 ? 1 : (ids.filter { $0.hasPrefix("gpu.") }.allSatisfy(basic.contains) ? 2 : 0)
    if mode != sensorMode {
      ready_telemetry_set_sensor_mode(reader, mode)
      sensorMode = mode
    }
  }

  func setTuning(_ text: String) {
    guard text != tuningText else { return }
    tuningRequested = ready_telemetry_set_tuning(reader, text)
    tuningText = text
    status = GPUTuningStatus()
    lastTuningRead = 0
  }

  /// The readings on screen belong to the game before.
  func forgetReadings() { hold.forget() }

  func readGPU(into snapshot: inout PerformanceSnapshot, now: UInt64) {
    var gpu = ReadyTelemetryGPU()
    let read = ready_telemetry_read_gpu(reader, &gpu)
    // The engine can publish while this turn is under way. The age of its
    // reading counts from here, not from when the turn began.
    let readAt = max(now, clock_gettime_nsec_np(CLOCK_UPTIME_RAW))
    if read {
      GPUCounters.apply(gpu, now: readAt, to: &snapshot)
      lastGPUProfile = snapshot.gpuProfile
    } else {
      snapshot.gpuProfile = lastGPUProfile
    }
    if let line = hold.complete(&snapshot, from: read ? gpu : nil, requested: sensorRequest ?? 0, now: readAt) {
      FileHandle.standardError.write(Data((line + "\n").utf8))
    }
    if now - lastTuningRead >= 250_000_000 {
      lastTuningRead = now
      var buffer = [CChar](repeating: 0, count: Int(READY_TELEMETRY_TEXT))
      if ready_telemetry_read_capabilities(reader, &buffer, buffer.count) != 0 {
        capabilities = GPUTuningCapabilities(text: String(cString: buffer))
      }
      var request: UInt64 = 0
      if ready_telemetry_read_status(reader, &request, &buffer, buffer.count) != 0,
         request == tuningRequested || tuningRequested == 0 {
        status = GPUTuningStatus(text: String(cString: buffer))
        statusAnswered = request
      }
    }
    snapshot.tuningCapabilities = capabilities
    snapshot.tuningStatus = status
    snapshot.tuningPending = !capabilities.isEmpty && tuningRequested != 0 && statusAnswered != tuningRequested
  }
}

// SPDX-License-Identifier: GPL-3.0-only
import Darwin
import Foundation
import LauncherCore
import ReadyTelemetry

/// A local diagnostic installation is opt-in. The directory is configured on the
/// host, never by the title, its arguments, or the Linux guest environment.
struct FrameMeasurementPlan: Sendable {
  static let rootKey = "ready.rocketLeague.measurements.root"
  static let enabledKey = "ready.rocketLeague.measurements.enabled"
  static let sensors = ["gpu.load", "gpu.core_clock", "gpu.temperature", "gpu.power",
                        "gpu.vram", "gpu.vram_total", "gpu.limit"]
  let root: URL
  let dxvk: URL
  let nvidia: URL?
  var stalls: StallLogFiles?

  static func enabled(in defaults: UserDefaults = .standard) -> Bool {
    defaults.string(forKey: rootKey) != nil &&
      (defaults.object(forKey: enabledKey) == nil || defaults.bool(forKey: enabledKey))
  }

  static func make(game: Game, profile: UUID, prefix: LinuxWinePrefix, paths: LauncherPaths,
                   nvidia: String?, defaults: UserDefaults = .standard) -> Self? {
    guard (game.store == .epic && game.storeID == "Sugar") ||
          (game.store == .steam && game.storeID == "252950"),
          enabled(in: defaults), let path = defaults.string(forKey: rootKey),
          path.hasPrefix("/"), path != "/" else { return nil }
    let drive = prefix.drive(profile: profile, store: game.store, appID: game.storeID)
    return Self(root: URL(fileURLWithPath: path, isDirectory: true),
                dxvk: paths.root.appendingPathComponent(drive + "/users/user/AppData/Local/dxvk"),
                nvidia: nvidia.map { URL(fileURLWithPath: $0, isDirectory: true) })
  }
}

/// One independent pair of cursors per title. Disk I/O, process counters and
/// summary generation never run on the game, UI or HUD queue.
final class FrameMeasurement: @unchecked Sendable {
  private let queue = DispatchQueue(label: "app.ready.frame-measurement", qos: .utility)
  private let plan: FrameMeasurementPlan
  private let reader: OpaquePointer
  private let gpu: OpaquePointer?
  private var timer: DispatchSourceTimer?
  private var output: MeasurementFiles?
  private var report = FrameMeasurementReport()
  private var cpu = MeasurementCPU()
  private var dxvk: CacheActivity
  private var nvidia: CacheActivity
  private var next: UInt64 = 0, nextFlip: UInt64 = 0
  private var lost: UInt64 = 0, lostFlips: UInt64 = 0
  private var origin: UInt64 = 0, previous: UInt64 = 0, lastFrame: UInt64 = 0
  private var writer: UInt32 = 0, segment = 0
  private var frameBuffer = [UInt64](repeating: 0, count: 512)
  private var flipBuffer = [ReadyTelemetryStreamFrame](repeating: .init(), count: 256)
  private var stopped = false
  private var onStop: (@Sendable () -> Void)?

  init?(plan: FrameMeasurementPlan, framesPath: String, gpuPath: String?) {
    guard let reader = ready_telemetry_observer_open(framesPath) else { return nil }
    self.plan = plan
    self.reader = reader
    gpu = gpuPath.flatMap { ready_telemetry_observer_open($0) }
    dxvk = CacheActivity(directory: plan.dxvk, extensions: ["lut", "bin"])
    nvidia = CacheActivity(directory: plan.nvidia, extensions: ["toc", "bin"])
  }

  deinit {
    timer?.cancel()
    if let gpu { ready_telemetry_reader_close(gpu) }
    ready_telemetry_reader_close(reader)
  }

  func start(onStop: @escaping @Sendable () -> Void) {
    queue.async { [self] in
      guard !stopped, timer == nil else { return }
      self.onStop = onStop
      let timer = DispatchSource.makeTimerSource(queue: queue)
      timer.schedule(deadline: .now(), repeating: .milliseconds(200), leeway: .milliseconds(10))
      timer.setEventHandler { [weak self] in self?.tick() }
      self.timer = timer
      timer.resume()
    }
  }

  func finish(completion: (@Sendable () -> Void)? = nil) {
    queue.async { [self] in
      if !stopped {
        tick()
        finalize()
      }
      completion?()
    }
  }

  private func tick() {
    guard !stopped else { return }
    do {
      try sample()
      if let output, output.full { finalize() }
    } catch {
      FileHandle.standardError.write(Data("READY_MEASUREMENT write_failed=1\n".utf8))
      finalize()
    }
  }

  private func finalize() {
    guard !stopped else { return }
    stopped = true
    timer?.cancel()
    timer = nil
    defer { onStop?(); onStop = nil }
    plan.stalls?.collect(into: output?.folder)
    guard let output else { return }
    self.output = nil
    output.close()
    do {
      try report.save(at: output.folder, template: plan.root.appendingPathComponent("Strumenti/modello.html"))
      FileHandle.standardError.write(Data("READY_MEASUREMENT complete=1\n".utf8))
    } catch {
      // The numeric files can still be opened by the standalone report tool.
      FileHandle.standardError.write(Data("READY_MEASUREMENT report_failed=1\n".utf8))
    }
  }

  private func sample() throws {
    // No directory for failed launches or sessions which never present.
    guard ready_telemetry_frame_count(reader) > 0 else { return }
    let pid = ready_telemetry_frame_writer(reader)
    if pid != writer {
      writer = pid
      segment += 1
      lastFrame = 0
    }

    var frames = [UInt64](), screen = [UInt64]()
    var maxGap: UInt64 = 0
    let frameLimit = ready_telemetry_frame_count(reader)
    let sampledAt = clock_gettime_nsec_np(CLOCK_UPTIME_RAW)
    while next < frameLimit {
      let before = next
      let count = ready_telemetry_read_frames(reader, &next, &frameBuffer, frameBuffer.count)
      if next > before + UInt64(count) {
        lost += next - before - UInt64(count)
        lastFrame = 0
      }
      for time in frameBuffer.prefix(count) where time > lastFrame && time > 0 {
        guard time <= sampledAt + 1_000_000_000, time + 8 * 3600 * 1_000_000_000 >= sampledAt else { continue }
        if origin == 0 { origin = time; previous = time }
        guard time >= origin else { continue }
        if lastFrame != 0 { maxGap = max(maxGap, time - lastFrame) }
        frames.append((time - origin) / 1000)
        lastFrame = time
      }
      if count == 0 { break }
    }
    guard origin != 0 else { return }
    if output == nil {
      output = try MeasurementFiles(root: plan.root)
      FileHandle.standardError.write(Data("READY_MEASUREMENT active=1\n".utf8))
    }
    guard let output else { return }
    let flipLimit = ready_telemetry_stream_count(reader)
    while nextFlip < flipLimit {
      let before = nextFlip
      let count = ready_telemetry_read_stream(reader, &nextFlip, &flipBuffer, flipBuffer.count)
      if nextFlip > before + UInt64(count) { lostFlips += nextFlip - before - UInt64(count) }
      for flip in flipBuffer.prefix(count) where flip.shown_ns >= origin && flip.shown_ns <= sampledAt + 1_000_000_000 {
        screen.append((flip.shown_ns - origin) / 1000)
        screen.append(UInt64(flip.latency_us))
      }
      if count == 0 { break }
    }
    let now = max(clock_gettime_nsec_np(CLOCK_UPTIME_RAW), lastFrame)
    guard now >= previous else { return }
    var info = ReadyTelemetryStreamInfo()
    _ = ready_telemetry_read_stream_info(reader, &info)
    var pressure: Int32 = -1
    var length = MemoryLayout.size(ofValue: pressure)
    if sysctlbyname("kern.memorystatus_vm_pressure_level", &pressure, &length, nil, 0) != 0 { pressure = -1 }
    let time = Double(now - origin) / 1e6
    let window = Double(now - previous) / 1e6
    let proc = cpu.sample(pid: pid, now: now)
    let card = cardSample()
    let dx = dxvk.changed(now), nv = nvidia.changed(now)
    let row = MeasurementSample(time: time, window: window, count: frames.count, flips: screen.count / 2,
      gap: Double(maxGap) / 1e6, cpu: proc, gpu: card, dxvk: dx, nvidia: nv, pressure: pressure,
      info: info, missed: lost, missedFlips: lostFlips, segment: segment)
    try output.write(frames, screen, row)
    report.add(row, frames: frames, screen: screen)
    previous = now
  }

  private func cardSample() -> [Double] {
    var sample = ReadyTelemetryGPU()
    let read = ready_telemetry_read_gpu(gpu ?? reader, &sample)
    // After the block: a reading published during this turn is not from the future.
    let now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW)
    guard read, sample.updated_ns > 0,
          now >= sample.updated_ns, now - sample.updated_ns <= 2_500_000_000,
          sample.block.schema == READY_GPU_CATALOG_V1 else { return Array(repeating: -1, count: 8) }
    let valid = sample.block.valid
    let ids = [READY_GPU_LOAD_PERCENT, READY_GPU_CORE_CLOCK_MHZ, READY_GPU_TEMPERATURE_C,
               READY_GPU_POWER_W, READY_GPU_VRAM_USED_MIB, READY_GPU_VRAM_TOTAL_MIB, READY_GPU_CLOCK_LIMIT_REASONS]
    return withUnsafeBytes(of: sample.block.values) { data in
      let values = data.bindMemory(to: Double.self)
      return ids.map { sensor in
        let v = values[Int(sensor.rawValue)]
        return v.isFinite && valid & (1 << sensor.rawValue) != 0 ? v : -1
      } + [Double(now - sample.updated_ns) / 1e6]
    }
  }
}

private struct CacheActivity {
  let directory: URL?
  let extensions: Set<String>
  private var paths: [String] = []
  private var previous: [String: Stamp] = [:]
  private var nextScan: UInt64 = 0
  private struct Stamp: Equatable { let size: off_t; let seconds: Int; let nanos: Int }

  init(directory: URL?, extensions: Set<String>) {
    self.directory = directory
    self.extensions = extensions
  }

  // Inspect metadata only. Refresh the small per-game list occasionally for new files.
  mutating func changed(_ now: UInt64) -> Int {
    guard let directory else { return -1 }
    if now >= nextScan {
      nextScan = now + 5_000_000_000
      paths.removeAll(keepingCapacity: true)
      if directory.resolvingSymlinksInPath().standardizedFileURL.path == directory.standardizedFileURL.path,
         let items = FileManager.default.enumerator(at: directory, includingPropertiesForKeys: nil,
                                                    options: [.skipsHiddenFiles, .skipsPackageDescendants]) {
        for case let file as URL in items {
          if items.level > 5 { items.skipDescendants(); continue }
          if extensions.contains(file.pathExtension) { paths.append(file.path) }
          if paths.count >= 64 { break }
        }
      }
    }
    var current: [String: Stamp] = [:]
    for path in paths {
      var st = stat()
      if lstat(path, &st) == 0 && (st.st_mode & S_IFMT) == S_IFREG {
        current[path] = Stamp(size: st.st_size, seconds: st.st_mtimespec.tv_sec, nanos: st.st_mtimespec.tv_nsec)
      }
    }
    let updated = previous.contains { path, stamp in current[path].map { $0 != stamp } ?? false }
    previous = current
    return current.isEmpty ? -1 : updated ? 1 : 0
  }
}

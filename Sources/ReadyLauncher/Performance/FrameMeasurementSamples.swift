// SPDX-License-Identifier: GPL-3.0-only
import Darwin
import Foundation
import ReadyTelemetry

struct MeasurementCPU {
  private static let timebase: Double = {
    var tb = mach_timebase_info_data_t()
    mach_timebase_info(&tb)
    return Double(tb.numer) / Double(tb.denom)
  }()
  private var previous: (pid: pid_t, time: UInt64, usage: rusage_info_v4)?
  private var threads: [UInt64: UInt64] = [:]
  private var tids = [UInt64](repeating: 0, count: 512)
  private var executablePID: pid_t = 0

  private mutating func isRenderer(_ pid: pid_t) -> Bool {
    if pid == getpid() || pid == executablePID { return true }
    var path = [CChar](repeating: 0, count: 4096)
    guard proc_pidpath(pid, &path, UInt32(path.count)) > 0,
          String(cString: path) == Bundle.main.executableURL?.path else { return false }
    executablePID = pid
    return true
  }

  /// Percent of one core. No thread names, identifiers or addresses are saved.
  mutating func sample(pid raw: UInt32, now: UInt64) -> [Double] {
    var result = [Double](repeating: -1, count: 7)
    var usage = rusage_info_v4()
    guard let pid = pid_t(exactly: raw), pid > 1, isRenderer(pid),
          withUnsafeMutablePointer(to: &usage, { ptr in
            ptr.withMemoryRebound(to: rusage_info_t?.self, capacity: 1) {
              proc_pid_rusage(pid, RUSAGE_INFO_V4, $0)
            }
          }) == 0 else {
      previous = nil
      executablePID = 0
      threads.removeAll()
      return result
    }
    result[3] = Double(usage.ri_phys_footprint) / 1048576
    var dt = 0.0
    if let old = previous, old.pid == pid, old.usage.ri_proc_start_abstime == usage.ri_proc_start_abstime,
       now > old.time {
      dt = Double(now - old.time)
      let total = Double(usage.ri_user_time) + Double(usage.ri_system_time)
      let before = Double(old.usage.ri_user_time) + Double(old.usage.ri_system_time)
      if total >= before { result[0] = (total - before) * Self.timebase * 100 / dt }
      func delta(_ current: UInt64, _ last: UInt64, scale: Double = 1) -> Double {
        current >= last ? Double(current - last) / scale : -1
      }
      result[4] = delta(usage.ri_pageins, old.usage.ri_pageins)
      result[5] = delta(usage.ri_diskio_bytesread, old.usage.ri_diskio_bytesread, scale: 1024)
      result[6] = delta(usage.ri_diskio_byteswritten, old.usage.ri_diskio_byteswritten, scale: 1024)
    }
    previous = (pid, now, usage)
    let bytes = tids.withUnsafeMutableBytes {
      proc_pidinfo(pid, PROC_PIDLISTTHREADS, 0, $0.baseAddress, Int32($0.count))
    }
    var current: [UInt64: UInt64] = [:]
    for tid in tids.prefix(max(0, Int(bytes)) / MemoryLayout<UInt64>.stride) where tid != 0 {
      var thread = proc_threadinfo()
      let size = Int32(MemoryLayout.size(ofValue: thread))
      guard proc_pidinfo(pid, PROC_PIDTHREADINFO, tid, &thread, size) == size else { continue }
      let ns = thread.pth_user_time + thread.pth_system_time
      current[tid] = ns
      // Thread times are already in ns, unlike the rusage Mach ticks.
      if dt > 0, let old = threads[tid], ns >= old {
        let percent = 100 * Double(ns - old) / dt
        if percent <= 110 { result[1] = max(result[1], min(percent, 100)) }
      }
    }
    if !current.isEmpty { result[2] = Double(current.count) }
    threads = current
    return result
  }
}

struct MeasurementSample {
  static let header = "t_ms,window_ms,frames,flips,max_ms,cpu_pct,thread_pct,threads,rss_mib,pageins,read_kib,write_kib,gpu_pct,clock_mhz,temp_c,power_w,vram_mib,vram_total_mib,clock_flags,age_gpu_ms,dxvk_write,nvidia_write,pressure,source,source_w,source_h,refresh_hz,missed,missed_flips,segment\n"
  let time, window: Double
  let count, flips: Int
  let gap: Double
  let cpu, gpu: [Double]
  let dxvk, nvidia: Int
  let pressure: Int32
  let info: ReadyTelemetryStreamInfo
  let missed, missedFlips: UInt64
  let segment: Int

  var csv: String {
    let values = (cpu + gpu).map { String(($0 * 100).rounded() / 100) }.joined(separator: ",")
    let hz = info.refresh_hz.isFinite ? info.refresh_hz : 0
    return "\(time),\(window),\(count),\(flips),\(gap),\(values),\(dxvk),\(nvidia),\(pressure),\(info.transport),\(info.source_width),\(info.source_height),\(hz),\(missed),\(missedFlips),\(segment)\n"
  }
}

/// One private folder per run, compatible with the offline report reader.
final class MeasurementFiles {
  let folder: URL
  private let frames, screen, samples: FileHandle
  private var bytes = 0
  private var checkAt = 0.0
  private(set) var full = false

  private static func hasRoom(_ url: URL) -> Bool {
    guard let capacity = try? url.resourceValues(forKeys: [.volumeAvailableCapacityKey]).volumeAvailableCapacity else {
      return false
    }
    return capacity >= 512 * 1024 * 1024
  }

  private static func create(_ url: URL) throws -> FileHandle {
    let fd = open(url.path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0o600)
    guard fd >= 0 else { throw CocoaError(.fileWriteUnknown) }
    return FileHandle(fileDescriptor: fd, closeOnDealloc: true)
  }

  init(root: URL) throws {
    let directory = root.appendingPathComponent("Misure", isDirectory: true)
    var st = stat()
    guard directory.standardizedFileURL.resolvingSymlinksInPath().path == directory.path,
          lstat(directory.path, &st) == 0, st.st_mode & S_IFMT == S_IFDIR,
          st.st_uid == geteuid(), st.st_mode & 0o077 == 0, Self.hasRoom(directory) else {
      throw CocoaError(.fileWriteNoPermission)
    }
    let stamp = DateFormatter()
    stamp.locale = Locale(identifier: "en_US_POSIX")
    stamp.dateFormat = "yyyy-MM-dd_HH-mm-ss"
    let label = stamp.string(from: Date()) + "-" + UUID().uuidString.prefix(8)
    let url = directory.appendingPathComponent(label, isDirectory: true)
    guard mkdir(url.path, 0o700) == 0 else { throw CocoaError(.fileWriteUnknown) }
    folder = url
    do {
      frames = try Self.create(url.appendingPathComponent("frame.us"))
      screen = try Self.create(url.appendingPathComponent("monitor.us"))
      samples = try Self.create(url.appendingPathComponent("campioni.csv"))
      try samples.write(contentsOf: Data(MeasurementSample.header.utf8))
    } catch {
      try? FileManager.default.removeItem(at: url)
      throw error
    }
  }

  func write(_ times: [UInt64], _ flips: [UInt64], _ row: MeasurementSample) throws {
    let sample = Data(row.csv.utf8)
    if !times.isEmpty { try frames.write(contentsOf: times.withUnsafeBytes { Data($0) }) }
    if !flips.isEmpty { try screen.write(contentsOf: flips.withUnsafeBytes { Data($0) }) }
    try samples.write(contentsOf: sample)
    bytes += sample.count + (times.count + flips.count) * 8
    if row.time >= checkAt {
      checkAt = row.time + 30_000
      if !Self.hasRoom(folder) { full = true }
    }
    if bytes >= 256 * 1024 * 1024 || row.time >= 8 * 3600 * 1000 { full = true }
  }

  func close() {
    try? frames.close()
    try? screen.close()
    try? samples.close()
  }
}

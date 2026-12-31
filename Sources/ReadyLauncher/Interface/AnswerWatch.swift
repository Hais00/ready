// SPDX-License-Identifier: GPL-3.0-only
import Darwin
import Foundation

/// Writes in the log when the main thread left the player without an answer, and what it did meanwhile: pages read back
/// from a disk, or work of its own. One question a second, and never a second one before the first has its answer.
final class AnswerWatch {
  static let shared = AnswerWatch()
  static let late: UInt64 = 150_000_000
  private let queue = DispatchQueue(label: "app.ready.answer-watch", qos: .utility)
  private var timer: DispatchSourceTimer?
  private var waiting = false

  func start() {
    queue.async { [self] in
      guard timer == nil else { return }
      let source = DispatchSource.makeTimerSource(queue: queue)
      source.schedule(deadline: .now() + 1, repeating: 1, leeway: .milliseconds(200))
      source.setEventHandler { [weak self] in self?.ask() }
      timer = source
      source.resume()
    }
  }

  private func ask() {
    guard !waiting else { return }
    waiting = true
    let before = Self.usage(), asked = clock_gettime_nsec_np(CLOCK_UPTIME_RAW)
    DispatchQueue.main.async { [self] in
      let took = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - asked
      queue.async { [self] in
        waiting = false
        if let line = Self.line(took: took, before, Self.usage()) {
          FileHandle.standardError.write(Data((line + "\n").utf8))
        }
      }
    }
  }

  static func line(took: UInt64, _ before: rusage_info_v4, _ after: rusage_info_v4) -> String? {
    guard took >= late else { return nil }
    return "READY_MAIN late ms=\(took / 1_000_000) pages=\(after.ri_pageins &- before.ri_pageins) " +
      "read_kb=\((after.ri_diskio_bytesread &- before.ri_diskio_bytesread) >> 10) " +
      "written_kb=\((after.ri_diskio_byteswritten &- before.ri_diskio_byteswritten) >> 10)"
  }

  /// All of Ready's process: a page that another thread waits for is counted too.
  static func usage() -> rusage_info_v4 {
    var info = rusage_info_v4()
    _ = withUnsafeMutablePointer(to: &info) {
      $0.withMemoryRebound(to: rusage_info_t?.self, capacity: 1) { proc_pid_rusage(getpid(), RUSAGE_INFO_V4, $0) }
    }
    return info
  }
}

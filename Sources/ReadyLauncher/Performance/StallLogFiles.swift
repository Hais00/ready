// SPDX-License-Identifier: GPL-3.0-only
import Darwin
import Foundation

/// What the threads of a measured title did in each stop. Its own processes write it
/// (Engine/LinuxWine/bridge/ReadyStallLog.h) beside the counters, and it joins the
/// frame times when the measurement ends. Engine/LinuxWine/stall_report.py reads it.
struct StallLogFiles: Sendable {
  static let environmentKey = "READY_STALL_LOG"
  private static let kind = "stalls"
  let directory: URL

  /// The directory, for the owner alone. Those that a crash has left behind go away after a day.
  init?(counters path: String) {
    let file = URL(fileURLWithPath: path), files = FileManager.default
    directory = file.deletingPathExtension().appendingPathExtension(Self.kind)
    let others = (try? files.contentsOfDirectory(at: file.deletingLastPathComponent(),
                                                 includingPropertiesForKeys: [.contentModificationDateKey])) ?? []
    for other in others where other.pathExtension == Self.kind {
      let changed = try? other.resourceValues(forKeys: [.contentModificationDateKey]).contentModificationDate
      if let changed, changed.timeIntervalSinceNow < -86_400 { try? files.removeItem(at: other) }
    }
    guard mkdir(directory.path, 0o700) == 0 else { return nil }
  }

  /// First part of the names of the files. Only the host's processes see it.
  var prefix: String { directory.appendingPathComponent("attese").path }

  /// Moves what was written into the folder of the measurement. Without one it is of no use.
  func collect(into folder: URL?) {
    let files = FileManager.default
    if let folder, let logs = try? files.contentsOfDirectory(at: directory, includingPropertiesForKeys: [.fileSizeKey]) {
      for log in logs where log.pathExtension == "txt" {
        guard let size = try? log.resourceValues(forKeys: [.fileSizeKey]).fileSize, size > 0 else { continue }
        try? files.copyItem(at: log, to: folder.appendingPathComponent(log.lastPathComponent))
      }
    }
    try? files.removeItem(at: directory)
  }
}

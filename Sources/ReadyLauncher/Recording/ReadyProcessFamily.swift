// SPDX-License-Identifier: GPL-3.0-only
import Darwin
import Foundation

/// The processes whose windows and sound belong to a recording of Ready: Ready, what it started
/// and what macOS attributes to it. Wine leaves its parent, and WebKit's sound comes from a
/// service of launchd, so neither the parent nor the responsible process alone is enough.
enum ReadyProcessFamily {
  private typealias Query = @convention(c) (pid_t) -> pid_t
  private static let responsible: Query? = {
    guard let library = dlopen("/usr/lib/system/libquarantine.dylib", RTLD_LAZY),
          let symbol = dlsym(library, "responsibility_get_pid_responsible_for_pid") else { return nil }
    return unsafeBitCast(symbol, to: Query.self)
  }()

  static func contains(_ pid: pid_t, of root: pid_t = getpid()) -> Bool {
    guard pid > 1 else { return false }
    if pid == root || responsible?(pid) == root { return true }
    var current = pid
    for _ in 0..<16 {
      var info = proc_bsdinfo()
      let size = Int32(MemoryLayout<proc_bsdinfo>.size)
      guard proc_pidinfo(current, PROC_PIDTBSDINFO, 0, &info, size) == size else { return false }
      current = pid_t(info.pbi_ppid)
      if current == root { return true }
      if current <= 1 { return false }
    }
    return false
  }
}

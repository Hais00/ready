// SPDX-License-Identifier: GPL-3.0-only
import Darwin
import Foundation

/// A short-lived, read-only mapping of an existing NVIDIA cache.
/// The driver keeps using its own file descriptors, reads and writes.
/// Construct on the launch worker and retain until the game has stopped.
final class NVIDIAResidentCache: @unchecked Sendable {
  static let setting = "READY_NVIDIA_CACHE_RESIDENT"
  static let maximum = 128 << 20

  /// Both Wine backends use the same host NVIDIA driver and cache budget.
  static func enabled(nvidia: Bool, preference: String?) -> Bool {
    nvidia && (preference == nil || preference == "1")
  }

  // Releasing the last session may overlap a new launch. Charge both to
  // the same ceiling, and do not hold the lock during filesystem calls.
  private final class Pool: @unchecked Sendable {
    private let lock = NSLock()
    private var used = 0
    func total() -> Int {
      lock.lock()
      defer { lock.unlock() }
      return used
    }
    func reserve(_ bytes: Int, limit: Int) -> Bool {
      lock.lock()
      defer { lock.unlock() }
      guard bytes <= min(limit, maximum) - used else { return false }
      used += bytes
      return true
    }
    func refund(_ bytes: Int) {
      lock.lock()
      used -= bytes
      lock.unlock()
    }
  }
  private static let pool = Pool()
  static var totalReservedBytes: Int { pool.total() }

  private struct Candidate {
    let path: String
    let priority: Int
    let info: stat
  }
  private final class Mapping {
    let address: UnsafeMutableRawPointer
    let length: Int
    let charged: Int
    init(_ address: UnsafeMutableRawPointer, _ length: Int, _ charged: Int) {
      self.address = address
      self.length = length
      self.charged = charged
    }
    static func release(_ base: UnsafeMutableRawPointer, _ bytes: Int, locked: Int, charged: Int) {
      let unlocked = locked == 0 || munlock(base, locked) == 0
      // Unmapping also removes any remaining locks. On a double failure,
      // conservatively keep the charge until the launcher exits.
      if munmap(base, bytes) == 0 || unlocked {
        NVIDIAResidentCache.pool.refund(charged)
      }
    }
    deinit { Mapping.release(address, length, locked: length, charged: charged) }
  }
  private var mappings: [Mapping] = []
  private(set) var reservedBytes = 0
  private(set) var skipped = 0
  var count: Int { mappings.count }

  /// Only use directories that Ready has itself made for this profile and game.
  /// Never scan custom driver paths or the user's home directory.
  static func roots(for directory: URL, cache: String, managedHome: Bool = true) -> [URL] {
    switch cache {
    case "NVIDIA": return [directory.appendingPathComponent("GLCache")]
    case "Linux":
      var paths = ["nvidia/GLCache"]
      if managedHome { paths += ["home/.cache/nvidia/GLCache", "home/.nv/GLCache"] }
      return paths.map { directory.appendingPathComponent($0) }
    default: return []
    }
  }

  /// The pair may change between enumeration and open. A replaced or oversized
  /// file is skipped. Do not dereference mapped data in the launcher. Skip this optimization
  /// when a file disappears or the system refuses a lock.
  init?(roots: [URL], budget: Int = maximum, cancelled: () -> Bool = { false }) {
    let limit = min(budget, Self.maximum)
    let page = Int(getpagesize())
    guard limit >= page, !cancelled() else { return nil }
    let baseFlags = O_RDONLY | O_CLOEXEC | O_NOFOLLOW_ANY | O_NONBLOCK
    var candidates = [Candidate]()
    var remaining = 1024
    func isHex(_ text: Substring) -> Bool {
      (8...64).contains(text.utf8.count) && text.utf8.allSatisfy {
        (48...57).contains($0) || (65...70).contains($0) || (97...102).contains($0)
      }
    }
    func scan(_ path: String, depth: Int, priority: Int) {
      guard remaining > 0, !cancelled() else { return }
      let fd = open(path, baseFlags | O_DIRECTORY)
      guard fd >= 0 else { return }
      guard let dir = fdopendir(fd) else { close(fd); return }
      defer { closedir(dir) }
      while remaining > 0, !cancelled(), let entry = readdir(dir) {
        let name = withUnsafePointer(to: &entry.pointee.d_name) {
          $0.withMemoryRebound(to: CChar.self, capacity: Int(entry.pointee.d_namlen) + 1) {
            String(cString: $0)
          }
        }
        if name == "." || name == ".." { continue }
        remaining -= 1
        let child = path + "/" + name
        if depth < 3, isHex(name[...]) { scan(child, depth: depth + 1, priority: priority); continue }
        guard name.hasSuffix(".bin") || name.hasSuffix(".toc"), isHex(name.dropLast(4)) else { continue }
        var info = stat()
        guard fstatat(fd, name, &info, AT_SYMLINK_NOFOLLOW) == 0,
              info.st_mode & S_IFMT == S_IFREG, info.st_uid == geteuid(),
              info.st_nlink == 1, info.st_size > 0, info.st_size <= limit else { continue }
        candidates.append(Candidate(path: child, priority: priority, info: info))
      }
    }
    for (priority, root) in roots.enumerated() where root.isFileURL && root.lastPathComponent == "GLCache" {
      scan(root.path, depth: 0, priority: priority)
    }
    var seen = Set<String>()
    for candidate in candidates.sorted(by: {
      if $0.priority != $1.priority { return $0.priority < $1.priority }
      if $0.info.st_mtimespec.tv_sec == $1.info.st_mtimespec.tv_sec { return $0.path < $1.path }
      return $0.info.st_mtimespec.tv_sec > $1.info.st_mtimespec.tv_sec
    }) {
      if cancelled() { return nil }
      if mappings.count == 64 { break }
      let fd = open(candidate.path, baseFlags)
      guard fd >= 0 else { skipped += 1; continue }
      defer { close(fd) }
      var info = stat()
      guard fstat(fd, &info) == 0, info.st_mode & S_IFMT == S_IFREG,
            info.st_dev == candidate.info.st_dev, info.st_ino == candidate.info.st_ino,
            info.st_size == candidate.info.st_size, info.st_uid == geteuid(),
            info.st_nlink == 1 else { skipped += 1; continue }
      guard seen.insert("\(info.st_dev):\(info.st_ino)").inserted else { continue }
      let bytes = Int(info.st_size)
      let rounded = (bytes + page - 1) / page * page
      guard rounded <= limit - reservedBytes, Self.pool.reserve(rounded, limit: limit) else {
        skipped += 1
        continue
      }
      guard let base = mmap(nil, bytes, PROT_READ, MAP_SHARED, fd, 0), base != MAP_FAILED else {
        Self.pool.refund(rounded)
        skipped += 1
        continue
      }
      // A regular file can block despite O_NONBLOCK. Check cancellation
      // between chunks and undo a partial lock before trying another file.
      var locked = 0
      while locked < bytes && !cancelled() {
        let length = min(2 << 20, bytes - locked)
        if mlock(base.advanced(by: locked), length) != 0 { break }
        locked += length
      }
      guard locked == bytes else {
        Mapping.release(base, bytes, locked: locked, charged: rounded)
        skipped += 1
        continue
      }
      reservedBytes += rounded
      mappings.append(Mapping(base, bytes, rounded))
    }
    if mappings.isEmpty || cancelled() { return nil }
  }
}

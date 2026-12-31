// SPDX-License-Identifier: GPL-3.0-only
import Darwin
import Foundation

/// A bind on another device is a volume boundary inside Z:. Wine cannot
/// translate a mount folder such as "Z:\game" with QueryDosDevice. Give the
/// install its own DOS root, keeping the original read-only LKD bind.
public enum LinuxWineGameDrive {
  public enum Mount: String {
    case resident = "/game"
    case standalone = "/mnt/ready-game"
  }

  private static var invalid: LauncherError {
    .invalid(loc("La cartella delle unità di Wine Linux non è sicura o non è accessibile."))
  }

  public static func prepare(home: URL, prefix: LinuxWinePrefix, mount: Mount,
                             installation: URL, guestRoot: URL) throws -> String? {
    var game = stat(), root = stat()
    guard stat(installation.path, &game) == 0, stat(guestRoot.path, &root) == 0,
          (game.st_mode & S_IFMT) == S_IFDIR, (root.st_mode & S_IFMT) == S_IFDIR else {
      throw invalid
    }
    guard game.st_dev != root.st_dev else { return nil }
    return try bind(home: home, prefix: prefix, mount: mount)
  }

  private static func openDirectory(_ parent: Int32, _ name: String, create: Bool = false) throws -> Int32 {
    if create && mkdirat(parent, name, 0o700) != 0 && errno != EEXIST { throw invalid }
    let fd = openat(parent, name, O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW)
    guard fd >= 0 else { throw invalid }
    var info = stat()
    guard fstat(fd, &info) == 0, info.st_uid == geteuid(), info.st_mode & 0o022 == 0 else {
      close(fd)
      throw invalid
    }
    return fd
  }

  /// Wine normally creates these links on first run. If dosdevices is
  /// already present the Wine initializer leaves it untouched. Publish
  /// the complete initial set atomically so a failed launch is retryable.
  private static func devices(in prefix: Int32) throws -> Int32 {
    var info = stat()
    if fstatat(prefix, "dosdevices", &info, AT_SYMLINK_NOFOLLOW) == 0 {
      return try openDirectory(prefix, "dosdevices")
    }
    guard errno == ENOENT else { throw invalid }
    close(try openDirectory(prefix, "drive_c", create: true))
    let temporary = ".ready-devices-" + UUID().uuidString
    guard mkdirat(prefix, temporary, 0o700) == 0 else { throw invalid }
    var published = false
    defer { if !published { unlinkat(prefix, temporary, AT_REMOVEDIR) } }
    let fd = try openDirectory(prefix, temporary)
    defer {
      if !published {
        unlinkat(fd, "c:", 0)
        unlinkat(fd, "z:", 0)
        close(fd)
      }
    }
    guard symlinkat("../drive_c", fd, "c:") == 0, symlinkat("/", fd, "z:") == 0,
          renameatx_np(prefix, temporary, prefix, "dosdevices", UInt32(RENAME_EXCL)) == 0 else {
      throw invalid
    }
    published = true
    return fd
  }

  static func bind(home: URL, prefix: LinuxWinePrefix, mount: Mount) throws -> String? {
    let owner = try openDirectory(AT_FDCWD, home.path)
    defer { close(owner) }
    guard flock(owner, LOCK_EX | LOCK_NB) == 0 else { throw LauncherError.busy }
    let directory = try openDirectory(owner, prefix.rawValue, create: true)
    defer { close(directory) }
    let fd = try devices(in: directory)
    defer { close(fd) }

    func occupied(_ name: String) throws -> Bool {
      var st = stat()
      if fstatat(fd, name, &st, AT_SYMLINK_NOFOLLOW) == 0 { return true }
      guard errno == ENOENT else { throw invalid }
      return false
    }
    func matches(_ name: String) -> Bool {
      let target = Array(mount.rawValue.utf8)
      var data = [UInt8](repeating: 0, count: target.count + 1)
      let count = data.withUnsafeMutableBytes { raw in
        readlinkat(fd, name, raw.baseAddress!.assumingMemoryBound(to: CChar.self), raw.count)
      }
      return count == target.count && data.prefix(count).elementsEqual(target)
    }

    // Prefer a stable existing assignment over a newly freed earlier letter.
    // Avoid floppy/system/root letters and raw devices, including dangling links.
    var free: [String] = []
    for character in "rstuvwxydefghijklmnopq" {
      let name = String(character) + ":"
      let upper = name.uppercased()
      if try occupied(name + ":") || occupied(upper + ":") { continue }
      if try occupied(name) {
        guard matches(name) else { continue }
        if try occupied(upper), !matches(upper) { continue }
        return String(character).uppercased()
      } else if try !occupied(upper) {
        free.append(name)
      }
    }
    for name in free {
      if symlinkat(mount.rawValue, fd, name) != 0 {
        guard errno == EEXIST else { throw invalid }
        if !matches(name) { continue }
      }
      return String(name.prefix(1)).uppercased()
    }
    // Preserve the original Z: path if the user assigned every letter.
    return nil
  }
}

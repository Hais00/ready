// SPDX-License-Identifier: GPL-3.0-only
import Darwin
import DiskArbitration
import Foundation
import IOKit
import LauncherCore

/// A connected disk that can receive a new Ready library.
struct InstallVolume: Equatable {
  let root: URL
  let name: String
  let freeBytes: UInt64
  let totalBytes: UInt64
}

/// The disks of this Mac, read without waiting for any of them: the kernel
/// answers from its own table, where a dead network mount costs nothing.
/// Only a local disk is ever looked at more closely.
enum InstallVolumes {
  struct Mount: Equatable {
    var path: String
    var device: String
    var type = "apfs"
    var flags = UInt32(MNT_LOCAL)
    var freeBytes: UInt64 = 0
    var totalBytes: UInt64 = 0
  }

  /// What the mount table does not say.
  struct Traits: Equatable {
    var diskImage = false
    var backup = false
    var system = false
    var writable = true
  }

  /// No game library makes sense on a disk with less room than this.
  static let minimumFree: UInt64 = 1_000_000_000

  static func mounts() -> [Mount] {
    let known = getfsstat(nil, 0, MNT_NOWAIT)
    guard known > 0 else { return [] }
    var table = Array(repeating: statfs(), count: Int(known) + 8)
    let size = Int32(MemoryLayout<statfs>.stride * table.count)
    let count = table.withUnsafeMutableBufferPointer { getfsstat($0.baseAddress, size, MNT_NOWAIT) }
    return table.prefix(Int(max(0, count))).map(Mount.init)
  }

  /// The disk itself, or nil on an answer that cannot be a local disk.
  static func mount(at path: String) -> Mount? {
    var info = statfs()
    return statfs(path, &info) == 0 ? Mount(info) : nil
  }

  static func suitable(_ mount: Mount) -> Bool {
    let refused = [MNT_RDONLY, MNT_DONTBROWSE, MNT_ROOTFS, MNT_AUTOMOUNTED].reduce(UInt32(0)) { $0 | UInt32($1) }
    guard mount.flags & UInt32(MNT_LOCAL) != 0, mount.flags & refused == 0,
          mount.path.hasPrefix("/Volumes/"), mount.device.hasPrefix("/dev/disk"),
          mount.freeBytes >= minimumFree else { return false }
    // FAT ends at 4 GB for a file. The others are discs.
    guard !["msdos", "cd9660", "udf", "cddafs"].contains(mount.type) else { return false }
    return !mount.path.split(separator: "/").contains { $0.hasPrefix(".") }
  }

  static func suitable(_ traits: Traits) -> Bool {
    traits.writable && !traits.diskImage && !traits.backup && !traits.system
  }

  /// Only names and attributes are read, never the contents of a folder.
  static func traits(of mount: Mount) -> Traits {
    var result = Traits(writable: access(mount.path, W_OK) == 0)
    let bsd = String(mount.device.dropFirst("/dev/".count))
    if let session = DASessionCreate(kCFAllocatorDefault),
       let disk = DADiskCreateFromBSDName(kCFAllocatorDefault, session, bsd),
       let facts = DADiskCopyDescription(disk) as? [String: Any] {
      result.diskImage = facts[kDADiskDescriptionDeviceProtocolKey as String] as? String == "Virtual Interface"
        || facts[kDADiskDescriptionDeviceModelKey as String] as? String == "Disk Image"
    }
    let volume = IOServiceGetMatchingService(kIOMainPortDefault, IOBSDNameMatching(kIOMainPortDefault, 0, bsd))
    if volume != 0 {
      let roles = IORegistryEntryCreateCFProperty(volume, "Role" as CFString, kCFAllocatorDefault, 0)?
        .takeRetainedValue() as? [String] ?? []
      IOObjectRelease(volume)
      result.backup = roles.contains("Backup")
      result.system = roles.contains { $0 != "Backup" && $0 != "User" }
    }
    func holds(_ name: String) -> Bool { access(mount.path + "/" + name, F_OK) == 0 }
    if holds("Backups.backupdb") { result.backup = true }
    if holds("System/Library/CoreServices/SystemVersion.plist") || holds(".IABootFiles") { result.system = true }
    return result
  }

  /// Every disk that can receive a library, the roomiest first.
  static func available() -> [InstallVolume] {
    choose(mounts(), traits: traits)
  }

  static func choose(_ mounts: [Mount], traits: (Mount) -> Traits) -> [InstallVolume] {
    mounts.filter { suitable($0) && suitable(traits($0)) }
      .sorted { $0.freeBytes > $1.freeBytes }
      .map { InstallVolume(root: URL(fileURLWithPath: $0.path, isDirectory: true), name: diskName($0.path),
                           freeBytes: $0.freeBytes, totalBytes: $0.totalBytes) }
  }

  private static let startupDisk: String = {
    let value = try? URL(fileURLWithPath: "/").resourceValues(forKeys: [.volumeNameKey]).volumeName
    return value ?? "Macintosh HD"
  }()

  /// From the path alone: the disk may be disconnected.
  static func diskName(_ path: String) -> String {
    let parts = path.split(separator: "/")
    return parts.count > 1 && parts[0] == "Volumes" ? String(parts[1]) : startupDisk
  }
}

private extension InstallVolumes.Mount {
  init(_ info: statfs) {
    func text<T>(_ field: T) -> String {
      withUnsafeBytes(of: field) { bytes in
        String(decoding: bytes.prefix { $0 != 0 }, as: UTF8.self)
      }
    }
    let block = UInt64(info.f_bsize)
    self.init(path: text(info.f_mntonname), device: text(info.f_mntfromname), type: text(info.f_fstypename),
              flags: info.f_flags, freeBytes: info.f_bavail.multipliedReportingOverflow(by: block).partialValue,
              totalBytes: info.f_blocks.multipliedReportingOverflow(by: block).partialValue)
  }
}

/// One element of the choice: where the game can go, or which edition of it.
struct InstallPlace: Equatable {
  enum Target: Equatable {
    case library(UUID)
    case standardLibrary
    case newLibrary(URL)
    case edition(String)

    /// The disk of a library that does not exist yet.
    var name: String? {
      switch self {
      case .standardLibrary: return InstallVolumes.diskName("/")
      case .newLibrary(let disk): return InstallVolumes.diskName(disk.path)
      case .library, .edition: return nil
      }
    }

    /// The registered library, made now when it does not exist yet.
    func resolve(_ registry: StorageLibraryRepository) throws -> UUID {
      switch self {
      case .library(let id): return id
      case .standardLibrary: return try registry.ensureStandardLibrary().id
      case .newLibrary(let disk): return try registry.create(in: disk).id
      case .edition: throw StorageLibraryFailure.notFound
      }
    }
  }

  enum Obstacle: Equatable {
    case offline, missing, changed, readOnly, unreachable

    var text: String {
      switch self {
      case .offline: return loc("Disco non collegato")
      case .missing: return loc("Cartella non trovata")
      case .changed: return loc("Disco o cartella diversi")
      case .readOnly: return loc("Sola lettura")
      case .unreachable: return loc("Non accessibile")
      }
    }
  }

  /// Every symbol that a place can carry, for the external display.
  static let symbols: Set<String> = ["internaldrive", "externaldrive", "plus", "desktopcomputer", "apple.logo", "arrow.left"]

  let target: Target
  var title: String
  /// Only an edition has one. A library is its disk.
  var subtitle = ""
  var symbol: String
  var freeBytes: UInt64 = 0
  var totalBytes: UInt64 = 0
  var isDefault = false
  var obstacle: Obstacle?
  /// An edition says something of its own instead of the room.
  var note: String?

  var id: String {
    switch target {
    case .library(let id): return id.uuidString
    case .standardLibrary: return "standard"
    case .newLibrary(let disk): return "new:" + disk.path
    case .edition(let id): return "edition:" + id
    }
  }

  var isEdition: Bool { if case .edition = target { return true } else { return false } }

  func accepts(_ bytes: UInt64?) -> Bool {
    obstacle == nil && (isEdition || freeBytes >= bytes ?? 0)
  }

  /// The default library first, then Ready's own, then the others as they
  /// were added: the order in which a game used to be placed.
  static func libraries(_ statuses: [StorageLibraryStatus], standardRoot: URL,
                        mounts: [InstallVolumes.Mount]) -> [InstallPlace] {
    let ordered = statuses.enumerated().sorted { a, b in
      func rank(_ status: StorageLibraryStatus) -> Int {
        status.isDefault ? 0 : status.library.rootPath == standardRoot.path ? 1 : 2
      }
      return (rank(a.element), a.offset) < (rank(b.element), b.offset)
    }
    let disks = statuses.map { InstallVolumes.diskName($0.library.rootPath) }
    return ordered.map { _, status in
      let path = status.library.rootPath, disk = InstallVolumes.diskName(path)
      // The disk is the name, not the folder. Only one that someone renamed,
      // or that shares its disk with another, says more.
      let plain = status.library.name == (path as NSString).lastPathComponent && disks.filter { $0 == disk }.count == 1
      let obstacle: Obstacle?
      switch status.availability {
      case .online: obstacle = nil
      case .offline:
        let connected = !path.hasPrefix("/Volumes/") || mounts.contains { path.hasPrefix($0.path + "/") && $0.path != "/" }
        obstacle = connected ? .missing : .offline
      case .changedVolume: obstacle = .changed
      case .readOnly: obstacle = .readOnly
      case .unavailable: obstacle = .unreachable
      }
      return InstallPlace(target: .library(status.id), title: plain ? disk : "\(status.library.name) · \(disk)",
                          symbol: path.hasPrefix("/Volumes/") ? "externaldrive" : "internaldrive",
                          freeBytes: status.availableBytes, totalBytes: status.totalBytes,
                          isDefault: status.isDefault, obstacle: obstacle)
    }
  }

  /// Ready's own location in the home folder, while it holds no library.
  static func standard(_ statuses: [StorageLibraryStatus], root: URL) -> InstallPlace? {
    guard !statuses.contains(where: { overlap($0.library.rootPath, root.path) }),
          let disk = InstallVolumes.mount(at: root.deletingLastPathComponent().path) else { return nil }
    let readOnly = access(root.deletingLastPathComponent().path, W_OK) != 0
    return InstallPlace(target: .standardLibrary, title: loc("Nuova libreria su %1$@", InstallVolumes.diskName(root.path)),
                        symbol: "plus",
                        freeBytes: disk.freeBytes, totalBytes: disk.totalBytes, obstacle: readOnly ? .readOnly : nil)
  }

  static func volumes(_ volumes: [InstallVolume], statuses: [StorageLibraryStatus]) -> [InstallPlace] {
    volumes.filter { volume in
      // A disconnected library may still name this path: it stays in charge.
      !statuses.contains { $0.library.rootPath.hasPrefix(volume.root.path + "/") }
    }.map { volume in
      InstallPlace(target: .newLibrary(volume.root), title: loc("Nuova libreria su %1$@", volume.name),
                   symbol: "plus",
                   freeBytes: volume.freeBytes, totalBytes: volume.totalBytes)
    }
  }

  private static func overlap(_ a: String, _ b: String) -> Bool {
    a == b || a.hasPrefix(b + "/") || b.hasPrefix(a + "/")
  }

  static func bytes(_ value: UInt64) -> String {
    ByteCountFormatter.string(fromByteCount: Int64(min(value, UInt64(Int64.max))), countStyle: .file)
  }
}

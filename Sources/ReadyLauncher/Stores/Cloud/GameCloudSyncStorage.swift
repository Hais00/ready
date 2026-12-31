// SPDX-License-Identifier: GPL-3.0-only
import CryptoKit
import Darwin
import Foundation
import LauncherCore

enum GameCloudSyncFailure: LocalizedError {
  case invalidConfiguration, unavailableFile, changed, busy, offline, remote(String), cancelled

  var errorDescription: String? {
    switch self {
    case .invalidConfiguration: return loc("Le associazioni dei salvataggi cloud non sono disponibili.")
    case .unavailableFile: return loc("Il file locale o la sua cartella non è disponibile.")
    case .changed: return loc("Un salvataggio è cambiato durante la sincronizzazione. Riprova dopo averlo controllato.")
    case .busy: return loc("La sincronizzazione è già in corso per questo gioco.")
    case .offline: return loc("La sessione dello store non è disponibile per la sincronizzazione.")
    case .remote(let code):
      if code == "cloud_version_changed" { return Self.changed.errorDescription }
      if code == "cloud_upload_unconfirmed" { return loc("Il caricamento non è confermato. Controlla la versione sul cloud prima di riprovare.") }
      if code == "cloud_unsafe_path" { return loc("La cartella o i file dei salvataggi non possono essere sincronizzati in sicurezza.") }
      if code == "cloud_file_too_large" { return loc("I salvataggi superano i limiti di dimensione o di numero di file.") }
      if code == "backend_missing" { return loc("Installa i componenti dello store di Ready per sincronizzare i salvataggi.") }
      return loc("Lo store non ha completato la sincronizzazione.")
    case .cancelled: return loc("Sincronizzazione annullata.")
    }
  }
}

enum CloudSaveProvider: Sendable {
  case steam, epic

  var directory: String { self == .steam ? "SteamCloud" : "EpicCloud" }
  var title: String { self == .steam ? "Steam Cloud" : "Epic Cloud" }
  var digestLength: Int { self == .steam ? 40 : 64 }
}

struct SteamCloudBinding: Codable, Equatable, Sendable {
  let name: String
  let localPath: String
  var baseline: String?
}

struct GameCloudSyncStore: Sendable {
  let root: URL
  let profile: UUID
  let account: String
  let appID: String
  let variantID: String
  let provider: CloudSaveProvider
  let platform: String?
  let linuxPrefix: LinuxWinePrefix?

  init(root: URL, profile: UUID, account: String, appID: UInt32, variantID: String,
    linuxPrefix: LinuxWinePrefix? = nil) {
    self.init(root: root, profile: profile, account: account, appID: String(appID),
      variantID: variantID, provider: .steam, platform: nil, linuxPrefix: linuxPrefix)
  }

  init(root: URL, profile: UUID, account: String, appID: String, variantID: String,
    provider: CloudSaveProvider, platform: String?, linuxPrefix: LinuxWinePrefix? = nil) {
    self.root = root
    self.profile = profile
    self.account = account
    self.appID = appID
    self.variantID = variantID
    self.provider = provider
    self.platform = platform
    self.linuxPrefix = linuxPrefix
  }

  private var appKey: String { provider == .steam ? appID : SafePath.key(appID) }
  private var appDirectory: String { "Profiles/\(profile.uuidString)/\(provider.directory)/\(account)/\(appKey)" }
  private var fileName: String {
    SafePath.key(variantID) + (linuxPrefix.map { ".linux-" + $0.rawValue } ?? "") + ".json"
  }

  /// Any account linked a save of this title in that prefix.
  static func isLinked(root: URL, profile: UUID, store: Store, appID: String, prefix: LinuxWinePrefix) -> Bool {
    let provider: CloudSaveProvider
    switch store {
    case .steam: provider = .steam
    case .epic: provider = .epic
    default: return false
    }
    let fm = FileManager.default, app = provider == .steam ? appID : SafePath.key(appID)
    let accounts = root.appendingPathComponent("Profiles/\(profile.uuidString)/\(provider.directory)", isDirectory: true)
    return ((try? fm.contentsOfDirectory(atPath: accounts.path)) ?? []).contains { account in
      ((try? fm.contentsOfDirectory(atPath: accounts.appendingPathComponent(account + "/" + app).path)) ?? [])
        .contains { $0.hasSuffix(".linux-" + prefix.rawValue + ".json") }
    }
  }

  private var linuxDrivePath: String? {
    linuxPrefix?.drive(profile: profile, store: provider == .steam ? .steam : .epic, appID: appID)
  }

  var linuxDrive: URL? {
    guard let drive = linuxDrivePath,
      (try? SafePath.requireDirectoryChain(drive, under: root)) != nil else { return nil }
    return root.standardizedFileURL.resolvingSymlinksInPath().appendingPathComponent(drive, isDirectory: true)
  }

  var linuxEdition: String? {
    linuxPrefix.map { $0 == .vulkan ? "Windows · Wine Linux Vulkan" : "Windows · Wine Linux Apple" }
  }

  // Keep the user's explicit binding. A different renderer can have an
  // entirely different local save history and needs a fresh baseline.
  func validateLocalSave(_ path: String) throws {
    guard linuxPrefix != nil else { return }
    guard let relativeDrive = linuxDrivePath, let drive = linuxDrive,
      SteamCloudLocal.isAbsolute(path), path.hasPrefix(drive.path + "/") else {
      throw GameCloudSyncFailure.unavailableFile
    }
    let components = path.dropFirst(drive.path.count + 1).split(separator: "/", omittingEmptySubsequences: false)
    // A folder transfer must never replace a user, an entire Documents
    // folder, AppData, the prefix, its registry or its Windows DLLs.
    let names = components.map { $0.lowercased() }
    let users = names.first == "users" && names.count >= 4 &&
      (names[2] != "appdata" || names.count >= 5)
    let shared = names.first == "programdata" && names.count >= 2
    guard (users || shared), components.allSatisfy({ !$0.isEmpty && $0 != "." && $0 != ".." }) else {
      throw GameCloudSyncFailure.unavailableFile
    }
    let directories = provider == .steam ? components.dropLast() : components[...]
    try SafePath.requireDirectoryChain(relativeDrive + "/" + directories.joined(separator: "/"), under: root)
    if provider == .steam {
      var file = stat()
      if lstat(path, &file) == 0 {
        guard file.st_mode & S_IFMT == S_IFREG, file.st_uid == getuid(), file.st_nlink == 1 else {
          throw GameCloudSyncFailure.unavailableFile
        }
      } else if errno != ENOENT { throw GameCloudSyncFailure.unavailableFile }
    }
  }

  final class Lease {
    fileprivate let fd: Int32
    fileprivate init(_ fd: Int32) { self.fd = fd }
    deinit { close(fd) }
  }

  private func checkedPath(_ relative: String, directory: Bool, create: Bool = false) throws -> URL {
    let validAccount = provider == .steam
      ? !account.isEmpty && account.utf8.count <= 20 && account.utf8.allSatisfy { (48...57).contains($0) }
      : Self.validDigest(account.lowercased(), length: 32)
    guard validAccount else { throw GameCloudSyncFailure.invalidConfiguration }
    let parents = directory ? relative : String(relative.prefix(upTo: relative.lastIndex(of: "/")!))
    try SafePath.requireDirectoryChain(parents, under: root)
    let path = try SafePath.resolve(relative, under: root)
    if create {
      try FileManager.default.createDirectory(at: path, withIntermediateDirectories: true,
        attributes: [.posixPermissions: 0o700])
      try SafePath.requireDirectoryChain(relative, under: root)
    }
    return path
  }

  func lock() throws -> Lease {
    let directory = try checkedPath(appDirectory, directory: true, create: true)
    let fd = open(directory.appendingPathComponent("sync.lock").path, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0o600)
    guard fd >= 0 else { throw GameCloudSyncFailure.invalidConfiguration }
    let lease = Lease(fd)
    var st = stat()
    guard fstat(fd, &st) == 0, st.st_mode & S_IFMT == S_IFREG, st.st_uid == getuid(),
      st.st_nlink == 1, st.st_mode & 0o077 == 0 else { throw GameCloudSyncFailure.invalidConfiguration }
    guard flock(lease.fd, LOCK_EX | LOCK_NB) == 0 else { throw GameCloudSyncFailure.busy }
    return lease
  }

  func load() throws -> [SteamCloudBinding] {
    let dir = try checkedPath(appDirectory, directory: true)
    let url = dir.appendingPathComponent(fileName)
    guard let file = try SteamCloudLocal.read(url, maximum: 1_048_576) else { return [] }
    let values = try JSONDecoder().decode([SteamCloudBinding].self, from: file.bytes)
    var names = Set<String>(), locations = Set<String>()
    for value in values {
      guard !value.name.isEmpty, value.name.utf8.count <= 4096,
        SteamCloudLocal.isAbsolute(value.localPath),
        names.insert(value.name).inserted, locations.insert(value.localPath).inserted,
        value.baseline.map({ Self.validDigest($0, length: provider.digestLength) }) != false,
        provider == .steam || value.name == "saves"
      else { throw GameCloudSyncFailure.invalidConfiguration }
    }
    return values
  }

  func save(_ values: [SteamCloudBinding]) throws {
    let dir = try checkedPath(appDirectory, directory: true, create: true)
    let bytes = try JSONEncoder().encode(values)
    guard bytes.count <= 1_048_576 else { throw GameCloudSyncFailure.invalidConfiguration }
    try AtomicFile.writePrivate(bytes, to: dir.appendingPathComponent(fileName))
  }

  func bind(name: String, to path: String?) throws {
    if let path { try validateLocalSave(path) }
    let lease = try lock()
    defer { withExtendedLifetime(lease) {} }
    var values = try load()
    if values.first(where: { $0.name == name })?.localPath == path { return }
    values.removeAll { $0.name == name }
    if let path {
      guard !values.contains(where: { $0.localPath == path }) else {
        throw LauncherError.invalid(loc("Questo percorso è già associato a un altro salvataggio."))
      }
      values.append(SteamCloudBinding(name: name, localPath: path, baseline: nil))
    }
    try save(values)
  }

  func backup(named name: String) throws -> URL {
    let relative = "Backups/\(provider.directory)/\(profile.uuidString)/\(account)/\(appKey)/\(UUID().uuidString)"
    return try checkedPath(relative, directory: true, create: true).appendingPathComponent(name)
  }

  static func validDigest(_ hash: String, length: Int) -> Bool {
    hash.utf8.count == length && hash.utf8.allSatisfy { (48...57).contains($0) || (97...102).contains($0) }
  }
}

enum SteamCloudLocal {
  static let maximum = 100_000_000

  struct Stamp: Equatable, Sendable {
    let device: dev_t
    let inode: ino_t
    let size: off_t
    let modifiedSeconds: Int
    let modifiedNanos: Int
    let changedSeconds: Int
    let changedNanos: Int

    init(_ info: stat) {
      device = info.st_dev
      inode = info.st_ino
      size = info.st_size
      modifiedSeconds = info.st_mtimespec.tv_sec
      modifiedNanos = info.st_mtimespec.tv_nsec
      changedSeconds = info.st_ctimespec.tv_sec
      changedNanos = info.st_ctimespec.tv_nsec
    }

    func matchesAfterRename(_ other: Stamp) -> Bool {
      device == other.device && inode == other.inode && size == other.size &&
        modifiedSeconds == other.modifiedSeconds && modifiedNanos == other.modifiedNanos
    }
  }

  struct Snapshot: Sendable {
    let stamp: Stamp
    let bytes: Data
    var sha: String { Insecure.SHA1.hash(data: bytes).map { String(format: "%02x", $0) }.joined() }
  }

  static func isAbsolute(_ path: String) -> Bool {
    path.hasPrefix("/") && path != "/" && !path.utf8.contains(0) &&
      !path.split(separator: "/").contains(where: { $0 == "." || $0 == ".." })
  }

  static func isDigest(_ hash: String) -> Bool {
    GameCloudSyncStore.validDigest(hash, length: 40)
  }

  static func target(_ url: URL) throws -> URL {
    let path = url.standardizedFileURL
    let parent = path.deletingLastPathComponent().resolvingSymlinksInPath()
    var info = stat()
    guard isAbsolute(path.path), stat(parent.path, &info) == 0, info.st_mode & S_IFMT == S_IFDIR else {
      throw GameCloudSyncFailure.unavailableFile
    }
    let target = parent.appendingPathComponent(path.lastPathComponent)
    _ = try stamp(target)
    return target
  }

  static func stamp(_ url: URL) throws -> Stamp? {
    guard isAbsolute(url.path), url.deletingLastPathComponent().resolvingSymlinksInPath().path ==
      url.deletingLastPathComponent().path else { throw GameCloudSyncFailure.unavailableFile }
    var info = stat()
    if lstat(url.path, &info) != 0 {
      if errno == ENOENT { return nil }
      throw GameCloudSyncFailure.unavailableFile
    }
    guard info.st_mode & S_IFMT == S_IFREG, info.st_uid == getuid(), info.st_size >= 0 else {
      throw GameCloudSyncFailure.unavailableFile
    }
    return Stamp(info)
  }

  static func read(_ url: URL, maximum: Int = maximum) throws -> Snapshot? {
    guard let expected = try stamp(url) else { return nil }
    let fd = open(url.path, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC)
    guard fd >= 0 else { throw GameCloudSyncFailure.unavailableFile }
    let handle = FileHandle(fileDescriptor: fd, closeOnDealloc: true)
    defer { try? handle.close() }
    var info = stat()
    guard fstat(fd, &info) == 0, info.st_mode & S_IFMT == S_IFREG,
      Stamp(info) == expected, expected.size <= maximum else { throw GameCloudSyncFailure.unavailableFile }
    var bytes = Data()
    while let chunk = try handle.read(upToCount: min(128 * 1024, Int(expected.size) - bytes.count + 1)), !chunk.isEmpty {
      bytes.append(chunk)
      guard bytes.count <= expected.size else { throw GameCloudSyncFailure.changed }
    }
    guard fstat(fd, &info) == 0, Stamp(info) == expected, bytes.count == expected.size, try stamp(url) == expected else {
      throw GameCloudSyncFailure.changed
    }
    return Snapshot(stamp: expected, bytes: bytes)
  }

  /// The displaced inode survives the atomic swap, even if an external writer
  /// replaced it between validation and publication.
  static func install(_ stage: URL, at destination: URL, expected: Stamp?) throws {
    guard try stamp(destination) == expected else { throw GameCloudSyncFailure.changed }
    if expected == nil {
      guard renamex_np(stage.path, destination.path, UInt32(RENAME_EXCL)) == 0 else {
        throw GameCloudSyncFailure.unavailableFile
      }
      return
    }
    guard renamex_np(stage.path, destination.path, UInt32(RENAME_SWAP)) == 0 else {
      throw GameCloudSyncFailure.unavailableFile
    }
    guard let expected, let displaced = try stamp(stage), expected.matchesAfterRename(displaced) else {
      // The staged name now holds the unexpected local file. Keep it alongside
      // the selected destination rather than deleting a concurrent write.
      throw GameCloudSyncFailure.changed
    }
    try? FileManager.default.removeItem(at: stage)
  }
}

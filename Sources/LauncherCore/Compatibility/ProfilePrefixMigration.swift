// SPDX-License-Identifier: GPL-3.0-only
import Darwin
import Foundation

/// Non-destructive promotion of an existing game environment to the profile's
/// common Windows environment. Registry/DLL trees from different Windows
/// installations cannot safely be merged: one is the seed, all others remain
/// intact, with that limitation recorded in a private durable receipt.
public enum ProfilePrefixMigration {
  public struct Receipt: Codable {
    public var schema = 1
    public var id: UUID
    public var profile: UUID
    public var status: String
    public var seed: String?
    public var retainedPrefixes: [String]
    public var unmergedRegistries: [String]
    public var conflicts: [String]
  }
  public static func receiptURL(paths: LauncherPaths, profile: UUID) -> URL {
    paths.root.appendingPathComponent("Migration/ProfilePrefixes/" + profile.uuidString + "/current.json")
  }
  public static func receipt(paths: LauncherPaths, profile: UUID) throws -> Receipt? {
    try validateProfileDirectories(paths: paths, profile: profile)
    let url = receiptURL(paths: paths, profile: profile)
    guard try kind(url) != nil else { return nil }
    guard try kind(url) == S_IFREG else { throw invalid() }
    let data = try Data(contentsOf: url)
    guard data.count <= 1_048_576 else { throw invalid() }
    let value = try JSONDecoder().decode(Receipt.self, from: data)
    guard value.schema == 1, value.profile == profile,
      ["copying", "awaiting-real-validation", "new-profile", "archived-for-rollback"].contains(value.status),
      value.retainedPrefixes.allSatisfy(validKey), value.seed.map(validKey) ?? true,
      value.seed.map({ value.retainedPrefixes.contains($0) }) ?? true
    else { throw invalid() }
    return value
  }
  private static func invalid() -> LauncherError {
    .invalid(loc("Migrazione del prefix del profilo non valida. Gli ambienti originali sono conservati."))
  }
  private static func validateProfileDirectories(paths: LauncherPaths, profile: UUID) throws {
    for relative in ["Prefixes/" + profile.uuidString, "Profiles/" + profile.uuidString,
      "Profiles/" + profile.uuidString + "/Windows", "Profiles/" + profile.uuidString + "/Games",
      "Migration/ProfilePrefixes/" + profile.uuidString] {
      try SafePath.requireDirectoryChain(relative, under: paths.root)
    }
  }
  private static func validKey(_ value: String) -> Bool {
    let parts = value.utf8
    return parts.count > 65 && parts.count <= 256 && !value.contains("/")
      && !value.contains("\\") && value.dropLast(64).last == "-"
      && value.suffix(64).utf8.allSatisfy { (48...57).contains($0) || (97...102).contains($0) }
  }
  private static func kind(_ url: URL) throws -> mode_t? {
    var s = stat()
    if lstat(url.path, &s) != 0 {
      if errno == ENOENT { return nil }
      throw invalid()
    }
    guard s.st_uid == getuid() else { throw invalid() }
    return s.st_mode & mode_t(S_IFMT)
  }
  private static func directory(_ url: URL) throws {
    if let type = try kind(url) { guard type == S_IFDIR else { throw invalid() }; return }
    try FileManager.default.createDirectory(at: url, withIntermediateDirectories: true,
      attributes: [.posixPermissions: 0o700])
  }
  private static func sourceKeys(_ root: URL) throws -> [String] {
    guard try kind(root) != nil else { return [] }
    guard try kind(root) == S_IFDIR else { throw invalid() }
    return try FileManager.default.contentsOfDirectory(at: root, includingPropertiesForKeys: nil)
      .filter { validKey($0.lastPathComponent) }.map {
        guard try kind($0) == S_IFDIR else { throw invalid() }; return $0.lastPathComponent
      }.sorted()
  }
  private static func transaction(_ value: Receipt, paths: LauncherPaths) -> URL {
    receiptURL(paths: paths, profile: value.profile).deletingLastPathComponent()
      .appendingPathComponent(value.id.uuidString)
  }
  private static func record(_ value: Receipt, paths: LauncherPaths) throws {
    let file = receiptURL(paths: paths, profile: value.profile)
    try directory(file.deletingLastPathComponent())
    let bytes = try JSONEncoder().encode(value)
    try directory(transaction(value, paths: paths))
    try AtomicFile.writePrivate(bytes, to: transaction(value, paths: paths).appendingPathComponent("receipt.json"))
    try AtomicFile.writePrivate(bytes, to: file)
  }
  static func requireOffline(_ prefix: URL) throws {
    guard try kind(prefix) != nil else { return }
    var info = stat()
    guard lstat(prefix.path, &info) == 0, info.st_mode & mode_t(S_IFMT) == S_IFDIR else { throw invalid() }
    let socket = URL(fileURLWithPath: "/private/tmp/.wine-\(getuid())/server-\(String(UInt64(info.st_dev), radix: 16))-\(String(info.st_ino, radix: 16))/socket")
    guard try kind(prefix.appendingPathComponent(".ready-windows-auth-prefix")) == nil else { throw LauncherError.busy }
    guard try kind(socket) != nil else { return }
    // A wineserver killed with its session (a crash, a quarantined GPU) leaves
    // its socket behind. Only a server that accepts connections is running;
    // a stale socket is removed, as wineserver itself does when it starts.
    switch serverOwner(socket) {
    case .none: break
    // Ready's own embedded wineserver: it serves this prefix's Windows services
    // between titles in the resident session, so the prefix is Ready's to use.
    case .thisProcess: return
    case .otherProcess: throw LauncherError.busy
    }
    guard unlink(socket.path) == 0 || errno == ENOENT else { throw LauncherError.busy }
  }
  private enum ServerOwner { case none, thisProcess, otherProcess }
  private static func serverOwner(_ url: URL) -> ServerOwner {
    let fd = Darwin.socket(AF_UNIX, SOCK_STREAM, 0)
    guard fd >= 0 else { return .otherProcess }
    defer { Darwin.close(fd) }
    guard connectUnix(fd, url) else {
      // Refused (nobody listening) or gone: stale. Anything else: assume alive.
      return errno == ECONNREFUSED || errno == ENOENT ? .none : .otherProcess
    }
    var peer: pid_t = 0
    var size = socklen_t(MemoryLayout<pid_t>.size)
    guard getsockopt(fd, SOL_LOCAL, LOCAL_PEERPID, &peer, &size) == 0 else { return .otherProcess }
    return peer == getpid() ? .thisProcess : .otherProcess
  }
  private static func connectUnix(_ fd: Int32, _ url: URL) -> Bool {
    var address = sockaddr_un()
    address.sun_family = sa_family_t(AF_UNIX)
    let path = Array(url.path.utf8)
    guard path.count < MemoryLayout.size(ofValue: address.sun_path) else { errno = ENAMETOOLONG; return false }
    withUnsafeMutableBytes(of: &address.sun_path) { raw in
      raw.copyBytes(from: path)
      raw[path.count] = 0
    }
    address.sun_len = UInt8(MemoryLayout<sockaddr_un>.size)
    return withUnsafePointer(to: &address) {
      $0.withMemoryRebound(to: sockaddr.self, capacity: 1) {
        Darwin.connect(fd, $0, socklen_t(MemoryLayout<sockaddr_un>.size))
      }
    } == 0
  }
  /// Caller holds the profile PrefixLease. Locks from the previous architecture
  /// are also held throughout copying, so a live old game cannot be snapshotted.
  static func prepare(paths: LauncherPaths, profile: UUID, gameID: String, userName: String) throws {
    guard paths.prefixScope == .profile else { return }
    let fm = FileManager.default, target = paths.profilePrefix(profile)
    let oldRoot = target.deletingLastPathComponent()
    var previous = try receipt(paths: paths, profile: profile)
    if previous?.status == "archived-for-rollback" {
      throw LauncherError.unavailable(loc("Il prefix condiviso è stato archiviato per il ripristino. Gli originali e i dati personali sono conservati; ripristina l’ambiente prima di avviare giochi Windows."))
    }
    if try kind(target) != nil {
      guard try kind(target) == S_IFDIR else { throw invalid() }
      try requireOffline(target)
      if var value = previous, value.status == "copying" {
        // The fully prepared directory was atomically published before a crash.
        let marker = target.appendingPathComponent(".ready/profile-migration-id")
        guard (try? String(contentsOf: marker, encoding: .utf8)) == value.id.uuidString else { throw invalid() }
        value.status = value.seed == nil ? "new-profile" : "awaiting-real-validation"
        try record(value, paths: paths)
      }
      return
    }
    if let previous, previous.status != "copying" {
      // Recreation must not resurrect the old registry/cache from a legacy seed.
      try directory(target)
      try directory(target.appendingPathComponent(".ready"))
      try AtomicFile.writePrivate(Data(previous.id.uuidString.utf8), to: target.appendingPathComponent(".ready/profile-migration-id"))
      return
    }
    let keys = try sourceKeys(oldRoot)
    var oldLocks = [FileHandle]()
    defer { for lock in oldLocks { try? lock.close() } }
    for key in keys {
      let file = paths.root.appendingPathComponent("Locks/" + profile.uuidString + "-" + key + ".lock")
      let fd = open(file.path, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0o600)
      guard fd >= 0 else { throw invalid() }
      let handle = FileHandle(fileDescriptor: fd, closeOnDealloc: true)
      guard flock(fd, LOCK_EX | LOCK_NB) == 0 else { throw LauncherError.busy }
      oldLocks.append(handle)
      // Unknown/unconfined Wine servers are never adopted, copied live or killed.
      let source = oldRoot.appendingPathComponent(key)
      try requireOffline(source)
    }
    // An interrupted staging copy is retained in its original transaction. A
    // retry uses a new directory and never attempts to run a partial Wine tree.
    let preferred = SafePath.key(gameID)
    let seed = keys.contains(preferred) ? preferred : keys.first
    var value = Receipt(id: UUID(), profile: profile, status: "copying", seed: seed,
      retainedPrefixes: keys, unmergedRegistries: keys.filter { $0 != seed }, conflicts: [])
    if let previous { try record(previous, paths: paths) }
    previous = nil
    try record(value, paths: paths)
    let work = transaction(value, paths: paths), stage = work.appendingPathComponent("prefix")
    if let seed { try fm.copyItem(at: oldRoot.appendingPathComponent(seed), to: stage) }
    else { try directory(stage) }
    try fm.setAttributes([.posixPermissions: 0o700], ofItemAtPath: stage.path)
    try directory(stage.appendingPathComponent(".ready"))
    try AtomicFile.writePrivate(Data(value.id.uuidString.utf8), to: stage.appendingPathComponent(".ready/profile-migration-id"))
    // Promote every old prefix-only save recipe, even for games that will not be
    // launched before the shared environment is eventually recreated.
    for key in keys {
      let config = oldRoot.appendingPathComponent(key + "/.ready")
      if try kind(config) != nil {
        guard try kind(config) == S_IFDIR else { throw invalid() }
        try PersistentGameFolders.importLegacyRules(from: config.appendingPathComponent("save-folders.json"),
          into: paths.profile(profile).appendingPathComponent("Games/" + key + "/save-folders.json"))
      }
    }
    // Assign the seed's old single-game recipe only to its own scoped manifest.
    if let seed {
      let old = stage.appendingPathComponent(".ready/save-folders.json")
      if try kind(old) != nil {
        guard try kind(old) == S_IFREG else { throw invalid() }
        let destination = stage.appendingPathComponent(".ready/SaveFolders/" + seed + ".json")
        try directory(destination.deletingLastPathComponent())
        if try kind(destination) == nil { try fm.copyItem(at: old, to: destination) }
      }
    }
    let gamesRoot = paths.profile(profile).appendingPathComponent("Games")
    let dataKeys = try sourceKeys(gamesRoot)
    let appData = paths.windowsData(profile).appendingPathComponent("AppData")
    try directory(appData)
    let ordered = ([seed].compactMap { $0 } + dataKeys).reduce(into: [String]()) { if !$0.contains($1) { $0.append($1) } }
    for key in ordered {
      let source = gamesRoot.appendingPathComponent(key + "/AppData")
      if try kind(source) != nil {
        try merge(source, into: appData, conflicts: work.appendingPathComponent("Conflicts/" + key),
          label: key, report: &value.conflicts)
      }
    }
    // Retain physical AppData from every old environment too. Symlinks are not
    // followed into arbitrary home folders; their sources remain untouched.
    for key in ([seed].compactMap { $0 } + keys.filter { $0 != seed }) {
      let user = oldRoot.appendingPathComponent(key + "/drive_c/users/" + SafePath.component(userName))
      let source = user.appendingPathComponent("AppData")
      if try kind(user) == S_IFDIR, try kind(source) == S_IFDIR {
        try merge(source, into: appData, conflicts: work.appendingPathComponent("Conflicts/" + key + "/" + user.lastPathComponent),
          label: key + "/" + user.lastPathComponent, report: &value.conflicts)
      }
    }
    try record(value, paths: paths)
    try directory(oldRoot)
    try fm.moveItem(at: stage, to: target)
    value.status = seed == nil ? "new-profile" : "awaiting-real-validation"
    try record(value, paths: paths)
  }
  /// Merge only absent names. Conflicting bytes are retained separately; never
  /// silently overwrite either game's personal data. Internal links stay in the
  /// untouched originals and are reported instead of being followed.
  private static func merge(_ source: URL, into target: URL, conflicts: URL, label: String, report: inout [String]) throws {
    guard try kind(source) == S_IFDIR else { throw invalid() }
    try directory(target)
    for item in try FileManager.default.contentsOfDirectory(at: source, includingPropertiesForKeys: nil).sorted(by: { $0.path < $1.path }) {
      let name = item.lastPathComponent, destination = target.appendingPathComponent(name)
      let sourceKind = try kind(item), targetKind = try kind(destination)
      if sourceKind == S_IFDIR, targetKind == nil || targetKind == S_IFDIR {
        try merge(item, into: destination, conflicts: conflicts.appendingPathComponent(name), label: label + "/" + name, report: &report)
      } else if sourceKind == S_IFREG, targetKind == nil {
        try FileManager.default.copyItem(at: item, to: destination)
      } else if sourceKind == S_IFREG, targetKind == S_IFREG,
        FileManager.default.contentsEqual(atPath: item.path, andPath: destination.path) {
        continue
      } else if sourceKind == S_IFREG || sourceKind == S_IFDIR || sourceKind == S_IFLNK {
        try directory(conflicts)
        let saved = conflicts.appendingPathComponent(name)
        if try kind(saved) == nil { try FileManager.default.copyItem(at: item, to: saved) }
        report.append(label + "/" + name)
      } else {
        // Sockets/devices/pipes have no portable persistent-data copy. Retain
        // their source without attempting a blocking read or recreating it.
        report.append(label + "/" + name)
      }
    }
  }
  /// Archives the new environment; leaves old game prefixes, game installations
  /// and persistent profile data intact. Launch stays blocked until restoration,
  /// rather than silently recreating the environment from outdated originals.
  @discardableResult public static func archiveForRollback(paths: LauncherPaths, profile: UUID) throws -> URL {
    let lease = try PrefixLease(paths: paths, profile: profile, gameID: "")
    return try withExtendedLifetime(lease) {
      guard var value = try receipt(paths: paths, profile: profile), value.status != "copying" else { throw invalid() }
      let target = paths.profilePrefix(profile)
      try requireOffline(target)
      let archive = transaction(value, paths: paths).appendingPathComponent("rollback-prefix")
      guard try kind(target) == S_IFDIR, try kind(archive) == nil else { throw invalid() }
      // Persist intent first: a crash cannot make the next launch reimport old data.
      value.status = "archived-for-rollback"; try record(value, paths: paths)
      try FileManager.default.moveItem(at: target, to: archive)
      return archive
    }
  }
  public static func restoreArchived(paths: LauncherPaths, profile: UUID) throws {
    let lease = try PrefixLease(paths: paths, profile: profile, gameID: "")
    try withExtendedLifetime(lease) {
      guard var value = try receipt(paths: paths, profile: profile), value.status == "archived-for-rollback" else { throw invalid() }
      let target = paths.profilePrefix(profile)
      let archive = transaction(value, paths: paths).appendingPathComponent("rollback-prefix")
      try requireOffline(target)
      if try kind(target) == nil {
        guard try kind(archive) == S_IFDIR else { throw invalid() }
        try FileManager.default.moveItem(at: archive, to: target)
      } else {
        // Also recovers a crash between either rename and its receipt update.
        guard try kind(target) == S_IFDIR, try kind(archive) == nil,
          (try? String(contentsOf: target.appendingPathComponent(".ready/profile-migration-id"), encoding: .utf8)) == value.id.uuidString
        else { throw invalid() }
      }
      value.status = value.seed == nil ? "new-profile" : "awaiting-real-validation"
      try record(value, paths: paths)
    }
  }
}

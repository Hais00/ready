// SPDX-License-Identifier: GPL-3.0-only
import CryptoKit
import Darwin
import Foundation

public struct LauncherPaths {
  public enum PrefixScope { case profile, isolatedGame }
  public let root: URL
  /// isolatedGame is retained for legacy recovery and explicit compatibility
  /// environments. Normal Ready callers use the profile-wide Windows prefix.
  public let prefixScope: PrefixScope
  public init(root: URL? = nil, prefixScope: PrefixScope = .profile) {
    self.prefixScope = prefixScope
    self.root =
      root
      ?? FileManager.default.urls(for: .applicationSupportDirectory, in: .userDomainMask)[0]
      .appendingPathComponent("M1Launcher", isDirectory: true)
  }
  public var library: URL { root.appendingPathComponent("library.pb") }
  public var legacyLibraryJSON: URL { root.appendingPathComponent("library.json") }
  public var legacyPrefix: URL { root.appendingPathComponent("SharedPrefix", isDirectory: true) }
  public var logs: URL { root.appendingPathComponent("Logs", isDirectory: true) }
  public var runtimes: URL { root.appendingPathComponent("Runtimes", isDirectory: true) }
  public func prefix(profile: UUID, gameID: String) -> URL {
    prefixScope == .profile ? profilePrefix(profile) : isolatedPrefix(profile: profile, gameID: gameID)
  }
  public func profilePrefix(_ profile: UUID) -> URL {
    root.appendingPathComponent("Prefixes/" + profile.uuidString + "/Shared", isDirectory: true)
  }
  public func isolatedPrefix(profile: UUID, gameID: String) -> URL {
    root.appendingPathComponent(
      "Prefixes/" + profile.uuidString + "/" + SafePath.key(gameID), isDirectory: true)
  }
  public func session(_ id: UUID) -> URL {
    root.appendingPathComponent("Sessions/" + id.uuidString, isDirectory: true)
  }
  public func lock(profile: UUID, gameID: String) -> URL {
    prefixScope == .profile
      ? root.appendingPathComponent("Locks/" + profile.uuidString + "-shared.lock")
      : isolatedLock(profile: profile, gameID: gameID)
  }
  public func isolatedLock(profile: UUID, gameID: String) -> URL {
    root.appendingPathComponent(
      "Locks/" + profile.uuidString + "-" + SafePath.key(gameID) + ".lock")
  }
  public func profile(_ id: UUID) -> URL {
    root.appendingPathComponent("Profiles/" + id.uuidString, isDirectory: true)
  }
  public func gameData(profile: UUID, gameID: String) -> URL {
    self.profile(profile).appendingPathComponent("Games/" + SafePath.key(gameID), isDirectory: true)
  }
  public func windowsData(_ profile: UUID) -> URL {
    self.profile(profile).appendingPathComponent("Windows", isDirectory: true)
  }
  public var isolatedGamePaths: LauncherPaths { .init(root: root, prefixScope: .isolatedGame) }
  public func prepare() throws {
    for p in [
      root, logs, runtimes, root.appendingPathComponent("Locks"),
      root.appendingPathComponent("Sessions"),
    ] {
      try FileManager.default.createDirectory(
        at: p, withIntermediateDirectories: true, attributes: [.posixPermissions: 0o700])
    }
  }
}
public enum AtomicFile {
  /// Set permissions at creation time, then atomically publish; watchers never see a permissive intermediate file.
  public static func writePrivate(_ data: Data, to destination: URL) throws {
    let temp = destination.deletingLastPathComponent().appendingPathComponent(
      ".ready-" + UUID().uuidString)
    let descriptor = Darwin.open(temp.path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0o600)
    guard descriptor >= 0 else { throw LauncherError.failed(loc("Impossibile creare il file privato.")) }
    defer {
      Darwin.close(descriptor)
      try? FileManager.default.removeItem(at: temp)
    }
    try data.withUnsafeBytes { bytes in
      var offset = 0
      while offset < bytes.count {
        let n = Darwin.write(
          descriptor, bytes.baseAddress!.advanced(by: offset), bytes.count - offset)
        if n < 0 && errno == EINTR { continue }
        guard n > 0 else { throw LauncherError.failed(loc("Scrittura del file privato non riuscita.")) }
        offset += n
      }
    }
    guard fsync(descriptor) == 0, Darwin.rename(temp.path, destination.path) == 0 else {
      throw LauncherError.failed(loc("Aggiornamento atomico non riuscito."))
    }
  }
}
private final class LibraryWriteQueue {
  let queue=DispatchQueue(label:"ready.library.persistence",qos:.utility)
  let key=DispatchSpecificKey<Bool>()
  init(){queue.setSpecific(key:key,value:true)}
  func sync<T>(_ body:()throws->T)rethrows->T{
    if DispatchQueue.getSpecific(key:key)==true{return try body()}
    return try queue.sync(execute:body)
  }
}
private final class WeakLibraryWriteQueue {weak var value:LibraryWriteQueue?;init(_ value:LibraryWriteQueue){self.value=value}}
private enum LibraryWriteQueues {
  static let lock=NSLock()
  static var roots=[String:WeakLibraryWriteQueue]()
  static func shared(_ root:URL)->LibraryWriteQueue{
    let path=root.standardizedFileURL.resolvingSymlinksInPath().path
    lock.lock();defer{lock.unlock()}
    if let existing=roots[path]?.value{return existing}
    roots=roots.filter{$0.value.value != nil}
    let writer=LibraryWriteQueue();roots[path]=WeakLibraryWriteQueue(writer);return writer
  }
}
public final class LibraryRepository {
  public let paths: LauncherPaths
  private let writer:LibraryWriteQueue
  private let beforeWrite:(()->Void)?
  public convenience init(paths:LauncherPaths){self.init(paths:paths,beforeWrite:nil)}
  // Internal fault-injection seam; ordinary callers use the public initializer.
  internal init(paths:LauncherPaths,beforeWrite:(()->Void)?){
    self.paths=paths;writer=LibraryWriteQueues.shared(paths.root);self.beforeWrite=beforeWrite
  }
  public func load() throws -> LibraryState {
    try writer.sync{
      try paths.prepare()
      if FileManager.default.fileExists(atPath:paths.library.path){
        let data=try Data(contentsOf:paths.library)
        return LibraryProtobufCodec.decodeState(from:data)
      }
      if FileManager.default.fileExists(atPath:paths.legacyLibraryJSON.path){
        let data=try Data(contentsOf:paths.legacyLibraryJSON)
        let state=try JSONDecoder().decode(LibraryState.self,from:data)
        try write(state)
        return state
      }
      let state=LibraryState.initial();try write(state);return state
    }
  }
  public func save(_ state:LibraryState)throws{try writer.sync{try write(state)}}
  /// Both synchronous/async writes and reads share the root's queue, including
  /// maintenance's separately constructed repository. An older queued snapshot
  /// cannot overwrite a newer submission to the same file.
  public func saveAsync(_ state:LibraryState,completion:@escaping(Result<Void,Error>)->Void){
    writer.queue.async{[self]in
      let result=Result{try write(state)}
      DispatchQueue.main.async{completion(result)}
    }
  }
  private func write(_ state:LibraryState)throws{
    beforeWrite?()
    try paths.prepare()
    let data=LibraryProtobufCodec.encodeState(state)
    try AtomicFile.writePrivate(data,to:paths.library)
  }
}
/// Serializes a profile's shared Windows environment, including renderer swaps,
/// bootstrap, game execution and verified server cleanup. Other profiles remain
/// independent. Native apps have separate locks and never reserve Wine state.
public final class PrefixLease {
  private var fd: Int32 = -1
  private var transferred = false
  private init(borrowedFD: Int32) { fd = borrowedFD; transferred = true }
  /// A resident supervisor and its games share one open file description. No
  /// borrower may explicitly unlock it while another holder is still alive.
  public func borrow() throws -> PrefixLease {
    let value = fcntl(fd, F_DUPFD_CLOEXEC, 10)
    guard value >= 0 else { throw LauncherError.failed(loc("Ambiente Windows non disponibile.")) }
    transferred = true
    return PrefixLease(borrowedFD: value)
  }
  public init(paths: LauncherPaths, profile: UUID, gameID: String, usesWine: Bool = true) throws {
    try paths.prepare()
    fd = Darwin.open(
      (usesWine ? paths.lock(profile: profile, gameID: gameID)
        : paths.root.appendingPathComponent("Locks/native-" + profile.uuidString + "-" + SafePath.key(gameID) + ".lock")).path,
      O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0o600)
    guard fd >= 0 else { throw LauncherError.failed(loc("Impossibile aprire il lock del prefix.")) }
    var info = stat()
    guard fstat(fd, &info) == 0, info.st_uid == getuid(), info.st_mode & mode_t(S_IFMT) == mode_t(S_IFREG), info.st_nlink == 1 else {
      Darwin.close(fd); fd = -1
      throw LauncherError.invalid(loc("Lock del prefix non valido."))
    }
    guard flock(fd, LOCK_EX | LOCK_NB) == 0 else {
      Darwin.close(fd)
      fd = -1
      throw LauncherError.busy
    }
  }
  public func handleForSessionHost() throws -> FileHandle {
    // Helpers map stdin/events/lifetime/health/service capabilities onto 0...6.
    // A low dup (especially 3 or 4) can be overwritten by an earlier spawn
    // action before its lease is copied. Keep every source outside that range.
    let inherited = fcntl(fd, F_DUPFD_CLOEXEC, 10)
    guard inherited >= 0 else {
      throw LauncherError.failed(loc("Impossibile trasferire il lock alla sessione."))
    }
    return FileHandle(fileDescriptor: inherited, closeOnDealloc: true)
  }
  public func markTransferredToSessionHost() { transferred = true }
  deinit {
    if fd >= 0 {
      if !transferred { flock(fd, LOCK_UN) }
      Darwin.close(fd)
    }
  }
}
public enum SafePath {
  /// Validate existing directory components with lstat rather than comparing
  /// canonical path strings: case-insensitive APFS can preserve a profile UUID's
  /// original casing. Symlinks are still rejected before descending into them.
  public static func requireDirectoryChain(_ relative: String, under root: URL) throws {
    guard !relative.isEmpty, !relative.hasPrefix("/"),
      !relative.split(separator: "/", omittingEmptySubsequences: false).contains(where: { $0.isEmpty || $0 == "." || $0 == ".." })
    else { throw LauncherError.invalid(loc("Percorso relativo non valido.")) }
    var current = root.standardizedFileURL.resolvingSymlinksInPath()
    for part in relative.split(separator: "/") {
      current.appendPathComponent(String(part))
      var info = stat()
      if lstat(current.path, &info) != 0 {
        if errno == ENOENT { return }
        throw LauncherError.invalid(loc("Cartella del profilo non disponibile."))
      }
      guard info.st_uid == getuid(), info.st_mode & mode_t(S_IFMT) == mode_t(S_IFDIR) else {
        throw LauncherError.invalid(loc("La cartella del profilo deve essere una directory dell’utente, senza collegamenti."))
      }
    }
  }
  public static func resolve(_ relative: String, under root: URL) throws -> URL {
    guard !relative.isEmpty, !relative.hasPrefix("/"),
      !relative.split(separator: "/").contains("..")
    else { throw LauncherError.invalid(loc("Percorso relativo non valido.")) }
    let base = root.standardizedFileURL.resolvingSymlinksInPath()
    var dest = base
    // Resolve each EXISTING component independently; Foundation may leave a non-existing leaf unresolved.
    for part in relative.split(separator: "/") {
      dest = dest.appendingPathComponent(String(part)).standardizedFileURL
      if let link = try? FileManager.default.destinationOfSymbolicLink(atPath: dest.path) {
        dest = URL(fileURLWithPath: link, relativeTo: dest.deletingLastPathComponent())
          .standardizedFileURL.resolvingSymlinksInPath()
      } else if FileManager.default.fileExists(atPath: dest.path) {
        dest = dest.resolvingSymlinksInPath()
      }
      guard dest.path == base.path || dest.path.hasPrefix(base.path + "/") else {
        throw LauncherError.invalid(loc("Percorso fuori dalla directory consentita."))
      }
    }
    return dest
  }
  public static func key(_ raw: String) -> String {
    component(String(raw.prefix(32))) + "-"
      + SHA256.hash(data: Data(raw.utf8)).map { String(format: "%02x", $0) }.joined()
  }
  public static func component(_ raw: String) -> String {
    let value = raw.unicodeScalars.map {
      CharacterSet.alphanumerics.contains($0) || "-_.".unicodeScalars.contains($0)
        ? String($0) : "_"
    }.joined()
    return value.isEmpty || value == "." || value == ".." ? "_" : value
  }
}

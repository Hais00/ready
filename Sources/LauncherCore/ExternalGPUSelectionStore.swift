// SPDX-License-Identifier: GPL-3.0-only
import Darwin
import Foundation

/// Stores only the user's profile/game-scoped external adapter intent. Live
/// control sessions, generations, capability evidence, and readiness never
/// enter this document.
public final class ExternalGPUSelectionStore {
  private struct Document: Codable {
    let schemaVersion: Int
    let adapterUUID: String
    let route: ExternalGPUExecutionRoute
    let presentationMode: ExternalGPUPresentationMode

    init(_ selection: ExternalGPUExecutionSelection) {
      schemaVersion = 1
      adapterUUID = selection.adapterUUID
      route = selection.route
      presentationMode = selection.presentationMode
    }
  }

  public let paths: LauncherPaths
  public init(paths: LauncherPaths) { self.paths = paths }

  public func load(profile: UUID, gameID: String) throws -> ExternalGPUExecutionSelection? {
    let url = try selectionURL(profile: profile, gameID: gameID)
    var info = stat()
    guard lstat(url.path, &info) == 0 else {
      if errno == ENOENT { return nil }
      throw LauncherError.invalid(loc("Impossibile verificare la preferenza dell’adattatore Vulkan esterno."))
    }
    try Self.requirePrivateRegularFile(info, size: 16_384)
    let document: Document
    do {
      document = try JSONDecoder().decode(Document.self, from: Data(contentsOf: url, options: .mappedIfSafe))
    } catch {
      throw LauncherError.invalid(loc("La preferenza dell’adattatore Vulkan esterno è danneggiata."))
    }
    guard document.schemaVersion == 1 else {
      throw LauncherError.invalid(loc("La versione della preferenza dell’adattatore Vulkan esterno non è supportata."))
    }
    return try ExternalGPUExecutionSelection(
      profileID: profile, gameID: gameID, adapterUUID: document.adapterUUID,
      route: document.route, presentationMode: document.presentationMode)
  }

  public func save(_ selection: ExternalGPUExecutionSelection) throws {
    try paths.prepare()
    let relative = try relativePath(profile: selection.profileID, gameID: selection.gameID)
    let parent = (relative as NSString).deletingLastPathComponent
    try SafePath.requireDirectoryChain(parent, under: paths.root)
    let root = paths.root.standardizedFileURL.resolvingSymlinksInPath()
    let parentURL = root.appendingPathComponent(parent, isDirectory: true)
    try FileManager.default.createDirectory(
      at: parentURL, withIntermediateDirectories: true,
      attributes: [.posixPermissions: 0o700])
    try SafePath.requireDirectoryChain(parent, under: paths.root)
    // Keep the final path literal. SafePath.resolve follows an in-root leaf
    // symlink, which could otherwise redirect an update into another profile.
    let destination = root.appendingPathComponent(relative)
    var existing = stat()
    if lstat(destination.path, &existing) == 0 {
      try Self.requirePrivateRegularFile(existing, size: 16_384)
    } else if errno != ENOENT {
      throw LauncherError.invalid(loc("Impossibile verificare la preferenza dell’adattatore Vulkan esterno."))
    }
    try AtomicFile.writePrivate(try JSONEncoder().encode(Document(selection)), to: destination)
  }

  public func clear(profile: UUID, gameID: String) throws {
    let url = try selectionURL(profile: profile, gameID: gameID)
    var info = stat()
    guard lstat(url.path, &info) == 0 else {
      if errno == ENOENT { return }
      throw LauncherError.invalid(loc("Impossibile verificare la preferenza dell’adattatore Vulkan esterno."))
    }
    try Self.requirePrivateRegularFile(info, size: 16_384)
    try FileManager.default.removeItem(at: url)
  }

  private func selectionURL(profile: UUID, gameID: String) throws -> URL {
    let relative = try relativePath(profile: profile, gameID: gameID)
    let parent = (relative as NSString).deletingLastPathComponent
    try SafePath.requireDirectoryChain(parent, under: paths.root)
    return paths.root.standardizedFileURL.resolvingSymlinksInPath().appendingPathComponent(relative)
  }

  private func relativePath(profile: UUID, gameID: String) throws -> String {
    guard !gameID.isEmpty,
      !gameID.unicodeScalars.contains(where: { CharacterSet.controlCharacters.contains($0) })
    else {
      throw LauncherError.invalid(loc("L’identità del gioco per la selezione Vulkan esterna non è valida."))
    }
    return "Profiles/\(profile.uuidString)/Preferences/GraphicsAdapters/\(SafePath.key(gameID)).json"
  }

  private static func requirePrivateRegularFile(_ info: stat, size limit: Int) throws {
    guard info.st_mode & mode_t(S_IFMT) == mode_t(S_IFREG),
      info.st_uid == getuid(), info.st_mode & 0o077 == 0,
      info.st_size > 0, info.st_size <= limit
    else {
      throw LauncherError.invalid(loc("La preferenza Vulkan esterna deve essere un file privato regolare."))
    }
  }
}

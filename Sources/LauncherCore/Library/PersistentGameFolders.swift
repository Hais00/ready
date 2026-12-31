// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import Darwin

/// Additional per-game save directories, outside the standard redirected user
/// folders. Rules use prefix-relative paths, e.g. drive_c/ProgramData/Game/Saves.
/// Caller holds the game/profile prefix lease for every filesystem mutation.
public enum PersistentGameFolders {
  private static func manifest(_ prefix: URL, gameID: String? = nil) -> URL {
    prefix.appendingPathComponent(gameID.map { ".ready/SaveFolders/" + SafePath.key($0) + ".json" }
      ?? ".ready/save-folders.json")
  }
  private static func durableManifest(profile: UUID, gameID: String, paths: LauncherPaths) throws -> URL {
    let file = paths.gameData(profile: profile, gameID: gameID).appendingPathComponent("save-folders.json")
    guard (try? FileManager.default.destinationOfSymbolicLink(atPath: file.path)) == nil else {
      throw LauncherError.invalid(loc("Il registro persistente dei salvataggi non può essere un collegamento."))
    }
    return try SafePath.resolve(
      "Profiles/" + profile.uuidString + "/Games/" + SafePath.key(gameID) + "/save-folders.json",
      under: paths.root)
  }
  private static func readRules(_ file: URL) throws -> [SaveRule] {
    var info = stat()
    if lstat(file.path, &info) != 0 {
      if errno == ENOENT { return [] }
      throw LauncherError.invalid(loc("Manifest dei salvataggi non disponibile."))
    }
    guard info.st_mode & mode_t(S_IFMT) == mode_t(S_IFREG), info.st_uid == getuid(),
      info.st_size <= 65_536 else {
      throw LauncherError.invalid(loc("Il manifest dei salvataggi deve essere un file regolare dell’utente, di dimensione limitata."))
    }
    let data = try Data(contentsOf: file)
    guard data.count <= 65_536 else { throw LauncherError.invalid(loc("Manifest dei salvataggi troppo grande.")) }
    return try JSONDecoder().decode([SaveRule].self, from: data)
  }
  public static func storedRules(prefix: URL, gameID: String? = nil) throws -> [SaveRule] {
    try readRules(manifest(prefix, gameID: gameID))
  }
  /// Authoritative game/profile bindings survive every disposable prefix.
  public static func storedRules(profile: UUID, gameID: String, paths: LauncherPaths) throws -> [SaveRule] {
    try readRules(durableManifest(profile: profile, gameID: gameID, paths: paths))
  }
  /// Promotion by an already validated legacy game key, without guessing a game
  /// identifier from its hash. Preserve both durable and prefix-only recipes.
  static func importLegacyRules(from source: URL, into destination: URL) throws {
    let names = try validatedNames(readRules(destination) + readRules(source))
    guard !names.isEmpty else { return }
    try FileManager.default.createDirectory(at: destination.deletingLastPathComponent(), withIntermediateDirectories: true,
      attributes: [.posixPermissions: 0o700])
    try AtomicFile.writePrivate(JSONEncoder().encode(names.map(SaveRule.init)), to: destination)
  }
  private static func normalized(_ rule: SaveRule) throws -> String {
    let path = rule.relativePath
    let parts = path.split(separator: "/", omittingEmptySubsequences: false).map(String.init)
    guard path.utf8.count <= 1024, parts.count >= 3, parts[0] == "drive_c",
      !path.contains("\\"), !path.contains("\0"),
      !parts.contains(where: { $0.isEmpty || $0 == "." || $0 == ".." }),
      !["windows", "users"].contains(parts[1].lowercased())
    else {
      throw LauncherError.invalid(
        loc("Usa una cartella del gioco relativa a drive_c; Windows e le cartelle utente standard sono gestiti separatamente.")
      )
    }
    return parts.joined(separator: "/")
  }
  private static func mergedNames(
    rules: [SaveRule], profile: UUID, gameID: String, paths: LauncherPaths, prefix: URL
  ) throws -> [String] {
    let all = try storedRules(profile: profile, gameID: gameID, paths: paths)
      + readRules(manifest(prefix, gameID: paths.prefixScope == .profile ? gameID : nil)) + rules
    return try validatedNames(all)
  }
  private static func validatedNames(_ rules: [SaveRule]) throws -> [String] {
    var names = [String]()
    for rule in rules {
      let name = try normalized(rule)
      if !names.contains(name) { names.append(name) }
    }
    guard names.count <= 128 else { throw LauncherError.invalid(loc("Troppe regole per i salvataggi.")) }
    // Preflight every rule before importing or moving any data.
    let keys = names.map { $0.precomposedStringWithCanonicalMapping.lowercased() }
    guard Set(keys).count == keys.count else {
      throw LauncherError.invalid(
        loc("Regole di salvataggio equivalenti per Windows: usa un solo percorso canonico."))
    }
    for name in keys {
      guard !keys.contains(where: { $0 != name && name.hasPrefix($0 + "/") }) else {
        throw LauncherError.invalid(
          loc("Le cartelle di salvataggio non possono essere annidate fra loro."))
      }
    }
    return names
  }
  private static func persist(_ names: [String], profile: UUID, gameID: String, paths: LauncherPaths) throws {
    guard !names.isEmpty else { return }
    let file = try durableManifest(profile: profile, gameID: gameID, paths: paths)
    let bytes = try JSONEncoder().encode(names.map(SaveRule.init))
    guard bytes.count <= 65_536 else { throw LauncherError.invalid(loc("Manifest dei salvataggi troppo grande.")) }
    try FileManager.default.createDirectory(
      at: file.deletingLastPathComponent(), withIntermediateDirectories: true,
      attributes: [.posixPermissions: 0o700])
    try AtomicFile.writePrivate(bytes, to: file)
  }
  /// Promote legacy prefix-only metadata BEFORE recreation can archive its only
  /// copy. Caller holds the game/profile lease; no prefix or save bytes move here.
  static func preserveRulesBeforeRecreation(
    profile: UUID, gameID: String, paths: LauncherPaths, prefix: URL
  ) throws -> [SaveRule] {
    let names = try mergedNames(rules: [], profile: profile, gameID: gameID, paths: paths, prefix: prefix)
    try persist(names, profile: profile, gameID: gameID, paths: paths)
    return names.map(SaveRule.init)
  }
  public static func prepare(
    rules: [SaveRule], profile: UUID, gameID: String,
    paths: LauncherPaths, prefix: URL
  ) throws {
    guard paths.prefixScope == .profile else {
      return try prepareOne(rules: rules, profile: profile, gameID: gameID, paths: paths, prefix: prefix)
    }
    let index = paths.windowsData(profile).appendingPathComponent("save-bindings.json")
    var bindings = [String: [SaveRule]]()
    var info = stat()
    if lstat(index.path, &info) == 0 {
      guard info.st_mode & mode_t(S_IFMT) == mode_t(S_IFREG), info.st_uid == getuid(), info.st_size <= 1_048_576 else {
        throw LauncherError.invalid(loc("Registro dei salvataggi del profilo non valido."))
      }
      bindings = try JSONDecoder().decode([String: [SaveRule]].self, from: Data(contentsOf: index))
    } else if errno != ENOENT { throw LauncherError.invalid(loc("Registro dei salvataggi non disponibile.")) }
    bindings[gameID] = try mergedNames(rules: rules, profile: profile, gameID: gameID, paths: paths, prefix: prefix).map(SaveRule.init)
    var owners = [(String, String)]()
    for id in bindings.keys.sorted() {
      for name in try validatedNames(bindings[id]!) {
        let key = name.precomposedStringWithCanonicalMapping.lowercased()
        guard !owners.contains(where: { $0.1 != id && ($0.0 == key || $0.0.hasPrefix(key + "/") || key.hasPrefix($0.0 + "/")) }) else {
          throw LauncherError.invalid(loc("Due giochi richiedono reindirizzamenti incompatibili della stessa cartella Windows. I dati sono conservati; serve una configurazione compatibile."))
        }
        owners.append((key, id))
      }
    }
    let bytes = try JSONEncoder().encode(bindings)
    guard bytes.count <= 1_048_576 else { throw LauncherError.invalid(loc("Troppe regole di salvataggio nel profilo.")) }
    for id in bindings.keys.sorted() {
      try prepareOne(rules: bindings[id]!, profile: profile, gameID: id, paths: paths, prefix: prefix, preflightOnly: true)
    }
    try FileManager.default.createDirectory(at: index.deletingLastPathComponent(), withIntermediateDirectories: true,
      attributes: [.posixPermissions: 0o700])
    try AtomicFile.writePrivate(bytes, to: index)
    // Reapply every registered mapping after recreating the common environment,
    // not just those of whichever game happens to be launched first.
    for id in bindings.keys.sorted() {
      try prepareOne(rules: bindings[id]!, profile: profile, gameID: id, paths: paths, prefix: prefix)
    }
  }
  private static func prepareOne(
    rules: [SaveRule], profile: UUID, gameID: String,
    paths: LauncherPaths, prefix: URL, preflightOnly: Bool = false
  ) throws {
    let fm = FileManager.default
    let names = try mergedNames(
      rules: rules, profile: profile, gameID: gameID, paths: paths, prefix: prefix)
    guard !names.isEmpty else { return }
    let dataRoot = paths.gameData(profile: profile, gameID: gameID)
    try fm.createDirectory(
      at: dataRoot, withIntermediateDirectories: true, attributes: [.posixPermissions: 0o700])
    var pairs = [(URL, URL)]()
    for name in names {
      let components = name.split(separator: "/").map(String.init)
      let parent = try SafePath.resolve(components.dropLast().joined(separator: "/"), under: prefix)
      let source = parent.appendingPathComponent(components.last!)
      let target = try SafePath.resolve("ExtraSaveFolders/" + SafePath.key(name), under: dataRoot)
      if let link = try? fm.destinationOfSymbolicLink(atPath: source.path) {
        let existing = URL(fileURLWithPath: link, relativeTo: parent).standardizedFileURL
          .resolvingSymlinksInPath()
        guard existing.path == target.standardizedFileURL.resolvingSymlinksInPath().path else {
          throw LauncherError.invalid(
            loc("La cartella di salvataggio rimanda a una destinazione diversa; dati conservati."))
        }
      } else if fm.fileExists(atPath: source.path) {
        var isDirectory: ObjCBool = false
        guard fm.fileExists(atPath: source.path, isDirectory: &isDirectory), isDirectory.boolValue
        else {
          throw LauncherError.invalid(
            loc("La regola richiede una cartella di salvataggio, non un singolo file."))
        }
        let entries = fm.enumerator(
          at: source, includingPropertiesForKeys: [.isSymbolicLinkKey], options: [])
        while let item = entries?.nextObject() as? URL {
          if (try item.resourceValues(forKeys: [.isSymbolicLinkKey])).isSymbolicLink == true {
            throw LauncherError.invalid(
              loc("Importazione di salvataggi con collegamenti interni non verificati: originali conservati.")
            )
          }
        }
      }
      pairs.append((source, target))
    }
    if preflightOnly { return }
    let metadata = manifest(prefix, gameID: paths.prefixScope == .profile ? gameID : nil)
    try fm.createDirectory(
      at: metadata.deletingLastPathComponent(), withIntermediateDirectories: true)
    // Persist outside the disposable prefix first. A crash after a later prefix
    // archive cannot erase the only recipe even if the new metadata never exists.
    try persist(names, profile: profile, gameID: gameID, paths: paths)
    try AtomicFile.writePrivate(JSONEncoder().encode(names.map(SaveRule.init)), to: metadata)
    for (source, target) in pairs {
      try fm.createDirectory(
        at: target, withIntermediateDirectories: true, attributes: [.posixPermissions: 0o700])
      if (try? fm.destinationOfSymbolicLink(atPath: source.path)) != nil { continue }
      try fm.createDirectory(
        at: source.deletingLastPathComponent(), withIntermediateDirectories: true)
      var backup: URL?
      if fm.fileExists(atPath: source.path) {
        for item in try fm.contentsOfDirectory(at: source, includingPropertiesForKeys: nil) {
          var destination = target.appendingPathComponent(item.lastPathComponent)
          if fm.fileExists(atPath: destination.path) {
            let conflict = target.appendingPathComponent("Imported-" + UUID().uuidString)
            try fm.createDirectory(at: conflict, withIntermediateDirectories: true)
            destination = conflict.appendingPathComponent(item.lastPathComponent)
          }
          try fm.copyItem(at: item, to: destination)
        }
        let archive = paths.root.appendingPathComponent("Backups/save-import-" + UUID().uuidString)
        try fm.createDirectory(
          at: archive.deletingLastPathComponent(), withIntermediateDirectories: true)
        try fm.moveItem(at: source, to: archive)
        backup = archive
      }
      do { try fm.createSymbolicLink(at: source, withDestinationURL: target) } catch {
        if let backup, !fm.fileExists(atPath: source.path) {
          try? fm.moveItem(at: backup, to: source)
        }
        throw error
      }
    }
  }
}

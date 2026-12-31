// SPDX-License-Identifier: GPL-3.0-only
import CryptoKit
import Darwin
import Foundation
import LauncherCore

/// Bind local installer metadata to the version the caller has selected, before
/// requesting Epic's short-lived exchange code and ownership proof.
enum ReadyEpicLaunchPreflight {
  static func options(_ supplied: [String: Any], stateRoot: URL, profile: UUID, account: String) throws -> [String: Any] {
    guard let app = supplied["gameID"] as? String, !app.isEmpty,
      let platform = (supplied["platform"] as? String).flatMap(GamePlatform.init(rawValue:)) else {
      throw invalidMetadata
    }
    let metadata = supplied["metadata"] as? [String: Any] ?? [:]
    var result = supplied
    result["expectedAccount"] = account
    result["additionalArguments"] = try arguments(metadata["additionalCommandLine"], platform: platform)
    var requiresOwnership = metadata["requiresOwnershipToken"] as? Bool == true
    if let install = result.removeValue(forKey: "installDir") as? String {
      let root = stateRoot.standardizedFileURL.resolvingSymlinksInPath()
      let key = digest(app)
      let games = "Profiles/\(profile.uuidString.lowercased())/Stores/epic/Games/\(key)"
      let edition = games + "/" + platform.rawValue
      try SafePath.requireDirectoryChain(edition, under: root)
      let editionDirectory = root.appendingPathComponent(edition, isDirectory: true)
      let pending = editionDirectory.appendingPathComponent("ready-epic-pending.json")
      var information = stat()
      if lstat(pending.path, &information) == 0 {
        throw LauncherError.unavailable(loc("L’installazione Epic Games è in aggiornamento o richiede una verifica."))
      }
      guard errno == ENOENT else { throw invalidMetadata }
      if let record = try readRecord(editionDirectory.appendingPathComponent("ready-epic-installed.json")) {
        guard record["schema"] as? Int == 1, record["accountDigest"] as? String == digest(account),
          record["app_name"] as? String == app, matches(record, installation: install, platform: platform),
          record["needs_verification"] as? Bool == false,
          let declared = record["requires_ot"] as? Bool else { throw invalidMetadata }
        requiresOwnership = requiresOwnership || declared
      } else {
        let classicDirectory = games + "/legendary-config"
        try SafePath.requireDirectoryChain(classicDirectory, under: root)
        for directory in [root.appendingPathComponent(classicDirectory), editionDirectory] {
          guard let state = try readRecord(directory.appendingPathComponent("installed.json")),
            let record = state[app] as? [String: Any] else { continue }
          if (record["app_name"] as? String ?? app) == app, matches(record, installation: install, platform: platform) {
            requiresOwnership = requiresOwnership || record["requires_ot"] as? Bool == true
          }
          break
        }
      }
    }
    result["installationRequiresOwnershipToken"] = requiresOwnership
    return result
  }

  private static var invalidMetadata: LauncherError {
    .invalid(loc("Impossibile verificare i dati di avvio dell’installazione Epic Games."))
  }

  private static func digest(_ value: String) -> String {
    SHA256.hash(data: Data(value.utf8)).map { String(format: "%02x", $0) }.joined()
  }

  private static func matches(_ record: [String: Any], installation: String, platform: GamePlatform) -> Bool {
    let recordedPlatform = record["platform"] as? String ?? "Windows"
    guard recordedPlatform == (platform == .windows ? "Windows" : "Mac"), installation.hasPrefix("/"),
      let path = record["install_path"] as? String, path.hasPrefix("/"),
      !path.utf8.contains(0), !installation.utf8.contains(0),
      let resolvedPath = realpath(path, nil) else { return false }
    defer { free(resolvedPath) }
    guard let resolvedInstallation = realpath(installation, nil) else { return false }
    defer { free(resolvedInstallation) }
    return String(cString: resolvedPath) == String(cString: resolvedInstallation)
  }

  private static func readRecord(_ url: URL) throws -> [String: Any]? {
    let descriptor = open(url.path, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW)
    if descriptor < 0 && errno == ENOENT { return nil }
    guard descriptor >= 0 else { throw invalidMetadata }
    let file = FileHandle(fileDescriptor: descriptor, closeOnDealloc: true)
    defer { try? file.close() }
    let limit = 8 * 1024 * 1024
    var information = stat()
    guard fstat(descriptor, &information) == 0, information.st_uid == getuid(),
      information.st_mode & S_IFMT == S_IFREG, information.st_mode & 0o022 == 0,
      information.st_size > 0, information.st_size <= limit,
      let data = try file.read(upToCount: limit + 1), data.count <= limit,
      let record = try JSONSerialization.jsonObject(with: data) as? [String: Any] else { throw invalidMetadata }
    return record
  }

  static func arguments(_ supplied: Any?, platform: GamePlatform) throws -> [String] {
    guard let supplied, !(supplied is NSNull) else { return [] }
    if let array = supplied as? [String] {
      guard array.count <= 1024, array.allSatisfy({ $0.utf8.count <= 131_072 && !$0.utf8.contains(0) }) else {
        throw invalidMetadata
      }
      return array
    }
    guard let command = supplied as? String, command.utf8.count <= 131_072, !command.utf8.contains(0) else {
      throw invalidMetadata
    }
    let bytes = Array(command.utf8)
    let parsed = platform == .windows ? windowsArguments(bytes) : try posixArguments(bytes)
    guard parsed.count <= 1024 else { throw invalidMetadata }
    return parsed
  }

  // Microsoft CRT parsing rules for the argument tail. Ready already owns argv[0].
  // https://learn.microsoft.com/en-us/cpp/c-language/parsing-c-command-line-arguments
  private static func windowsArguments(_ bytes: [UInt8]) -> [String] {
    let quote: UInt8 = 34, backslash: UInt8 = 92
    var index = 0
    var result = [String]()
    while index < bytes.count {
      while index < bytes.count && (bytes[index] == 32 || bytes[index] == 9) { index += 1 }
      if index == bytes.count { break }
      var arg = [UInt8](), quoted = false
      while index < bytes.count {
        var slashes = 0
        while index < bytes.count && bytes[index] == backslash { slashes += 1; index += 1 }
        if index < bytes.count && bytes[index] == quote {
          arg.append(contentsOf: repeatElement(backslash, count: slashes / 2))
          index += 1
          if slashes % 2 != 0 {
            arg.append(quote)
          } else if quoted && index < bytes.count && bytes[index] == quote {
            arg.append(quote)
            index += 1
          } else {
            quoted.toggle()
          }
          continue
        }
        arg.append(contentsOf: repeatElement(backslash, count: slashes))
        if index == bytes.count || (!quoted && (bytes[index] == 32 || bytes[index] == 9)) { break }
        arg.append(bytes[index])
        index += 1
      }
      result.append(String(decoding: arg, as: UTF8.self))
    }
    return result
  }

  // Match Legendary's Ready bridge: POSIX quoting without shell evaluation.
  private static func posixArguments(_ bytes: [UInt8]) throws -> [String] {
    let doubleQuote: UInt8 = 34, singleQuote: UInt8 = 39, backslash: UInt8 = 92
    var index = 0, result = [String]()
    var arg = [UInt8](), quote: UInt8?, started = false
    while index < bytes.count {
      let byte = bytes[index]
      index += 1
      if let delimiter = quote {
        if byte == delimiter {
          quote = nil
        } else if byte == backslash && delimiter == doubleQuote {
          guard index < bytes.count else { throw invalidMetadata }
          let escaped = bytes[index]
          if escaped != delimiter && escaped != backslash { arg.append(backslash) }
          arg.append(escaped)
          index += 1
        } else {
          arg.append(byte)
        }
      } else if byte == singleQuote || byte == doubleQuote {
        quote = byte
        started = true
        continue
      } else if byte == backslash {
        guard index < bytes.count else { throw invalidMetadata }
        arg.append(bytes[index]); index += 1; started = true
        continue
      } else if byte == 32 || byte == 9 || byte == 10 || byte == 13 {
        if started { result.append(String(decoding: arg, as: UTF8.self)); arg.removeAll(keepingCapacity: true); started = false }
        continue
      } else {
        arg.append(byte); started = true
        continue
      }
    }
    guard quote == nil else { throw invalidMetadata }
    if started { result.append(String(decoding: arg, as: UTF8.self)) }
    return result
  }
}

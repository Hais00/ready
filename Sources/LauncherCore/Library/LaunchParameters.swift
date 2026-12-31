// SPDX-License-Identifier: GPL-3.0-only
import Foundation

/// What the player adds to one executable's start: arguments after the
/// game's own, environment variables, and Wine DLL overrides. Kept per profile
/// and game (`GamePreferences`), keyed by the executable's path, so a store's
/// refresh of the library does not drop them and another executable of the
/// same game does not inherit them.
public struct LaunchParameters: Codable, Equatable {
  public var arguments: [String]
  public var environment: [String: String]
  /// Wine's syntax: `name[,name]=mode` entries separated by `;`, with mode
  /// `n`, `b`, `n,b`, `b,n` or empty (disabled).
  public var dllOverrides: String
  public init(arguments: [String] = [], environment: [String: String] = [:], dllOverrides: String = "") {
    self.arguments = arguments
    self.environment = environment
    self.dllOverrides = dllOverrides
  }
  public var isEmpty: Bool { arguments.isEmpty && environment.isEmpty && dllOverrides.isEmpty }

  /// The key an executable's parameters are kept under: its standardized path.
  public static func key(_ variant: GameVariant) -> String? {
    guard let executable = variant.executable, executable.hasPrefix("/") else { return nil }
    return URL(fileURLWithPath: executable).standardizedFileURL.path
  }

  /// Variables Ready sets for every game. Shared with the session's own check.
  public static func reservedEnvironment(_ key: String) -> Bool {
    key == "WINEPREFIX" || key == "WINEDLLOVERRIDES" || key == "WINEARCH" || key == "WINELOADER"
      || key == "WINESERVER" || key == "WINEDLLPATH" || key == "VK_DRIVER_FILES"
      || key == "VK_ICD_FILENAMES" || key.hasPrefix("VIRTGPU_")
      || key == "MESA_VK_WSI_HEADLESS_SWAPCHAIN" || key.hasPrefix("READY_") || key.hasPrefix("M1L_")
      || key.hasPrefix("DYLD_")
      || key.hasPrefix("Steam") || key.hasPrefix("STEAM") || key.hasPrefix("steam_")
      || key.hasPrefix("MTL_HUD_")
  }

  // MARK: Text forms, as the options show and take them

  /// Arguments split on spaces. `"…"` and `'…'` group; inside single quotes
  /// everything is literal. A backslash is an ordinary character, as in
  /// Windows paths (`Z:\Giochi\gioco.exe`), except before a quote, which it
  /// makes literal (`\"`).
  public static func parseArguments(_ text: String) throws -> [String] {
    var result = [String](), current = "", started = false
    var quote: Character?
    let chars = Array(text)
    var i = 0
    while i < chars.count {
      let c = chars[i]
      i += 1
      if quote == "'" {
        if c == "'" { quote = nil } else { current.append(c) }
        continue
      }
      if c == "\\", i < chars.count, chars[i] == "\"" || (quote == nil && chars[i] == "'") {
        current.append(chars[i]); i += 1; started = true; continue
      }
      if quote == "\"" {
        if c == "\"" { quote = nil } else { current.append(c) }
        continue
      }
      switch c {
      case "\"", "'": quote = c; started = true
      case " ", "\t", "\n", "\r":
        if started { result.append(current); current = ""; started = false }
      default: current.append(c); started = true
      }
    }
    guard quote == nil else { throw LauncherError.invalid(loc("Argomenti: virgolette non chiuse.")) }
    if started { result.append(current) }
    guard !result.contains(where: { $0.utf8.contains(0) }) else {
      throw LauncherError.invalid(loc("Argomenti: carattere nullo non ammesso."))
    }
    return result
  }

  /// The arguments as one line that `parseArguments` reads back the same:
  /// plain when nothing needs quoting, else in single quotes, with each `'`
  /// written as `"'"` between them.
  public static func formatArguments(_ arguments: [String]) -> String {
    arguments.map { arg -> String in
      if !arg.isEmpty, !arg.contains(where: { " \t\n\r\"'".contains($0) }) { return arg }
      return "'" + arg.replacingOccurrences(of: "'", with: "'\"'\"'") + "'"
    }.joined(separator: " ")
  }

  /// One `NAME=value` per line; blank lines and lines starting with `#` are
  /// skipped. Names are letters, digits and `_`, not starting with a digit,
  /// and not one of Ready's own (`reservedEnvironment`).
  public static func parseEnvironment(_ text: String) throws -> [String: String] {
    var result = [String: String]()
    for (index, raw) in text.split(separator: "\n", omittingEmptySubsequences: false).enumerated() {
      let line = raw.trimmingCharacters(in: .whitespaces)
      if line.isEmpty || line.hasPrefix("#") { continue }
      guard let equal = line.firstIndex(of: "=") else {
        throw LauncherError.invalid(loc("Variabili, riga %1$@: scrivi NOME=valore.", "\(index + 1)"))
      }
      let name = String(line[..<equal]).trimmingCharacters(in: .whitespaces)
      let value = String(line[line.index(after: equal)...])
      guard let first = name.unicodeScalars.first, !CharacterSet.decimalDigits.contains(first),
        name.unicodeScalars.allSatisfy({ $0.isASCII && (CharacterSet.alphanumerics.contains($0) || $0 == "_") })
      else { throw LauncherError.invalid(loc("Variabili, riga %1$@: nome non valido «%2$@».", "\(index + 1)", "\(name)")) }
      guard !reservedEnvironment(name) else {
        throw LauncherError.invalid(loc("Variabili, riga %1$@: %2$@ è gestita da Ready. Per le DLL usa il campo Override DLL.", "\(index + 1)", "\(name)"))
      }
      guard !value.utf8.contains(0) else { throw LauncherError.invalid(loc("Variabili, riga %1$@: carattere nullo.", "\(index + 1)")) }
      result[name] = value
    }
    return result
  }

  /// The variables as lines that `parseEnvironment` reads back the same.
  public static func formatEnvironment(_ environment: [String: String]) -> String {
    environment.keys.sorted().map { $0 + "=" + environment[$0]! }.joined(separator: "\n")
  }

  /// Wine DLL override entries, checked: `name[,name]=mode` separated by `;`.
  public static func parseDLLOverrides(_ text: String) throws -> [(dlls: [String], mode: String)] {
    let modes: Set<String> = ["n", "b", "n,b", "b,n", "", "d"]
    var result = [(dlls: [String], mode: String)]()
    for entry in text.split(separator: ";").map({ $0.trimmingCharacters(in: .whitespaces) }) where !entry.isEmpty {
      guard let equal = entry.firstIndex(of: "=") else {
        throw LauncherError.invalid(loc("Override DLL: «%1$@» non ha la forma nome=modo (es. d3dcompiler_47=n).", "\(entry)"))
      }
      let mode = entry[entry.index(after: equal)...].replacingOccurrences(of: " ", with: "")
      guard modes.contains(mode) else {
        throw LauncherError.invalid(loc("Override DLL: modo «%1$@» non valido; usa n, b, n,b, b,n o vuoto.", "\(mode)"))
      }
      let dlls = entry[..<equal].split(separator: ",").map { $0.trimmingCharacters(in: .whitespaces).lowercased() }
      guard !dlls.isEmpty, dlls.allSatisfy({ name in
        !name.isEmpty && name.unicodeScalars.allSatisfy {
          $0.isASCII && (CharacterSet.alphanumerics.contains($0) || "_-.*".unicodeScalars.contains($0))
        }
      }) else { throw LauncherError.invalid(loc("Override DLL: nome non valido in «%1$@».", "\(entry)")) }
      result.append((dlls.map { $0.hasSuffix(".dll") ? String($0.dropLast(4)) : $0 }, mode))
    }
    return result
  }

  /// Parameters from the three text fields; throws the first problem found.
  public static func parse(arguments: String, environment: String, dllOverrides: String) throws -> LaunchParameters {
    let entries = try parseDLLOverrides(dllOverrides)
    return LaunchParameters(
      arguments: try parseArguments(arguments), environment: try parseEnvironment(environment),
      dllOverrides: entries.map { $0.dlls.joined(separator: ",") + "=" + $0.mode }.joined(separator: ";"))
  }

  /// DLLs the engine overrides itself when the variable does not name them
  /// (`Engine/Host/ReadyWineLauncher.m`): the graphics stack, NVAPI and AMD's
  /// libraries. Naming one would turn the engine's choice off, so they stay Ready's.
  public static let engineDLLs: Set<String> = [
    "d3d8", "d3d9", "d3d10core", "d3d11", "dxgi", "d3d12", "d3d12core", "nvapi", "nvapi64", "nvofapi64",
    "amd_ags_x64", "amdxc64",
  ]

  /// The DLL names Ready decides: those in its `WINEDLLOVERRIDES` and the engine's own.
  private static func readyDLLs(_ existing: String?) -> Set<String> {
    engineDLLs.union((existing ?? "").split(separator: ";").flatMap { entry -> [String] in
      let names = entry.split(separator: "=", maxSplits: 1).first ?? ""
      return names.split(separator: ",").map { $0.trimmingCharacters(in: .whitespaces).lowercased() }
    })
  }

  /// Ready's `WINEDLLOVERRIDES` with these overrides added for the DLLs it
  /// does not decide: Ready's own choices stay as they are.
  public func mergedDLLOverrides(into existing: String?) -> String? {
    guard let mine = try? Self.parseDLLOverrides(dllOverrides), !mine.isEmpty else { return existing }
    let ready = Self.readyDLLs(existing)
    let added = mine.compactMap { entry -> String? in
      let dlls = entry.dlls.filter { !ready.contains($0) }
      return dlls.isEmpty ? nil : dlls.joined(separator: ",") + "=" + entry.mode
    }
    guard !added.isEmpty else { return existing }
    let base = existing ?? ""
    return (base.isEmpty ? "" : base + ";") + added.joined(separator: ";")
  }

  /// The DLLs these overrides name that Ready already sets, which stay Ready's.
  public func ignoredDLLOverrides(given existing: String?) -> [String] {
    guard let mine = try? Self.parseDLLOverrides(dllOverrides) else { return [] }
    let ready = Self.readyDLLs(existing)
    return mine.flatMap(\.dlls).filter { ready.contains($0) }
  }
}

extension Game {
  /// The player's parameters for one executable of this game (set by
  /// `LibraryState.configured`), nil when there are none.
  public func launchParameters(for variant: GameVariant) -> LaunchParameters? {
    guard let key = LaunchParameters.key(variant), let value = launchParameters?[key], !value.isEmpty else { return nil }
    return value
  }
}

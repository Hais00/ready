// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import LauncherCore

/// What one game does with the controllers. Empty: the default profile of each family.
struct GameControllerAssignment: Codable, Equatable {
  var disabled = false
  /// Family → profile.
  var profiles = [String: UUID]()
  var title = ""

  var isDefault: Bool { !disabled && profiles.isEmpty }
}

/// Everything Ready remembers about controllers. Tuning is in the profiles and
/// measurements are filed under the physical controller, so that no profile or
/// game choice can lose a calibration.
struct ControllerLibrary: Codable, Equatable {
  static let currentVersion = 1
  var version = currentVersion
  var profiles = [ControllerProfile]()
  var defaults = [String: UUID]()
  var games = [String: GameControllerAssignment]()
  var calibrations = [String: ControllerCalibration]()
  /// Controllers go back to macOS while another app is in front and no game runs.
  var releasesInBackground = true
  /// Off: Ready reads every pad beside macOS, games included. On: the pads are Ready's
  /// alone (a DualSense or DualShock 4 on USB through the helper, at 1000 Hz).
  var exclusiveAccess = false

  init() {}
  private struct Lenient<T: Decodable>: Decodable {
    let value: T?
    init(from decoder: Decoder) { value = try? T(from: decoder) }
  }
  init(from decoder: Decoder) throws {
    let c = try decoder.container(keyedBy: CodingKeys.self)
    version = (try? c.decode(Int.self, forKey: .version)) ?? Self.currentVersion
    profiles = ((try? c.decode([Lenient<ControllerProfile>].self, forKey: .profiles)) ?? []).compactMap(\.value)
    defaults = (try? c.decode([String: UUID].self, forKey: .defaults)) ?? [:]
    games = ((try? c.decode([String: Lenient<GameControllerAssignment>].self, forKey: .games)) ?? [:]).compactMapValues(\.value)
    calibrations = ((try? c.decode([String: Lenient<ControllerCalibration>].self, forKey: .calibrations)) ?? [:]).compactMapValues(\.value)
    releasesInBackground = (try? c.decode(Bool.self, forKey: .releasesInBackground)) ?? true
    exclusiveAccess = (try? c.decode(Bool.self, forKey: .exclusiveAccess)) ?? false
  }

  func profile(_ id: UUID?) -> ControllerProfile? { id.flatMap { id in profiles.first { $0.id == id } } }
  func profiles(_ family: ControllerFamily) -> [ControllerProfile] { profiles.filter { $0.family == family } }

  func defaultProfile(_ family: ControllerFamily) -> ControllerProfile {
    if let chosen = profile(defaults[family.rawValue]), chosen.family == family { return chosen }
    return profiles(family).first ?? ControllerProfile(name: loc("Standard"), family: family)
  }

  /// The profile a pad of FAMILY uses in GAME (a key of `gameKey`), nil outside games.
  func profile(_ family: ControllerFamily, game: String?) -> ControllerProfile {
    if let game, let own = profile(games[game]?.profiles[family.rawValue]), own.family == family { return own }
    return defaultProfile(family)
  }
  func disables(game: String?) -> Bool { game.flatMap { games[$0] }?.disabled ?? false }

  /// Every family always has a profile to show and edit.
  mutating func ensureProfile(_ family: ControllerFamily) {
    guard profiles(family).isEmpty else { return }
    let profile = ControllerProfile(name: loc("Standard"), family: family)
    profiles.append(profile)
    defaults[family.rawValue] = profile.id
  }

  func freeName(_ wanted: String, family: ControllerFamily, except: UUID? = nil) -> String {
    let base = String(wanted.trimmingCharacters(in: .whitespacesAndNewlines).prefix(60))
    let names = Set(profiles(family).filter { $0.id != except }.map(\.name))
    var name = base.isEmpty ? loc("Profilo") : base, n = 2
    let stem = name
    while names.contains(name) { name = "\(stem) \(n)"; n += 1 }
    return name
  }

  mutating func add(_ profile: ControllerProfile) {
    var added = profile
    added.name = freeName(profile.name, family: profile.family)
    profiles.append(added)
  }

  /// The last profile of a family stays. Games that used a removed one go back to the default.
  @discardableResult mutating func remove(_ id: UUID) -> Bool {
    guard let profile = profile(id), profiles(profile.family).count > 1 else { return false }
    profiles.removeAll { $0.id == id }
    if defaults[profile.family.rawValue] == id { defaults[profile.family.rawValue] = nil }
    for (game, var assignment) in games {
      assignment.profiles = assignment.profiles.filter { $0.value != id }
      games[game] = assignment.isDefault ? nil : assignment
    }
    return true
  }

  mutating func assign(_ assignment: GameControllerAssignment, game: String) {
    games[game] = assignment.isDefault ? nil : assignment
  }

  /// The overlay changes what this pad will load on the next launch.
  /// A per-game choice for this family would otherwise mask the new default.
  mutating func selectDefault(_ id: UUID, for family: ControllerFamily, game: String?) {
    guard profile(id)?.family == family else { return }
    defaults[family.rawValue] = id
    guard let game, var assignment = games[game] else { return }
    assignment.disabled = false
    assignment.profiles[family.rawValue] = nil
    assign(assignment, game: game)
  }

  static func gameKey(profile: UUID, gameID: String) -> String { GamePreferences.key(profile: profile, gameID: gameID) }
}

/// Reads and writes the library as one JSON file in Ready's data folder.
@MainActor final class ControllerStore {
  static let changed = Notification.Name("app.ready.controllers.library-changed")
  private(set) var library: ControllerLibrary
  let file: URL?
  private(set) var lastError: String?
  private let writer = DispatchQueue(label: "ready.controllers.persistence", qos: .utility)
  private var pending: DispatchWorkItem?

  /// FILE nil keeps everything in memory (previews and tests).
  init(file: URL?, readOnly: Bool = false) {
    self.file = readOnly ? nil : file
    var loaded = ControllerLibrary()
    if let file, let data = try? Data(contentsOf: file) {
      if let saved = try? JSONDecoder().decode(ControllerLibrary.self, from: data) {
        loaded = saved
      } else if !readOnly {
        // Never write over a file that could not be understood.
        let copy = file.deletingPathExtension().appendingPathExtension("unreadable.json")
        try? FileManager.default.removeItem(at: copy)
        try? FileManager.default.moveItem(at: file, to: copy)
      }
    }
    library = loaded
  }

  static func location(_ paths: LauncherPaths) -> URL { paths.root.appendingPathComponent("controllers.json") }

  func update(_ change: (inout ControllerLibrary) -> Void) {
    let before = library
    change(&library)
    guard library != before else { return }
    NotificationCenter.default.post(name: Self.changed, object: self)
    guard file != nil else { return }
    // A slider changes the profile many times a second; the file follows once it rests.
    pending?.cancel()
    let work = DispatchWorkItem { [weak self] in MainActor.assumeIsolated { self?.save(wait: false) } }
    pending = work
    DispatchQueue.main.asyncAfter(deadline: .now() + 0.4, execute: work)
  }

  func flush() {
    if let pending, !pending.isCancelled { pending.cancel(); save(wait: true) }
    pending = nil
    writer.sync {}
  }

  private func save(wait: Bool) {
    pending = nil
    guard let file else { return }
    let snapshot = library
    let write = {
      try FileManager.default.createDirectory(at: file.deletingLastPathComponent(), withIntermediateDirectories: true)
      let encoder = JSONEncoder()
      encoder.outputFormatting = .sortedKeys
      try AtomicFile.writePrivate(encoder.encode(snapshot), to: file)
    }
    if wait {
      do { try writer.sync(execute: write) } catch { lastError = locError(error) }
      return
    }
    writer.async { [weak self] in
      let result = Result { try write() }
      DispatchQueue.main.async {
        MainActor.assumeIsolated {
          if case .failure(let error) = result { self?.lastError = locError(error) } else { self?.lastError = nil }
        }
      }
    }
  }
}

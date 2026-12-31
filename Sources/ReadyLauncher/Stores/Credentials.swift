// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import LauncherCore

enum CredentialVault {
  enum Storage: Equatable { case privateFile }
  static func storage(for store: Store, preferences: UserDefaults = .standard) -> Storage {
    .privateFile
  }
  // All private file calls share this serial queue.
  private static let worker = DispatchQueue(label: "ready.credentials.serial", qos: .userInitiated)
  private static let workerKey = DispatchSpecificKey<Bool>()
  private static let installWorkerKey: Void = { worker.setSpecific(key: workerKey, value: true) }()
  static func perform<T>(_ body: @escaping () -> T, completion: @escaping (T) -> Void) {
    _ = installWorkerKey
    worker.async { let result = body(); DispatchQueue.main.async { completion(result) } }
  }
  static func serialized<T>(_ body: () throws -> T) rethrows -> T {
    _ = installWorkerKey
    if DispatchQueue.getSpecific(key: workerKey) == true { return try body() }
    return try worker.sync(execute: body)
  }

  enum SteamStatus { case missing, expired, available }
  /// One Steam account per profile/data root. Backend/platform is never a key.
  static func steamStatus(_ data: Data?, now: TimeInterval = Date().timeIntervalSince1970) -> SteamStatus {
    guard let data,
      let value = (try? JSONSerialization.jsonObject(with: data)) as? [String: Any],
      let account = value["username"] as? String, (1...64).contains(account.utf8.count),
      account.utf8.allSatisfy({ (48...57).contains($0) || (65...90).contains($0)
        || (97...122).contains($0) || $0 == 95 }),
      let token = value["refresh_token"] as? String, (1...8192).contains(token.utf8.count),
      token.utf8.allSatisfy({ (33...126).contains($0) })
    else { return .missing }
    if let expiry = value["refresh_token_expires_at_epoch"] as? Double, expiry <= now {
      return .expired
    }
    return .available
  }

  /// Check Epic Games session status.
  static func epicStatus(_ data: Data?, now: TimeInterval = Date().timeIntervalSince1970) -> SteamStatus {
    guard let data,
      let value = (try? JSONSerialization.jsonObject(with: data)) as? [String: Any],
      let token = (value["access_token"] as? String) ?? (value["refresh_token"] as? String),
      !token.isEmpty
    else { return .missing }
    if let expiry = value["refresh_expires_at_epoch"] as? Double ?? value["expires_at_epoch"] as? Double, expiry <= now {
      return .expired
    }
    return .available
  }

  static func credentialRoot(stateRoot: URL?, preferences: UserDefaults = .standard) -> URL {
    let actual = (stateRoot ?? LauncherPaths().root).standardizedFileURL.resolvingSymlinksInPath()
    if let selected = try? ApplicationDataLocation.resolve(savedPath: preferences.string(forKey: ApplicationDataLocation.preferenceKey)),
      selected.path == actual.path,
      let origin = try? ApplicationDataLocation.resolve(savedPath: preferences.string(forKey: ApplicationDataLocation.credentialOriginPreferenceKey)) {
      return origin
    }
    return actual
  }

  static func save(_ data: Data, profile: UUID, store: Store, stateRoot: URL? = nil, preferences: UserDefaults = .standard) throws {
    try serialized {
      let root = credentialRoot(stateRoot: stateRoot, preferences: preferences)
      try PrivateCredentialFile(stateRoot: root, store: store).save(data, profile: profile)
    }
  }

  static func load(profile: UUID, store: Store, stateRoot: URL? = nil, preferences: UserDefaults = .standard) -> Data? {
    serialized {
      let root = credentialRoot(stateRoot: stateRoot, preferences: preferences)
      return try? PrivateCredentialFile(stateRoot: root, store: store).load(profile: profile)
    }
  }

  static func remove(profile: UUID, store: Store, stateRoot: URL? = nil, preferences: UserDefaults = .standard) {
    serialized {
      let root = credentialRoot(stateRoot: stateRoot, preferences: preferences)
      try? PrivateCredentialFile(stateRoot: root, store: store).remove(profile: profile)
    }
  }
}

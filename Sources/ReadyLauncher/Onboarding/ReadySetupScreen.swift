// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import LauncherCore

enum ReadyGuardMethod: String, CaseIterable {
  case confirmation = "device_confirmation", authenticator = "device_code", email = "email"
  var needsCode: Bool { self != .confirmation }

  var title: String {
    switch self {
    case .confirmation: return loc("Conferma nell’app Steam")
    case .authenticator: return loc("Codice dell’app Steam")
    case .email: return loc("Codice via email")
    }
  }

  var instructions: String {
    switch self {
    case .confirmation: return loc("Apri Steam sul telefono e approva la richiesta di accesso.")
    case .authenticator: return loc("Inserisci il codice di Steam Guard mostrato nell’app.")
    case .email: return loc("Inserisci il codice che Steam ti ha inviato via email.")
    }
  }
}

struct ReadyGuardPrompt: Equatable {
  let id: String
  let method: ReadyGuardMethod
  let alternatives: [ReadyGuardMethod]

  init?(_ event: [String:Any]) {
    guard let raw = event["method"] as? String, let chosen = ReadyGuardMethod(rawValue:raw) else { return nil }
    let challenge = event["challengeID"] as? String ?? ""
    guard !chosen.needsCode || !challenge.isEmpty else { return nil }
    id = challenge
    method = chosen
    let allowed = event["methods"] as? [String] ?? []
    alternatives = challenge.isEmpty ? [] : ReadyGuardMethod.allCases.filter { $0 != chosen && allowed.contains($0.rawValue) }
  }
}

struct ReadySetupScreen: Equatable {
  enum Step: Equatable { case welcome, checking, helper, permissions, accounts, signIn, toolkit, driver, colors, preparing, saveError }
  enum LoginField: Equatable { case username, password, guardCode }
  enum Action: Equatable {
    case field(LoginField), newQR, sync, reconnect, offline, signOut
    case guardOptions, guardMethod(ReadyGuardMethod)
    case back, next, retry, approve, permission(ReadyPermission), account(Store), toolkit, license, install, color(ReadyTheme)
  }
  struct Row: Equatable {
    let title: String
    let symbol: String
    let value: String
    let action: Action
    var done = false
    var enabled = true

    static func account(_ store: Store, displayName: String? = nil) -> Self {
      let name = displayName?.split(whereSeparator: { $0.isNewline }).joined(separator:" ")
        .trimmingCharacters(in:.whitespacesAndNewlines) ?? ""
      let connected = displayName != nil
      let title = store == .steam && !name.isEmpty ? "\(store.title) (\(name))" : store.title
      return Self(title:title,symbol:"",value:store == .steam ? "" : name,
                  action:.account(store),done:connected,enabled:!connected)
    }
  }
  let step: Step
  var title = ""
  var note = ""
  var rows: [Row] = []
  var progress: Double?
  var next = true
  var back = true
  var exit = false
  var retry = false
  var wordmark: Bool { step == .welcome || step == .colors || progress != nil }
  static func loading(_ note: String, _ amount: Double, covers: Bool = false) -> Self {
    Self(step: covers ? .preparing : .checking, note: note, progress: min(1,max(0,amount)))
  }
}

/// Only the setup version and color live here. A successful check is never
/// reused as authority for the next launch.
struct ReadySetupRecord: Codable, Equatable {
  let version: Int
  let color: ReadyTheme?
  private static func file(_ root: URL) -> URL {
    root.appendingPathComponent("Preferences/onboarding.json")
  }
  static func read(in root: URL) -> Self? {
    guard let data = try? Data(contentsOf:file(root)),
          let value = try? JSONDecoder().decode(Self.self,from:data),
          value.version == 1 || (value.version == 2 && value.color != nil) else { return nil }
    return value
  }
  static func finished(in root: URL) -> Bool { read(in:root) != nil }
  static func complete(in root: URL, color: ReadyTheme = .violet) throws {
    let url = file(root)
    try FileManager.default.createDirectory(at: url.deletingLastPathComponent(), withIntermediateDirectories: true,
                                            attributes: [.posixPermissions: 0o700])
    try AtomicFile.writePrivate(JSONEncoder().encode(Self(version:2,color:color)), to: url)
  }
}

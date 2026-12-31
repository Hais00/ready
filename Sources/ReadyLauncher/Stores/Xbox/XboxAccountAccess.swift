// SPDX-License-Identifier: GPL-3.0-only
import CryptoKit
import Foundation
#if READY_XBOX_NATIVE_AVAILABLE
import ReadyXboxKit
#endif

/// The public Microsoft client of this copy of Ready. The ID is not a secret: a build puts it in
/// Info.plist and whoever runs Ready can use another one, with
/// `defaults write <bundle ID> ready.xbox.clientID <ID>` or READY_XBOX_CLIENT_ID.
struct XboxClientConfiguration: Equatable, Sendable {
  let clientID: String
  let redirectURI: String

  init(environment: [String: String] = ProcessInfo.processInfo.environment, preferences: UserDefaults = .standard,
       information: [String: Any] = Bundle.main.infoDictionary ?? [:]) {
    func text(_ value: Any?) -> String? {
      (value as? String)?.trimmingCharacters(in: .whitespacesAndNewlines).nonEmpty
    }
    // Microsoft's form for a native macOS app, registered with its bundle ID.
    let standard = "msauth.\(text(information["CFBundleIdentifier"]) ?? "app.ready.launcher")://auth"
    let sources = [
      (environment["READY_XBOX_CLIENT_ID"] as Any?, environment["READY_XBOX_REDIRECT_URI"] as Any?),
      (preferences.string(forKey: "ready.xbox.clientID"), preferences.string(forKey: "ready.xbox.redirectURI")),
      (information["ReadyXboxClientID"], information["ReadyXboxRedirectURI"]),
    ]
    let chosen = sources.first { text($0.0) != nil }
    clientID = text(chosen?.0) ?? ""
    redirectURI = text(chosen?.1) ?? standard
  }
}

private extension String {
  var nonEmpty: String? { isEmpty ? nil : self }
}

struct XboxFailure: Error, Equatable {
  let code: String
}

struct XboxSignInPage: Equatable, Sendable {
  let attempt: String
  let url: URL
  let callbackScheme: String
  let expiresIn: TimeInterval
}

struct XboxAccount: Equatable, Sendable {
  /// Xbox Live's own answer. The Microsoft account is connected in every case.
  enum Service: Equatable, Sendable {
    case available
    case unavailable(String)
  }

  let id: String
  let displayName: String
  let expiresIn: TimeInterval
  let service: Service
}

/// What a session asks of the native engine. No value contains a token.
struct XboxAccountAccess: Sendable {
  typealias Cancelled = @Sendable () -> Bool

  var begin: @Sendable (UUID) throws -> XboxSignInPage
  var complete: @Sendable (UUID, String, URL, @escaping Cancelled) throws -> XboxAccount
  /// With its identifier, also undoes an attempt that connected before the person went back.
  var cancel: @Sendable (UUID, _ attempt: String?) throws -> Void
  var restore: @Sendable (UUID, _ renew: Bool, @escaping Cancelled) throws -> XboxAccount
  /// Without the network. Nil when the profile has no session.
  var storedName: @Sendable (UUID) throws -> String?
  var signOut: @Sendable (UUID) throws -> Void

  static var isNativeAvailable: Bool {
    #if READY_XBOX_NATIVE_AVAILABLE
    ReadyXboxClient.isCompatible
    #else
    false
    #endif
  }

  /// One keychain service for each data folder, so a disposable one cannot use or remove real sessions.
  static func keychainService(root: URL) -> String {
    let digest = SHA256.hash(data: Data(root.standardizedFileURL.path.utf8))
    return "app.ready.xbox." + digest.prefix(8).map { String(format: "%02x", $0) }.joined()
  }

  static func native(root: URL, configuration: XboxClientConfiguration = .init()) -> XboxAccountAccess {
    #if READY_XBOX_NATIVE_AVAILABLE
    if let client = try? ReadyXboxClient(clientID: configuration.clientID, redirectURI: configuration.redirectURI,
                                         keychainService: keychainService(root: root)) {
      @Sendable func run<T>(_ body: () throws -> T) throws -> T {
        do { return try body() } catch let error as ReadyXboxError { throw XboxFailure(code: error.code) }
      }
      @Sendable func account(_ value: ReadyXboxAccount) -> XboxAccount {
        let service: XboxAccount.Service
        switch value.xbox {
        case .available: service = .available
        case .unavailable(let reason): service = .unavailable(reason)
        }
        return XboxAccount(id: value.id, displayName: value.displayName, expiresIn: value.expiresIn, service: service)
      }
      return XboxAccountAccess(
        begin: { profile in
          try run {
            let page = try client.beginSignIn(profile: profile)
            return XboxSignInPage(attempt: page.attempt, url: page.url, callbackScheme: page.callbackScheme,
                                  expiresIn: page.expiresIn)
          }
        },
        complete: { profile, attempt, callback, cancelled in
          try run { account(try client.completeSignIn(profile: profile, attempt: attempt, callback: callback,
                                                      cancelled: cancelled)) }
        },
        cancel: { profile, attempt in try run { try client.cancelSignIn(profile: profile, attempt: attempt) } },
        restore: { profile, renew, cancelled in
          try run { account(try client.restore(profile: profile, renew: renew, cancelled: cancelled)) }
        },
        storedName: { profile in try run { try client.storedName(profile: profile) } },
        signOut: { profile in try run { try client.signOut(profile: profile) } })
    }
    #endif
    let missing = XboxFailure(code: "engine_unavailable")
    return XboxAccountAccess(begin: { _ in throw missing }, complete: { _, _, _, _ in throw missing }, cancel: { _, _ in },
                             restore: { _, _, _ in throw missing }, storedName: { _ in nil }, signOut: { _ in })
  }
}

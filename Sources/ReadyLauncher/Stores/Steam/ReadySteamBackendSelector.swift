// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import LauncherCore
#if READY_STEAM_NATIVE_AVAILABLE
import ReadySteamKit
#endif

enum ReadySteamBackendSelector {
  static var isNativeAvailable: Bool {
    #if READY_STEAM_NATIVE_AVAILABLE
    return ReadySteamRuntime.abiVersion >> 24 == 1
    #else
    return false
    #endif
  }

}

@MainActor
protocol ReadySteamSessionHandling: ReadyStoreSession {
  var serviceRunning: Bool { get }
  var onAuthentication: (([String: Any]) -> Void)? { get set }
  var onSocialDiagnostic: (([String: Any]) -> Void)? { get set }
  func accountReadyForGame() -> Bool
  func start()
  func stop()
  func reconnect()
  func goOffline()
  func logout()
  @discardableResult func authenticate(method: String, username: String, password: String) -> String
  func cancelAuthentication()
  func submitGuard(challengeID: String, code: String)
  func setPresence(_ presence: String)
  func refreshCredentialSnapshot(completion: ((Data?) -> Void)?)
}

extension ReadySteamSessionHandling {
  @discardableResult
  func request(_ operation: String, event: @escaping ([String: Any]) -> Void) -> String {
    request(operation, options: [:], event: event)
  }

  @discardableResult
  func authenticate(method: String = "qr", username: String = "", password: String = "") -> String {
    authenticate(method: method, username: username, password: password)
  }

  func refreshCredentialSnapshot(completion: ((Data?) -> Void)? = nil) {
    refreshCredentialSnapshot(completion: completion)
  }
}

func readySteamSessionIdentityEqual(
  _ lhs: (any ReadyStoreSession)?,
  _ rhs: (any ReadyStoreSession)?
) -> Bool {
  guard let lhs, let rhs else { return lhs == nil && rhs == nil }
  return ObjectIdentifier(lhs) == ObjectIdentifier(rhs)
}

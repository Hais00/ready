// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import LauncherCore

/// The Microsoft account of one Ready profile, with the life cycle of the Steam and Epic sessions. The
/// connection says that Microsoft verified the account. `service` says whether Xbox Live accepts it too.
@MainActor
final class XboxClientSession: ReadyStoreSession {
  private final class Work: @unchecked Sendable {
    private let lock = NSLock()
    private var stopped = false
    var cancelled: Bool { lock.withLock { stopped } }
    func cancel() { lock.withLock { stopped = true } }
  }

  var store: Store { .xbox }
  let profile: UUID
  private(set) var generation = UUID()
  private(set) var state = SteamClientState()
  private(set) var service: XboxAccount.Service?
  /// The page that may still answer. A new one makes the callback of the previous one worthless.
  private(set) var signInAttempt: String?
  /// The profile has a session on this Mac, also while Microsoft cannot be reached or refuses this client.
  private(set) var hasStoredSession = false
  /// Asking again may be enough. Otherwise the person has to sign in.
  var canReconnect: Bool { hasStoredSession && state.connection == "offline" }
  var onChange: ((SteamClientState) -> Void)?
  var onAuthentication: (([String: Any]) -> Void)?
  var onSocialEvent: (([String: Any]) -> Void)?

  private let access: XboxAccountAccess
  private let firstRetry: TimeInterval
  // Beginning, cancelling and removing are quick and must keep their order.
  private static let local = DispatchQueue(label: "ready.xbox.local", qos: .userInitiated)
  private static let network = DispatchQueue(label: "ready.xbox.network", qos: .userInitiated, attributes: .concurrent)
  private var check: Work?
  private var signIn: Work?
  private var submittedAttempt: String?
  private var timer: Timer?
  private var retryDelay: TimeInterval

  var checkingConnection: Bool { check != nil && !state.online }

  init(profile: UUID, access: XboxAccountAccess, firstRetry: TimeInterval = 30) {
    self.profile = profile
    self.access = access
    self.firstRetry = firstRetry
    retryDelay = firstRetry
  }

  func start() {
    guard !state.online, check == nil, signIn == nil else { return }
    verify()
  }

  func stop() {
    generation = UUID()
    abandon()
    state.connection = "offline"
    state.presence = "offline"
    onChange?(state)
  }

  /// Asks Microsoft again, also when the current session has not expired.
  func reconnect() {
    guard signIn == nil else { return }
    generation = UUID()
    verify(renew: true)
  }

  func goOffline() {
    abandon()
    state.connection = "offline"
    state.presence = "offline"
    state.reason = ""
    onChange?(state)
  }

  func authenticate() {
    guard signIn == nil else { return }
    abandon()
    let work = Work()
    signIn = work
    state.connection = "authenticating"
    state.reason = ""
    onChange?(state)
    perform(on: Self.local, { [access, profile] in try access.begin(profile) }) { [weak self] result in
      guard let self, self.signIn === work else { return }
      switch result {
      case .success(let page):
        self.signInAttempt = page.attempt
        self.onAuthentication?(["type": "xbox_sign_in", "url": page.url, "callbackScheme": page.callbackScheme,
                                "expiresIn": page.expiresIn])
      case .failure(let failure): self.endSignIn(failure)
      }
    }
  }

  func submit(callback: URL, attempt: String) {
    guard let work = signIn, signInAttempt == attempt else { return }
    signInAttempt = nil
    submittedAttempt = attempt
    perform(on: Self.network, { [access, profile] in
      try access.complete(profile, attempt, callback) { work.cancelled }
    }) { [weak self] result in
      guard let self, self.signIn === work else { return }
      switch result {
      case .success(let account):
        self.signIn = nil
        self.submittedAttempt = nil
        self.connect(account)
        self.onAuthentication?(["type": "result"])
      case .failure(let failure): self.endSignIn(failure)
      }
    }
  }

  func cancelAuthentication() {
    guard signIn != nil else { return }
    abandon()
    restoreStoredState()
  }

  func logout() {
    abandon()
    generation = UUID()
    state = SteamClientState()
    state.connection = "logged_out"
    service = nil
    hasStoredSession = false
    onChange?(state)
    let identity = generation
    perform(on: Self.local, { [access, profile] in try access.signOut(profile) }) { [weak self] result in
      guard let self, self.generation == identity, case .failure(let failure) = result else { return }
      self.hasStoredSession = true
      self.state.reason = failure.code
      self.onAuthentication?(["type": "error", "code": failure.code, "operation": "sign_out"])
    }
  }

  @discardableResult
  func request(_ operation: String, options: [String: Any] = [:], event: @escaping ([String: Any]) -> Void) -> String {
    // The account is connected. Its library, friends and downloads need permissions Ready does not have yet.
    event(["type": "error", "code": "unsupported_operation"])
    return UUID().uuidString
  }

  func cancel(_ id: String) {}

  private func perform<T: Sendable>(on queue: DispatchQueue, _ body: @escaping @Sendable () throws -> T,
                                    completion: @escaping @MainActor (Result<T, XboxFailure>) -> Void) {
    queue.async {
      let result: Result<T, XboxFailure>
      do { result = .success(try body()) }
      catch { result = .failure(error as? XboxFailure ?? XboxFailure(code: "internal_error")) }
      DispatchQueue.main.async { MainActor.assumeIsolated { completion(result) } }
    }
  }

  private func abandon() {
    timer?.invalidate()
    timer = nil
    retryDelay = firstRetry
    check?.cancel()
    check = nil
    if let signIn {
      signIn.cancel()
      let attempt = submittedAttempt
      self.signIn = nil
      signInAttempt = nil
      submittedAttempt = nil
      Self.local.async { [access, profile] in try? access.cancel(profile, attempt) }
    }
  }

  private func verify(renew: Bool = false, quietly: Bool = false) {
    abandonCheck()
    let work = Work()
    check = work
    if !quietly {
      state.connection = "connecting"
      state.reason = ""
      onChange?(state)
      guard check === work else { return }
    }
    perform(on: Self.network, { [access, profile] in try access.restore(profile, renew) { work.cancelled } }) {
      [weak self] result in
      guard let self, self.check === work else { return }
      self.check = nil
      switch result {
      case .success(let account): self.connect(account)
      case .failure(let failure): self.lose(failure)
      }
    }
  }

  private func abandonCheck() {
    timer?.invalidate()
    timer = nil
    check?.cancel()
  }

  private func connect(_ account: XboxAccount) {
    if state.steamID != account.id { generation = UUID() }
    hasStoredSession = true
    retryDelay = firstRetry
    service = account.service
    state = SteamClientState()
    state.connection = "online"
    state.presence = "unknown"
    state.steamID = account.id
    state.displayName = account.displayName
    state.accountName = account.displayName.isEmpty ? loc("Account Microsoft") : account.displayName
    onChange?(state)
    // Microsoft can end a session at any time. Ask before the current one runs out.
    schedule(after: account.service == .unavailable("service_unavailable")
      ? min(900, account.expiresIn) : max(60, account.expiresIn - 240))
  }

  private func lose(_ failure: XboxFailure) {
    switch failure.code {
    case "not_signed_in", "session_expired", "account_changed":
      if !state.steamID.isEmpty { generation = UUID() }
      state = SteamClientState()
      state.connection = "logged_out"
      service = nil
      findStoredSession()
    case "engine_unavailable", "oauth_configuration_required", "oauth_configuration_invalid",
         "credential_storage_locked", "credential_storage_unavailable":
      // Asking again does not help. The stored session, if any, is still there.
      state = SteamClientState()
      state.connection = "logged_out"
      service = nil
      findStoredSession()
    default:
      hasStoredSession = true
      state.connection = "offline"
      state.presence = "offline"
      schedule(after: retryDelay)
      retryDelay = min(retryDelay * 2, 900)
    }
    state.reason = failure.code == "not_signed_in" ? "" : failure.code
    onChange?(state)
  }

  /// A session of another client ID, or one that this copy of Ready cannot renew, can still be removed.
  private func findStoredSession() {
    hasStoredSession = false
    let identity = generation
    perform(on: Self.local, { [access, profile] in try access.storedName(profile) }) { [weak self] result in
      guard let self, self.generation == identity, !self.state.online, case .success(.some) = result else { return }
      self.hasStoredSession = true
      self.onChange?(self.state)
    }
  }

  private func schedule(after delay: TimeInterval) {
    timer?.invalidate()
    timer = Timer.scheduledTimer(withTimeInterval: delay, repeats: false) { [weak self] _ in
      MainActor.assumeIsolated { self?.verify(quietly: true) }
    }
  }

  private func endSignIn(_ failure: XboxFailure) {
    signIn = nil
    signInAttempt = nil
    submittedAttempt = nil
    restoreStoredState()
    onAuthentication?(["type": "error", "code": failure.code])
  }

  /// A sign-in that did not finish leaves the previous session of the profile as it was.
  private func restoreStoredState() {
    state.connection = hasStoredSession ? "offline" : "logged_out"
    if hasStoredSession { schedule(after: retryDelay) }
    onChange?(state)
  }
}

// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import LauncherCore
#if READY_STEAM_NATIVE_AVAILABLE
import ReadySteamKit

extension ReadySteamClientSession: SteamTransferSession {
  var transferAccount: SteamTransferAccount? {
    guard transferSession != nil, let id = UInt64(state.steamID), id > 0 else { return nil }
    return SteamTransferAccount(profile: profile, generation: generation, steamID: id)
  }

  func transfer(_ request: SteamTransfer, progress: @escaping @Sendable (SteamTransfer.Progress) -> Void) async throws -> Data {
    guard let native = transferSession, request.account == transferAccount else { throw SteamQueue.authorization }
    let mode: SteamContentMode
    switch request.mode {
    case .install: mode = .install
    case .update: mode = .update
    case .verify: mode = .verify
    case .importInstallation: mode = .importInstallation
    case .resolveLaunch: mode = .resolveLaunch
    case .inspectUpdate: mode = .inspectUpdate
    }
    guard let platform = GamePlatform(rawValue: request.platform) else { throw SteamQueue.invalid }
    let plan = InstallPlanRequest(appID: request.appID, platform: platform == .windows ? .windows : .macos,
                                  branch: "public", language: "english", architecture: "64")
    let content = SteamContentRequest(plan: plan, expectedPlanFingerprint: request.fingerprint,
      steamID: request.account.steamID, target: request.target, stateRoot: request.stateRoot,
      jobID: request.jobID, variantID: request.variantID, mode: mode, reservedBytes: request.bytes,
      targetIdentity: SteamContentIdentity(device: request.device, inode: request.inode, volumeUUID: request.volumeUUID),
      previousPlanFingerprint: request.previousFingerprint)
    do {
      try Task.checkCancellation()
      let result = try await native.contentInstall(content) { counts in
        progress(.init(phase: counts.phase, completed: counts.bytesCompleted, total: counts.bytesTotal,
                       network: counts.networkBytesReceived))
      }
      guard transferAccount == request.account else { throw SteamQueue.authorization }
      return result.data
    } catch let error as ReadySteamError {
      // Only stable engine error codes are allowed in persistent records.
      let local = ["disk_full", "steam_plan_changed", "steam_content_local_changes", "installation_changed",
                   "steam_publication_conflict", "steam_content_receipt_mismatch", "steam_content_stage_conflict",
                   "installation_busy", "unsafe_installation", "integrity_error"]
      if local.contains(error.detailCode) {
        throw NativeDownloadQueueFiles.Failure(error.detailCode, loc("La verifica del contenuto Steam non è riuscita."))
      }
      let code: String
      switch error.code {
      case .cancelled: throw CancellationError()
      case .authRequired, .authFailed, .notOnline, .accountMismatch, .credentialsRejected, .profileIsolation:
        throw SteamQueue.authorization
      case .timeout: code = "network_timeout"
      case .network, .disconnected: code = "network_error"
      case .rateLimited: code = "rate_limited"
      case .busy: code = "installation_busy"
      case .notAuthorized: code = "not_authorized"
      case .io: code = "local_io"
      case .notImplemented: code = "unsupported_content"
      default: code = "content_verification_failed"
      }
      throw NativeDownloadQueueFiles.Failure(code, loc("Impossibile completare il download Steam."))
    }
  }
}
#endif

/// Runs entirely in the selected native session. No store credentials, signed
/// URLs or command lines cross the download queue boundary.
@MainActor
final class ReadySteamNativeDownloadProvider: ReadyDownloadSteamProvider {
  typealias Event = ([String: Any]) -> Void
  private let profile: UUID
  private let queue: SteamQueue
  private weak var session: (any SteamTransferSession)?
  private var transfers: [UUID: (job: UUID, task: Task<Void, Never>)] = [:]

  init(root: URL, profile: UUID, session: (any SteamTransferSession)?) {
    self.profile = profile
    self.queue = SteamQueue(root: root, profile: profile)
    self.session = session
  }

  private func checkedID(profile: UUID, options: [String: Any]) throws -> UUID {
    guard profile == self.profile, let key = options["jobID"] as? String,
      let job = UUID(uuidString: key) else { throw SteamQueue.invalid }
    return job
  }

  private func decode(_ data: Data) throws -> [String: Any] {
    guard let value = try JSONSerialization.jsonObject(with: data) as? [String: Any] else { throw SteamQueue.invalid }
    return value
  }

  private func deliver(_ error: Error, _ event: Event) {
    let details = error as? NativeDownloadQueueFiles.Failure
    event(["type": "error", "code": details?.code ?? "download_failed",
           "message": details?.errorDescription ?? loc("Impossibile aggiornare la coda Steam.")])
  }

  func requestList(profile: UUID, event: @escaping Event) {
    Task {
      do {
        guard profile == self.profile else { throw SteamQueue.invalid }
        event(try decode(await queue.list()))
      } catch { deliver(error, event) }
    }
  }

  func requestPrepare(profile: UUID, options: [String: Any], event: @escaping Event) {
    let account = session?.transferAccount
    Task {
      do {
        guard profile == self.profile, let account, account == session?.transferAccount else { throw SteamQueue.authorization }
        let allowed: Set<String> = ["gameID", "variantID", "platform", "installDir", "storageReservationID",
                                    "expectedInstallPlan", "previousVersion", "manualUpdate"]
        let data = try JSONSerialization.data(withJSONObject: options.filter { allowed.contains($0.key) })
        let job = try decode(await queue.prepare(options: data, account: account))
        guard account == session?.transferAccount else {
          if let id = (job["jobID"] as? String).flatMap(UUID.init(uuidString:)) {
            _ = try? await queue.control(id, options: Data(#"{"action":"cancel"}"#.utf8))
          }
          throw SteamQueue.authorization
        }
        event(["type": "result", "job": job])
      } catch { deliver(error, event) }
    }
  }

  private func observe(_ job: [String: Any], id: UUID) {
    guard let state = job["state"] as? String, ["cancelling", "pausing"].contains(state) else { return }
    for entry in transfers.values where entry.job == id { entry.task.cancel() }
  }

  func requestControl(profile: UUID, options: [String: Any], event: @escaping Event) {
    Task {
      do {
        let id = try checkedID(profile: profile, options: options)
        let data = try JSONSerialization.data(withJSONObject: options)
        let job = try decode(await queue.control(id, options: data))
        observe(job, id: id)
        event(["type": "result", "job": job])
      } catch { deliver(error, event) }
    }
  }

  func requestStatus(profile: UUID, options: [String: Any], event: @escaping Event) {
    Task {
      do {
        let id = try checkedID(profile: profile, options: options)
        let job = try decode(await queue.status(id))
        observe(job, id: id)
        event(["type": "result", "job": job])
      } catch { deliver(error, event) }
    }
  }

  /// Bound progress updates even when a CDN supplies thousands of small chunks.
  private final class ProgressGate: @unchecked Sendable {
    private let lock = NSLock()
    private var lastTime: TimeInterval = 0
    private var lastPhase = ""
    func accept(_ progress: SteamTransfer.Progress) -> Bool {
      lock.lock()
      defer { lock.unlock() }
      let now = ProcessInfo.processInfo.systemUptime
      guard lastPhase != progress.phase || now - lastTime >= 0.25 else { return false }
      lastPhase = progress.phase
      lastTime = now
      return true
    }
  }

  private func start(profile: UUID, options: [String: Any], resolve: Bool, event: @escaping Event) -> UUID {
    let key = UUID(), account = session?.transferAccount
    guard let id = try? checkedID(profile: profile, options: options) else {
      Task { self.deliver(SteamQueue.invalid, event) }
      return key
    }
    let task = Task { @MainActor in
      defer { transfers[key] = nil }
      do {
        let admission = try await queue.begin(id, account: account, resolve: resolve)
        guard let work = admission.work else {
          event(["type": "result", "job": try decode(admission.initial)])
          return
        }
        // Keep the run lease until the terminal record is durable, including
        // during cancellation and when the UI has already switched profiles.
        let result: Result<Data, Error>
        do {
          guard let session, session.transferAccount == work.account else { throw SteamQueue.authorization }
          if !resolve { event(["type": "progress", "job": try decode(admission.initial)]) }
          try Task.checkCancellation()
          let gate = ProgressGate(), attempt = admission.attempt
          let data = try await session.transfer(work) { [weak owner = self] update in
            guard !resolve, gate.accept(update) else { return }
            Task { @MainActor [weak owner] in
              guard let owner, owner.transfers[key] != nil,
                let bytes = try? await owner.queue.progress(id, attempt: attempt, counts: update),
                owner.transfers[key] != nil, let value = try? owner.decode(bytes) else { return }
              event(["type": "progress", "job": value])
            }
          }
          guard session.transferAccount == work.account else { throw SteamQueue.authorization }
          result = .success(data)
        } catch { result = .failure(error) }
        let final = try await queue.finish(admission, result: result)
        event(["type": "result", "job": try decode(final)])
      } catch { deliver(error, event) }
    }
    transfers[key] = (id, task)
    return key
  }

  @discardableResult
  func requestRun(profile: UUID, options: [String: Any], event: @escaping Event) -> UUID {
    start(profile: profile, options: options, resolve: false, event: event)
  }

  func resolveLaunch(profile: UUID, options: [String: Any], event: @escaping Event) {
    _ = start(profile: profile, options: options, resolve: true, event: event)
  }

  func cancel(_ id: UUID) {
    transfers[id]?.task.cancel()
  }
}

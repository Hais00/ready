// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore

@MainActor
final class GameCloudRun {
  let identity: ReadyGameSessionIdentity
  let title: String
  let store: GameCloudSyncStore
  let network: any ReadyStoreSession
  private(set) var generation: UUID
  private let lease: GameCloudSyncStore.Lease
  var bindings: [SteamCloudBinding]
  var deferred = Set<String>()

  init(identity: ReadyGameSessionIdentity, title: String, store: GameCloudSyncStore,
    network: any ReadyStoreSession) throws {
    self.identity = identity
    self.title = title
    self.store = store
    self.network = network
    generation = network.generation
    lease = try store.lock()
    bindings = try store.load()
  }

  var sameAccount: Bool {
    network.generation == generation && network.state.steamID == store.account
  }

  var serviceTitle: String { store.provider.title }

  func refreshSessionForExit() -> Bool {
    guard network.profile == store.profile, network.state.steamID == store.account,
      network.state.online else { return false }
    generation = network.generation
    return true
  }

  func record(_ digest: String, at index: Int) throws {
    if bindings[index].baseline == digest { return }
    var updated = bindings
    updated[index].baseline = digest
    try store.save(updated)
    bindings = updated
  }
}

@MainActor
final class GameCloudSyncJob {
  enum Phase { case beforeLaunch, afterExit }
  struct Outcome {
    var deferred = 0
    var unavailable = 0
    var title = "Steam Cloud"
    var summary: String {
      if unavailable > 0 { return loc("%1$@ · %2$@ salvataggi non disponibili.", title, "\(unavailable)") }
      if deferred > 0 { return loc("%1$@ · %2$@ conflitti da risolvere.", title, "\(deferred)") }
      return loc("%1$@ · salvataggi sincronizzati.", title)
    }
  }

  private struct RemoteSave {
    let name: String
    let offset: UInt32
    let sha: String
  }
  private struct Pending {
    let key: UUID
    var requestID: String?
    let continuation: CheckedContinuation<[String: Any], Error>
  }
  private struct Question {
    var dialogID: UUID?
    let continuation: CheckedContinuation<Int, Never>
  }

  let run: GameCloudRun
  let phase: Phase
  private let current: () -> Bool
  private let present: (String, String, [ReadyDialogAction], @escaping (Int) -> Void) -> UUID
  private let dismiss: (UUID) -> Void
  private let deferConflicts: () -> Bool
  private var pending: Pending?
  private var question: Question?
  private var cancelled = false

  init(run: GameCloudRun, phase: Phase, current: @escaping () -> Bool,
    present: @escaping (String, String, [ReadyDialogAction], @escaping (Int) -> Void) -> UUID,
    dismiss: @escaping (UUID) -> Void, deferConflicts: @escaping () -> Bool) {
    self.run = run
    self.phase = phase
    self.current = current
    self.present = present
    self.dismiss = dismiss
    self.deferConflicts = deferConflicts
  }

  func cancel() {
    cancelled = true
    let request = pending
    pending = nil
    if let id = request?.requestID { run.network.cancel(id) }
    request?.continuation.resume(throwing: GameCloudSyncFailure.cancelled)
    let prompt = question
    question = nil
    if let id = prompt?.dialogID { dismiss(id) }
    prompt?.continuation.resume(returning: -1)
  }

  private func verify() throws {
    guard !cancelled, current(), run.sameAccount else { throw GameCloudSyncFailure.cancelled }
    guard run.network.state.online else { throw GameCloudSyncFailure.offline }
  }

  func synchronize() async throws -> Outcome {
    try verify()
    // Wine can change the directory tree during a game. Validate on both
    // sides of the launch, before disclosing a path to a store service.
    for binding in run.bindings { try run.store.validateLocalSave(binding.localPath) }
    if run.store.provider == .epic { return try await synchronizeEpic() }
    let names = Set(run.bindings.map(\.name)).subtracting(run.deferred)
    let remote = try await remoteSaves(names)
    var outcome = Outcome(deferred: run.deferred.count)
    for (index, binding) in run.bindings.enumerated() where !run.deferred.contains(binding.name) {
      try verify()
      guard let remote = remote[binding.name] else {
        outcome.unavailable += 1
        continue
      }
      let destination = URL(fileURLWithPath: binding.localPath)
      try run.store.validateLocalSave(binding.localPath)
      let local = try await Task.detached(priority: .utility) {
        let snapshot = try SteamCloudLocal.read(destination)
        return (snapshot, snapshot?.sha)
      }.value
      var decision = SteamCloudSyncDecision.between(local: local.1, cloud: remote.sha, baseline: binding.baseline)
      if decision == .conflict {
        let selection = await resolveConflict(binding.name)
        try verify()
        switch selection {
        case 0: decision = .upload
        case 1: decision = .download
        case 2:
          run.deferred.insert(binding.name)
          outcome.deferred += 1
          continue
        default: throw GameCloudSyncFailure.cancelled
        }
      }
      try verify()
      try run.store.validateLocalSave(binding.localPath)
      switch decision {
      case .current: try run.record(remote.sha, at: index)
      case .download:
        try await pull(remote, to: destination, previous: local.0)
        try run.record(remote.sha, at: index)
      case .upload:
        guard let snapshot = local.0, let hash = local.1 else { throw GameCloudSyncFailure.changed }
        try await push(remote, from: destination, snapshot: snapshot)
        try run.record(hash, at: index)
      case .unavailable, .conflict: outcome.unavailable += 1
      }
    }
    return outcome
  }

  private func synchronizeEpic() async throws -> Outcome {
    var outcome = Outcome(deferred: run.deferred.count, title: run.serviceTitle)
    guard let binding = run.bindings.first, !run.deferred.contains(binding.name),
      let platform = run.store.platform else { return outcome }
    let options = ["platform": platform, "directory": binding.localPath]
    let state = try await request("epic_cloud_check", options)
    if state["status"] as? String == "unsupported" {
      outcome.unavailable = 1
      return outcome
    }
    guard state["status"] as? String == "ready" else { throw GameCloudSyncFailure.remote("cloud_invalid_response") }
    func digest(_ key: String) throws -> String? {
      if state[key] is NSNull { return nil }
      guard let hash = state[key] as? String, GameCloudSyncStore.validDigest(hash, length: 64) else {
        throw GameCloudSyncFailure.remote("cloud_invalid_response")
      }
      return hash
    }
    let local = try digest("local"), remote = try digest("remote")
    if local == nil, remote == nil { return outcome }
    var decision = SteamCloudSyncDecision.between(local: local, cloud: remote, baseline: binding.baseline)
    // An Epic title may have never published any save. A prior remote
    // revision that has since disappeared still needs an explicit decision.
    if remote == nil, state["revision"] is NSNull, binding.baseline == nil, local != nil {
      decision = .upload
    }
    if decision == .conflict {
      let choice = await resolveConflict(loc("Cartella dei salvataggi"))
      try verify()
      switch choice {
      case 0: decision = .upload
      case 1: decision = .download
      case 2:
        run.deferred.insert(binding.name)
        outcome.deferred += 1
        return outcome
      default: throw GameCloudSyncFailure.cancelled
      }
    }
    switch decision {
    case .current:
      if let remote { try run.record(remote, at: 0) }
    case .upload, .download:
      let upload = decision == .upload
      guard let expected = upload ? local : remote, let revision = state["revision"] else {
        throw GameCloudSyncFailure.remote("cloud_invalid_response")
      }
      var payload: [String: Any] = options
      payload["snapshot"] = ["local": local as Any? ?? NSNull(), "remote": remote as Any? ?? NSNull(), "revision": revision]
      payload["action"] = upload ? "upload" : "download"
      try run.store.validateLocalSave(binding.localPath)
      let result = try await request("epic_cloud_apply", payload)
      guard result["status"] as? String == "synced", result["digest"] as? String == expected else {
        throw GameCloudSyncFailure.remote("cloud_invalid_response")
      }
      try run.record(expected, at: 0)
    case .conflict, .unavailable:
      outcome.unavailable = 1
    }
    return outcome
  }

  /// Offsets are hints from this fresh listing. The bridge verifies the exact
  /// name and digest again when it starts each transfer.
  private func remoteSaves(_ names: Set<String>) async throws -> [String: RemoteSave] {
    var matched = [String: RemoteSave]()
    var remaining = names
    var offset: UInt32 = 0
    while !remaining.isEmpty {
      let page = try await request("cloud_list", ["offset": offset])
      guard let rows = page["files"] as? [[String: Any]], rows.count <= 100 else {
        throw GameCloudSyncFailure.remote("cloud_invalid_response")
      }
      for row in rows {
        guard let name = row["name"] as? String, remaining.remove(name) != nil,
          let sha = (row["sha"] as? String)?.lowercased(), SteamCloudLocal.isDigest(sha),
          let size = row["size"] as? Int, (0...SteamCloudLocal.maximum).contains(size) else { continue }
        matched[name] = RemoteSave(name: name, offset: offset, sha: sha)
      }
      guard let next = page["nextOffset"] as? UInt32 else { break }
      guard next > offset, next <= 999_900 else { throw GameCloudSyncFailure.remote("cloud_invalid_response") }
      offset = next
    }
    return matched
  }

  private func pull(_ remote: RemoteSave, to destination: URL, previous: SteamCloudLocal.Snapshot?) async throws {
    let work = try scratch()
    defer { try? FileManager.default.removeItem(at: work) }
    let downloaded = work.appendingPathComponent("download")
    let result = try await request("cloud_download", [
      "offset": remote.offset, "name": remote.name, "sha": remote.sha, "destination": downloaded.path,
    ])
    guard result["status"] as? String == "downloaded" else { throw GameCloudSyncFailure.remote("cloud_invalid_response") }
    let stage = destination.deletingLastPathComponent().appendingPathComponent(".ready-cloud-" + UUID().uuidString)
    let backup = try previous.map { _ in try run.store.backup(named: destination.lastPathComponent) }
    let expected = previous?.stamp
    let staged = try await Task.detached(priority: .utility) {
      guard let file = try SteamCloudLocal.read(downloaded), file.sha == remote.sha,
        try SteamCloudLocal.stamp(destination) == expected
      else { throw GameCloudSyncFailure.changed }
      if let previous, let backup {
        try AtomicFile.writePrivate(previous.bytes, to: backup)
      }
      try AtomicFile.writePrivate(file.bytes, to: stage)
      return try SteamCloudLocal.stamp(stage)
    }.value
    defer {
      // Only remove our staged download. On a raced swap this name holds the
      // displaced version and must survive for recovery.
      if let staged, (try? SteamCloudLocal.stamp(stage)) == staged {
        try? FileManager.default.removeItem(at: stage)
      }
    }
    try verify()
    try SteamCloudLocal.install(stage, at: destination, expected: expected)
  }

  private func push(_ remote: RemoteSave, from source: URL, snapshot: SteamCloudLocal.Snapshot) async throws {
    let work = try scratch()
    defer { try? FileManager.default.removeItem(at: work) }
    let stage = work.appendingPathComponent("upload")
    let backup = try run.store.backup(named: source.lastPathComponent)
    try await Task.detached(priority: .utility) {
      try AtomicFile.writePrivate(snapshot.bytes, to: stage)
    }.value
    guard try SteamCloudLocal.stamp(source) == snapshot.stamp else { throw GameCloudSyncFailure.changed }
    let result = try await request("cloud_upload", [
      "offset": remote.offset, "name": remote.name, "sha": remote.sha, "source": stage.path, "backup": backup.path,
    ])
    guard result["status"] as? String == "uploaded" else { throw GameCloudSyncFailure.remote("cloud_upload_unconfirmed") }
  }

  private func scratch() throws -> URL {
    let directory = FileManager.default.temporaryDirectory
      .appendingPathComponent("ready-cloud-" + UUID().uuidString, isDirectory: true)
      .resolvingSymlinksInPath()
    try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: false,
      attributes: [.posixPermissions: 0o700])
    return directory
  }

  private func request(_ operation: String, _ options: [String: Any]) async throws -> [String: Any] {
    try verify()
    let key = UUID()
    let result: [String: Any] = try await withCheckedThrowingContinuation { continuation in
      var payload = options
      payload["gameID"] = run.store.appID
      let steam = run.store.provider == .steam
      payload[steam ? "steamID" : "account"] = run.store.account
      pending = Pending(key: key, requestID: nil, continuation: continuation)
      let id = run.network.request(operation, options: steam ? ["options": payload] : payload) { [weak self] event in
        guard let self, let call = self.pending, call.key == key else { return }
        self.pending = nil
        if let result = event["cloud"] as? [String: Any] {
          call.continuation.resume(returning: result)
        } else {
          call.continuation.resume(throwing: GameCloudSyncFailure.remote(event["code"] as? String ?? "cloud_unavailable"))
        }
      }
      if pending?.key == key { pending?.requestID = id }
    }
    try verify()
    return result
  }

  private func resolveConflict(_ name: String) async -> Int {
    if phase == .afterExit, deferConflicts() { return 2 }
    var actions: [ReadyDialogAction] = [.init(loc("Usa copia locale")), .init(loc("Usa copia %1$@", run.serviceTitle))]
    if phase == .beforeLaunch {
      actions += [.init(loc("Rimanda e avvia")), .init(loc("Annulla avvio"), role: .cancel)]
    } else {
      actions.append(.init(loc("Rimanda"), role: .cancel))
    }
    return await ask(loc("Conflitto %1$@", run.serviceTitle),
      "\(run.title) · \(String(name.prefix(240)))\n" + loc("Il file locale e quello sul cloud sono diversi. Ready salva una copia della versione che sostituisci."),
      actions: actions)
  }

  func ask(_ title: String, _ message: String, actions: [ReadyDialogAction]) async -> Int {
    if cancelled || !current() { return -1 }
    return await withCheckedContinuation { continuation in
      question = Question(dialogID: nil, continuation: continuation)
      let id = present(title, message, actions) { [weak self] choice in
        guard let self, let prompt = self.question else { return }
        self.question = nil
        prompt.continuation.resume(returning: choice)
      }
      question?.dialogID = id
    }
  }
}

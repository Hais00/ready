// SPDX-License-Identifier: GPL-3.0-only
import CoreFoundation
import Darwin
import Foundation
import LauncherCore

struct SteamTransferAccount: Equatable, Sendable {
  let profile: UUID
  let generation: UUID
  let steamID: UInt64

  var digest: String { NativeDownloadQueueFiles.digest(String(steamID)) }
}

struct SteamTransfer: Sendable {
  enum Mode: Sendable { case install, update, resolveLaunch, importInstallation, verify, inspectUpdate }
  struct Progress: Sendable {
    let phase: String
    let completed: UInt64
    let total: UInt64
    let network: UInt64
  }

  let account: SteamTransferAccount
  let jobID: UUID
  let appID: UInt32
  let platform: String
  let variantID: String
  let target: URL
  let stateRoot: URL
  let fingerprint: String
  let previousFingerprint: String?
  let device: UInt64
  let inode: UInt64
  let volumeUUID: String?
  let bytes: UInt64
  let mode: Mode
}

@MainActor
protocol SteamTransferSession: AnyObject {
  var transferAccount: SteamTransferAccount? { get }
  func transfer(_ request: SteamTransfer, progress: @escaping @Sendable (SteamTransfer.Progress) -> Void) async throws -> Data
}

/// A Steam plan is immutable between confirmation and queue admission. Only
/// numeric depot fields are persisted. The C++ worker revalidates the live
/// account and plan independently before obtaining any content.
struct SteamQueuePlan: Sendable {
  typealias Failure = NativeDownloadQueueFiles.Failure
  let appID: UInt32
  let platform: String
  let fingerprint: String
  let download: UInt64
  let installed: UInt64
  let manifests: [String: String]

  static func uint(_ value: Any?) -> UInt64? {
    guard let n = value as? NSNumber, CFGetTypeID(n) != CFBooleanGetTypeID() else { return nil }
    return UInt64(n.stringValue)
  }

  init(_ value: [String: Any], app: UInt32, platform: String, account: SteamTransferAccount, now: Date = Date()) throws {
    let invalid = Failure("invalid_install_plan", loc("Il piano Steam non corrisponde all’edizione scelta."))
    guard app != 0, Self.uint(value["appID"]) == UInt64(app),
      ["windows", "macOS"].contains(platform), value["platform"] as? String == platform,
      value["source"] as? String == "steam_pics", value["basis"] as? String == "selected_depot_payload_totals",
      value["branch"] as? String == "public", value["language"] as? String == "english",
      value["architecture"] as? String == "64", value["status"] as? String == "available",
      let verified = value["verified"] as? NSNumber, CFGetTypeID(verified) == CFBooleanGetTypeID(), verified.boolValue,
      let depots = value["selectedDepots"] as? [[String: Any]], (1...256).contains(depots.count),
      Self.uint(value["selectedDepotCount"]) == UInt64(depots.count),
      let stamp = value["calculatedAt"] as? String, let date = ISO8601DateFormatter().date(from: stamp)
    else { throw invalid }
    guard value["accountDigest"] as? String == account.digest else { throw SteamQueue.authorization }
    guard (-300...3600).contains(now.timeIntervalSince(date)) else {
      throw Failure("stale_install_plan", loc("Ricalcola lo spazio per il gioco prima di installarlo."))
    }

    var manifests = [String: String]()
    var byID = [UInt64: String]()
    var download: UInt64 = 0, installed: UInt64 = 0
    for depot in depots {
      guard let id = Self.uint(depot["depotID"]), (1...UInt64(UInt32.max)).contains(id), byID[id] == nil,
        let source = Self.uint(depot["sourceAppID"]), (1...UInt64(UInt32.max)).contains(source),
        let manifest = Self.uint(depot["manifestID"]), manifest > 0, manifest < UInt64.max,
        let size = Self.uint(depot["installedBytes"]), size <= UInt64.max - installed,
        let compressed = Self.uint(depot["downloadBytes"]), compressed <= UInt64.max - download
      else { throw invalid }
      manifests[String(id)] = String(manifest)
      // Match the exact field ordering used by DepotSelector and the classic queue.
      byID[id] = #"{"DepotID":\#(id),"SourceAppID":\#(source),"ManifestID":\#(manifest),"DownloadBytes":\#(compressed),"InstalledBytes":\#(size)}"#
      download += compressed
      installed += size
    }
    let payload = byID.keys.sorted().compactMap { byID[$0] }.joined(separator: ",")
    let canonical = #"{"AppID":\#(app),"Platform":"\#(platform)","Branch":"public","Language":"english","Architecture":"64","depots":[\#(payload)]}"#
    let digest = NativeDownloadQueueFiles.digest(canonical)
    guard value["fingerprint"] as? String == digest, Self.uint(value["downloadBytes"]) == download,
      Self.uint(value["installedBytes"]) == installed, Self.uint(value["requiredBytes"]) == installed,
      installed > 0, installed <= Int64.max, download <= Int64.max
    else { throw invalid }
    self.appID = app
    self.platform = platform
    self.fingerprint = digest
    self.manifests = manifests
    self.download = download
    self.installed = installed
  }
}

/// Access to on-disk records is serialized off the UI thread. A job lock
/// spans a transfer, whereas its short metadata lock also admits pause,
/// resume and cancellation from another Ready process.
actor SteamQueue {
  typealias Files = NativeDownloadQueueFiles
  typealias Failure = Files.Failure
  static let authorization = Failure("authentication_required", loc("Accedi all’account Steam associato a questo download."))
  static let invalid = Failure("invalid_download_state", loc("La scheda del download Steam non è valida."))
  static let storage = Failure("invalid_storage_reservation", loc("La prenotazione Steam non corrisponde alla cartella selezionata."))
  private let stateRoot: URL
  private let profile: UUID

  init(root: URL, profile: UUID) {
    self.stateRoot = root
    self.profile = profile
  }

  private func directories() throws -> (root: URL, jobs: URL) {
    guard let physical = Files.physicalPath(stateRoot.path), physical != "/" else { throw Self.storage }
    let root = URL(fileURLWithPath: physical, isDirectory: true)
    return (root, try Files.folder(root, ["Profiles", profile.uuidString.lowercased(), "Stores", "steam", "NativeDownloadQueue"]))
  }

  private func validate(_ job: [String: Any], _ id: UUID) throws {
    guard job["jobID"] as? String == id.uuidString.lowercased(),
      job["profileID"] as? String == profile.uuidString.lowercased(),
      job["store"] as? String == "steam", job["nativeSteam"] as? Bool == true,
      job["schema"] as? Int == 1, let raw = job["gameID"] as? String,
      let app = UInt32(raw), app > 0, raw == String(app),
      let platform = job["platform"] as? String, GamePlatform(rawValue: platform) != nil,
      let variant = job["variantID"] as? String, !variant.isEmpty, variant.utf8.count <= 512,
      (job["storageReservationID"] as? String).flatMap(UUID.init(uuidString:)) != nil,
      (job["planFingerprint"] as? String)?.utf8.count == 64,
      (job["accountDigest"] as? String)?.utf8.count == 64,
      let path = job["installDir"] as? String, path.hasPrefix("/"), !path.utf8.contains(0),
      let bytes = SteamQueuePlan.uint(job["plannedInstalledBytes"]), bytes > 0, bytes <= Int64.max,
      let revision = SteamQueuePlan.uint(job["sequence"]), revision < UInt64.max,
      ReadyDownloadJob(job) != nil
    else { throw Self.invalid }
  }

  private func checkedFile(_ id: UUID) throws -> URL {
    let file = Files.jobFile(try directories().jobs, id)
    try validate(Files.read(file), id)
    return file
  }

  private func data(_ raw: Any) throws -> Data {
    try JSONSerialization.data(withJSONObject: raw, options: [.sortedKeys])
  }

  private func diskTarget(_ job: [String: Any], root: URL, jobID: UUID?, previous: String?) throws
    -> (device: UInt64, inode: UInt64, volume: String?) {
    let storage = StorageLibraryRepository(paths: LauncherPaths(root: root))
    let state = try storage.load()
    guard let raw = job["storageReservationID"] as? String, let id = UUID(uuidString: raw),
      let binding = state.reservations.first(where: { $0.id == id }),
      binding.ownerProfileID == profile, binding.nativeSteamQueue == true,
      binding.jobID?.lowercased() == jobID?.uuidString.lowercased(),
      (binding.preservesInstalled == true) == (previous != nil),
      let bytes = SteamQueuePlan.uint(job["plannedInstalledBytes"]), let reserved = binding.requestedBytes,
      reserved >= bytes, let path = job["installDir"] as? String,
      let installation = state.installations.first(where: { $0.id == binding.installationID }),
      installation.store == .steam, installation.libraryID == binding.libraryID,
      installation.gameID == job["gameID"] as? String, installation.platform.rawValue == job["platform"] as? String,
      let library = state.libraries.first(where: { $0.id == binding.libraryID && !$0.isRemoved }),
      let target = try? storage.installationURL(for: binding, create: false), target.path == path,
      reserved == SteamQueuePlan.uint(job["reservedBytes"])
    else { throw Self.storage }
    var info = stat()
    if lstat(path, &info) != 0 {
      // Exclusive moves on HFS+ can leave the destination temporarily absent.
      // Only a previously bound job with the matching journal may reach the
      // native recovery code. It checks all inode pins and both tree seals.
      guard errno == ENOENT, let jobID, let app = job["gameID"] as? String,
        let platform = job["platform"] as? String,
        let identity = job["targetIdentity"] as? [UInt64], identity.count == 2,
        let journal = try? Files.read(Self.contentRoot(root, profile, app, platform)
          .appendingPathComponent("publishing.json")),
        Self.canRecover(job: job, id: jobID, journal: journal, volume: library.volumeUUID)
      else { throw Self.storage }
      return (identity[0], identity[1], library.volumeUUID)
    }
    guard info.st_mode & S_IFMT == S_IFDIR, Files.physicalPath(path) == path else { throw Self.storage }
    return (UInt64(UInt32(bitPattern: info.st_dev)), UInt64(info.st_ino), library.volumeUUID)
  }

  private static func contentRoot(_ root: URL, _ profile: UUID, _ game: String, _ platform: String) -> URL {
    root.appendingPathComponent("Profiles/\(profile.uuidString.lowercased())/Stores/steam/NativeContent/\(game)/\(platform)")
  }

  static func canRecover(job: [String: Any], id: UUID, journal: [String: Any], volume: String?) -> Bool {
    guard let target = job["installDir"] as? String, target.hasPrefix("/"), !target.utf8.contains(0),
      let identity = job["targetIdentity"] as? [UInt64], identity.count == 2,
      let scope = journal["receipt"] as? [String: Any], scope["schema"] as? Int == 1,
      let owner = scope["steamID"] as? String, Files.digest(owner) == job["accountDigest"] as? String,
      let profile = scope["profileID"] as? String, profile == job["profileID"] as? String,
      let appID = SteamQueuePlan.uint(scope["appID"]), appID <= UInt32.max, String(appID) == job["gameID"] as? String,
      let platform = scope["platform"] as? String, platform == job["platform"] as? String,
      scope["installDir"] as? String == target, scope["jobID"] as? String == id.uuidString.lowercased(),
      job["jobID"] as? String == scope["jobID"] as? String,
      let pin = scope["manifestFingerprint"] as? String, pin == job["planFingerprint"] as? String,
      journal["method"] as? String == "exclusive",
      journal["previousFingerprint"] as? String == (job["previousVersion"] as? String ?? ""),
      let original = journal["original"] as? [UInt64], original.count == 2, original[1] == identity[1],
      let parent = journal["parent"] as? [UInt64], parent.count == 2,
      let replacement = journal["replacement"] as? [UInt64], replacement.count == 2, replacement[1] != original[1],
      scope["targetIdentity"] as? [UInt64] == replacement else { return false }
    let folder = URL(fileURLWithPath: target).deletingLastPathComponent().path
    var info = stat()
    guard lstat(target, &info) != 0, errno == ENOENT, Files.physicalPath(folder) == folder,
      lstat(folder, &info) == 0, info.st_mode & S_IFMT == S_IFDIR, UInt64(info.st_ino) == parent[1] else { return false }
    if let volume, !volume.isEmpty {
      return (journal["volumeUUID"] as? String)?.caseInsensitiveCompare(volume) == .orderedSame
    }
    return original == identity && parent[0] == UInt64(UInt32(bitPattern: info.st_dev))
  }

  static func installedFingerprint(root: URL, account: SteamTransferAccount, gameID: String, platform: String,
                                   target: String) -> String? {
    guard let id = UInt32(gameID), id > 0, String(id) == gameID, GamePlatform(rawValue: platform) != nil,
      let physical = Files.physicalPath(root.path), Files.physicalPath(target) == target else { return nil }
    let receipt = contentRoot(URL(fileURLWithPath: physical), account.profile, gameID, platform)
      .appendingPathComponent("installed.json")
    var info = stat()
    guard let state = try? Files.read(receipt), state["schema"] as? Int == 1,
      state["steamID"] as? String == String(account.steamID), SteamQueuePlan.uint(state["appID"]) == UInt64(id),
      state["profileID"] as? String == account.profile.uuidString.lowercased(),
      state["platform"] as? String == platform, state["installDir"] as? String == target,
      let expected = state["targetIdentity"] as? [UInt64], expected.count == 2,
      lstat(target, &info) == 0, info.st_mode & S_IFMT == S_IFDIR, UInt64(info.st_ino) == expected[1],
      let fingerprint = state["manifestFingerprint"] as? String, fingerprint.count == 64,
      fingerprint.utf8.allSatisfy({ (48...57).contains($0) || (97...102).contains($0) })
    else { return nil }
    if expected[0] != UInt64(UInt32(bitPattern: info.st_dev)) {
      guard let volume = state["volumeUUID"] as? String, !volume.isEmpty,
        let actual = try? URL(fileURLWithPath: target).resourceValues(forKeys: [.volumeUUIDStringKey]).volumeUUIDString,
        volume.caseInsensitiveCompare(actual) == .orderedSame else { return nil }
    }
    return fingerprint
  }

  private func checkedJob(_ id: UUID) throws -> [String: Any] {
    let file = Files.jobFile(try directories().jobs, id)
    let job = try Files.read(file)
    try validate(job, id)
    return job
  }

  func list() throws -> Data {
    let queue = try directories().jobs
    var entries = [[String: Any]]()
    for path in try FileManager.default.contentsOfDirectory(at: queue, includingPropertiesForKeys: []) {
      guard path.pathExtension == "json", let id = UUID(uuidString: path.deletingPathExtension().lastPathComponent) else { continue }
      guard path.lastPathComponent == Files.jobFile(queue, id).lastPathComponent else { throw Self.invalid }
      let job = try Files.status(checkedFile(id))
      try validate(job, id)
      entries.append(job)
    }
    return try data(["type": "result", "jobs": entries])
  }

  func status(_ id: UUID) throws -> Data {
    let job = try Files.status(checkedFile(id))
    try validate(job, id)
    return try data(job)
  }

  func control(_ id: UUID, options: Data) throws -> Data {
    guard let options = try JSONSerialization.jsonObject(with: options) as? [String: Any] else { throw Self.invalid }
    let job = try Files.control(checkedFile(id), options: options)
    try validate(job, id)
    return try data(job)
  }

  func prepare(options: Data, account: SteamTransferAccount?) throws -> Data {
    guard let account, account.profile == profile else { throw Self.authorization }
    guard let args = try JSONSerialization.jsonObject(with: options) as? [String: Any],
      let raw = args["gameID"] as? String, let app = UInt32(raw), raw == String(app),
      let platform = args["platform"] as? String, let selected = args["installDir"] as? String,
      let path = Files.physicalPath(selected), path == selected, path != "/",
      let variant = args["variantID"] as? String, !variant.isEmpty, variant.utf8.count <= 512,
      let reservation = args["storageReservationID"] as? String, UUID(uuidString: reservation) != nil,
      let expected = args["expectedInstallPlan"] as? [String: Any] else { throw Self.storage }
    let plan = try SteamQueuePlan(expected, app: app, platform: platform, account: account)
    let (root, queue) = try directories()
    return try Files.withLock(queue.appendingPathComponent("queue.lock")) {
      if let other = try Files.jobs(queue).first(where: {
        $0["gameID"] as? String == raw && $0["platform"] as? String == platform &&
        !Files.terminal.contains($0["state"] as? String ?? "")
      }) {
        guard let id = (other["jobID"] as? String).flatMap(UUID.init(uuidString:)),
          other["accountDigest"] as? String == account.digest, other["variantID"] as? String == variant,
          other["planFingerprint"] as? String == plan.fingerprint, other["installDir"] as? String == path,
          other["storageReservationID"] as? String == reservation, other["previousVersion"] as? String == args["previousVersion"] as? String
        else { throw Failure("download_plan_conflict", loc("Questa edizione ha già un download Steam in corso.")) }
        try validate(other, id)
        return try data(Files.snapshot(other))
      }
      let id = UUID(), now = Date().timeIntervalSince1970
      var job: [String: Any] = [
        "schema": 1, "type": "download", "store": "steam", "nativeSteam": true,
        "jobID": id.uuidString.lowercased(), "profileID": profile.uuidString.lowercased(),
        "gameID": raw, "platform": platform, "variantID": variant, "installDir": path,
        "accountDigest": account.digest, "storageReservationID": reservation,
        "planFingerprint": plan.fingerprint, "selectedManifests": plan.manifests,
        "plannedInstalledBytes": plan.installed, "plannedDownloadBytes": plan.download,
        "bytesTotal": plan.installed, "bytesCompleted": 0, "networkBytesReceived": 0,
        "state": "queued", "phase": "queued", "desiredState": "run",
        "createdAt": now, "updatedAt": now, "sequence": 0, "attempts": 0,
        "autoResume": false, "retryable": false
      ]
      let previous = args["previousVersion"] as? String
      let extraBytes = SteamQueuePlan.uint(expected["extraBytes"]) ?? 0
      guard extraBytes <= UInt64(Int64.max) - plan.installed, previous != nil || extraBytes == 0 else { throw Self.storage }
      job["reservedBytes"] = plan.installed + extraBytes
      if let previous {
        guard previous != plan.fingerprint,
          Self.installedFingerprint(root: root, account: account, gameID: raw, platform: platform, target: path) == previous
        else { throw Failure("installation_changed", loc("L’installazione Steam è cambiata. Verifica gli aggiornamenti.")) }
        job["previousVersion"] = previous
        job["updateAccountDigest"] = account.digest
        job["manualUpdate"] = args["manualUpdate"] as? Bool == true
      }
      let identity = try diskTarget(job, root: root, jobID: nil, previous: previous)
      job["targetIdentity"] = [identity.device, identity.inode]
      job["volumeUUID"] = identity.volume
      try validate(job, id)
      try Files.save(job, to: Files.jobFile(queue, id))
      return try data(Files.snapshot(job))
    }
  }

  private func work(_ id: UUID, job: [String: Any], account: SteamTransferAccount, resolve: Bool) throws -> SteamTransfer {
    let root = try directories().root
    guard account.profile == profile, account.digest == job["accountDigest"] as? String else { throw Self.authorization }
    guard let app = (job["gameID"] as? String).flatMap(UInt32.init), let platform = job["platform"] as? String,
      let variant = job["variantID"] as? String, let install = job["installDir"] as? String,
      let pin = job["planFingerprint"] as? String, let total = SteamQueuePlan.uint(job["reservedBytes"]),
      let identity = job["targetIdentity"] as? [UInt64], identity.count == 2, identity[1] > 0 else { throw Self.invalid }
    let previous = job["previousVersion"] as? String
    let volume = job["volumeUUID"] as? String
    if !resolve {
      let target = try diskTarget(job, root: root, jobID: id, previous: previous)
      // The C++ worker checks the original directory identity under its exclusive
      // lease. A publication interrupted after a swap can have the new inode.
      guard target.volume == volume, volume != nil || target.device == identity[0] else { throw Self.storage }
    }
    return SteamTransfer(account: account, jobID: id, appID: app, platform: platform, variantID: variant,
      target: URL(fileURLWithPath: install, isDirectory: true), stateRoot: root, fingerprint: pin,
      previousFingerprint: previous, device: identity[0], inode: identity[1], volumeUUID: volume,
      bytes: total, mode: resolve ? .resolveLaunch : (previous == nil ? .install : .update))
  }

  func progress(_ id: UUID, attempt: Int, counts: SteamTransfer.Progress) throws -> Data? {
    guard ["preparing", "downloading", "verifying"].contains(counts.phase),
      counts.completed <= counts.total, counts.network <= Int64.max else { return nil }
    let file = try checkedFile(id)
    var applied = false
    let job = try Files.mutate(file) { current in
      guard current["attempts"] as? Int == attempt, current["desiredState"] as? String == "run",
        ["preparing", "downloading", "verifying"].contains(current["state"] as? String ?? ""),
        let maximum = SteamQueuePlan.uint(current["plannedInstalledBytes"]), counts.total <= maximum,
        counts.network >= (SteamQueuePlan.uint(current["networkBytesReceived"]) ?? 0)
      else { return }
      // A resumed native transfer first replays the already verified file
      // ranges from offset zero. Preserve the last saved count while it
      // checks them, until a fresh network transfer gives an authoritative
      // new count (a damaged staging file can legitimately need repair).
      let saved = min(SteamQueuePlan.uint(current["bytesCompleted"]) ?? 0, maximum)
      let checking = attempt > 1 && counts.network == 0 && counts.completed < saved
      let phase = checking ? "verifying" : counts.phase
      current["state"] = phase
      current["phase"] = phase
      current["bytesCompleted"] = checking ? saved : counts.completed
      current["networkBytesReceived"] = counts.network
      applied = true
    }
    return applied ? try data(Files.snapshot(job)) : nil
  }

  struct Admission: Sendable {
    let lease: Files.Lease
    let work: SteamTransfer?
    let initial: Data
    let attempt: Int
  }

  func begin(_ id: UUID, account: SteamTransferAccount?, resolve: Bool) throws -> Admission {
    let file = try checkedFile(id)
    let lease = try Files.Lease(file.deletingPathExtension().appendingPathExtension("run.lock"))
    var job = try checkedJob(id)
    let state = job["state"] as? String
    let run = resolve ? (state == "completed" && job["launchSelectionRequired"] as? Bool == true)
      : (state == "queued" && job["desiredState"] as? String == "run")
    var request: SteamTransfer?
    if run {
      do {
        guard let account else { throw Self.authorization }
        request = try work(id, job: job, account: account, resolve: resolve)
        if !resolve {
          job = try Files.mutate(file) { current in
            guard current["state"] as? String == "queued", current["desiredState"] as? String == "run" else {
              request = nil
              return
            }
            guard let attempt = current["attempts"] as? Int, (0..<Int.max).contains(attempt) else { throw Self.invalid }
            current["attempts"] = attempt + 1
            current["phase"] = "preparing"
            current["state"] = "preparing"
            current["errorCode"] = nil
            current["retryable"] = false
            current["networkBytesReceived"] = 0
          }
        }
      } catch {
        if resolve { throw error }
        request = nil
        job = try failed(file, error: error)
      }
    }
    return Admission(lease: lease, work: request, initial: try data(Files.snapshot(job)), attempt: job["attempts"] as? Int ?? 0)
  }

  private func failed(_ file: URL, error: Error) throws -> [String: Any] {
    let code = error is CancellationError ? "cancelled" : (error as? Failure)?.code ?? "download_failed"
    return try Files.mutate(file) { job in
      guard !Files.terminal.contains(job["state"] as? String ?? "") else { return }
      let desired = job["desiredState"] as? String ?? "run"
      job["retryable"] = false
      if ["paused", "cancelled"].contains(desired) {
        job["state"] = desired
        job["errorCode"] = nil
      } else {
        job["state"] = code == "authentication_required" ? "authorization_required"
          : code == "cancelled" ? "interrupted" : "failed"
        job["errorCode"] = code == "cancelled" ? "worker_interrupted" : code
        job["retryable"] = ["network_error", "network_timeout", "rate_limited", "installation_busy"].contains(code)
      }
      job["phase"] = job["state"]
    }
  }

  func finish(_ admission: Admission, result: Result<Data, Error>) throws -> Data {
    guard let request = admission.work else { return admission.initial }
    let file = try checkedFile(request.jobID)
    let resolve = request.mode == .resolveLaunch
    do {
      let bytes = try result.get()
      guard bytes.count <= 1024 * 1024,
        let response = try JSONSerialization.jsonObject(with: bytes) as? [String: Any],
        response["downloadComplete"] as? Bool == true, response["verification"] as? String == "verified",
        response["manifestFingerprint"] as? String == request.fingerprint,
        let identities = response["targetIdentity"] as? [UInt64], identities.count == 2,
        let manifests = response["manifests"] as? [String: String],
        Self.installedFingerprint(root: request.stateRoot, account: request.account, gameID: String(request.appID),
                                  platform: request.platform, target: request.target.path) == request.fingerprint
      else { throw Failure("integrity_error", loc("La ricevuta Steam non conferma i file installati.")) }
      let selection = response["launchSelectionRequired"] as? Bool == true
      var installed: [String: Any]?
      if let variant = response["installedVariant"] as? [String: Any] {
        let decoded = try JSONDecoder().decode(GameVariant.self, from: data(variant))
        guard !selection, decoded.installed, decoded.platform.rawValue == request.platform,
          decoded.installationRoot == request.target.path,
          Files.physicalPath(try decoded.installationDirectory().path) == request.target.path,
          let path = decoded.executable, FileManager.default.fileExists(atPath: path) else { throw Self.invalid }
        installed = variant
      } else if !selection { throw Self.invalid }
      let job = try Files.mutate(file) { job in
        guard job["attempts"] as? Int == admission.attempt,
          job["planFingerprint"] as? String == request.fingerprint,
          job["selectedManifests"] as? [String: String] == manifests else { throw Self.invalid }
        job["state"] = "completed"
        job["phase"] = "completed"
        job["desiredState"] = "run"
        job["targetIdentity"] = identities
        job["installedVariant"] = installed
        job["launchCandidates"] = response["launchCandidates"]
        job["launchSelectionRequired"] = selection
        job["downloadComplete"] = true
        job["executionVerified"] = false
        job["bytesCompleted"] = job["plannedInstalledBytes"]
        if let network = SteamQueuePlan.uint(response["networkBytesReceived"]), network <= Int64.max {
          job["networkBytesReceived"] = network
        }
        job["autoResume"] = false
        job["retryable"] = false
        job["errorCode"] = nil
      }
      return try data(Files.snapshot(job))
    } catch {
      if resolve { throw error }
      return try data(Files.snapshot(failed(file, error: error)))
    }
  }
}

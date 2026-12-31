// SPDX-License-Identifier: GPL-3.0-only
import CoreFoundation
import Darwin
import Foundation
import LauncherCore
#if READY_EPIC_NATIVE_AVAILABLE
import ReadyEpicKit
#endif

/// Durable queue adapter for ReadyEpic. The framework owns artifact selection,
/// content verification, staging and publication. The launcher owns its jobs
/// and storage reservations, including jobs restored with Epic signed out.
enum ReadyEpicDownloadRuntime {
  private typealias Files = NativeDownloadQueueFiles
  typealias Failure = NativeDownloadQueueFiles.Failure

  static func physicalPath(_ path: String) -> String? { Files.physicalPath(path) }
  static func digest(_ value: String) -> String { Files.digest(value) }

  static let operations: Set<String> = ["download_prepare", "download_run", "download_list",
    "download_status", "download_control", "download_resolve_launch"]

  typealias NativeRequest = (String, [String: Any], (@Sendable ([String: Any]) -> Void)?,
                             (@Sendable () -> Bool)?) throws -> [String: Any]

  static func cacheRoot(dataRoot: URL, profile: UUID, app: String, platform: GamePlatform) -> URL {
    let root = physicalPath(dataRoot.path).map { URL(fileURLWithPath: $0, isDirectory: true) } ?? dataRoot
    return root.appendingPathComponent("Profiles/\(profile.uuidString.lowercased())/Stores/epic/Games")
      .appendingPathComponent(digest(app)).appendingPathComponent(platform.rawValue)
  }

  static func nativeBaselineExists(dataRoot: URL, profile: UUID, app: String, platform: GamePlatform) -> Bool {
    let cache = cacheRoot(dataRoot: dataRoot, profile: profile, app: app, platform: platform)
    return (try? Files.read(cache.appendingPathComponent("ready-epic-installed.json"), privateMode: false)) != nil
  }

  static func installedVersion(dataRoot: URL, profile: UUID, app: String, platform: GamePlatform,
                               installDir: String) -> String? {
    let cache = cacheRoot(dataRoot: dataRoot, profile: profile, app: app, platform: platform)
    let native = try? Files.read(cache.appendingPathComponent("ready-epic-installed.json"), privateMode: false)
    let legacy = try? Files.read(cache.appendingPathComponent("installed.json"), privateMode: false)
    let selected = native ?? legacy?[app] as? [String: Any]
    guard let selected, selected["app_name"] as? String == app,
      selected["install_path"] as? String == installDir,
      selected["platform"] as? String == (platform == .windows ? "Windows" : "Mac"),
      selected["needs_verification"] as? Bool == false,
      selected["is_dlc"] as? Bool != true else { return nil }
    return selected["buildVersion"] as? String ?? selected["version"] as? String
  }

  private static func accountDigest(_ credentials: Data?) -> String? {
    guard let credentials, let json = (try? JSONSerialization.jsonObject(with: credentials)) as? [String: Any],
      let id = (json["account_id"] as? String) ?? (json["accountId"] as? String), !id.isEmpty else { return nil }
    return digest(id)
  }

  private static func reserveBinding(
    dataRoot: URL, profile: UUID, options: [String: Any], preferredJob: String?
  ) throws {
    let repository = StorageLibraryRepository(paths: LauncherPaths(root: dataRoot))
    let registry = try repository.load()
    guard let raw = options["storageReservationID"] as? String, let id = UUID(uuidString: raw),
      let reservation = registry.reservations.first(where: { $0.id == id && $0.ownerProfileID == profile }) else {
      throw Failure("invalid_storage_reservation", loc("La prenotazione Epic non appartiene al profilo attivo."))
    }
    guard preferredJob == nil ? reservation.jobID == nil : reservation.jobID?.lowercased() == preferredJob,
      let game = options["gameID"] as? String, let platform = options["platform"] as? String,
      registry.installations.contains(where: {
        $0.id == reservation.installationID && $0.store == .epic && $0.gameID == game && $0.platform.rawValue == platform
      }) else {
      throw Failure("invalid_storage_reservation", loc("La prenotazione Epic non corrisponde al lavoro o all’edizione."))
    }
    let folder = try repository.installationURL(for: reservation, create: false)
    guard let selected = options["installDir"] as? String else {
      throw Failure("invalid_storage_reservation", loc("Manca la cartella di installazione Epic."))
    }
    if let physical = physicalPath(selected) {
      guard physicalPath(folder.path) == physical else {
        throw Failure("invalid_storage_reservation", loc("La prenotazione Epic non corrisponde alla cartella fisica del gioco."))
      }
    } else {
      // A file system without RENAME_SWAP can lose power between the two
      // exclusive moves. Only the already bound job may reach the native
      // recovery code. It verifies the journal and both directory inodes.
      guard reservation.nativeEpicQueue == true, let job = preferredJob,
        let platform = (options["platform"] as? String).flatMap(GamePlatform.init(rawValue:)),
        let game = options["gameID"] as? String, let engine = options["options"] as? [String: Any],
        selected == folder.path, engine["installDir"] as? String == selected,
        let pending = try? Files.read(cacheRoot(dataRoot: dataRoot, profile: profile, app: game, platform: platform)
          .appendingPathComponent("ready-epic-pending.json")),
        pendingPublication(pending, selected: selected, engine: engine, job: job)
      else { throw Failure("invalid_storage_reservation", loc("La cartella del gioco Epic non è disponibile.")) }
    }
    if preferredJob == nil, let bytes = (options["expectedInstallPlan"] as? [String: Any])?["requiredBytes"] as? UInt64,
      (reservation.requestedBytes ?? 0) < bytes {
      throw Failure("disk_full", loc("La prenotazione non copre lo spazio per la verifica Epic."))
    }
  }

  static func pendingPublication(_ pending: [String: Any], selected: String,
                                 engine: [String: Any], job: String) -> Bool {
    var info = stat()
    let parent = URL(fileURLWithPath: selected).deletingLastPathComponent().path
    guard lstat(selected, &info) != 0, errno == ENOENT, physicalPath(parent) == parent,
      let account = engine["accountDigest"] as? String, account.count == 64,
      let manifest = engine["manifestSHA256"] as? String, manifest.count == 64,
      let record = pending["record"] as? [String: Any],
      UUID(uuidString: job) != nil, job == engine["jobID"] as? String,
      pending["jobID"] as? String == job, pending["accountDigest"] as? String == account,
      record["install_path"] as? String == selected, record["manifestSHA256"] as? String == manifest
    else { return false }
    return true
  }

  private static func prepare(dataRoot: URL, profile: UUID, credentials: Data?,
                              options: [String: Any], queue: URL) throws -> [String: Any] {
    guard let account = accountDigest(credentials), let game = options["gameID"] as? String,
      !game.isEmpty, game.utf8.count <= 200, let platform = options["platform"] as? String,
      GamePlatform(rawValue: platform) != nil, let requested = options["installDir"] as? String,
      let install = physicalPath(requested),
      let target = try? URL(fileURLWithPath: install).resourceValues(forKeys: [.isDirectoryKey]), target.isDirectory == true,
      let plan = options["expectedInstallPlan"] as? [String: Any], plan["verified"] as? Bool == true,
      plan["platform"] as? String == platform, plan["gameID"] as? String == game,
      plan["accountDigest"] as? String == account, let version = plan["buildVersion"] as? String, !version.isEmpty,
      let manifest = plan["manifestSHA256"] as? String, manifest.utf8.count == 64,
      let bytes = plan["installedBytes"] as? UInt64 else {
      throw Failure("invalid_install_plan", loc("Serve un piano Epic verificato per l’account e la versione selezionata."))
    }
    return try Files.withLock(queue.appendingPathComponent("queue.lock")) {
      if let existing = try Files.jobs(queue).first(where: {
        $0["gameID"] as? String == game && $0["platform"] as? String == platform &&
        !Files.terminal.contains($0["state"] as? String ?? "")
      }) {
        guard existing["storageReservationID"] as? String == options["storageReservationID"] as? String,
          existing["installDir"] as? String == install,
          let stored = existing["options"] as? [String: Any], stored["manifestSHA256"] as? String == manifest,
          stored["accountDigest"] as? String == account else {
          throw Failure("download_plan_conflict", loc("Questo titolo Epic ha già un download per la stessa edizione."))
        }
        return Files.snapshot(existing)
      }
      try reserveBinding(dataRoot: dataRoot, profile: profile, options: options, preferredJob: nil)
      var info = stat()
      guard lstat(install, &info) == 0, (info.st_mode & S_IFMT) == S_IFDIR else {
        throw Failure("installation_changed", loc("La cartella del gioco Epic è cambiata."))
      }
      let id = UUID(), now = Date().timeIntervalSince1970
      let previous = options["previousVersion"] as? String
      let metadata = (options["metadata"] as? [String: Any] ?? [:]).filter {
        ["appName", "namespace", "catalogItemId"].contains($0.key) && $0.value is String
      }
      var engine: [String: Any] = ["gameID": game, "platform": platform, "installDir": install, "metadata": metadata]
      engine["variantID"] = options["variantID"] as? String
      engine["previousVersion"] = previous
      engine["profileID"] = profile.uuidString.lowercased()
      engine["dataRoot"] = dataRoot.path
      engine["jobID"] = id.uuidString.lowercased()
      engine["buildVersion"] = version
      engine["manifestSHA256"] = manifest
      engine["accountDigest"] = account
      engine["reservedBytes"] = plan["requiredBytes"]
      engine["targetIdentity"] = [UInt64(UInt32(bitPattern: info.st_dev)), UInt64(info.st_ino)]
      var value: [String: Any] = ["schema": 1, "type": "download", "store": "epic", "nativeEpic": true,
        "state": "queued",
        "desiredState": "run", "phase": "queued", "jobID": id.uuidString.lowercased(),
        "profileID": profile.uuidString.lowercased(), "gameID": game, "platform": platform,
        "installDir": install, "sequence": UInt64(0), "createdAt": now, "updatedAt": now,
        "bytesTotal": bytes, "bytesCompleted": UInt64(0), "attempts": 0, "retryable": false,
        "autoResume": false, "options": engine]
      value["variantID"] = options["variantID"]
      value["storageReservationID"] = options["storageReservationID"]
      if plan["classicRecovery"] != nil || plan["approvedRecovery"] != nil {
        guard let previous, !previous.isEmpty, plan["approvedRecovery"] as? Bool == true,
              let data = plan["classicRecovery"] as? [String: Any], let proof = ReadyEpicRecovery(data) else {
          throw Failure("invalid_install_plan", loc("Il recupero di questa edizione richiede una conferma esplicita."))
        }
        engine["classicRecovery"] = proof.proof
        value["options"] = engine
        value["approvedRecovery"] = true
      }
      if previous != nil {
        value["updateAccountDigest"] = account
        value["updateBuildVersion"] = version
        // Asked for with "Aggiorna": it runs even with automatic updates off.
        if plan["approvedUpdate"] as? Bool == true { value["approvedUpdate"] = true }
        // What the update takes from the network; the engine confirms it before writing.
        if let transfer = plan["downloadBytes"] as? UInt64 { value["downloadTotal"] = transfer }
      }
      try Files.save(value, to: Files.jobFile(queue, id))
      return Files.snapshot(value)
    }
  }

  private static func run(_ file: URL, dataRoot: URL, profile: UUID, credentials: Data?,
                          canceled: @escaping @Sendable () -> Bool, requestNative: NativeRequest,
                          emit: @escaping @Sendable ([String: Any]) -> Void) throws -> [String: Any] {
    try Files.withLock(file.deletingPathExtension().appendingPathExtension("run.lock"), wait: false) {
      let job = try Files.read(file)
      guard job["desiredState"] as? String == "run", job["state"] as? String != "completed",
        let engine = job["options"] as? [String: Any] else { return Files.snapshot(job) }
      let account = accountDigest(credentials)
      guard account != nil, engine["accountDigest"] as? String == account else {
        return Files.snapshot(try Files.mutate(file) { current in
          current["state"] = "authorization_required"
          current["errorCode"] = "authentication_required"
        })
      }
      try reserveBinding(dataRoot: dataRoot, profile: profile, options: job, preferredJob: job["jobID"] as? String)
      let started = try Files.mutate(file) { current in
        if current["desiredState"] as? String == "run" {
          // An update first checks the installed files against the old manifest, without
          // progress: say so instead of a download standing at 0 %. The first report ends it.
          let update = (engine["previousVersion"] as? String).map { !$0.isEmpty } ?? false
          current["state"] = update ? "verifying" : "downloading"
          current["phase"] = update ? "verifying" : "downloading"
          current["attempts"] = (current["attempts"] as? Int ?? 0) + 1
          current["errorCode"] = nil
        }
      }
      guard started["desiredState"] as? String == "run" else { return Files.snapshot(started) }
      emit(["type": "progress", "job": Files.snapshot(started)])
      let progress = ProgressReporter(file: file, emit: emit)
      do {
        let result = try requestNative("epic_payload_install", engine, { progress.report($0) }, {
          canceled() || progress.jobCancelled()
        })
        return Files.snapshot(try Files.mutate(file) { current in
          current["state"] = "completed"
          current["phase"] = "completed"
          current["downloadComplete"] = true
          current["executionVerified"] = false
          current["installedVariant"] = result["installedVariant"]
          current["errorCode"] = nil
          current["bytesCompleted"] = current["bytesTotal"]
          current["autoResume"] = false
        })
      } catch {
        let code: String
        #if READY_EPIC_NATIVE_AVAILABLE
        code = (error as? ReadyEpicError)?.code ?? (error as? Failure)?.code ?? "download_failed"
        #else
        code = (error as? Failure)?.code ?? "download_failed"
        #endif
        // The engine's own sentence (no paths or account data): which check refused.
        let detail = String((error as? LocalizedError)?.errorDescription?.prefix(200) ?? "")
        FileHandle.standardError.write(Data("READY_EPIC_DOWNLOAD failed code=\(code) detail=\(detail)\n".utf8))
        return Files.snapshot(try Files.mutate(file) { current in
          current["errorDetail"] = detail.isEmpty ? nil : detail
          let desired = current["desiredState"] as? String ?? "run"
          if desired != "run" {
            current["state"] = desired
            current["errorCode"] = nil
          } else if canceled() || code == "cancelled" {
            current["state"] = "interrupted"
            current["errorCode"] = "worker_interrupted"
          } else {
            current["state"] = code == "authentication_required" ? "authorization_required" : "failed"
            current["errorCode"] = code
            current["retryable"] = ["network_error", "network_timeout", "installation_busy"].contains(code)
          }
          current["phase"] = current["state"]
        })
      }
    }
  }

  private final class ProgressReporter: @unchecked Sendable {
    private let file: URL
    private let emit: @Sendable ([String: Any]) -> Void
    private let lock = NSLock()
    private var last: CFAbsoluteTime = 0
    private var lastIntentCheck: CFAbsoluteTime = 0
    private var cancelledIntent = false

    init(file: URL, emit: @escaping @Sendable ([String: Any]) -> Void) {
      self.file = file
      self.emit = emit
    }

    func jobCancelled() -> Bool {
      lock.lock()
      defer { lock.unlock() }
      let now = CFAbsoluteTimeGetCurrent()
      if !cancelledIntent && now - lastIntentCheck >= 0.1 {
        lastIntentCheck = now
        cancelledIntent = ((try? Files.read(file)["desiredState"] as? String) ?? "cancelled") != "run"
      }
      return cancelledIntent
    }

    func report(_ counts: [String: Any]) {
      if let planned = counts["downloadTotal"] {
        // Sent once: never dropped by the rate limit below.
        if let job = try? Files.mutate(file, { $0["downloadTotal"] = planned }) {
          emit(["type": "progress", "job": Files.snapshot(job)])
        }
        return
      }
      lock.lock()
      let now = CFAbsoluteTimeGetCurrent(), ready = now - last >= 0.25
      if ready { last = now }
      lock.unlock()
      guard ready, let job = try? Files.mutate(file, { current in
        if counts["verifyTotal"] != nil {
          current["verifyCompleted"] = counts["verifyCompleted"]
          current["verifyTotal"] = counts["verifyTotal"]
          if current["state"] as? String == "downloading" { current["state"] = "verifying"; current["phase"] = "verifying" }
          return
        }
        for key in ["bytesCompleted", "bytesTotal", "networkBytesReceived"] { current[key] = counts[key] }
        if current["state"] as? String == "verifying" { current["state"] = "downloading"; current["phase"] = "downloading" }
      }) else { return }
      emit(["type": "progress", "job": Files.snapshot(job)])
    }
  }

  static func request(operation: String, dataRoot: URL, profile: UUID, credentials: Data?,
                      options: [String: Any], canceled: @escaping @Sendable () -> Bool,
                      requestNative: NativeRequest, emit: @escaping @Sendable ([String: Any]) -> Void)
    throws -> [String: Any] {
    guard let physical = physicalPath(dataRoot.path) else {
      throw Failure("unsafe_state_path", loc("La cartella dati di Ready non è disponibile."))
    }
    let dataRoot = URL(fileURLWithPath: physical, isDirectory: true)
    let queue = try Files.folder(dataRoot, ["Profiles", profile.uuidString.lowercased(), "Stores", "epic", "NativeDownloadQueue"])
    if operation == "download_list" {
      let entries = try Files.jobs(queue).compactMap { entry -> [String: Any]? in
        guard let id = (entry["jobID"] as? String).flatMap(UUID.init(uuidString:)) else { return nil }
        return try Files.status(Files.jobFile(queue, id))
      }
      return ["type": "result", "jobs": entries]
    }
    if operation == "download_prepare" {
      return ["type": "result", "job": try prepare(dataRoot: dataRoot, profile: profile, credentials: credentials,
                                                   options: options, queue: queue)]
    }
    guard let id = (options["jobID"] as? String).flatMap(UUID.init(uuidString:)) else {
      throw Failure("invalid_request", loc("Identificatore del download Epic non valido."))
    }
    let file = Files.jobFile(queue, id)
    let result: [String: Any]
    switch operation {
    case "download_status", "download_resolve_launch": result = try Files.status(file)
    case "download_control": result = try Files.control(file, options: options)
    case "download_run": result = try run(file, dataRoot: dataRoot, profile: profile, credentials: credentials,
                                          canceled: canceled, requestNative: requestNative, emit: emit)
    default: throw Failure("unsupported_operation", loc("Operazione Epic sconosciuta."))
    }
    return ["type": "result", "job": result]
  }
}

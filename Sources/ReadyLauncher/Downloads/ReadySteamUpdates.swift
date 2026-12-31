// SPDX-License-Identifier: GPL-3.0-only
import Darwin
import Foundation
import LauncherCore
#if READY_STEAM_NATIVE_AVAILABLE
import ReadySteamKit

extension ReadySteamClientSession: ReadySteamPlanSession {
  func freshSteamPlan(appID: UInt32, platform: GamePlatform, account: SteamTransferAccount) async throws -> Data {
    guard transferAccount == account, let native = transferSession else { throw SteamQueue.authorization }
    let request = InstallPlanRequest(appID: appID, platform: platform == .windows ? .windows : .macos,
                                     branch: "public", language: "english", architecture: "64")
    let plan = try await native.buildInstallPlan(request, verifyDepotKeys: true)
    guard transferAccount == account else { throw SteamQueue.authorization }
    var raw = Self.installPlanDict(plan)
    raw["accountDigest"] = account.digest
    return try JSONSerialization.data(withJSONObject: raw)
  }
}
#endif

@MainActor
protocol ReadySteamPlanSession: SteamTransferSession {
  func freshSteamPlan(appID: UInt32, platform: GamePlatform, account: SteamTransferAccount) async throws -> Data
}

/// A Steam update is a new, account-bound job. A classic installation has
/// no native receipt until the user requests a read-only manifest comparison.
@MainActor
final class ReadySteamUpdates {
  struct Scope: Equatable, Sendable {
    let root: URL
    let account: SteamTransferAccount
    var preference: String {
      let key = root.path + "\n" + account.profile.uuidString + "\n" + String(account.steamID)
      return "ready.steam.automaticUpdates." + NativeDownloadQueueFiles.digest(key)
    }
    func permits(_ job: ReadyDownloadJob, automatic: Bool) -> Bool {
      job.store == .steam && job.raw["nativeSteam"] as? Bool == true &&
        job.raw["accountDigest"] as? String == account.digest &&
        job.raw["updateAccountDigest"] as? String == account.digest &&
        job.raw["profileID"] as? String == account.profile.uuidString.lowercased() &&
        (automatic || job.raw["manualUpdate"] as? Bool == true)
    }
  }

  private struct Edition {
    let game: Game
    let variant: GameVariant
    let target: URL
    let previous: String?
    let device: UInt64
    let inode: UInt64
    let volume: String?
    let appID: UInt32
  }

  private weak var app: AppDelegate?
  private var timer: Timer?
  private var scheduled: Scope?
  private var task: Task<Void, Never>?
  private var token = UUID()
  private var statusText: String?
  private var checkingFiles = false

  init(app: AppDelegate) { self.app = app }

  deinit {
    timer?.invalidate()
    task?.cancel()
  }

  fileprivate var scope: Scope? {
    guard let app, ReadySteamBackendSelector.isNativeAvailable,
      let source = app.steamNetwork as? any ReadySteamPlanSession, let account = source.transferAccount,
      account.profile == app.state.activeProfile else { return nil }
    return Scope(root: app.paths.root.resolvingSymlinksInPath(), account: account)
  }
  var available: Bool { scope != nil }
  var busy: Bool { task != nil }
  var enabled: Bool { scope.map { UserDefaults.standard.bool(forKey: $0.preference) } ?? false }
  private var idle: Bool {
    guard let app else { return false }
    return !app.maintenanceInProgress && app.session?.running != true && app.pendingLaunch == nil &&
      app.gameCloudJob == nil && app.gameCloudRun == nil && app.readyDownloads?.canCheckSteamUpdates == true
  }
  var status: String {
    if !available { return loc("Scegli ReadySteam C++ in Account e accedi a Steam per controllare i giochi.") }
    if busy { return checkingFiles ? loc("Verifica dei file con i manifest di Steam in corso…") : loc("Controllo dei manifest di Steam in corso…") }
    if let statusText { return statusText }
    return enabled ? loc("Controllo automatico ogni 15 minuti mentre Ready è aperto.") : loc("Aggiornamenti automatici disattivati per questo account.")
  }

  func start() {
    timer?.invalidate()
    stop()
    scheduled = nil
    accountChanged()
    timer = Timer.scheduledTimer(withTimeInterval: 15 * 60, repeats: true) { [weak self] _ in
      MainActor.assumeIsolated { self?.check() }
    }
  }

  func stop() {
    task?.cancel()
    task = nil
    token = UUID()
    statusText = nil
  }

  func accountChanged() {
    let observed = scope
    guard observed != scheduled else { return }
    stop()
    scheduled = observed
    app?.readyDownloads?.reconsiderNativeJobs()
    guard let observed, enabled else { return }
    DispatchQueue.main.asyncAfter(deadline: .now() + 10) { [weak self] in
      guard let self, self.scope == observed else { return }
      self.check()
    }
  }

  func setEnabled(_ value: Bool) {
    guard let scope else { return }
    UserDefaults.standard.set(value, forKey: scope.preference)
    stop()
    app?.readyDownloads?.reconsiderNativeJobs()
    if value { check() }
  }

  func permits(_ job: ReadyDownloadJob) -> Bool {
    idle && scope?.permits(job, automatic: enabled) == true
  }

  private func current(_ id: UUID, _ identity: Scope) -> Bool {
    id == token && !Task.isCancelled && idle && scope == identity
  }

  /// Do not infer ownership or a file layout from a directory name or a
  /// catalog path. Require a matching installation on its recorded volume.
  private nonisolated static func edition(_ game: Game, _ variant: GameVariant, scope: Scope) throws -> Edition {
    let storage = StorageLibraryRepository(paths: LauncherPaths(root: scope.root))
    guard game.store == .steam, game.profileIDs?.contains(scope.account.profile) != false,
      variant.installed, let appID = UInt32(game.storeID), String(appID) == game.storeID, appID != 0,
      let directory = try? variant.installationDirectory(), let root = variant.installationRoot,
      NativeDownloadQueueFiles.physicalPath(directory.path) == root else { throw SteamQueue.storage }
    let target = URL(fileURLWithPath: root, isDirectory: true)
    try storage.validateLaunch(variant)
    let registry = try storage.load()
    guard let record = registry.installations.first(where: { item in
      item.store == .steam && item.gameID == game.storeID && item.platform == variant.platform &&
      item.state == .installed && registry.libraries.contains {
        !$0.isRemoved && $0.id == item.libraryID && $0.rootPath + "/" + item.relativePath == target.path
      }
    }), !registry.reservations.contains(where: { $0.installationID == record.id }),
      let library = registry.libraries.first(where: { $0.id == record.libraryID }) else { throw SteamQueue.storage }
    var info = stat()
    guard lstat(target.path, &info) == 0, info.st_mode & S_IFMT == S_IFDIR else { throw SteamQueue.storage }
    let previous = SteamQueue.installedFingerprint(root: scope.root, account: scope.account, gameID: game.storeID,
                                                   platform: variant.platform.rawValue, target: target.path)
    return Edition(game: game, variant: variant, target: target, previous: previous,
                   device: UInt64(UInt32(bitPattern: info.st_dev)), inode: UInt64(info.st_ino),
                   volume: library.volumeUUID, appID: appID)
  }

  /// Manual checks list changes. Only "Aggiorna ora" or the per-account
  /// opt-in can enqueue them. Adoption never downloads a game payload.
  func check(manual: Bool = false, verify: Bool = false, apply: Bool = false) {
    guard let app, let source = app.steamNetwork as? any ReadySteamPlanSession, let identity = scope,
      manual || enabled, !busy, let downloads = app.readyDownloads else { return }
    guard idle else {
      if manual { app.canvas.showStatus(loc("Riprova al termine della partita o del ripristino dei download.")) }
      return
    }
    checkingFiles = verify
    let id = UUID()
    token = id
    let blocked = Set(downloads.snapshot.filter {
      $0.store == .steam && $0.state != "cancelled" && ($0.state != "completed" || $0.needsLaunchResolution)
    }.map { $0.gameID + "|" + $0.platform })
    let work = app.state.games.filter {
      $0.store == .steam && $0.profileIDs?.contains(identity.account.profile) != false &&
        $0.metadata?["libraryKind"] != .string("tool") && $0.metadata?["isDLC"] != .bool(true)
    }.flatMap { game in
      game.variants.filter { $0.installed && !blocked.contains(game.storeID + "|" + $0.platform.rawValue) }
        .map { (game, $0) }
    }
    task = Task { [weak self, weak app, weak downloads, weak source] in
      guard let self, let app, let downloads, let source else { return }
      defer { if self.token == id { self.task = nil } }
      if manual { app.canvas.showStatus(self.status) }
      var updated = 0, available = 0, unverified = 0, errors = 0, verified = 0
      for (game, variant) in work {
        guard self.current(id, identity), app.readyDownloads === downloads else { return }
        do {
          let item = try await Task.detached(priority: .utility) {
            try Self.edition(game, variant, scope: identity)
          }.value
          guard self.current(id, identity) else { return }
          if item.previous == nil && !verify { unverified += 1; continue }
          if item.previous != nil && verify { continue }
          let bytes = try await source.freshSteamPlan(appID: item.appID, platform: variant.platform, account: identity.account)
          guard self.current(id, identity),
            let raw = try JSONSerialization.jsonObject(with: bytes) as? [String: Any]
          else { return }
          let plan = try SteamQueuePlan(raw, app: item.appID, platform: variant.platform.rawValue, account: identity.account)
          guard app.state.games.contains(where: { $0.id == game.id && $0.variants.contains(variant) }) else {
            errors += 1
            continue
          }
          if verify {
            let comparison = SteamTransfer(account: identity.account, jobID: UUID(), appID: item.appID,
              platform: variant.platform.rawValue, variantID: variant.id, target: item.target, stateRoot: identity.root,
              fingerprint: plan.fingerprint, previousFingerprint: nil, device: item.device, inode: item.inode,
              volumeUUID: item.volume, bytes: plan.installed, mode: .importInstallation)
            let result = try await source.transfer(comparison) { _ in }
            guard self.current(id, identity) else { return }
            if let value = try JSONSerialization.jsonObject(with: result) as? [String: Any],
              value["downloadComplete"] as? Bool == true, value["verification"] as? String == "verified",
              value["manifestFingerprint"] as? String == plan.fingerprint {
              verified += 1
            } else { unverified += 1 }
            continue
          }
          guard let prior = item.previous, prior != plan.fingerprint else { continue }
          available += 1
          guard manual ? apply : self.enabled else { continue }
          // Extra files (mods, configuration, local content) have to fit in
          // staging too. Measure them under the native read lease only when
          // the live depot selection actually differs.
          let inspection = SteamTransfer(account: identity.account, jobID: UUID(), appID: item.appID,
            platform: variant.platform.rawValue, variantID: variant.id, target: item.target, stateRoot: identity.root,
            fingerprint: prior, previousFingerprint: nil, device: item.device, inode: item.inode,
            volumeUUID: item.volume, bytes: 0, mode: .inspectUpdate)
          let measured = try await source.transfer(inspection) { _ in }
          guard self.current(id, identity) else { return }
          guard let values = try JSONSerialization.jsonObject(with: measured) as? [String: Any],
            values["manifestFingerprint"] as? String == prior,
            let extra = SteamQueuePlan.uint(values["extraBytes"]), extra <= UInt64(Int64.max) - plan.installed
          else { throw SteamQueue.storage }
          var metadata = try JSONDecoder().decode([String: JSONValue].self, from: bytes)
          metadata["extraBytes"] = .unsigned(extra)
          let storage = app.storageLibraries
          let reservation = try await Task.detached(priority: .utility) {
            try storage.reserveSteamUpdate(gameID: game.storeID, platform: variant.platform, root: item.target,
                                           bytes: plan.installed + extra, profileID: identity.account.profile)
          }.value
          let release: @Sendable () -> Void = { [root = identity.root, reservationID = reservation.id] in
            try? StorageLibraryRepository(paths: LauncherPaths(root: root)).release(reservationID: reservationID)
          }
          guard self.current(id, identity), app.readyDownloads === downloads,
            app.state.games.contains(where: { $0.id == game.id && $0.variants.contains(variant) }) else {
            app.storageWork.async(execute: release)
            return
          }
          let success = await withCheckedContinuation { reply in
            downloads.enqueue(game: game, variant: variant, installation: item.target, reservationID: reservation.id,
                              installPlan: metadata, previousVersion: prior, manualUpdate: manual) { result in
              if case .failure = result {
                app.storageWork.async(execute: release)
                reply.resume(returning: false)
              } else { reply.resume(returning: true) }
            }
          }
          if success { updated += 1 } else { errors += 1 }
        } catch { errors += 1 }
      }
      guard self.current(id, identity) else { return }
      let message = verify ? loc("%1$@ edizioni verificate, %2$@ da controllare, %3$@ non disponibili.", "\(verified)", "\(unverified)", "\(errors)")
        : loc("%1$@ aggiornamenti Steam disponibili, %2$@ accodati. %3$@ installazioni senza ricevuta, %4$@ non disponibili.", "\(available)", "\(updated)", "\(unverified)", "\(errors)")
      self.statusText = message
      if manual { app.canvas.showStatus(message) }
    }
  }
}

extension AppDelegate {
  @MainActor func configureSteamUpdates() {
    let updates = steamUpdates ?? ReadySteamUpdates(app: self)
    steamUpdates = updates
    readyDownloads?.automaticSteamUpdateAllowed = { [weak updates] job in updates?.permits(job) == true }
    readyDownloads?.nativeSteamJobAllowed = { [weak self] job in
      guard let self, let owner = (self.steamNetwork as? any SteamTransferSession)?.transferAccount else { return false }
      return owner.profile == self.state.activeProfile && job.raw["accountDigest"] as? String == owner.digest
    }
    updates.start()
  }

  @MainActor func showSteamUpdateSettings(onBack: @escaping () -> Void) {
    let updates = steamUpdates ?? ReadySteamUpdates(app: self)
    steamUpdates = updates
    let presented = updates.scope
    let enabled = updates.enabled
    let busy = updates.busy
    var actions = [ReadyDialogAction]()
    if presented != nil {
      actions.append(.init(updates.enabled ? loc("Disattiva aggiornamenti automatici") : loc("Attiva aggiornamenti automatici"),
                           role: .primary))
      actions.append(.init(loc("Controlla adesso"), enabled: !updates.busy))
      actions.append(.init(loc("Aggiorna ora"), enabled: !updates.busy))
      actions.append(.init(updates.busy ? loc("Interrompi controllo") : loc("Verifica installazioni precedenti")))
    }
    actions.append(.init(loc("Indietro"), role: .cancel))
    presentDialog(title: loc("Aggiornamenti Steam"),
      message: updates.status + "\n\n" + loc("Le preferenze valgono per questo account. La verifica confronta i file già presenti con i manifest di Steam. Aggiorna ora accoda le nuove versioni delle edizioni verificate e conserva la copia precedente."),
      actions: actions) { [weak self, weak updates] selection in
      guard let self, let updates else { return }
      guard let presented, updates.scope == presented else { onBack(); return }
      switch selection {
      case 0 where enabled == updates.enabled: updates.setEnabled(!enabled); self.showSteamUpdateSettings(onBack: onBack)
      case 1 where !busy: updates.check(manual: true); onBack()
      case 2 where !busy: updates.check(manual: true, apply: true); onBack()
      case 3 where busy == updates.busy:
        if busy { updates.stop() }
        else { updates.check(manual: true, verify: true) }
        onBack()
      default: onBack()
      }
    }
  }
}

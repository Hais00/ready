// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore

@MainActor
final class ReadyEpicUpdates {
  private struct Scope: Equatable {
    let profile: UUID
    let networkGeneration: UUID
    let account: String
    let root: URL

    var preference: String {
      let identity = root.path + "\n" + profile.uuidString + "\n" + account
      return "ready.epic.automaticUpdates." + ReadyEpicDownloadRuntime.digest(identity)
    }
  }

  private struct Edition {
    let game: Game
    let variant: GameVariant
    let target: URL
    let version: String
    let hasNativeBaseline: Bool

    var nativePlatform: String { variant.platform == .windows ? "Windows" : "Mac" }
    var key: String { game.storeID + "|" + variant.platform.rawValue }

    var contentDescriptor: [String: String] {
      var result = ["appName": game.storeID, "buildVersion": version]
      if case .string(let value) = game.metadata?["namespace"] { result["namespace"] = value }
      if case .string(let value) = game.metadata?["catalogItemId"] { result["catalogItemId"] = value }
      return result
    }
  }

  private struct Candidate {
    let edition: Edition
    let build: String
  }

  /// What Epic said about one installed edition, for the launch that waits on it.
  enum LaunchCheck: Equatable {
    case current
    case outdated(installed: String, available: String)
    case unverified(String)
  }

  private struct Checked {
    let generation: UUID
    let account: String
    let version: String
    let at: Date
    let result: LaunchCheck

    /// A confirmed version holds for ten minutes, a failed check for one: a launch after
    /// that asks Epic again.
    func valid(for identity: Scope, version: String?) -> Bool {
      guard generation == identity.networkGeneration, account == identity.account else { return false }
      if case .unverified = result { return Date().timeIntervalSince(at) < 60 }
      return self.version == version && Date().timeIntervalSince(at) < 600
    }
  }

  private weak var app: AppDelegate?
  private var timer: Timer?
  private var checked = [String: Checked]()
  private var approvedTicket: UUID?
  private var retryScheduled = false
  private var ticket: UUID?
  private var recoveryTicket: UUID?
  private var recoveryRequest: UUID?
  private var lastStatus: (scope: Scope, text: String)?
  private var scheduledScope: Scope?
  private var skippedReasons = Set<String>()

  init(app: AppDelegate) { self.app = app }

  func start() {
    timer?.invalidate()
    stopRecovery()
    ticket = nil
    scheduledScope = nil
    accountChanged()
    timer = Timer.scheduledTimer(withTimeInterval: 15 * 60, repeats: true) { [weak self] _ in
      MainActor.assumeIsolated { self?.check(manually: false) }
    }
    // Installed editions are compared with Epic as soon as the account is there, whether or not
    // updates download by themselves: a launch waits for that answer.
    DispatchQueue.main.asyncAfter(deadline: .now() + 2) { [weak self] in self?.check(manually: false) }
  }

  deinit { timer?.invalidate() }

  func accountChanged() {
    let identity = scope
    guard scheduledScope != identity else { return }
    scheduledScope = identity
    stopRecovery()
    ticket = nil
    app?.readyDownloads?.reconsiderEpicUpdates()
    checked.removeAll()
    guard let identity else { return }
    DispatchQueue.main.asyncAfter(deadline: .now() + 1) { [weak self] in
      guard let self, self.scope == identity else { return }
      self.check(manually: false)
    }
  }

  private var scope: Scope? {
    guard let app, let network = app.epicNetwork, network.profile == app.state.activeProfile,
      network.state.online, !network.state.steamID.isEmpty,
      ReadyEpicBackendSelector.isNativeABICompatible else { return nil }
    return Scope(profile: network.profile, networkGeneration: network.generation, account: network.state.steamID,
      root: app.paths.root.resolvingSymlinksInPath())
  }

  var available: Bool { scope != nil }
  var recovering: Bool { ticket != nil && ticket == recoveryTicket }
  var busy: Bool { ticket != nil }

  func stopRecovery() {
    if let request = recoveryRequest { app?.storeClient.cancel(request) }
    if recovering { ticket = nil }
    recoveryTicket = nil
    recoveryRequest = nil
  }
  var enabled: Bool { scope.map { UserDefaults.standard.bool(forKey: $0.preference) } ?? false }

  var status: String {
    guard let scope else { return loc("Collega un account nel motore ReadyEpic C++ per verificare gli aggiornamenti.") }
    if recovering { return loc("Confronto dei file con il manifest corrente. La verifica può richiedere diversi minuti.") }
    if ticket != nil { return loc("Verifica delle edizioni Epic installate in corso…") }
    if let lastStatus, lastStatus.scope == scope { return lastStatus.text }
    return enabled ? loc("Controllo automatico ogni 15 minuti mentre Ready è aperto.")
      : loc("Gli aggiornamenti automatici sono disattivati per questo account.")
  }

  func setEnabled(_ value: Bool) {
    guard let scope else { return }
    UserDefaults.standard.set(value, forKey: scope.preference)
    if !value { stopRecovery(); ticket = nil }
    app?.readyDownloads?.reconsiderEpicUpdates()
    if value { check(manually: true) }
  }

  func permits(_ job: ReadyDownloadJob) -> Bool {
    guard let scope, stillIdle, enabled || job.raw["approvedRecovery"] as? Bool == true
      || job.raw["approvedUpdate"] as? Bool == true else { return false }
    return job.raw["updateAccountDigest"] as? String == ReadyEpicDownloadRuntime.digest(scope.account)
  }

  private var stillIdle: Bool {
    guard let app else { return false }
    return !app.maintenanceInProgress && app.session?.running != true && app.pendingLaunch == nil &&
      app.gameCloudJob == nil && app.gameCloudRun == nil
  }

  private func current(_ id: UUID, _ identity: Scope) -> Bool {
    guard ticket == id else { return false }
    guard scope == identity, stillIdle else { stopRecovery(); ticket = nil; return false }
    return true
  }

  func check(manually: Bool, recover: Bool = false) {
    guard let identity = scope, let app else {
      FileHandle.standardError.write(Data("READY_EPIC_UPDATES skipped reason=no-account\n".utf8))
      return
    }
    // Without automatic updates the check still runs: it only reports, and launches wait on it.
    guard ticket == nil, !recover || manually else { return }
    guard stillIdle, let downloads = app.readyDownloads, downloads.canCheckEpicUpdates else {
      FileHandle.standardError.write(Data(("READY_EPIC_UPDATES skipped reason=" +
        (stillIdle ? "downloads-restoring" : "busy") + "\n").utf8))
      if manually { app.canvas.showStatus(loc("Riprova il controllo dopo la partita o al termine del ripristino download.")) }
      // At start-up the download queue may still be restoring: try again soon, not in 15 minutes.
      else if stillIdle, !retryScheduled {
        retryScheduled = true
        DispatchQueue.main.asyncAfter(deadline: .now() + 5) { [weak self] in
          guard let self else { return }
          self.retryScheduled = false
          if self.scope == identity { self.check(manually: false) }
        }
      }
      return
    }
    FileHandle.standardError.write(Data("READY_EPIC_UPDATES check begins\n".utf8))
    let id = UUID()
    ticket = id
    recoveryTicket = recover ? id : nil
    skippedReasons.removeAll()
    if manually { app.canvas.showStatus(status) }
    // A profile/account change can suppress an old StoreClient callback.
    DispatchQueue.main.asyncAfter(deadline: .now() + .seconds(recover ? 3600 : 180)) { [weak self] in
      guard let self, self.ticket == id else { return }
      self.finish(id, identity, loc("Controllo Epic scaduto. Riprova quando lo store è raggiungibile."), manually)
    }
    let games = app.state.games.filter { game in
      game.store == .epic && game.profileIDs?.contains(identity.profile) != false &&
        game.metadata?["isDLC"] != .bool(true) && game.metadata?["libraryKind"] != .string("tool")
    }
    // Only a download still writing files leaves the installed build unknown. A finished one
    // that waits to confirm its executable does not: skipping it hid outdated editions.
    let blocked = Set(downloads.snapshot.filter {
      $0.store == .epic && $0.state != "completed" && $0.state != "cancelled"
    }.map { $0.gameID + "|" + $0.platform })
    let work = app.storageWork
    work.async { [weak self] in
      var editions = [Edition]()
      var unknown = 0
      for game in games {
        for variant in game.variants where variant.installed && !blocked.contains(game.storeID + "|" + variant.platform.rawValue) {
          guard let root = try? variant.installationDirectory(), let installation = variant.installationRoot,
            root.path == installation, let version = ReadyEpicDownloadRuntime.installedVersion(dataRoot: identity.root,
              profile: identity.profile, app: game.storeID, platform: variant.platform, installDir: installation)
          else { unknown += 1; continue }
          let nativeBaseline = ReadyEpicDownloadRuntime.nativeBaselineExists(dataRoot: identity.root,
            profile: identity.profile, app: game.storeID, platform: variant.platform)
          editions.append(Edition(game: game, variant: variant, target: root, version: version,
                                  hasNativeBaseline: nativeBaseline))
        }
      }
      DispatchQueue.main.async {
        guard let self, self.current(id, identity) else { return }
        self.readVersions(Array(Set(editions.map(\.nativePlatform))).sorted(), editions: editions,
                          prior: [], unknown: unknown, id: id, identity: identity, manually: manually)
      }
    }
  }

  private func readVersions(_ platforms: [String], editions: [Edition], prior: [Candidate],
                            unknown: Int, id: UUID, identity: Scope, manually: Bool) {
    guard current(id, identity), let app else { return }
    guard let platform = platforms.first else {
      plan(prior, available: prior.count, queued: 0, unknown: unknown,
           id: id, identity: identity, manually: manually)
      return
    }
    let installed = editions.filter { $0.nativePlatform == platform }
    let options: [String: Any] = ["platform": platform, "accountID": identity.account,
      "expectedAccount": identity.account, "installations": installed.map(\.contentDescriptor)]
    app.storeClient.request(operation: "epic_content_versions", store: .epic, profile: identity.profile, options: options) { [weak self] event in
      guard let self, self.current(id, identity) else { return }
      guard event["type"] as? String == "result", event["accountID"] as? String == identity.account,
        event["platform"] as? String == platform, let updates = event["updates"] as? [[String: String]],
        let liveAssets = event["assets"] as? [[String: String]] else {
        Self.logRefusal(event, expectedAccount: identity.account, platform: platform)
        self.finish(id, identity, loc("Epic non ha confermato le versioni di questa piattaforma."), manually)
        return
      }
      let candidates = updates.compactMap { update -> Candidate? in
        guard update["platform"] == platform, let build = update["buildVersion"], !build.isEmpty,
          let edition = installed.first(where: { $0.game.storeID == update["appName"] && $0.version != build })
        else { return nil }
        return Candidate(edition: edition, build: build)
      }
      for edition in installed {
        self.remember(edition, identity: identity, result: Self.result(edition, candidates: candidates, assets: liveAssets))
      }
      if self.enabled, !self.recovering, let current = installed.first(where: { edition in
        !edition.hasNativeBaseline && liveAssets.contains {
          $0["appName"] == edition.game.storeID && $0["buildVersion"] == edition.version
        }
      }) {
        let baseline: [String: Any] = ["gameID": current.game.storeID, "platform": current.variant.platform.rawValue,
          "buildVersion": current.version, "installDir": current.target.path, "expectedAccount": identity.account,
          "metadata": current.game.metadata?.mapValues(\.foundation) ?? [:]]
        app.storeClient.request(operation: "epic_cache_baseline", store: .epic, profile: identity.profile,
                                options: baseline) { _ in }
      }
      self.readVersions(Array(platforms.dropFirst()), editions: editions, prior: prior + candidates,
                        unknown: unknown, id: id, identity: identity, manually: manually)
    }
  }

  private func plan(_ queue: [Candidate], available: Int, queued: Int, unknown: Int,
                    id: UUID, identity: Scope, manually: Bool) {
    guard current(id, identity), let app, app.readyDownloads != nil else { return }
    let recovery = recoveryTicket == id
    let approved = approvedTicket == id
    guard enabled || recovery || approved, let candidate = queue.first else {
      var summary = loc("Ready ha trovato %1$@ aggiornamenti Epic e ne ha accodati %2$@.", "\(available)", "\(queued)")
      if unknown > 0 { summary += " " + loc("Nessuna versione verificabile per %1$@ edizioni.", "\(unknown)") }
      if !skippedReasons.isEmpty { summary += " " + skippedReasons.sorted().joined(separator: " ") }
      finish(id, identity, summary, manually)
      return
    }
    let edition = candidate.edition
    let remaining = Array(queue.dropFirst())
    let next: (Int) -> Void = { [weak self] added in
      self?.plan(remaining, available: available, queued: queued + added, unknown: unknown,
                 id: id, identity: identity, manually: manually)
    }
    var options: [String: Any] = ["gameID": edition.game.storeID, "platform": edition.variant.platform.rawValue,
      "buildVersion": candidate.build, "previousVersion": edition.version, "installDir": edition.target.path,
      "expectedAccount": identity.account, "metadata": edition.game.metadata?.mapValues(\.foundation) ?? [:]]
    if recovery {
      guard !edition.hasNativeBaseline, let source = ReadyEpicRecovery.source(edition.variant) else {
        skippedReasons.insert(loc("Il recupero richiede un’installazione precedente con launcher verificato."))
        next(0)
        return
      }
      options["classicRecovery"] = source
    }
    let request = app.storeClient.request(operation: "install_size_plan", store: .epic, profile: identity.profile, options: options) { [weak self] event in
      guard let self, self.current(id, identity), let app = self.app, self.enabled || recovery || approved else { return }
      if recovery { self.recoveryRequest = nil }
      guard event["type"] as? String == "result", var raw = event["plan"] as? [String: Any],
        raw["accountDigest"] as? String == ReadyEpicDownloadRuntime.digest(identity.account),
        raw["buildVersion"] as? String == candidate.build, raw["gameID"] as? String == edition.game.storeID,
        raw["verified"] as? Bool == true, let bytes = raw["requiredBytes"] as? UInt64, bytes > 0 else {
        let code = event["code"] as? String ?? "manifest_unavailable"
        self.skippedReasons.insert(Self.summary(code: code))
        next(0)
        return
      }
      let proof = (raw["classicRecovery"] as? [String: Any]).flatMap(ReadyEpicRecovery.init)
      if var details = raw["classicRecovery"] as? [String: Any] {
        details.removeValue(forKey: "differences")
        raw["classicRecovery"] = details
      }
      guard recovery == (raw["classicRecovery"] != nil),
            let data = try? JSONSerialization.data(withJSONObject: raw),
            let plan = try? JSONDecoder().decode([String: JSONValue].self, from: data) else {
        self.skippedReasons.insert(loc("Piano di installazione Epic non valido."))
        next(0)
        return
      }
      if recovery {
        guard let proof, proof.describes(edition.variant) else {
          self.skippedReasons.insert(loc("Il launcher registrato non corrisponde al piano di recupero."))
          next(0)
          return
        }
        let cancel: () -> Void = { [weak self] in
          guard let self, self.current(id, identity) else { return }
          self.finish(id, identity, loc("Recupero annullato. I file del gioco sono invariati."), true)
        }
        app.presentDialog(title: loc("Recupera aggiornamento"),
          message: proof.message(title: edition.game.title, required: bytes),
          actions: [.init(loc("Aggiorna e conserva la copia"), role: .primary), .init(loc("Annulla"), role: .cancel)],
          onCancel: cancel) { [weak self] selection in
            guard let self, self.current(id, identity) else { return }
            guard selection == 0 else { cancel(); return }
            var approved = plan
            approved["approvedRecovery"] = .bool(true)
            self.reserve(edition, plan: approved, bytes: bytes, id: id, identity: identity, next: next)
          }
      } else if approved {
        var approvedPlan = plan
        approvedPlan["approvedUpdate"] = .bool(true)
        self.reserve(edition, plan: approvedPlan, bytes: bytes, id: id, identity: identity, next: next)
      } else {
        self.reserve(edition, plan: plan, bytes: bytes, id: id, identity: identity, next: next)
      }
    }
    if recovery { recoveryRequest = request }
  }

  private func reserve(_ edition: Edition, plan: [String: JSONValue], bytes: UInt64, id: UUID,
                       identity: Scope, next: @escaping (Int) -> Void) {
    guard current(id, identity), let app, let downloads = app.readyDownloads,
          enabled || recoveryTicket == id || approvedTicket == id else { return }
    let repository = app.storageLibraries
    let work = app.storageWork
    work.async {
      let reservation = Result {
        try repository.reserveEpicUpdate(gameID: edition.game.storeID, platform: edition.variant.platform,
          root: edition.target, bytes: bytes, profileID: identity.profile)
      }
      DispatchQueue.main.async { [weak self, weak app, weak downloads] in
        guard let self, let app, let downloads, app.readyDownloads === downloads, self.current(id, identity),
          (self.enabled || self.recoveryTicket == id || self.approvedTicket == id), app.state.games.contains(where: {
            $0.id == edition.game.id && $0.variants.contains(edition.variant)
          }) else {
          if case .success(let value) = reservation {
            work.async { try? repository.release(reservationID: value.id) }
          }
          return
        }
        switch reservation {
        case .failure(let error):
          self.skippedReasons.insert(locError(error))
          next(0)
        case .success(let value):
          downloads.enqueue(game: edition.game, variant: edition.variant, installation: edition.target,
                            reservationID: value.id, installPlan: plan, previousVersion: edition.version) { result in
            if case .failure = result {
              work.async { try? repository.release(reservationID: value.id) }
              self.skippedReasons.insert(loc("Alcuni aggiornamenti sono già in coda o richiedono una verifica."))
              next(0)
            } else { next(1) }
          }
        }
      }
    }
  }

  /// Why Epic's answer was not used: only its kind, code and field names, never values.
  private static func logRefusal(_ event: [String: Any], expectedAccount: String, platform: String) {
    let line = "READY_EPIC_UPDATES refused type=\(event["type"] as? String ?? "-") code=\(event["code"] as? String ?? "-")" +
      " sameAccount=\(event["accountID"] as? String == expectedAccount ? 1 : 0)" +
      " samePlatform=\(event["platform"] as? String == platform ? 1 : 0)" +
      " updates=\(event["updates"].map { "\(type(of: $0))" } ?? "-") assets=\(event["assets"].map { "\(type(of: $0))" } ?? "-")" +
      " keys=\(event.keys.sorted().joined(separator: ","))\n"
    FileHandle.standardError.write(Data(line.utf8))
  }

  // MARK: Launch

  private static func result(_ edition: Edition, candidates: [Candidate], assets: [[String: String]]) -> LaunchCheck {
    if let newer = candidates.first(where: { $0.edition.key == edition.key }) {
      return .outdated(installed: edition.version, available: newer.build)
    }
    let live = assets.filter { $0["appName"] == edition.game.storeID }
    if live.contains(where: { $0["buildVersion"] == edition.version }) { return .current }
    if let build = live.compactMap({ $0["buildVersion"] }).first(where: { !$0.isEmpty }) {
      return .outdated(installed: edition.version, available: build)
    }
    return .unverified(loc("Epic non ha indicato la versione corrente di questo gioco."))
  }

  private func remember(_ edition: Edition, identity: Scope, result: LaunchCheck) {
    checked[edition.key] = Checked(generation: identity.networkGeneration, account: identity.account,
                                   version: edition.version, at: Date(), result: result)
    FileHandle.standardError.write(Data("READY_EPIC_VERSION game=\(edition.game.storeID) installed=\(edition.version) result=\(result)\n".utf8))
    app?.refreshGameDetails()
  }

  /// The build Epic offers for STOREID on PLATFORM when the installed one is older, for the Play
  /// button: it then reads "Aggiorna" and starts the update.
  func pendingUpdate(storeID: String, platform: GamePlatform) -> String? {
    guard let identity = scope, let known = checked[storeID + "|" + platform.rawValue],
          known.generation == identity.networkGeneration, known.account == identity.account,
          case .outdated(_, let available) = known.result else { return nil }
    return available
  }

  /// The edition of GAME in VARIANT as Ready installed it, read off the main thread.
  private func edition(_ game: Game, _ variant: GameVariant, identity: Scope,
                       done: @escaping @MainActor (Edition?) -> Void) {
    guard let app else { done(nil); return }
    app.storageWork.async {
      var found: Edition?
      if variant.installed, let root = try? variant.installationDirectory(), let installation = variant.installationRoot,
         root.path == installation, let version = ReadyEpicDownloadRuntime.installedVersion(dataRoot: identity.root,
           profile: identity.profile, app: game.storeID, platform: variant.platform, installDir: installation) {
        found = Edition(game: game, variant: variant, target: root, version: version,
          hasNativeBaseline: ReadyEpicDownloadRuntime.nativeBaselineExists(dataRoot: identity.root,
            profile: identity.profile, app: game.storeID, platform: variant.platform))
      }
      DispatchQueue.main.async { MainActor.assumeIsolated { done(found) } }
    }
  }

  /// What the last check said about GAME in VARIANT, if it still holds; nil sends the launch to Epic.
  func launchCheck(game: Game, variant: GameVariant) -> LaunchCheck? {
    guard let identity = scope, let known = checked[game.storeID + "|" + variant.platform.rawValue],
          known.valid(for: identity, version: known.version) else { return nil }
    // An old edition is asked about again: the update may have finished in the meantime.
    if case .outdated = known.result { return nil }
    return known.result
  }

  /// Asks Epic for the current build of GAME in VARIANT. DONE runs once, on the main thread.
  func verifyForLaunch(game: Game, variant: GameVariant, done: @escaping @MainActor (LaunchCheck) -> Void) {
    guard let identity = scope, let app else {
      done(.unverified(loc("Accedi a Epic Games per verificare gli aggiornamenti.")))
      return
    }
    var answered = false
    let key = game.storeID + "|" + variant.platform.rawValue
    let answer: @MainActor (LaunchCheck) -> Void = { [weak self] result in
      guard !answered else { return }
      answered = true
      // Every answer is kept, a failed one too, so the launch that resumes does not ask again.
      if case .unverified = result, let self, self.checked[key]?.at ?? .distantPast < Date().addingTimeInterval(-1) {
        self.checked[key] = Checked(generation: identity.networkGeneration, account: identity.account,
                                    version: "", at: Date(), result: result)
      }
      done(result)
    }
    DispatchQueue.main.asyncAfter(deadline: .now() + 25) {
      MainActor.assumeIsolated { answer(.unverified(loc("Epic non ha risposto in tempo sulla versione del gioco."))) }
    }
    edition(game, variant, identity: identity) { [weak self] edition in
      guard let self, self.scope == identity else { answer(.unverified(loc("L’account Epic è cambiato durante la verifica."))); return }
      guard let edition else {
        answer(.unverified(loc("Ready non conosce la versione installata di questo gioco.")))
        return
      }
      let options: [String: Any] = ["platform": edition.nativePlatform, "accountID": identity.account,
        "expectedAccount": identity.account, "installations": [edition.contentDescriptor]]
      app.storeClient.request(operation: "epic_content_versions", store: .epic, profile: identity.profile, options: options) { [weak self] event in
        MainActor.assumeIsolated {
          guard let self else { return }
          guard event["type"] as? String == "result", event["accountID"] as? String == identity.account,
            let updates = event["updates"] as? [[String: String]], let assets = event["assets"] as? [[String: String]] else {
            Self.logRefusal(event, expectedAccount: identity.account, platform: edition.nativePlatform)
            let result = LaunchCheck.unverified(loc("Epic non ha confermato la versione di questo gioco."))
            self.remember(edition, identity: identity, result: result)
            answer(result)
            return
          }
          let candidates = updates.compactMap { update -> Candidate? in
            guard update["appName"] == edition.game.storeID, let build = update["buildVersion"], !build.isEmpty,
              build != edition.version else { return nil }
            return Candidate(edition: edition, build: build)
          }
          let result = Self.result(edition, candidates: candidates, assets: assets)
          self.remember(edition, identity: identity, result: result)
          answer(result)
        }
      }
    }
  }

  /// Downloads the update the user just asked for, with or without automatic updates.
  func approveUpdate(game: Game, variant: GameVariant, available: String) {
    guard let identity = scope, let app else {
      app?.canvas.showStatus(loc("Accedi a Epic Games per aggiornare il gioco."))
      return
    }
    guard stillIdle, let downloads = app.readyDownloads, downloads.canCheckEpicUpdates else {
      app.canvas.showStatus(loc("Ready aggiornerà il gioco al termine della partita o dei download in corso."))
      return
    }
    if ticket != nil { stopRecovery(); ticket = nil }
    let id = UUID()
    ticket = id
    approvedTicket = id
    skippedReasons.removeAll()
    app.canvas.showStatus(loc("Preparazione dell’aggiornamento di %1$@…", game.title))
    DispatchQueue.main.asyncAfter(deadline: .now() + 180) { [weak self] in
      guard let self, self.ticket == id else { return }
      self.finish(id, identity, loc("Controllo Epic scaduto. Riprova quando lo store è raggiungibile."), true)
    }
    edition(game, variant, identity: identity) { [weak self] edition in
      guard let self, self.current(id, identity) else { return }
      guard let edition else {
        self.finish(id, identity, loc("Ready non conosce la versione installata di questo gioco."), true)
        return
      }
      self.checked[edition.key] = nil
      self.plan([Candidate(edition: edition, build: available)], available: 1, queued: 0, unknown: 0,
                id: id, identity: identity, manually: true)
    }
  }

  private static func summary(code: String) -> String {
    switch code {
    case "epic_baseline_unavailable": return loc("Se manca il manifest, usa Recupera installazioni precedenti.")
    case "epic_local_changes", "epic_local_conflict": return loc("Ready ha rilevato modifiche locali nella cartella del gioco.")
    case "installation_busy": return loc("Alcune installazioni sono in uso.")
    case "authentication_required", "permission_denied": return loc("Epic richiede una nuova verifica dell’account.")
    case "encrypted_buildpatch": return loc("Epic ha fornito un manifest cifrato incompatibile.")
    default: return loc("Epic non ha confermato tutti i manifest.")
    }
  }

  private func finish(_ id: UUID, _ identity: Scope, _ message: String, _ manually: Bool) {
    guard ticket == id else { return }
    stopRecovery()
    ticket = nil
    if approvedTicket == id { approvedTicket = nil }
    FileHandle.standardError.write(Data("READY_EPIC_UPDATES finished: \(message)\n".utf8))
    guard scope == identity else { return }
    lastStatus = (identity, message)
    if manually { app?.canvas.showStatus(message) }
  }
}

extension AppDelegate {
  @MainActor func configureEpicUpdates() {
    let updates = epicUpdates ?? ReadyEpicUpdates(app: self)
    epicUpdates = updates
    readyDownloads?.automaticEpicUpdateAllowed = { [weak updates] job in updates?.permits(job) == true }
    updates.start()
  }

  @MainActor func showEpicUpdateSettings(onBack: @escaping () -> Void) {
    let updates = epicUpdates ?? ReadyEpicUpdates(app: self)
    epicUpdates = updates
    var actions: [ReadyDialogAction] = []
    if updates.available {
      actions.append(.init(updates.enabled ? loc("Disattiva aggiornamenti automatici") : loc("Attiva aggiornamenti automatici"), role: .primary))
      actions.append(.init(loc("Controlla adesso"), enabled: !updates.busy))
      actions.append(.init(updates.recovering ? loc("Annulla verifica") : loc("Recupera installazioni precedenti"),
                           enabled: !updates.busy || updates.recovering))
    }
    actions.append(.init(loc("Indietro"), role: .cancel))
    presentDialog(title: loc("Aggiornamenti Epic Games"),
      message: updates.status + "\n\n" + loc("L’aggiornamento automatico vale per questo account. Se manca il manifest di una vecchia installazione, il recupero verifica i file e richiede conferma prima del download. Ready conserva la versione precedente."),
      actions: actions) { [weak self, weak updates] selection in
      guard let self, let updates else { return }
      if updates.available && selection == 0 {
        updates.setEnabled(!updates.enabled)
        self.showEpicUpdateSettings(onBack: onBack)
      } else if updates.available && selection == 1 {
        updates.check(manually: true)
        onBack()
      } else if updates.available && selection == 2 {
        if updates.recovering { updates.stopRecovery() }
        else { updates.check(manually: true, recover: true) }
        onBack()
      } else { onBack() }
    }
  }
}

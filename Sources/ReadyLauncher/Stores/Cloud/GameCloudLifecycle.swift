// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore

extension AppDelegate {
  @MainActor var gameCloudFinishing: Bool { gameCloudJob?.phase == .afterExit }

  @MainActor func linuxCloudPrefix(game: Game, variant: GameVariant) throws -> LinuxWinePrefix? {
    guard ReadyLinuxWineProfile.isPackaged, ReadyLinuxWineProfile.applies(to: game, variant: variant) else { return nil }
    guard let backend = ReadyWineBackendChoice.load(state.activeProfile, game, variant) else {
      throw LauncherError.unavailable(loc("Scegli e salva la versione di Wine in Opzioni › Grafica prima di collegare i salvataggi."))
    }
    guard backend == .linuxV1 else { return nil }
    let vulkan = ReadyWineRoute.linuxTitleUsesVulkan(profile: state.activeProfile, game: game, root: paths.root)
    return try ReadyLinuxWineProfile.configuredPrefix(vulkan: vulkan)
  }

  @MainActor private func cloudNetwork(_ store: Store) -> (any ReadyStoreSession)? {
    switch store {
    case .steam: return steamNetwork
    case .epic: return epicNetwork
    default: return nil
    }
  }

  @MainActor func synchronizeGameCloudBeforeLaunch(game: Game, variant: GameVariant, profile: UUID,
    launchID: UUID, linuxPrefix: LinuxWinePrefix? = nil, proceed: @escaping () -> Void) {
    guard gameCloudJob == nil else { return }
    guard let network = cloudNetwork(game.store), network.profile == profile, !network.state.steamID.isEmpty else {
      proceed()
      return
    }
    let store: GameCloudSyncStore
    if game.store == .epic {
      store = epicCloudStore(game: game, variant: variant, profile: profile, account: network.state.steamID,
        linuxPrefix: linuxPrefix)
    } else {
      guard let appID = UInt32(game.storeID), appID > 0 else { proceed(); return }
      store = GameCloudSyncStore(root: paths.root, profile: profile, account: network.state.steamID,
        appID: appID, variantID: variant.id, linuxPrefix: linuxPrefix)
    }
    let identity = ReadyGameSessionIdentity(generation: launchID, gameID: game.id, profile: profile)
    let run: GameCloudRun
    do {
      guard try !store.load().isEmpty else { proceed(); return }
      run = try GameCloudRun(identity: identity, title: LibraryEntryPresentation.title(game), store: store, network: network)
      guard !run.bindings.isEmpty else { proceed(); return }
    } catch {
      pendingLaunch = nil
      cancelSteamGamePreparation()
      showError(error)
      return
    }
    let job = makeGameCloudJob(run: run, phase: .beforeLaunch)
    gameCloudJob = job
    launchSplash?.setCloudSyncStatus(run.store.provider)
    Task { [weak self] in
      guard let self else { return }
      var useAfterExit = true
      do {
        let result = try await job.synchronize()
        if result.unavailable > 0 {
          let choice = await job.ask(run.serviceTitle, result.summary,
            actions: [.init(loc("Avvia con i file locali")), .init(loc("Annulla avvio"), role: .cancel)])
          guard choice == 0 else { throw GameCloudSyncFailure.cancelled }
        }
      } catch {
        guard self.gameCloudJob === job, self.pendingLaunch == launchID, self.state.activeProfile == profile else { return }
        if case GameCloudSyncFailure.cancelled = error {
          self.gameCloudJob = nil
          self.resumeLaunchSplash()
          self.launchSplash?.onCancel?()
          return
        }
        let choice = await job.ask(run.serviceTitle, locError(error),
          actions: [.init(loc("Avvia senza sincronizzazione")), .init(loc("Annulla avvio"), role: .cancel)])
        guard self.gameCloudJob === job, self.pendingLaunch == launchID else { return }
        if choice != 0 {
          self.gameCloudJob = nil
          self.resumeLaunchSplash()
          self.launchSplash?.onCancel?()
          return
        }
        useAfterExit = false
      }
      guard self.gameCloudJob === job, self.pendingLaunch == launchID, self.state.activeProfile == profile else { return }
      guard run.sameAccount, self.cloudNetwork(game.store) === run.network else {
        self.gameCloudJob = nil
        self.resumeLaunchSplash()
        self.launchSplash?.onCancel?()
        return
      }
      self.gameCloudJob = nil
      self.gameCloudRun = useAfterExit ? run : nil
      self.launchSplash?.setCloudSyncStatus(nil)
      self.resumeLaunchSplash()
      proceed()
    }
  }

  @MainActor func cancelGameCloudLaunch() {
    if let job = gameCloudJob, job.phase == .beforeLaunch {
      gameCloudJob = nil
      job.cancel()
    }
    if session?.running != true, gameCloudJob?.phase != .afterExit { gameCloudRun = nil }
  }

  @MainActor func cancelGameCloudForAccountChange() {
    if let job = gameCloudJob {
      // The workflow owns its completion and any wait to quit the launcher.
      job.cancel()
    }
  }

  @MainActor func synchronizeGameCloudAfterExit(_ identity: ReadyGameSessionIdentity?) {
    guard let run = gameCloudRun, run.identity == identity else { finishGameCloudQuit(); return }
    gameCloudRun = nil
    guard state.activeProfile == run.identity.profile, cloudNetwork(run.network.store) === run.network,
      run.refreshSessionForExit() else {
      if state.activeProfile == run.identity.profile {
        reportGameCloud(loc("%1$@ · sessione non disponibile. Ready conserva i salvataggi locali.", run.serviceTitle), retain: true)
      }
      finishGameCloudQuit()
      return
    }
    let job = makeGameCloudJob(run: run, phase: .afterExit)
    gameCloudJob = job
    reportGameCloud(loc("%1$@ · sincronizzazione dei salvataggi…", run.serviceTitle), retain: false)
    Task { [weak self] in
      guard let self else { return }
      let message: String
      let retain: Bool
      do {
        let result = try await job.synchronize()
        message = result.summary
        retain = result.unavailable > 0 || result.deferred > 0
      } catch {
        message = run.serviceTitle + " · " + locError(error)
        retain = true
      }
      guard self.gameCloudJob === job else { return }
      self.gameCloudJob = nil
      if self.state.activeProfile == run.identity.profile { self.reportGameCloud(message, retain: retain) }
      self.finishGameCloudQuit()
    }
  }

  @MainActor func finishGameCloudQuit() {
    let completion = gameCloudQuit
    gameCloudQuit = nil
    completion?()
  }

  @MainActor func deferQuitForGameCloud(_ sender: NSApplication) -> Bool {
    guard gameCloudRun != nil || gameCloudFinishing else { return false }
    gameCloudQuit = { sender.reply(toApplicationShouldTerminate: true) }
    return true
  }

  @MainActor private func reportGameCloud(_ message: String, retain: Bool) {
    if retain, !backgroundNotices.contains(message) {
      backgroundNotices.append(message)
      if backgroundNotices.count > 8 { backgroundNotices.removeFirst() }
    }
    guard !gameCloseActive, session?.running != true else { return }
    canvas?.showStatus(message)
    canvas?.refresh()
  }

  @MainActor private func makeGameCloudJob(run: GameCloudRun, phase: GameCloudSyncJob.Phase) -> GameCloudSyncJob {
    GameCloudSyncJob(run: run, phase: phase, current: { [weak self, weak run] in
      guard let self, let run, self.state.activeProfile == run.identity.profile,
        self.cloudNetwork(run.network.store) === run.network, self.session?.running != true,
        !self.maintenanceInProgress else { return false }
      return phase == .afterExit || self.pendingLaunch == run.identity.generation
    }, present: { [weak self] title, message, actions, completion in
      guard let self else { completion(-1); return UUID() }
      if phase == .beforeLaunch { self.suspendLaunchSplashForAccount() }
      return self.dialogs.present(title: title, message: message, content: nil, actions: actions) { [weak self] choice in
        if phase == .beforeLaunch { self?.resumeLaunchSplash() }
        completion(choice)
      }
    }, dismiss: { [weak self] id in self?.dialogs.dismiss(id) },
      deferConflicts: { [weak self] in self?.gameCloudQuit != nil })
  }
}

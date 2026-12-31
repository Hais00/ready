// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore

extension AppDelegate {
  @MainActor func configureSteamNetwork() {
    cancelGameCloudForAccountChange()
    readySocial?.stop();readySocial=nil;readySocialView=nil;readyRequestsView=nil;readyAddFriendView=nil;socialOnlineAccessory=nil;pendingGameInvite=nil
    readySocialAssets?.stop();readySocialAssets=nil
    gameAchievementsSidebar?.stop();gameAchievementsSidebar=nil
    canvas?.socialUnreadCount=0
    readyAchievementsView?.stop();readyAchievementsView=nil
    residentServices.reset{[weak self]in self?.residentServices.observeAccount()}
    cancelAutomaticInstallationRequests()
    cancelSteamGamePreparation()
    readyDownloads?.stop()
    steamLibrary?.stop(); steamLibrary = nil
    steamNetwork?.stop()
    steamNetwork = nil; steamAccountView = nil; steamGuardChallenge = nil
    // Cached public platform data can fill download choices before account
    // restoration. No installed/path/ownership field is inferred from it.
    if SteamLibraryMerge.projectCachedAvailability(in:&state){try? persist()}
    let profile = state.activeProfile
    let nativeSession = ReadySteamClientSession(profile:profile, stateRoot:paths.root,
      credentialAccess:.persistent(stateRoot:paths.root))
    let network: any ReadySteamSessionHandling = nativeSession
    let provider = ReadySteamNativeDownloadProvider(root:paths.root, profile:profile, session:network as? any SteamTransferSession)
    let downloads = ReadyDownloads(profile:profile, client:storeClient, stores:[.steam,.epic], steamProvider:provider)
    readyDownloads=downloads
    configureStorageDownloads(downloads)
    downloads.onChange = {[weak self,weak downloads] jobs in
      guard let self,let downloads,self.readyDownloads===downloads,self.state.activeProfile==profile else{return}
      self.handleStorageDownloadProgress(jobs,profile:profile)
      self.readyDownloadsView?.update(jobs,histories:downloads.speedHistory,gamePaused:downloads.pausedForGame)
      if self.canNavigateInterfaceWhilePlaying { self.refreshGameDetails() }
    }
    downloads.onError = {[weak self] message in self?.showError(LauncherError.failed(message))}
    downloads.onInstalled = {[weak self] job in self?.acceptStoreInstallation(job,profile:profile) ?? false}
    downloads.setGameplayActive(session.running,pauseDownloads:state.downloadsPauseForGameEnabled)
    configureEpicNetwork()
    configureXboxNetwork()
    defer { downloads.restore() }
    steamNetwork = network
    configureSteamUpdates()
    configureReadySocial(network)
    let library = SteamLibraryCoordinator(profile: profile, network: network)
    library.setMaintenanceSuspended(canvas.artworkCache.maintenanceSuspended || session.running)
    steamLibrary = library
    downloads.canResolveLaunchMetadata = {[weak self,weak network]in
      guard let self,let network,readySteamSessionIdentityEqual(self.steamNetwork,network),self.state.activeProfile==profile else{return false}
      return self.steamAccountReady(network)
    }
    downloads.fetchLaunchMetadata = {[weak self,weak network] job,complete in
      guard let self,let network,readySteamSessionIdentityEqual(self.steamNetwork,network),self.state.activeProfile==profile,
        let app=UInt32(job.gameID),app>0 else{complete(nil);return}
      network.request("install_size_overview",options:["gameID":job.gameID,"platform":job.platform]){event in
        guard event["type"]as?String=="result",(event["appID"]as?NSNumber)?.uint32Value==app,
          let plan=event["plan"]as?[String:Any],plan["launchMetadataSource"]as?String=="steam_pics",
          let launch=plan["launch"]as?[[String:Any]],!launch.isEmpty else{complete(nil);return}
        complete(launch)
      }
    }
    library.onAccountChanged = { [weak self, weak library] account in
      guard let self, let library, self.steamLibrary === library, self.state.activeProfile == profile else { return }
      SteamLibraryMerge.clearOtherAccountMembership(in: &self.state, profile: profile, account: account)
      try? self.persist()
      if self.canNavigateInterfaceWhilePlaying { self.refreshGameDetails() }
    }
    library.onGames = { [weak self, weak library] games, account in
      guard let self, let library, self.steamLibrary === library, self.state.activeProfile == profile,
        network.state.online, network.state.steamID == account else { return }
      SteamLibraryMerge.apply(games, to: &self.state, profile: profile, account: account, retainMissing: !library.lastMembershipComplete)
      self.readyDownloads?.repairPendingLaunches()
      self.canvas.showStatus("")
      do { try self.persist() } catch { self.showError(error) }
      self.repairSteamLibraryCache()
      if self.canNavigateInterfaceWhilePlaying { self.refreshGameDetails() }
    }
    library.onScopeChanged = {[weak self,weak library] in
      guard let self,let library,self.steamLibrary===library,self.state.activeProfile==profile else{return}
      self.repairSteamLibraryCache()
    }
    library.onError = { [weak self, weak library] message in
      guard let self, let library, self.steamLibrary === library, self.state.activeProfile == profile else { return }
      self.canvas.showErrorNotice(message)
      if self.canNavigateInterfaceWhilePlaying { self.canvas.refresh() }
    }
    let presenceObservation=ReadyPresenceObservation(request:{[weak network]reply in
      guard let network else{reply(["type":"error","code":"service_unavailable"]);return ""}
      return network.request("social_presence",event:reply)
    },cancel:{[weak network]id in network?.cancel(id)},record:{[weak self,weak network]facts in
      guard let self,let network,readySteamSessionIdentityEqual(self.steamNetwork,network),self.state.activeProfile==profile,
        let data=try?JSONSerialization.data(withJSONObject:facts,options:[.sortedKeys])else{return}
      try?AtomicFile.writePrivate(data,to:self.paths.logs.appendingPathComponent("ready-presence-publication.json"))
    })
    var downloadAccount: String?
    network.onChange = { [weak self, weak network] status in
      guard let self, let network, readySteamSessionIdentityEqual(self.steamNetwork, network), self.state.activeProfile == profile else { return }
      if let cloud = self.gameCloudJob, readySteamSessionIdentityEqual(cloud.run.network, network), !cloud.run.sameAccount {
        self.cancelGameCloudForAccountChange()
      }
      presenceObservation.observe(account:status.steamID,generation:network.generation,online:status.online,
        persona:status.presence,blocked:status.playingBlockedByOtherClient,app:status.otherClientPlayingAppID)
      self.readySocial?.updateConnection()
      self.readyAchievementsView?.updateConnection()
      self.gameAchievementsSidebar?.updateConnection()
      let playingSignature=status.connection+":"+status.presence+":"+String(describing:status.playingBlockedByOtherClient)+":"+String(describing:status.otherClientPlayingAppID)
      if playingSignature != self.steamPlayingDiagnosticSignature {
        self.steamPlayingDiagnosticSignature=playingSignature
        let facts:[String:Any]=["schema":1,"uptimeMilliseconds":DispatchTime.now().uptimeNanoseconds/1_000_000,
          "connection":status.connection,"presence":status.presence,"known":status.playingBlockedByOtherClient != nil,
          "playingBlockedByOtherClient":status.playingBlockedByOtherClient as Any? ?? NSNull(),
          "otherClientAppID":status.otherClientPlayingAppID as Any? ?? NSNull(),"source":"SteamKit PlayingSessionStateCallback"]
        if let data=try?JSONSerialization.data(withJSONObject:facts,options:[.sortedKeys]){
          try?FileManager.default.createDirectory(at:self.paths.logs,withIntermediateDirectories:true,attributes:[.posixPermissions:0o700])
          try?AtomicFile.writePrivate(data,to:self.paths.logs.appendingPathComponent("steam-playing-session-state.json"))
        }
      }
      let signature = status.connection + ":" + status.reason + ":" + (status.steamResult ?? "") + ":" + (status.connectionResultContext ?? "")
      if signature != self.steamConnectionDiagnosticSignature {
        self.steamConnectionDiagnosticSignature = signature
        let reasons:Set<String> = ["explicit_connect","explicit_authentication","manual_offline","manual_logout","shutdown","reconnect_budget_exhausted","server_logoff","server_rejected","network_disconnected","network_lost","login_rejected","invalid_password","revoked","expired","credentials_rejected","not_connected","service_pipe","service_unresponsive","service_disconnected","service_unavailable","invalid_service_response","session_replaced","logged_in_elsewhere","remote_logout","session_expired","server_session_revoked","server_session_rejected","account_disabled","account_locked","logon","logon_failed","login_incomplete","logon_success","reconnected","reconnect_exhausted","startup_retry"]
        let diagnostic:[String:Any] = ["schema":1,"uptimeMilliseconds":DispatchTime.now().uptimeNanoseconds/1_000_000,"connection":status.connection,
          "reason":reasons.contains(status.reason) ? status.reason : "unspecified",
          "steamResult":status.steamResult as Any? ?? NSNull(),
          "connectionResultContext":status.connectionResultContext as Any? ?? NSNull()]
        if let data=try?JSONSerialization.data(withJSONObject:diagnostic,options:[.sortedKeys]) {
          try?FileManager.default.createDirectory(at:self.paths.logs,withIntermediateDirectories:true,attributes:[.posixPermissions:0o700])
          try?AtomicFile.writePrivate(data,to:self.paths.logs.appendingPathComponent("steam-last-connection-state.json"))
          let transportFailure=["offline","reconnecting"].contains(status.connection)&&["transport_cleanup","transport_connect"].contains(status.connectionResultContext ?? "")
          if transportFailure || (status.steamResult != nil && status.steamResult != "OK" && status.steamResult != "Unknown" && status.connectionResultContext != nil) {
            // A later idle/successful startup must not erase the last actual
            // server failure needed to diagnose a user-reported interruption.
            try?AtomicFile.writePrivate(data,to:self.paths.logs.appendingPathComponent("steam-last-connection-failure.json"))
          }
        }
      }
      self.steamUpdates?.accountChanged()
      if !status.online { downloadAccount = nil }
      self.steamAccountView?.update(status)
      self.accountSettingsView?.updateCards()
      if self.activeAccountPopup?.store == .steam {
        self.activeAccountPopup?.update(state: status)
      }
      self.canvas?.steamStatus = status.online ? (status.displayName.isEmpty ? loc("Steam online") : status.displayName) : "Steam · " + status.connection
      if self.canNavigateInterfaceWhilePlaying { self.canvas?.refresh() }
      self.steamLibrary?.observe(status)
      if self.steamAccountReady(network){
        if downloadAccount != status.steamID {
          downloadAccount = status.steamID
          self.readyDownloads?.resumeAfterAuthorization(store: .steam)
        }
        self.resumeInstallationAfterSignIn(store: .steam, profile: profile)
        self.readyDownloads?.repairPendingLaunches()
        self.residentServices.observeAccount()
      }
      // Account setup is optional. Only an explicit sign-in, a logout
      // from its popup or a game requiring Steam should solicit a QR.
      if let continuation = self.steamLaunchContinuation, self.steamAccountReady(network) {
        self.steamLaunchContinuation = nil; self.steamLaunchCancellation = nil
        if let dialog = self.steamAccountDialog { self.dismissDialog(dialog) }
        self.steamAccountDialog = nil; self.steamAccountView = nil
        self.resumeLaunchSplash()
        continuation()
      }
      if ["logged_out", "authorization_required"].contains(status.connection)
        || ["logged_in_elsewhere", "session_replaced", "remote_logout","manual_offline"].contains(status.reason) {
        self.cancelAutomaticInstallationRequests()
        self.residentServices.reset()
        self.steamGameAuthorization?.cancel()
        self.steamNativeGame?.stopForAccountChange()
        let message=status.reason=="server_session_revoked"
          ? loc("Steam ha revocato la sessione durante la preparazione del gioco Windows. L’avvio è stato interrotto; non è stato richiesto un nuovo accesso.")
          : loc("La sessione dell’account Steam è cambiata durante la preparazione del gioco Windows.")
        self.session?.stopSteamWineForAccountChange(profile:profile,message:message)
      }
    }
    network.onAuthentication = { [weak self, weak network] event in
      guard let self, let network, readySteamSessionIdentityEqual(self.steamNetwork, network), self.state.activeProfile == profile else { return }
      if event["type"]as?String=="guard" { self.steamGuardChallenge = event["challengeID"]as?String }
      self.steamAccountView?.authenticationEvent(event)
      if self.activeAccountPopup?.store == .steam {
        self.activeAccountPopup?.handleAuthEvent(event)
      }
    }
    // Startup is nonblocking even when Keychain authorization is locked.
    network.start()
    repairSteamLibraryCache()
    canvas.artworkCache.prepare(games:canvas.allProfileGames,visibleGameIDs:canvas.visibleGames.prefix(24).map(\.id))
  }
  @MainActor private func acceptStoreInstallation(_ job:ReadyDownloadJob,profile:UUID)->Bool {
    if job.store == .steam, job.raw["nativeSteam"] as? Bool == true {
      guard let account = (steamNetwork as? any SteamTransferSession)?.transferAccount,
        account.profile == profile, account.digest == job.raw["accountDigest"] as? String,
        let path = job.raw["installDir"] as? String, let pin = job.raw["planFingerprint"] as? String,
        SteamQueue.installedFingerprint(root: paths.root, account: account, gameID: job.gameID,
                                       platform: job.platform, target: path) == pin else { return false }
    }
    guard state.activeProfile==profile, job.raw["downloadComplete"] as? Bool == true,
      let value=job.raw["installedVariant"]as?[String:Any],
      let data=try?JSONSerialization.data(withJSONObject:value),var variant=try?JSONDecoder().decode(GameVariant.self,from:data),
      variant.installed, variant.platform.rawValue == job.platform,
      let targetRoot = job.raw["installDir"] as? String, targetRoot.hasPrefix("/"),
      let index=state.games.firstIndex(where:{$0.store == job.store && $0.storeID==job.gameID})else{return false}
    variant.installationRoot=targetRoot
    guard (try? storageLibraries.validateLaunch(variant)) != nil else { return false }
    guard let root = try? variant.installationDirectory(), let executable = variant.executable,
      FileManager.default.fileExists(atPath: executable) else { return false }
    if let workingDirectory = variant.workingDirectory {
      let working = URL(fileURLWithPath: workingDirectory).standardizedFileURL.resolvingSymlinksInPath()
      var isDirectory: ObjCBool = false
      guard workingDirectory.hasPrefix("/"), (working.path == root.path || working.path.hasPrefix(root.path + "/")),
        FileManager.default.fileExists(atPath: working.path, isDirectory: &isDirectory), isDirectory.boolValue
      else { return false }
    }
    let previous = state.games[index]
    let requested = job.raw["variantID"] as? String
    let slot = previous.variants.first(where: { $0.id == requested && $0.platform == variant.platform }) ??
      previous.variants.first(where: { $0.platform == variant.platform })
    if let slot { variant.id = slot.id }
    let preferences = state.gamePreferences
    if !state.configured(previous).variants.contains(where: { $0.id == variant.id && $0.installed }) {
      state.clearVariantOverride(profile: profile, gameID: previous.id, variantID: variant.id)
    }
    if let position=state.games[index].variants.firstIndex(where:{$0.id==variant.id}){state.games[index].variants[position]=variant}else{state.games[index].variants.append(variant)}
    PEImports.annotate(&state.games[index],variant:variant)
    do { try persist() } catch {
      state.games[index] = previous
      state.gamePreferences = preferences
      showError(error); return false
    }
    storageWork.async { [storageLibraries, variant] in
      try? storageLibraries.rememberLaunch(store: job.store, gameID: job.gameID, variant: variant)
    }
    gameStorageSizes.invalidate(game:state.games[index])
    updateLibraryWatcherPaths()
    residentServices.observeAccount()
    return true
  }
  @MainActor func configureEpicNetwork() {
    if let cloud = gameCloudJob, cloud.run.network === epicNetwork { cancelGameCloudForAccountChange() }
    epicSocial?.stop(); epicSocial = nil
    epicNetwork?.stop(); epicNetwork = nil
    let profile = state.activeProfile
    let network = EpicClientSession(profile: profile, client: storeClient, credentialAccess: .persistent(stateRoot: paths.root))
    epicNetwork = network
    network.onAuthentication = { [weak self, weak network] event in
      guard let self, let network, self.epicNetwork === network, self.state.activeProfile == profile else { return }
      if self.activeAccountPopup?.store == .epic {
        self.activeAccountPopup?.handleAuthEvent(event)
      }
      if event["type"] as? String == "result" {
        self.readyDownloads?.resumeAfterAuthorization(store: .epic)
        if !self.epicLibrarySynced {
          self.epicLibrarySynced = true
          self.syncStore(.epic, profile: profile)
        }
      }
    }
    var downloadAccount: String?
    network.onChange = { [weak self, weak network] status in
      guard let self, let network, self.epicNetwork === network, self.state.activeProfile == profile else { return }
      if let cloud = self.gameCloudJob, cloud.run.network === network, !cloud.run.sameAccount || !status.online {
        self.cancelGameCloudForAccountChange()
      }
      self.epicUpdates?.accountChanged()
      self.accountSettingsView?.updateCards()
      if self.activeAccountPopup?.store == .epic {
        self.activeAccountPopup?.update(state: status)
      }
      self.epicSocial?.updateConnection()
      self.readyAchievementsView?.updateConnection()
      self.gameAchievementsSidebar?.updateConnection()
      self.steamUpdates?.accountChanged()
      if !status.online { downloadAccount = nil }
      if status.online, !status.steamID.isEmpty {
        if downloadAccount != status.steamID {
          downloadAccount = status.steamID
          self.readyDownloads?.resumeAfterAuthorization(store: .epic)
        }
        self.resumeInstallationAfterSignIn(store: .epic, profile: profile)
      }
      if status.online && !self.epicLibrarySynced {
        self.epicLibrarySynced = true
        self.syncStore(.epic, profile: profile)
      }
    }
    configureReadySocialEpic(network)
    network.start()
    configureEpicUpdates()
    repairEpicLibraryCache()
  }
  @MainActor func configureXboxNetwork() {
    xboxNetwork?.stop()
    let profile = state.activeProfile
    // The engine orders the renewals and sign-outs of all profiles, so they share one.
    let root = CredentialVault.credentialRoot(stateRoot: paths.root), service = XboxAccountAccess.keychainService(root: root)
    let access = xboxAccess?.service == service ? xboxAccess!.access : .native(root: root)
    xboxAccess = (service, access)
    let network = XboxClientSession(profile: profile, access: access)
    xboxNetwork = network
    network.onAuthentication = { [weak self, weak network] event in
      guard let self, let network, self.xboxNetwork === network, self.state.activeProfile == profile,
        self.activeAccountPopup?.store == .xbox else { return }
      self.activeAccountPopup?.handleAuthEvent(event)
    }
    network.onChange = { [weak self, weak network] status in
      guard let self, let network, self.xboxNetwork === network, self.state.activeProfile == profile else { return }
      self.accountSettingsView?.updateCards()
      if self.activeAccountPopup?.store == .xbox { self.activeAccountPopup?.update(state: status) }
    }
    network.start()
  }
  /// The stores whose account Ready can connect.
  static let accountStores: [Store] = [.steam, .epic, .xbox]
  @MainActor func accountSession(_ store: Store) -> (any ReadyStoreSession)? {
    switch store {
    case .steam: return steamNetwork
    case .epic: return epicNetwork
    case .xbox: return xboxNetwork
    default: return nil
    }
  }
  @MainActor func onboardingAccountName(_ store: Store) -> String? {
    let network = accountSession(store)
    guard let network, network.profile == state.activeProfile, network.state.online else { return nil }
    // Steam may deliver its public persona after the connection event.
    // An empty string still means connected. Never display the login identifier.
    if store == .steam { return network.state.displayName }
    let label = network.state.displayName.isEmpty ? network.state.accountName : network.state.displayName
    return label.isEmpty ? store.title : label
  }

  @MainActor func showOnboardingAccount(_ store: Store, didClose: @escaping () -> Void) {
    guard Self.accountStores.contains(store) else { didClose(); return }
    showStoreAccountPopup(store: store, onConnectedOrClosed: didClose)
  }

  @MainActor func showStoreAccountPopup(store: Store, onConnectedOrClosed: (() -> Void)? = nil) {
    guard let window = self.window else { onConnectedOrClosed?(); return }
    activeAccountPopup?.dismiss()

    if store == .steam && steamNetwork == nil && !session.running { configureSteamNetwork() }
    if store == .epic && epicNetwork == nil { configureEpicNetwork() }
    if store == .xbox && xboxNetwork == nil { configureXboxNetwork() }

    accountSettingsView?.setSelectedCard(store)

    let popup = StoreAccountPopup(store: store, appDelegate: self)
    activeAccountPopup = popup
    popup.onDisplayProjectionChanged = { [weak self] in self?.displayLibraryProbe?.scheduleLibraryRefresh() }
    popup.dismissWhenConnected = onConnectedOrClosed != nil
    popup.onDismiss = { [weak self, weak popup] in
      guard let self, let popup, self.activeAccountPopup === popup else { return }
      self.activeAccountPopup = nil
      self.accountSettingsView?.setSelectedCard(nil)
      self.displayLibraryProbe?.scheduleLibraryRefresh()
      onConnectedOrClosed?()
    }
    if Self.accountStores.contains(store) {
      let host: ReadySetupView
      if let onboarding { host = onboarding.view }
      else {
        host = ReadySetupView(canvas:canvas,initial:.init(step:.signIn))
        host.layer?.zPosition = 2000
        canvas.addSubview(host,positioned:.above,relativeTo:nil)
        host.notify = { [weak self] in self?.displayLibraryProbe?.setupFrame($0) }
        host.geometryChanged = { [weak self] in self?.displayLibraryProbe?.scheduleLibraryRefresh() }
        host.begin()
        if let probe = displayLibraryProbe, probe.rendersLibraryOnMonitor {
          host.route(scale:probe.interfaceScale,viewport:probe.projectionViewport)
        }
      }
      popup.presentInline(in:host,ownsHost:onboarding == nil)
      displayLibraryProbe?.scheduleLibraryRefresh()
    } else {
      popup.present(in:window)
    }

    if Self.accountStores.contains(store) {
      // A session that lost its connection does not need a new sign-in.
      if store == .xbox, let xboxNetwork, xboxNetwork.canReconnect { xboxNetwork.reconnect() }
      popup.beginAuthenticationIfNeeded(state: accountSession(store)?.state ?? SteamClientState())
    } else {
      popup.updateUpcoming(store: store)
    }
  }

  @MainActor func showAccountSettings(selectedStore: Store? = nil) {
    if pendingLaunch != nil { suspendLaunchSplashForAccount() }
    guard canNavigateInterfaceWhilePlaying, !maintenanceInProgress else { return }
    cancelAuthentication()
    beginSettingsSection(.accounts)
    if steamNetwork == nil && !session.running { configureSteamNetwork() }
    if epicNetwork == nil { configureEpicNetwork() }
    if xboxNetwork == nil { configureXboxNetwork() }

    let view = AccountSettingsView(appDelegate: self, initialStore: selectedStore)
    accountSettingsView = view
    view.onDisplayProjectionChanged = { [weak self] in self?.displayLibraryProbe?.scheduleLibraryRefresh() }

    let hint = loc("Seleziona uno store per gestire l’account. Ready conserva le credenziali solo su questo Mac: Steam ed Epic Games in file privati protetti, Xbox nel Portachiavi.")
    presentDialog(
      title: loc("Account"),
      message: hint,
      content: view,
      actions: []
    ) { [weak self] _ in
      self?.activeAccountPopup?.dismiss()
      self?.activeAccountPopup = nil
      self?.accountSettingsView = nil
      self?.steamAccountView = nil
      self?.installationAfterSignIn = nil
      self?.steamLaunchContinuation = nil
      let cancelled = self?.steamLaunchCancellation
      self?.steamLaunchCancellation = nil
      cancelled?()
    }
    steamNetwork?.start()
    epicNetwork?.start()
    xboxNetwork?.start()

    if let selectedStore {
      showStoreAccountPopup(store: selectedStore)
    }
  }
  @MainActor func showSteamAccount() {
    showAccountSettings(selectedStore: .steam)
  }
  @MainActor func requestSteamLibrary(profile:UUID, event:@escaping ([String:Any])->Void) {
    guard profile == state.activeProfile else { return }
    guard !canvas.artworkCache.maintenanceSuspended else{event(["type":"error","code":"maintenance_suspended"]);return}
    if steamNetwork == nil { guard !session.running else{return};configureSteamNetwork() }
    guard let network = steamNetwork else { event(["type":"error","message":loc("Servizio Steam non installato.")]); return }
    network.request("library",event:event)
  }
  @MainActor func syncSteamLibrary() {
    if steamNetwork == nil { guard !session.running else{return};configureSteamNetwork() }
    steamLibrary?.sync()
  }
  @MainActor func requestSteamGameDetails(gameID: String, refresh: Bool = false, completion: @escaping ([String:Any]) -> Void) {
    if steamNetwork == nil { guard !session.running else{return};configureSteamNetwork() }
    let profile = state.activeProfile
    guard let library = steamLibrary, let network = steamNetwork else {
      completion(["type":"error", "code":"service_unavailable"]); return
    }
    library.metadata(gameID: gameID, refresh: refresh, priority: refresh) { [weak self, weak library, weak network] event in
      guard let self, let library, let network, self.steamLibrary === library, readySteamSessionIdentityEqual(self.steamNetwork, network),
        self.state.activeProfile == profile else { return }
      if event["type"] as? String == "result", let value = event["metadata"] as? [String:Any],
        let data = try? JSONSerialization.data(withJSONObject: value),
        let metadata = try? JSONDecoder().decode([String:JSONValue].self, from: data) {
        SteamLibraryMerge.enrich(metadata, gameID: gameID, in: &self.state)
        self.scheduleSteamCatalogUpdate(gameID:gameID)
      }
      completion(event)
    }
  }

  @MainActor private func repairSteamLibraryCache() {
    guard let library=steamLibrary,let network=steamNetwork else{return}
    let profile=state.activeProfile
    library.repairCached(games:state.games,prepare:{[weak self]ids in
      guard let self,self.steamLibrary===library,self.state.activeProfile==profile else{return}
      var changed=false
      for id in ids {if SteamLibraryMerge.addArtworkFallback(gameID:id,in:&self.state){changed=true}}
      if changed{self.scheduleSteamCatalogUpdate()}
    },event:{[weak self,weak library,weak network]id,event in
      guard let self,let library,let network,self.steamLibrary===library,readySteamSessionIdentityEqual(self.steamNetwork,network),self.state.activeProfile==profile else{return}
      if event["type"]as?String=="result",let value=event["metadata"]as?[String:Any],
        let bytes=try?JSONSerialization.data(withJSONObject:value),let metadata=try?JSONDecoder().decode([String:JSONValue].self,from:bytes) {
        SteamLibraryMerge.enrich(metadata,gameID:id,in:&self.state)
        self.scheduleSteamCatalogUpdate(gameID:id)
      } else if event["code"]as?String=="metadata_not_found",
        SteamLibraryMerge.markPublicMetadataUnavailable(gameID:id,in:&self.state) {
        self.scheduleSteamCatalogUpdate(gameID:id)
      }

    })
  }

  /// Metadata arrives in batches. Keep serialization and fsync off the input
  /// thread and coalesce model publication rather than rebuild on every reply.
  @MainActor func scheduleSteamCatalogUpdate(gameID:String?=nil) {
    // Replies from the two already-active metadata requests may enrich the
    // model. Publication/artwork warming waits until the game has finished.
    guard !canvas.artworkCache.maintenanceSuspended else{return}
    if let gameID,let game=state.games.first(where:{$0.store == .steam && $0.storeID==gameID}) {
      canvas.artworkCache.prepare(games:[game])
      if gameDetailID==game.id{refreshGameDetails()}
    }
    guard steamCatalogUpdate==nil else{return}
    let work=DispatchWorkItem{[weak self]in
      guard let self else{return};self.steamCatalogUpdate=nil
      guard !self.canvas.artworkCache.maintenanceSuspended else{return}
      let snapshot=self.state
      self.repository.saveAsync(snapshot){[weak self]result in
        if case .failure = result{self?.canvas.showErrorNotice(loc("Impossibile salvare la cache della libreria."))}
      }
      self.canvas.state=snapshot
      self.displayLibraryProbe?.scheduleLibraryRefresh()
      if !self.session.running{self.canvas.refresh()}
    }
    steamCatalogUpdate=work;DispatchQueue.main.asyncAfter(deadline:.now()+0.6,execute:work)
  }

  @MainActor func setSteamMaintenanceSuspended(_ value:Bool){
    canvas.artworkCache.setMaintenanceSuspended(value)
    steamLibrary?.setMaintenanceSuspended(value)
    if value {
      steamCatalogUpdate?.cancel();steamCatalogUpdate=nil
    }else{
      repairSteamLibraryCache()
      repairEpicLibraryCache()
      canvas.artworkCache.prepare(games:canvas.allProfileGames,visibleGameIDs:canvas.visibleGames.prefix(24).map(\.id))
      scheduleSteamCatalogUpdate()
    }
  }

  // MARK: - Epic Games Metadata & Enrichment

  @MainActor func requestEpicGameDetails(game: Game, refresh: Bool = false, completion: @escaping ([String: Any]) -> Void) {
    let profile = state.activeProfile
    EpicMarketplaceEngine.shared.fetchMetadata(for: game) { [weak self] metadata in
      guard let metadata else {
        DispatchQueue.main.async {
          completion(["type": "error", "code": "metadata_not_found"])
        }
        return
      }
      DispatchQueue.main.async {
        guard let self, self.state.activeProfile == profile else { return }
        EpicLibraryMerge.enrich(metadata, gameID: game.storeID, in: &self.state)
        EpicLibraryMerge.enrich(metadata, gameID: game.id, in: &self.state)
        self.scheduleEpicCatalogUpdate(gameID: game.id)
        completion(["type": "result", "metadata": metadata])
      }
    }
  }

  @MainActor func scheduleEpicCatalogUpdate(gameID: String? = nil) {
    guard !canvas.artworkCache.maintenanceSuspended else { return }
    if let gameID, let game = state.games.first(where: { $0.store == .epic && ($0.storeID == gameID || $0.id == gameID) }) {
      canvas.artworkCache.prepare(games: [game])
      if gameDetailID == game.id { refreshGameDetails() }
    }
    guard steamCatalogUpdate == nil else { return }
    let work = DispatchWorkItem { [weak self] in
      guard let self else { return }; self.steamCatalogUpdate = nil
      guard !self.canvas.artworkCache.maintenanceSuspended else { return }
      let snapshot = self.state
      self.repository.saveAsync(snapshot) { [weak self] result in
        if case .failure = result { self?.canvas.showErrorNotice(loc("Impossibile salvare la cache della libreria.")) }
      }
      self.canvas.state = snapshot
      if !self.session.running { self.canvas.refresh() }
    }
    steamCatalogUpdate = work; DispatchQueue.main.asyncAfter(deadline: .now() + 0.6, execute: work)
  }

  @MainActor func repairEpicLibraryCache() {
    let profile = state.activeProfile
    let candidates = state.games.filter { $0.store == .epic && EpicLibraryMerge.needsEnrichment($0) }
    guard !candidates.isEmpty else { return }

    var queue = candidates
    func pumpNext() {
      guard self.state.activeProfile == profile, !self.canvas.artworkCache.maintenanceSuspended, !queue.isEmpty else { return }
      let nextGame = queue.removeFirst()
      self.requestEpicGameDetails(game: nextGame, refresh: false) { [weak self] _ in
        guard let self else { return }
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.5) {
          pumpNext()
        }
      }
    }
    pumpNext()
  }

}

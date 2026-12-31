// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore

extension GameDetailView:ReadyPageTransparentContent,ReadyPageEdgeToEdgeContent,ReadyPageBoundedScrollingContent {}

extension AppDelegate {
  @MainActor func showGameDetails(id:String){
    guard !maintenanceInProgress,canNavigateInterfaceWhilePlaying,
      let stored=state.games.first(where:{$0.id==id}),stored.profileIDs==nil || stored.profileIDs!.contains(state.activeProfile)else{return}
    installationPickerView=nil;installationPickerID=nil
    let resolved=GameDeduplication.mergedGame(for:stored,in:state.games)
    let game=state.configured(resolved),profile=state.activeProfile
    beginPage(.utility)
    let view=GameDetailView(game:game,artwork:canvas.artworkCache,profile:profile)
    gameDetailView=view;gameDetailID=id
    view.onBack={[weak self]in ReadyInterfaceSounds.play(.back); self?.navigateToLibrary(store:self?.canvas.filter,preservingSelection:true)}
    view.onVariantChanged={[weak self] _ in self?.refreshGameStorageDetails()}
    view.onPlay={[weak self,weak view] variant in
      if let self,self.session.running {
        guard self.gameInterfaceVisible,self.gameDetailView===view,id==self.canvas.currentGameID else{return}
        self.session.resume();return
      }
      guard let self,let view,self.gameDetailView===view,self.state.activeProfile==profile,
        !self.maintenanceInProgress,self.session?.running != true,self.pendingLaunch==nil else{
        FileHandle.standardError.write(Data("READY_LAUNCH play ignored: detail, profile, maintenance or pending launch\n".utf8))
        return
      }
      let (targetGame, targetVariant) = GameDeduplication.resolveLaunchTarget(for: id, variant: variant, in: self.state.games)
      guard let targetGame, let targetVariant, targetVariant.installed else{
        FileHandle.standardError.write(Data("READY_LAUNCH play ignored: no installed launch target\n".utf8))
        return
      }
      let current=self.state.configured(targetGame)
      // The button reads "Aggiorna": the update starts, the game does not.
      if targetGame.store == .epic, let updates=self.epicUpdates,
         let available=updates.pendingUpdate(storeID:targetGame.storeID,platform:targetVariant.platform) {
        updates.approveUpdate(game:current,variant:targetVariant,available:available)
        return
      }
      self.launchGame(current,variant:targetVariant)
    }
    view.updatePending={[weak self] variant in
      guard let self else{return false}
      let (targetGame, targetVariant) = GameDeduplication.resolveLaunchTarget(for: id, variant: variant, in: self.state.games)
      guard let targetGame, let targetVariant, targetGame.store == .epic else{return false}
      return self.epicUpdates?.pendingUpdate(storeID:targetGame.storeID,platform:targetVariant.platform) != nil
    }
    view.onInstall={[weak self,weak view] variant in
      guard let self,let view,self.gameDetailView===view,self.state.activeProfile==profile,
        !self.maintenanceInProgress,self.session?.running != true,self.pendingLaunch==nil else{return}
      let (targetGame, targetVariant) = GameDeduplication.resolveLaunchTarget(for: id, variant: variant, in: self.state.games)
      guard let targetGame, let targetVariant, !targetVariant.installed,
        let index=self.state.games.firstIndex(where:{$0.id==targetGame.id})else{return}
      let current=self.state.configured(targetGame)
      guard current.profileIDs==nil || current.profileIDs!.contains(profile) else{return}
      self.installGame(index:index,variant:targetVariant,showDownloads:false)
    }
    view.installChoice=installChoice
    view.onChooseEdition={[weak self,weak view] editions in
      guard let self,let view,self.gameDetailView===view,let stored=self.state.games.first(where:{$0.id==id})else{return}
      let shown=self.state.configured(GameDeduplication.mergedGame(for:stored,in:self.state.games))
      self.chooseEdition(of:shown,editions:editions){[weak view]variant in view?.selectOptionsVariant(variant.id);view?.onInstall?(variant)}
    }
    view.onOptions={[weak self,weak view]in
      guard let self,let view,self.gameDetailView===view,self.state.activeProfile==profile else{return}
      self.showGameOptionsPopup(id:id,detail:view)
    }
    view.onDownloadControl={[weak self,weak view]jobID,action in
      guard let self,let view,self.gameDetailView===view,self.state.activeProfile==profile,
        self.readyDownloads?.profile==profile else{return}
      self.readyDownloads?.control(jobID,action:action)
    }
    view.onDetach={[weak self,weak view]in
      guard let self,let view,self.gameDetailView===view else{return}
      self.gameDetailView=nil;self.gameDetailID=nil
    }
    pages.configureNavigation(title:loc("Libreria"),tabs:[],selected:nil,onBack:{[weak self]in self?.navigateToLibrary(store:self?.canvas.filter,preservingSelection:true)})
    pages.present(title:"",message:"",content:view,actions:[],onCancel:{[weak self,weak view]in
      guard let self,self.gameDetailView===view else{return};self.gameDetailView=nil;self.gameDetailID=nil
    }){_ in}
    view.unavailableLaunches = unavailableLaunches
    view.launchFailure = launchFailure(of: game)
    view.update(game:game,jobs:readyDownloads?.snapshot ?? [])
    view.protectDuringGame(runningGameID:session.running ? canvas.currentGameID:nil)
    if let mirror = displayLibraryProbe {
      view.onDisplayProjectionChanged = { [weak mirror] in mirror?.scheduleLibraryRefresh() }
      mirror.showDetail(gameID:id)
    }
    refreshGameStorageDetails()
    canvas.artworkCache.prefetch(game:game)
    let stores = GameDeduplication.stores(for: game)
    if stores.contains(.steam) {
      let steamStoreID = (game.metadata?["steamStoreID"]?.foundation as? String) ?? (game.store == .steam ? game.storeID : "")
      if !steamStoreID.isEmpty {
        let isComplete = (game.metadata?["metadataComplete"]?.foundation as? Bool) == true
        if !isComplete {
          canvas.artworkCache.revalidate(game:game)
          requestSteamGameDetails(gameID:steamStoreID,refresh:false){[weak self,weak view]_ in
            guard let self,let view,self.gameDetailView===view,self.state.activeProfile==profile else{return}
            self.refreshGameDetails()
            if let stored=self.state.games.first(where:{$0.id==id}) {
              let updated=self.state.configured(stored)
              if GameArtwork.Role.allCases.contains(where:{GameArtwork.candidates(for:game,role:$0) != GameArtwork.candidates(for:updated,role:$0)}){self.canvas.artworkCache.revalidate(game:updated)}
            }
          }
        }
      }
    }
    if stores.contains(.epic) {
      let targetGame = game.store == .epic ? game : (state.games.first(where: { $0.store == .epic && ($0.id == (game.metadata?["epicGameID"]?.foundation as? String) || GameDeduplication.normalizeTitle($0.title) == GameDeduplication.normalizeTitle(game.title)) }) ?? game)
      let isComplete = (targetGame.metadata?["metadataComplete"]?.foundation as? Bool) == true && (targetGame.metadata?["bannerURL"]?.foundation as? String)?.isEmpty == false
      if !isComplete {
        canvas.artworkCache.revalidate(game:targetGame)
        requestEpicGameDetails(game: targetGame, refresh: false) { [weak self, weak view] _ in
          guard let self, let view, self.gameDetailView === view, self.state.activeProfile == profile else { return }
          self.refreshGameDetails()
          if let stored = self.state.games.first(where: { $0.id == id }) {
            let updated = self.state.configured(stored)
            if GameArtwork.Role.allCases.contains(where: { GameArtwork.candidates(for: game, role: $0) != GameArtwork.candidates(for: updated, role: $0) }) {
              self.canvas.artworkCache.revalidate(game: updated)
            }
          }
        }
      }
    }
  }
  /// A merged title fails under the store that it was started from.
  @MainActor private func launchFailure(of game: Game) -> String? {
    let ids = [game.id] + GameDeduplication.stores(for: game).compactMap {
      game.metadata?[$0.rawValue + "GameID"]?.foundation as? String
    }
    return ids.lazy.compactMap { self.canvas.launchFailures[$0] }.first
  }
  @MainActor func refreshGameDetails(){
    guard let view=gameDetailView,let id=gameDetailID,canNavigateInterfaceWhilePlaying,pendingLaunch==nil else{return}
    guard view.profile==state.activeProfile,let stored=state.games.first(where:{$0.id==id}),stored.profileIDs==nil || stored.profileIDs!.contains(state.activeProfile)else{
      navigateToLibrary(store:canvas.filter,preservingSelection:true);return
    }
    let resolved=GameDeduplication.mergedGame(for:stored,in:state.games)
    let game=state.configured(resolved)
    view.unavailableLaunches = unavailableLaunches
    view.launchFailure = launchFailure(of: game)
    view.update(game:game,jobs:readyDownloads?.snapshot ?? [])
    view.protectDuringGame(runningGameID:session.running ? canvas.currentGameID:nil)
    if let variant=view.selectedVariant{
      let info=GameStorageDisplayCache.info(metadata:game.metadata ?? [:],platform:variant.platform)
      if !variant.installed{view.updateStorage(variantID:variant.id,installedBytes:info.installedBytes,downloadBytes:info.downloadBytes,requiredBytes:info.requiredBytes)}
    }
  }
  @MainActor func showGameOptionsPopup(id:String,detail:GameDetailView){
    let profile=state.activeProfile
    guard !maintenanceInProgress,pendingLaunch==nil,authenticationSession==nil,
      gameDetailView===detail,gameDetailID==id,detail.profile==profile,detail.window===window,pages.isDisplayingContent(detail),
      let stored=state.games.first(where:{$0.id==id}),
      stored.profileIDs==nil || stored.profileIDs!.contains(profile)else{return}
    let running=session?.running==true
    guard !running || (gameInterfaceVisible && canvas.currentGameID==id)else{return}
    let original=state.configured(stored)
    let externalGPUStore=ExternalGPUSelectionStore(paths:paths)
    let savedExternalGPUSelection:ExternalGPUExecutionSelection?
    let externalGPUSelectionLoadFailed:Bool
    do{
      savedExternalGPUSelection=try externalGPUStore.load(profile:profile,gameID:id)
      externalGPUSelectionLoadFailed=false
    }catch{
      savedExternalGPUSelection=nil
      externalGPUSelectionLoadFailed=true
    }
    let admittedExternalGPURequests=externalGPUControlRegistry?.admittedRenderingRequests(
      profile:profile,gameID:id) ?? []
    // The in-process engine replaces the adapter and local-engine lists with one GPU choice.
    // Direct Display can own the GPU without creating the setup coordinator.
    // Read the same PCI inventory used by the output picker on every open.
    let devices = ExternalGPUMonitor.connectedHardware()
    let nativeGPU = NativeGPUChoice.load(profile: profile, gameID: id, devices: devices)
    let engineGPUOptions = activeRuntime().isInProcessEngine ? EngineGPUOption.available(
      devices: devices,
      residentID: displayLibraryProbe?.hasResidentOutput == true ? displayLibraryProbe?.gpuRegistryID : nil
    ) : nil
    guard let popup=detail.presentOptionsPopup(
      game:original,running:running,profileID:profile,
      savedExternalGPUSelection:savedExternalGPUSelection,
      externalGPUSelectionLoadFailed:externalGPUSelectionLoadFailed,
      admittedExternalGPURequests:admittedExternalGPURequests,
      engineGPUOptions:engineGPUOptions,savedEngineGPU:EngineGPUChoice.load(profile:profile,gameID:id),
      nativeGPUDevices: devices, savedNativeGPU: nativeGPU,
      controllerLibrary:controllerService.store.library,
      engineHasControllers:activeRuntime().supportsControllerBus)else{return}
    popup.onAchievements={[weak self,weak detail,weak popup]in
      guard let self,let detail,let popup,self.state.activeProfile==profile,detail.ownsOptionsPopup(popup)else{return}
      detail.dismissOptionsPopup(restoreFocus:false);self.showReadyAchievements(gameID:id)
    }
    popup.onCloudSaves = { [weak self, weak detail, weak popup] in
      guard let self, let detail, let popup, self.state.activeProfile == profile,
        detail.ownsOptionsPopup(popup), self.session?.running != true,
        self.pendingLaunch == nil, !self.maintenanceInProgress, !self.gameCloudFinishing,
        let current = self.state.games.first(where: { $0.id == id }),
        current.profileIDs?.contains(profile) != false else { return }
      let variant = self.state.configured(current).variants.first { $0.id == popup.selection?.variantID }
      if current.store == .epic {
        guard let variant else { popup.showError(loc("Seleziona la versione del gioco da sincronizzare.")); return }
        if self.epicNetwork == nil { self.configureEpicNetwork() }
        guard let network = self.epicNetwork, network.profile == profile, network.state.online,
          !network.state.steamID.isEmpty else {
          popup.showError(loc("Collega l’account Epic Games in Impostazioni › Account."))
          return
        }
        detail.dismissOptionsPopup(restoreFocus: false)
        self.showEpicCloud(game: current, variant: variant, network: network)
        return
      }
      guard current.store == .steam, let appID = UInt32(current.storeID), appID > 0 else { return }
      if self.steamNetwork == nil { self.configureSteamNetwork() }
      guard let network = self.steamNetwork, network.profile == profile, network.accountReadyForGame() else {
        popup.showError(loc("Collega l’account Steam in Impostazioni › Account per accedere ai salvataggi."))
        return
      }
      detail.dismissOptionsPopup(restoreFocus: false)
      self.showSteamCloud(game: current, variant: variant, appID: appID, network: network)
    }
    popup.onCommit={[weak self,weak detail,weak popup]selection,launch in
      guard let self,let detail,let popup,detail.ownsOptionsPopup(popup)else{return}
      guard !self.maintenanceInProgress,self.pendingLaunch==nil,self.authenticationSession==nil,
        self.session?.running != true,self.state.activeProfile==profile,
        self.gameDetailView===detail,self.gameDetailID==id,detail.profile==profile,self.pages.isDisplayingContent(detail),
        let index=self.state.games.firstIndex(where:{$0.id==id}),
        self.state.games[index].profileIDs==nil || self.state.games[index].profileIDs!.contains(profile)else{
        popup.showError(loc("Il gioco o il profilo non è più disponibile. Chiudi e riapri le opzioni."));return
      }
      let current=self.state.configured(self.state.games[index])
      guard let chosen=original.variants.first(where:{$0.id==selection.variantID}),
        let variant=current.variants.first(where:{$0.id==selection.variantID}),variant==chosen else{
        popup.showError(loc("La versione del gioco è cambiata. Chiudi e riapri le opzioni."));return
      }
      guard variant.platform != .macOS || selection.controllerMode != .forceBuiltin else{
        popup.showError(loc("XInput Wine non si applica alla versione macOS."));return
      }
      if let engineGPU=selection.engineGPU,variant.platform == .windows{engineGPU.save(profile:profile,gameID:id)}
      if let renderer = selection.engineRenderer, variant.platform == .windows { EngineRendererChoice.save(renderer, profile: profile, gameID: id) }
      if let metalFX = selection.metalFX, variant.platform == .windows { EngineRendererChoice.saveMetalFX(metalFX, profile: profile, gameID: id) }
      if selection.externalGPUSelectionChanged,let externalSelection=selection.externalGPUSelection,
        variant.platform == .windows{
        guard externalSelection.profileID==profile,externalSelection.gameID==id,
          self.externalGPUControlRegistry?.admittedRenderingRequests(profile:profile,gameID:id)
            .contains(where:{$0.selection==externalSelection}) == true else{
          popup.showError(loc("La GPU Vulkan esterna selezionata non è più disponibile. Scegli Apple in locale o riapri le opzioni."));return
        }
      }
      let key=GamePreferences.key(profile:profile,gameID:id),previous=self.state.gamePreferences
      if self.state.gamePreferences==nil{self.state.gamePreferences=[:]}
      let variants=self.state.gamePreferences?[key]?.variants
      var launchParameters=self.state.gamePreferences?[key]?.launchParameters ?? [:]
      if let changed=selection.launchParameters,let executable=LaunchParameters.key(variant){
        launchParameters[executable]=changed.isEmpty ? nil:changed
      }
      self.state.gamePreferences?[key]=GamePreferences(engine:selection.engine,selectedVariant:variant.id,variants:variants,controllerInputMode:selection.controllerMode,launchParameters:launchParameters.isEmpty ? nil:launchParameters)
      do{try self.persist()}catch{
        self.state.gamePreferences=previous;popup.showError(loc("Salvataggio delle opzioni non riuscito: %1$@", locError(error)));return
      }
      do{
        if variant.platform == .windows,selection.externalGPUSelectionChanged{
          if let externalSelection=selection.externalGPUSelection{try externalGPUStore.save(externalSelection)}
          else{try externalGPUStore.clear(profile:profile,gameID:id)}
        }
      }catch{
        self.state.gamePreferences=previous
        do{try self.persist()}catch let rollbackError{
          popup.showError(loc("Salvataggio GPU esterna non riuscito (%1$@); anche il ripristino delle opzioni non è riuscito (%2$@).", locError(error), locError(rollbackError)));return
        }
        popup.showError(loc("Salvataggio GPU esterna non riuscito: %1$@", locError(error)));return
      }
      if variant.platform == .macOS, let choice = selection.nativeGPU, choice != nativeGPU {
        choice.save(profile: profile, gameID: id, devices: devices)
      }
      if var assignment=selection.controllers{
        assignment.title=LibraryEntryPresentation.title(current)
        self.controllerService.store.update{$0.assign(assignment,game:ControllerLibrary.gameKey(profile:profile,gameID:id))}
      }
      selection.wineBackend?.save(profile, current, variant)
      if selection.wineBackend == .linuxV1, let enabled = selection.linuxVSync {
        ReadyWineBackendChoice.saveVSync(enabled, profile, current, variant)
      }
      detail.dismissOptionsPopup(restoreFocus:!launch)
      detail.update(game:self.state.configured(self.state.games[index]),jobs:self.readyDownloads?.snapshot ?? [])
      detail.selectOptionsVariant(variant.id)
      if launch{
        if variant.installed{self.launchGame(self.state.configured(self.state.games[index]),variant:variant)}
        else{self.installGame(index:index,variant:variant,showDownloads:false)}
      }
    }
    popup.onQuit={[weak self,weak detail,weak popup]in
      guard let self,let detail,let popup,detail.ownsOptionsPopup(popup)else{return}
      guard self.state.activeProfile==profile,self.gameDetailView===detail,
        self.pages.isDisplayingContent(detail),self.session?.running==true,
        self.gameInterfaceVisible,self.canvas.currentGameID==id else{
        popup.showError(loc("La sessione del gioco non è più disponibile."));return
      }
      detail.dismissOptionsPopup(restoreFocus:false)
      _=self.requestGameClose(gameID:id)
    }
  }

}

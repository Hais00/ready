// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore

extension AppDelegate {
  @MainActor func configureReadySocial(_ network: any ReadySteamSessionHandling){
    let profile=network.profile
    achievementStateCache=ReadyAchievementCache(directory:paths.root.appendingPathComponent("Profiles/"+profile.uuidString.lowercased()+"/Cache/Achievements"))
    let preference=paths.root.appendingPathComponent("Profiles/"+profile.uuidString.lowercased()+"/Preferences/social.json")
    let model=ReadySocialCoordinator(network:network,preferenceURL:preference);readySocial=model
    let assets=ReadySocialAssets(cacheDirectory:paths.root.appendingPathComponent("Profiles/"+profile.uuidString.lowercased()+"/Cache/Social"),titleResolver:{[weak self,weak network]app in
      guard let self,let network,self.state.activeProfile==profile,readySteamSessionIdentityEqual(self.steamNetwork,network) else{return nil}
      if let game=self.state.games.first(where:{$0.store == .steam&&$0.storeID==String(app)}),!SteamLibraryMerge.placeholderTitle(game){return LibraryEntryPresentation.title(game)}
      return await ReadySocialTitleRequest.load(app:app,network:network)
    });readySocialAssets=assets
    assets.onChange={[weak self,weak assets]in
      guard let self,let assets,self.readySocialAssets===assets,self.canNavigateInterfaceWhilePlaying,
        let view=self.readySocialView,self.pages.isDisplayingContent(view)else{return}
      view.refreshAssets()
    }
    var diagnosticEvents=[[String:Any]]()
    network.onSocialDiagnostic={[weak self,weak network]event in
      guard let self,let network,readySteamSessionIdentityEqual(self.steamNetwork,network),self.state.activeProfile==profile else{return}
      diagnosticEvents.append(event)
      if diagnosticEvents.count>32{diagnosticEvents.removeFirst(diagnosticEvents.count-32)}
      let record:[String:Any]=["schema":1,"source":"Ready social protocol metadata","events":diagnosticEvents,"containsMessageContent":false,"containsAccountIDs":false]
      if let data=try?JSONSerialization.data(withJSONObject:record,options:[.sortedKeys]){
        try?AtomicFile.writePrivate(data,to:self.paths.logs.appendingPathComponent("ready-social-state.json"))
      }
    }
    model.onIdentityChanged={[weak self,weak assets]in
      self?.pendingGameInvite=nil;assets?.reset()
      if let self,let view=self.readySocialView,self.canNavigateInterfaceWhilePlaying,self.pages.isDisplayingContent(view){assets?.setActive(true)}
    }
    model.onChange={[weak self,weak model]in
      guard let self,let model,self.readySocial===model,self.state.activeProfile==profile else{return}
      self.residentServices.updateNativePresence(model.sdkPersonaState)
      let privacy=model.privacy
      let privacySignature=(privacy?.profilePrivacy ?? "unknown")+":"+(privacy?.gameDetailsPrivacy ?? "unknown")+":"+(privacy?.playtimePrivacy ?? "unknown")
      if privacySignature != self.socialPrivacyDiagnosticSignature {
        self.socialPrivacyDiagnosticSignature=privacySignature
        let fields:[String:Any]=["schema":1,"source":"Steam Player.GetPrivacySettings","profile":privacy?.profilePrivacy ?? "unknown",
          "gameDetails":privacy?.gameDetailsPrivacy ?? "unknown","playtime":privacy?.playtimePrivacy ?? "unknown",
          "profileKnown":privacy?.profilePrivacyKnown ?? false,"gameDetailsKnown":privacy?.gameDetailsPrivacyKnown ?? false,
          "playtimeKnown":privacy?.playtimePrivacyKnown ?? false,"readOnly":true]
        if let data=try?JSONSerialization.data(withJSONObject:fields,options:[.sortedKeys]){
          try?FileManager.default.createDirectory(at:self.paths.logs,withIntermediateDirectories:true,attributes:[.posixPermissions:0o700])
          try?AtomicFile.writePrivate(data,to:self.paths.logs.appendingPathComponent("ready-social-privacy.json"))
        }
      }
      if self.canNavigateInterfaceWhilePlaying {
        if let view=self.readySocialView,self.pages.isDisplayingContent(view){view.update()}
        if let view=self.readyRequestsView,self.pages.isDisplayingContent(view){view.update()}
        if let view=self.readyAddFriendView,self.pages.isDisplayingContent(view){view.update()}
        self.socialOnlineAccessory?.update()
      }
      self.updateCombinedSocialUnread()
    }
    model.isConversationVisible={[weak self]friend in
      guard let self,self.canNavigateInterfaceWhilePlaying,NSApp.isActive,
        let view=self.readySocialView,self.pages.isDisplayingContent(view)else{return false}
      return view.selectedFriendID==friend
    }
    model.onJoin={[weak self,weak model]invite in
      guard let self,let model,self.readySocial===model,self.state.activeProfile==profile,
        let app=invite.appID,let game=self.state.games.first(where:{$0.store == .steam&&$0.storeID==String(app)}),
        game.profileIDs==nil||game.profileIDs!.contains(profile)else{
        model?.showNotice(loc("Il gioco dell’invito non è disponibile nella libreria di questo profilo."));return
      }
      self.pendingGameInvite=(invite,profile,network.state.steamID)
      if self.session.running {
        model.showNotice(loc("Invito selezionato. Chiudi il gioco dal suo menu e avvia il gioco dell’invito dalla libreria per utilizzarlo."))
        return
      }
      let configured=self.state.configured(game)
      if let variant=configured.currentVariant,variant.installed{self.launchGame(configured,variant:variant)}
      else{self.showGameDetails(id:game.id);model.showNotice(loc("Installa il gioco per utilizzare l’invito prima che scada."))}
    }
  }
  @MainActor func updateCombinedSocialUnread() {
    let steamUnread = (readySocial?.unreadCount ?? 0) + (readySocial?.network.state.friends.filter { $0.relationship == "RequestRecipient" }.count ?? 0)
    let epicUnread = (epicSocial?.unreadCount ?? 0) + (epicSocial?.network.state.friends.filter { $0.relationship == "RequestRecipient" }.count ?? 0)
    let total = steamUnread + epicUnread
    if pages.displaySocialNavigation != nil { pages.updateSocialTitles(socialTabTitles()) }
    if canvas.socialUnreadCount != total {
      canvas.socialUnreadCount = total
      if canNavigateInterfaceWhilePlaying { canvas.refresh() }
    }
  }
  @MainActor func configureReadySocialEpic(_ network:EpicClientSession){
    let profile=network.profile
    let preference=paths.root.appendingPathComponent("Profiles/"+profile.uuidString.lowercased()+"/Preferences/epic_social.json")
    let model=ReadySocialCoordinator(network:network,preferenceURL:preference);epicSocial=model
    network.inviteService.installedTitle = { [weak self] product in
      guard let self, self.state.activeProfile == profile else { return nil }
      return product.installedTitle(in:self.state.games, profile:profile)
    }
    model.onEpicInvite = { [weak self, weak model] kind, title in
      guard let self, let model, self.epicSocial === model, self.state.activeProfile == profile else { return }
      ReadyInterfaceSounds.play(.message)
      // No identifiers or payloads in the background notification history.
      let text = kind.title + " · " + (title ?? loc("Inviti ai giochi"))
      if !self.backgroundNotices.contains(text) {
        self.backgroundNotices.append(text)
        self.backgroundNotices = Array(self.backgroundNotices.suffix(8))
      }
    }
    model.onChange={[weak self,weak model]in
      guard let self,let model,self.epicSocial===model,self.state.activeProfile==profile else{return}
      if self.canNavigateInterfaceWhilePlaying {
        if let view=self.readySocialView,self.pages.isDisplayingContent(view){view.update()}
        if let view=self.readyRequestsView,self.pages.isDisplayingContent(view){view.update()}
        if let view=self.readyAddFriendView,self.pages.isDisplayingContent(view){view.update()}
        self.socialOnlineAccessory?.update()
      }
      self.updateCombinedSocialUnread()
    }
    model.isConversationVisible={[weak self]friend in
      guard let self,self.canNavigateInterfaceWhilePlaying,NSApp.isActive,
        let view=self.readySocialView,self.pages.isDisplayingContent(view)else{return false}
      return view.selectedFriendID==friend
    }
  }
  @MainActor private func socialTitle(_ app:UInt32)->String{
    if let game=state.games.first(where:{$0.store == .steam&&$0.storeID==String(app)}),!SteamLibraryMerge.placeholderTitle(game){return LibraryEntryPresentation.title(game)}
    return readySocialAssets?.title(for:app) ?? loc("Gioco %1$@", "\(app)")
  }
  @MainActor private func socialTabTitles() -> [String:String] {
    let reqCount = (readySocial?.network.state.friends.filter { $0.relationship == "RequestRecipient" }.count ?? 0) +
                   (epicSocial?.network.state.friends.filter { $0.relationship == "RequestRecipient" }.count ?? 0)
    let reqTitle = reqCount > 0 ? loc("Richieste (%1$@)", "\(reqCount)") : loc("Richieste")

    return ["requests":reqTitle]
  }

  @MainActor func socialTabs(_ selected:String, store:Store? = nil){
    canvas.socialNavigationVisible = true
    let titles = socialTabTitles()
    let accessory: ReadySocialOnlineAccessory = {
      if let existing = socialOnlineAccessory {
        existing.setModels(steam: readySocial, epic: epicSocial)
        return existing
      }
      let acc = ReadySocialOnlineAccessory(steamModel: readySocial, epicModel: epicSocial)
      socialOnlineAccessory = acc
      return acc
    }()
    accessory.update()

    pages.configureNavigation(title:"",tabs:[
      ReadyPageTab(id:"friends",title:loc("Amici e chat"),action:{[weak self]in self?.showReadySocial()}),
      ReadyPageTab(id:"requests",title:titles["requests"] ?? loc("Richieste"),action:{[weak self]in self?.showReadyRequests()}),
      ReadyPageTab(id:"add",title:loc("Aggiungi"),action:{[weak self]in self?.showReadyAddFriend()}),
    ],selected:selected,onBack:{ [weak self] in
      self?.navigateToLibrary(preservingSelection:true)
    },trailingAccessory:accessory,social:true)
  }
  @MainActor func showReadySocial(store:Store? = nil){
    guard canNavigateInterfaceWhilePlaying,!maintenanceInProgress else{return}
    if steamNetwork == nil && !session.running { configureSteamNetwork() }
    if epicNetwork == nil { configureEpicNetwork() }

    beginPage(.steamAccount)
    socialTabs("friends")
    readySocialAssets?.setActive(true)
    let view=ReadySocialView(steamModel:readySocial,epicModel:epicSocial)
    readySocialView=view
    view.onDisplayProjectionChanged = { [weak self] in self?.displayLibraryProbe?.scheduleLibraryRefresh() }
    view.avatarForFriend={[weak self]in self?.readySocialAssets?.avatar(for:$0)}
    view.titleForApp={[weak self]in self?.socialTitle($0) ?? loc("Gioco %1$@", "\($0)")}
    view.onRequests={[weak self]in self?.showReadyRequests()}
    view.onAddFriend={[weak self]in self?.showReadyAddFriend()}
    view.onOpenSettingsAccounts={[weak self]in self?.showAccountSettings()}
    _=pages.present(title:"",message:"",content:view,actions:[],onCancel:{[weak self,weak view]in
      if self?.readySocialView===view{self?.readySocialView=nil;self?.readySocialAssets?.setActive(false)}
    }){_ in}
    view.update()
    view.refreshAssets()
    readySocial?.refresh()
    epicSocial?.refresh()
    if let steamNet=steamNetwork,steamNet.state.playingBlockedByOtherClient==true,let app=steamNet.state.otherClientPlayingAppID{readySocial?.requestJoinState(app:app)}
  }
  @MainActor func showReadyRequests(){
    guard canNavigateInterfaceWhilePlaying else{return}
    beginPage(.steamAccount);socialTabs("requests")
    let view=ReadyRequestsView(steamModel:readySocial,epicModel:epicSocial)
    readyRequestsView=view
    view.onDisplayProjectionChanged = { [weak self] in self?.displayLibraryProbe?.scheduleLibraryRefresh() }
    _=pages.present(title:"",message:"",content:view,actions:[],onCancel:{[weak self,weak view]in
      if self?.readyRequestsView===view{self?.readyRequestsView=nil}
    }){_ in};view.update();readySocial?.refresh();epicSocial?.refresh()
  }
  @MainActor func showReadyAddFriend(){
    guard canNavigateInterfaceWhilePlaying else{return}
    beginPage(.steamAccount);socialTabs("add")
    let view=ReadyAddFriendView(steamModel:readySocial,epicModel:epicSocial)
    readyAddFriendView=view
    view.onDisplayProjectionChanged = { [weak self] in self?.displayLibraryProbe?.scheduleLibraryRefresh() }
    _=pages.present(title:"",message:"",content:view,actions:[],onCancel:{[weak self,weak view]in
      if self?.readyAddFriendView===view{self?.readyAddFriendView=nil}
    }){_ in};view.update();readySocial?.refresh();epicSocial?.refresh()
  }
  @MainActor func showEpicAccount(){
    showAccountSettings(selectedStore: .epic)
  }
  @MainActor func showReadyAchievements(gameID:String){
    guard canNavigateInterfaceWhilePlaying,
      let game=state.games.first(where:{$0.id==gameID && ($0.store == .steam || $0.store == .epic)}) else{return}
    readyAchievementsView?.stop()
    beginPage(.steamAccount)
    pageReopening={[weak self]in MainActor.assumeIsolated{self?.showReadyAchievements(gameID:gameID)}}
    canvas.pageTitle=loc("Obiettivi")
    pages.configureNavigation(title:"",tabs:[],selected:nil,onBack:{[weak self]in self?.showGameDetails(id:gameID)})
    if game.store == .epic && epicNetwork == nil { configureEpicNetwork() }
    let session:ReadyStoreSession? = game.store == .epic ? epicNetwork : steamNetwork
    guard let network=session,network.state.online else{
      if game.store == .epic{showEpicAccount()}else{showSteamAccount()}
      return
    }
    let app=UInt32(game.storeID) ?? 0
    let namespace: String? = {
      if case .string(let ns) = game.metadata?["namespace"] { return ns }
      return nil
    }()
    let view=ReadyAchievementsView(network:network,gameID:game.storeID,namespace:namespace,appID:app,cacheDirectory:achievementIconDirectory(network.profile),stateCache:game.store == .steam ? achievementStateCache : nil);readyAchievementsView=view
    view.onDisplayProjectionChanged = { [weak self] in self?.displayLibraryProbe?.scheduleLibraryRefresh() }
    _=pages.present(title:LibraryEntryPresentation.title(game),message:"",content:view,actions:[],onCancel:{[weak self,weak view]in
      view?.stop();if self?.readyAchievementsView===view{self?.readyAchievementsView=nil}
    }){_ in};view.start()
  }
  @MainActor func configureGameSessionAchievements(_ page:GameSessionPageView,identity:ReadyGameSessionIdentity){
    guard let game=state.games.first(where:{$0.id==identity.gameID && ($0.store == .steam || $0.store == .epic)}) else{return}
    if game.store == .epic && epicNetwork == nil { configureEpicNetwork() }
    let session:ReadyStoreSession? = game.store == .epic ? epicNetwork : steamNetwork
    guard let network=session,network.profile==identity.profile else{return}
    let app=UInt32(game.storeID) ?? 0
    let namespace: String? = {
      if case .string(let ns) = game.metadata?["namespace"] { return ns }
      return nil
    }()
    gameAchievementsSidebar?.stop()
    let sidebar=ReadyAchievementsView(network:network,gameID:game.storeID,namespace:namespace,appID:app,presentation:.sidebar,cacheDirectory:achievementIconDirectory(network.profile),stateCache:game.store == .steam ? achievementStateCache : nil);gameAchievementsSidebar=sidebar
    sidebar.onDisplayProjectionChanged = { [weak self] in self?.displayLibraryProbe?.scheduleLibraryRefresh() }
    page.setAchievements(sidebar,onRetire:{[weak self,weak sidebar]in
      sidebar?.stop();if self?.gameAchievementsSidebar===sidebar{self?.gameAchievementsSidebar=nil}
    });sidebar.start()
  }
  @MainActor private func achievementIconDirectory(_ profile:UUID)->URL{paths.root.appendingPathComponent("Profiles/"+profile.uuidString.lowercased()+"/Cache/AchievementIcons")}
}

// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore
import QuartzCore

extension AppDelegate {
  /// True while the Home interface covers the live game or during its close.
  var gameInterfaceVisible:Bool {
    guard Thread.isMainThread else{return false}
    return MainActor.assumeIsolated{
      hostedPresentation?.interfaceVisible == true || displayLibraryProbe?.residentOverlayVisible == true ||
        (gameCloseState?.preservesInterface == true && canvas?.window === window)
    }
  }
  var gameCloseActive:Bool{gameCloseState != nil}
  @MainActor var gameLibraryIsOnMonitor: Bool {
    // A standalone game can own the monitor and its HUD while the library
    // stays on the Mac. Only a live Qt projection can replace the Mac UI.
    displayLibraryProbe?.rendersLibraryOnMonitor == true
  }
  var canNavigateInterfaceWhilePlaying:Bool {
    guard !gameCloseActive else { return false }
    if session?.running != true || gameInterfaceVisible { return true }
    return Thread.isMainThread && MainActor.assumeIsolated {
      launchSplash?.backgroundPreparation == true && canvas?.window === window
    }
  }

  @MainActor func beginGameInterface(gameID:String){
    guard !gameCloseActive,session?.running==true,let game=state.games.first(where:{$0.id==gameID}) else{return}
    if case .webApp = canvas.section { webApps.returnToHome() }
    if activeGameSession==nil{activeGameSession=ReadyGameSessionIdentity(generation:UUID(),gameID:gameID,profile:state.activeProfile)}
    pageNavigationTransition=true
    pages.cancelCurrent();_ = pages.detachForSession()
    pageNavigationTransition=false
    canvas.sessionHasLocalPicture = hostedPresentation?.monitorOwnsHUD != true
    canvas.gameInterfaceMode=true;canvas.currentGameID=game.id;canvas.currentGameName=LibraryEntryPresentation.title(game)
    canvas.runningGames=[ReadyShellRunningGame(id:game.id,title:LibraryEntryPresentation.title(game))]
    canvas.interactionEnabled=true
    canvas.artworkCache.resumeForGameInterface()
    showGameSessionPage(gameID:gameID)
    if !gameLibraryIsOnMonitor { canvas.resumeGraphics() }
    canvas.refresh()
  }

  @MainActor func showGameSessionPage(gameID:String){
    guard let identity=activeGameSession,identity.gameID==gameID,identity.profile==state.activeProfile,
      session?.running==true || gameCloseActive else{return}
    if let page=gameSessionPage,page.gameID==gameID,pages.isDisplayingContent(page) {
      if canvas.section != .library || canvas.libraryTab != .home || canvas.selectedLibraryItem?.gameID != gameID {
        canvas.showHome(gameID:gameID)
      }
      window.makeFirstResponder(canvas)
      return
    }
    settingsBack = nil
    pages.leaveSettings()
    pageNavigationTransition=true;pages.cancelCurrent();_=pages.detachForSession();pageNavigationTransition=false
    gameSessionPage?.finish()
    let controller=ControllerWidgetView(service:controllerService,state:controllerSettingsState)
    controller.onProjection = { [weak self] in self?.displayLibraryProbe?.scheduleLibraryRefresh() }
    controller.onEdit = { [weak self] in
      guard let self, self.activeGameSession == identity, !self.gameCloseActive else { return }
      self.controllerSettingsState.tab = .sticks
      self.showControllerSettings { [weak self] in
        guard let self, self.activeGameSession == identity, self.gameInterfaceVisible else { return }
        self.showGameSessionPage(gameID: gameID)
      }
    }
    let page=GameSessionPageView(gameID:gameID,title:canvas.currentGameName ?? state.games.first{$0.id==gameID}?.title ?? loc("Gioco"),controller:controller,embeddedOnHome:true)
    gameSessionPage=page
    canvas.sessionWidgets = page
    pages.configureNavigation(title:"",tabs:[],selected:nil,onBack:nil)
    _=pages.present(title:"",message:"",content:page,actions:[]){_ in}
    canvas.showHome(gameID:gameID)
    page.onClose={[weak self]in guard let self,self.activeGameSession==identity else{return};_=self.requestGameClose(gameID:gameID)}
    page.onHeightChange={[weak self,weak page]in
      guard let self,let page,self.pages.isDisplayingContent(page)else{return}
      self.pages.layoutCurrentNow()
    }
    page.onResume={[weak self]in guard let self,!self.gameCloseActive,self.activeGameSession==identity else{return};self.session?.resume()}
    page.onReturnToHomeRow = { [weak self] in
      guard let self, self.activeGameSession == identity else { return }
      self.window.makeFirstResponder(self.canvas)
    }
    page.onSelectWindow={[weak self,weak page]window in
      guard let self,!self.gameCloseActive,self.activeGameSession==identity else{return}
      if self.hostedPresentation?.focusWineWindow(window)==true{self.session?.resume()}
      else{page?.updateWindows(self.hostedPresentation?.wineWindows ?? []);self.pages.layoutCurrentNow()}
    }
    page.updateWindows(hostedPresentation?.wineWindows ?? [])
    configureGameSessionAchievements(page,identity:identity)
    pages.layoutCurrentNow();window.makeFirstResponder(canvas);canvas.refresh()
    displayLibraryProbe?.showSession(gameID: gameID)
    displayLibraryProbe?.showGameMenu(true)
    displayLibraryProbe?.setInterfaceInputEnabled(true)
    updateControllerFocus()
  }

  @MainActor func openRunningGameFromHome(gameID: String) {
    guard !gameCloseActive, session?.running == true,
          activeGameSession?.gameID == gameID, activeGameSession?.profile == state.activeProfile else { return }
    if case .webApp = canvas.section { webApps.interruptForGameHandoff() }
    session.resume()
  }

  @MainActor func returnFromWebAppInGameInterface() -> Bool {
    guard !gameCloseActive, gameInterfaceVisible, case .webApp = canvas.section else { return false }
    webApps.toggleOverlay()
    return true
  }

  @MainActor @discardableResult func requestGameClose(gameID:String)->Bool{
    guard !gameCloseActive,session?.running==true,
      let game=state.games.first(where:{$0.id==gameID}),game.profileIDs==nil || game.profileIDs!.contains(state.activeProfile)else{return false}
    let identity:ReadyGameSessionIdentity
    if let active=activeGameSession{guard active.gameID==gameID,active.profile==state.activeProfile else{return false};identity=active}
    else{guard canvas.currentGameID==gameID else{return false};identity=ReadyGameSessionIdentity(generation:UUID(),gameID:gameID,profile:state.activeProfile);activeGameSession=identity}
    let preserve=gameInterfaceVisible && canvas.window===window
    gameCloseState=ReadyGameCloseState(identity:identity,preservesInterface:preserve)
    if preserve{showGameSessionPage(gameID:gameID)}
    hostedPresentation?.beginClosingInterface()
    if preserve{
      CATransaction.begin();CATransaction.setDisableActions(true)
      canvas.wantsLayer=true;canvas.layer?.backgroundColor=NSColor.black.cgColor;canvas.alphaValue=1;window.backgroundColor = .black
      CATransaction.commit()
      gameSessionPage?.beginClosing();canvas.interactionEnabled=false
      canvas.refresh()
      if !gameLibraryIsOnMonitor { canvas.renderDisplayTick();CATransaction.flush() }
    }
    // Once-only, exact current identity. onFinish is the sole exit barrier;
    // neither the dock icon nor the game page is removed by this request.
    session.quit(origin:.gameClose);return true
  }

  @MainActor func abandonGameCloseUI(){
    guard gameCloseActive else{return}
    gameCloseState=nil;activeGameSession=nil
    if let page=gameSessionPage,pages.isDisplayingContent(page){pageNavigationTransition=true;_=pages.detachForSession();pageNavigationTransition=false}
    gameSessionPage?.finish();gameSessionPage=nil
    CATransaction.begin();CATransaction.setDisableActions(true);canvas?.layer?.removeAllAnimations();canvas?.alphaValue=1;canvas?.interactionEnabled=true;CATransaction.commit()
  }

  @MainActor func endGameInterface(){
    guard canvas != nil else{return}
    settingsBack = nil
    displayLibraryProbe?.showGameMenu(false)
    displayLibraryProbe?.setInterfaceInputEnabled(session?.running != true)
    defer{updateControllerFocus()}
    if gameCloseState?.preservesInterface==true{
      canvas.interactionEnabled=false;canvas.layer?.backgroundColor=NSColor.black.cgColor;gameSessionPage?.focusInitial();return
    }
    gameSessionPage?.finish();gameSessionPage=nil
    readySocialAssets?.setActive(false);readySocialView=nil
    if case .webApp = canvas.section { webApps.dismissForGameHandoff() }
    pageNavigationTransition=true
    pages.cancelCurrent();_ = pages.detachForSession()
    pageNavigationTransition=false
    gameDetailView=nil;gameDetailID=nil;installationPickerView=nil;installationPickerID=nil
    steamAccountView=nil;readyDownloadsView=nil
    // Retire all real UI graphics and decoded artwork while the game remains
    // open. Release first, then reset mode, avoiding an opaque intermediate UI.
    canvas.releaseGraphics()
    canvas.artworkCache.beginGameplay();canvas.artworkCache.setMaintenanceSuspended(true)
    canvas.gameInterfaceMode=false;canvas.currentGameName=nil;canvas.currentGameID=nil
    canvas.section = .library;canvas.pageTitle=nil
    displayLibraryProbe?.showLibrary()
  }
}

extension AppDelegate {
  @MainActor @discardableResult func handleGameInterfaceController(_ action:ControllerNavigation.Action)->Bool {
    if gameCloseActive{return true}
    guard gameInterfaceVisible,!maintenanceInProgress,NSApp.isActive else{return false}
    if dialogs.isPresenting{dialogs.handleController(action);return true}
    if canvas.section == .library, window.firstResponder === canvas, canvas.handleHomeNavigation(action) { return true }
    if let page=gameSessionPage,pages.isDisplayingContent(page),page.handleController(action){return true}
    if pages.isPresenting{
      if let page=controllerSettingsView,pages.isDisplayingContent(page),
         (page.capturesController || !pages.settingsNavigationFocused),page.handleController(action){return true}
      if let downloads=readyDownloadsView,pages.isDisplayingContent(downloads),downloads.handleController(action){return true}
      if let detail=gameDetailView,detail.window===window,detail.handleController(action){return true}
      if let install=installationPickerView,install.window===window,install.handleController(action){return true}
      if action == .cancel{if !pages.backFromSettings(){navigateToLibrary(preservingSelection:true)};return true}
      if action == .previousStore || action == .nextStore{if canvas.section != .settings{navigateToLibrary()};return true}
      if !pages.handleController(action){canvas.handleShellController(action)}
      return true
    }
    if action == .profiles { showSteamAccount() }
    else if canvas.section == .library { canvas.handleHomeNavigation(action) }
    else if action == .cancel { session.resume() }
    else { canvas.handleShellController(action) }
    return true
  }
  @MainActor func moveGameInterfaceSelection(_ delta:Int){
    guard delta != 0 else{return};_ = handleGameInterfaceController(.move(delta>0 ? .down:.up))
  }
  @MainActor func activateGameInterfaceSelection(){_ = handleGameInterfaceController(.activate)}
}

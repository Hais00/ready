// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore

extension AppDelegate {
  @MainActor func showLaunchSplash(game:Game,variant:GameVariant,launchID:UUID){
    let profile=state.activeProfile
    let splash:GameLaunchSplash
    if let current=launchSplash,current.gameID==game.id,current.profileID==profile,current.canReuseForRetry{
      splash=current;splash.restartLoading()
    }else{
      finishLaunchSplash()
      // Enter Home exactly once. An Epic verification can resume through
      // launchGame after the user has already opened Settings or a web app.
      if canvas.section != .library { navigateToLibrary(preservingSelection:true) }
      canvas.showHome(gameID:game.id)
      displayLibraryProbe?.showLibrary()
      splash=GameLaunchSplash(game:game,profileID:profile,backgroundPreparation:true)
    }
    launchSplash=splash;launchSplashID=launchID
    canvas.launchFailures[game.id] = nil
    canvas.loadingGameID = game.id
    displayLibraryProbe?.scheduleLibraryRefresh()
    updateControllerFocus()
    var callbackBusy=false
    splash.onCancel = {[weak self,weak splash] in
      guard let self,let splash,!callbackBusy,self.launchSplashID==launchID,self.state.activeProfile==profile else{return}
      callbackBusy=true
      splash.onCancel=nil;splash.onRetry=nil
      self.pendingLaunch=nil
      // Revoke auth/proceed callbacks before backend cancellation. Their old
      // launch ID must not tear down the banner while it is moving backwards.
      self.steamLaunchCancellation=nil;self.steamLaunchContinuation=nil
      if let dialog=self.steamAccountDialog{self.dismissDialog(dialog)}
      self.steamAccountDialog=nil;self.steamAccountView=nil
      self.cancelSteamGamePreparation()
      if self.session?.running==true{
        // The session owns cleanup once its keeper has started.
        self.cancelledLaunch=launchID
        self.finishLaunchSplash(animatedChrome:false)
        self.session.quit(origin:.launchCancelled)
        return
      }
      self.finishLaunchSplash(animatedChrome:false)
      self.canvas.message=""
    }
    splash.onRetry = {[weak self,weak splash] in
      guard let self,let splash,!callbackBusy,self.launchSplashID==launchID,self.state.activeProfile==profile else{return}
      callbackBusy=true;defer{callbackBusy=false}
      self.pendingLaunch=nil
      // Retire the old auth continuation before cancelling its backend. It must
      // not tear down the real banner that the new launch will keep using.
      self.steamLaunchCancellation=nil;self.steamLaunchContinuation=nil
      if let dialog=self.steamAccountDialog{self.dismissDialog(dialog)}
      self.steamAccountDialog=nil;self.steamAccountView=nil
      self.cancelSteamGamePreparation()
      guard let current=self.state.games.first(where:{$0.id==game.id}),let selected=self.state.configured(current).variants.first(where:{$0.id==variant.id})else{return}
      splash.prepareRetry()
      self.launchGame(self.state.configured(current),variant:selected)
    }
    if game.store == .steam {
      requestSteamGameDetails(gameID:game.storeID){[weak self,weak splash] _ in
        guard let self,let splash,self.launchSplashID==launchID,
          let fresh=self.state.games.first(where:{$0.id==game.id}) else{return}
        splash.update(game:self.state.configured(fresh))
      }
    }
  }
  @MainActor func suspendLaunchSplashForAccount(){launchSplash?.removeFromSuperview()}
  @MainActor func resumeLaunchSplash(){
    guard let splash=launchSplash,!splash.backgroundPreparation,let parent=window?.contentView?.interfaceStage() else{return}
    splash.frame=parent.bounds;splash.autoresizingMask=[.width,.height]
    if splash.superview !== parent{parent.addSubview(splash,positioned:.above,relativeTo:nil)}
    window.makeFirstResponder(splash)
  }
  @MainActor func finishLaunchSplash(animatedChrome:Bool=true){
    if let returnID=launcherReturnID,pendingLaunch==returnID{pendingLaunch=nil}
    launcherReturnID=nil
    let restoring=session?.running != true,current=launchSplash
    // Clear ownership before finishing: a cancelled reverse may synchronously
    // call its completion, which must not tear down a newer/current splash.
    launchSplash=nil;launchSplashID=nil
    canvas?.loadingGameID = nil
    displayLibraryProbe?.finishLaunchMotion()
    current?.finish(restoringHero:restoring)
    if current?.backgroundPreparation != true {
      canvas?.finishLaunchChrome(restoring:restoring,animated:restoring && animatedChrome)
    }
    displayLibraryProbe?.scheduleLibraryRefresh()
    updateControllerFocus()
    if restoring, pendingLaunch == nil, displayRoutingDeferred {
      DispatchQueue.main.async { [weak self] in
        if let self, self.displayRoutingDeferred { self.applyDisplayRouting() }
      }
    }
  }

  /// Unhosted games own their own window and cannot report a Ready frame.
  @MainActor func beginPreparedGameLaunch() {
    guard hostedPresentation?.active != true || !session.keepsLauncherWindow else { return }
    commitGameLaunchToForeground(hosted: false)
    retireGameLaunchCover()
    canvas.releaseGraphics()
    window.orderOut(nil)
    window.contentView = nil
  }

  @MainActor func commitGameLaunchToForeground(hosted: Bool = true) {
    webApps.interruptForGameHandoff()
    if hosted && displayLibraryProbe?.directLibrary != true {
      ensureReadyLaunchFullscreen()
    }
    displayLibraryProbe?.setGameSessionActive(true)
    LaunchMemory.shared.started()
    readyDownloads?.setGameplayActive(true, pauseDownloads: state.downloadsPauseForGameEnabled)
    setSteamMaintenanceSuspended(true)
  }

  @MainActor func retireGameLaunchCover() {
    webApps.dismissForGameHandoff()
    readySocialAssets?.setActive(false)
    readySocialView = nil
    // Keep the current Settings or WebKit pixels available for the fade.
    // Closing a page here must not trigger its normal trip back through Home.
    let notices = (pages.detachForSession() + dialogs.detachForSession()).filter { !$0.isEmpty }
    canvas.artworkCache.beginGameplay()
    for notice in notices where !backgroundNotices.contains(notice) { backgroundNotices.append(notice) }
    if backgroundNotices.count > 8 { backgroundNotices = Array(backgroundNotices.suffix(8)) }
    canvas.section = .library
  }
}

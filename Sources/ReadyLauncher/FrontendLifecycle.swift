// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore
import QuartzCore

extension AppDelegate {
  func restoreLauncher(_ message: String) {
    MainActor.assumeIsolated {
      guard session?.running != true else{return}
      if let identity=activeGameSession,identity.profile != state.activeProfile{
        invalidateStaleGameClose();return
      }
      if let closing=gameCloseState{
        guard activeGameSession==closing.identity,closing.identity.profile==state.activeProfile else{invalidateStaleGameClose();return}
        if closing.preservesInterface{beginGameCloseLibraryTransition(message:message,identity:closing.identity);return}
      }
      // Cleanup may have left the original loading page mounted (for example
      // during prefix setup). Reverse that exact hero before replacing pages.
      hostedPresentation?.stop();hostedPresentation=nil
      if let destination=launchReturnGame,destination.profile==state.activeProfile,
        reverseCancelledLoadingHero(gameID:destination.id,profile:destination.profile){launchReturnGame=nil;return}
      let destination=launchReturnGame;launchReturnGame=nil
      let exitingGame=activeGameSession?.gameID
      activeGameSession=nil;gameCloseState=nil
      resetGameSessionUIAfterExit(gameID:exitingGame)
      finishLaunchSplash(animatedChrome:false)
      // Session cleanup has stopped the producer. No game surface or old detail
      // view is retained to manufacture the return animation.
      hostedPresentation?.stop();hostedPresentation=nil
      canvas.message=backgroundNotices.isEmpty ? message:message+loc(" · Nuove notifiche in Libreria → Notifiche")
      if let destination,destination.profile==state.activeProfile,
         let stored=state.games.first(where:{$0.id==destination.id}),
         stored.profileIDs==nil || stored.profileIDs!.contains(destination.profile){
        restoreGameDetailAfterSession(game:state.configured(stored),profile:destination.profile)
        return
      }
      window.contentView=canvas;canvas.state=state;canvas.resumeGraphics()
      restoreLibraryArtworkAfterSession(priorityGameID:exitingGame);window.makeFirstResponder(canvas)
      canvas.renderDisplayTick();window.makeKeyAndOrderFront(nil)
      NSApp.activate(ignoringOtherApps:true);canvas.refresh();dialogs.attach()
    }
  }

  @MainActor private func reverseCancelledLoadingHero(gameID:String,profile:UUID)->Bool{
    guard let splash=launchSplash,splash.gameID==gameID,splash.window===window,
      let detail=gameDetailView,gameDetailID==gameID,pages.isDisplayingContent(detail)else{return false}
    let returnID=UUID();launcherReturnID=returnID;pendingLaunch=returnID
    let accepted=splash.reverseHero(onStart:{[weak self]start,duration in
      guard let self,self.launcherReturnID==returnID else{return};self.canvas.beginReturnChromeMotion(start:start,duration:duration)
      self.displayLibraryProbe?.beginLaunchMotion(gameID:gameID,duration:duration,returning:true)
    },completion:{[weak self,weak detail]valid in
      guard let self,self.launcherReturnID==returnID else{return}
      self.activeGameSession=nil;self.finishGameDetailReturn(returnID:returnID,profile:profile,detail:valid ? detail:nil)
    })
    if !accepted{if pendingLaunch==returnID{pendingLaunch=nil};launcherReturnID=nil}
    return accepted
  }

  @MainActor private func restoreGameDetailAfterSession(game:Game,profile:UUID){
    let returnID=UUID();launcherReturnID=returnID;pendingLaunch=returnID
    CATransaction.begin();CATransaction.setDisableActions(true)
    window.contentView=canvas;canvas.resumeGraphics();canvas.prepareReturnChrome()
    CATransaction.commit()
    // Reload only this game's indexed detail artwork. This never retains an
    // image during gameplay and does not wait for uncached network artwork.
    canvas.artworkCache.restoreFirstViewport(games:[game],roles:[.banner,.icon]){[weak self]in
      MainActor.assumeIsolated{
        guard let self,self.launcherReturnID==returnID else{return}
        guard self.pendingLaunch==returnID,self.state.activeProfile==profile,
              self.session?.running != true else{
          self.finishLaunchSplash(animatedChrome:false)
          return
        }
        // showGameDetails guards pending launches. Temporarily lift the gate
        // only within this synchronous stack, then keep it until completion.
        self.pendingLaunch=nil;self.showGameDetails(id:game.id);self.pendingLaunch=returnID
        self.pages.layoutCurrentNow();self.gameDetailView?.layoutSubtreeIfNeeded()
        guard let detail=self.gameDetailView,self.gameDetailID==game.id,
              self.pages.isDisplayingContent(detail),detail.window===self.window else{
          self.finishGameDetailReturn(returnID:returnID,profile:profile,detail:nil)
          return
        }
        guard detail.artworkSnapshot.hasImage,
              let lease=detail.beginHeroLaunch(in:self.canvas,isCurrent:{[weak self,weak detail]in
                guard let self,let detail else{return false}
                return self.launcherReturnID==returnID && self.state.activeProfile==profile
                  && self.session?.running != true && self.gameDetailView===detail
                  && self.pages.isDisplayingContent(detail)
              })else{
          // An absent indexed banner/icon returns to the ordinary detail. Do
          // not animate a placeholder and replace it with an unrelated image.
          self.finishGameDetailReturn(returnID:returnID,profile:profile,detail:detail)
          return
        }
        let splash=GameLaunchSplash(game:game,heroLease:lease,profileID:profile)
        self.launchSplash=splash;self.launchSplashID=returnID;self.resumeLaunchSplash()
        splash.onCancel=nil;splash.onRetry=nil
        let reversing=splash.beginHeroReturn(onStart:{[weak self]start,duration in
          guard let self,self.launcherReturnID==returnID else{return}
          self.canvas.beginReturnChromeMotion(start:start,duration:duration)
          self.displayLibraryProbe?.showDetail(gameID:game.id)
          self.displayLibraryProbe?.beginLaunchMotion(gameID:game.id,duration:duration,returning:true)
        },completion:{[weak self,weak detail]restored in
          guard let self,self.launcherReturnID==returnID else{return}
          self.finishGameDetailReturn(returnID:returnID,profile:profile,detail:restored ? detail:nil)
        })
        if !reversing{self.finishGameDetailReturn(returnID:returnID,profile:profile,detail:detail)}
        self.canvas.renderDisplayTick();self.window.makeKeyAndOrderFront(nil)
        NSApp.activate(ignoringOtherApps:true)
      }
    }
  }

  @MainActor private func finishGameDetailReturn(returnID:UUID,profile:UUID,detail:GameDetailView?){
    guard launcherReturnID==returnID else{return}
    finishLaunchSplash(animatedChrome:false)
    guard state.activeProfile==profile,session?.running != true else{return}
    if let detail,gameDetailView===detail,pages.isDisplayingContent(detail){window.makeFirstResponder(detail)}
    else if !pages.isPresenting{window.makeFirstResponder(canvas)}
    // A missing-artwork fallback can finish inside the detail cache callback.
    // Its restoreFirstViewport completion must unwind before the next card
    // restore claims the cache's single in-flight return slot.
    launcherReturnID=returnID
    DispatchQueue.main.async{[weak self]in
      MainActor.assumeIsolated{
        guard let self,self.launcherReturnID==returnID else{return}
        self.launcherReturnID=nil
        guard self.state.activeProfile==profile,self.session?.running != true,
              self.pendingLaunch==nil,self.launchSplashID==nil else{return}
        self.restoreLibraryArtworkAfterSession()
      }
    }
    canvas.refresh();canvas.renderDisplayTick()
    window.makeKeyAndOrderFront(nil);NSApp.activate(ignoringOtherApps:true);dialogs.attach()
  }

  @MainActor private func resetGameSessionUIAfterExit(gameID:String?){
    pageNavigationTransition=true;pages.cancelCurrent();_=pages.detachForSession();pageNavigationTransition=false
    gameSessionPage?.finish();gameSessionPage=nil;gameDetailView=nil;gameDetailID=nil
    canvas.gameInterfaceMode=false;canvas.currentGameID=nil;canvas.currentGameName=nil
    canvas.section = .library;canvas.pageTitle=nil;canvas.filter=nil
    if let gameID{canvas.runningGames.removeAll{$0.id==gameID}}else{canvas.runningGames=[]}
    canvas.interactionEnabled = !gameCloseActive
  }

  @MainActor private func invalidateStaleGameClose(){
    let old=gameCloseState?.identity ?? activeGameSession
    gameCloseState=nil
    if activeGameSession==old || activeGameSession?.profile != state.activeProfile{
      activeGameSession=nil
      if let old{canvas.runningGames.removeAll{$0.id==old.gameID};if canvas.currentGameID==old.gameID{canvas.currentGameID=nil;canvas.currentGameName=nil;canvas.gameInterfaceMode=false}}
      if launchReturnGame?.profile != state.activeProfile{launchReturnGame=nil}
      CATransaction.begin();CATransaction.setDisableActions(true);canvas.layer?.removeAllAnimations();canvas.alphaValue=1;canvas.interactionEnabled=true;CATransaction.commit()
    }
    if let page=gameSessionPage,!pages.isDisplayingContent(page){page.finish();gameSessionPage=nil}
  }

  @MainActor private func currentGameClose(_ identity:ReadyGameSessionIdentity)->Bool{
    gameCloseState?.identity==identity && activeGameSession==identity && state.activeProfile==identity.profile && session?.running != true && pendingLaunch==nil
  }
  @MainActor private func beginGameCloseLibraryTransition(message:String,identity:ReadyGameSessionIdentity){
    guard currentGameClose(identity),gameCloseState?.phase == .waitingForExit else{return}
    finishLaunchSplash(animatedChrome:false);hostedPresentation?.stop();hostedPresentation=nil
    // Keep the named game page and dock icon visible during bounded disk reads.
    // Only the already cached first viewport is warmed; no catalog/network wait.
    gameCloseState?.phase = .warmingLibrary;canvas.interactionEnabled=false
    warmLibraryArtworkAfterSession(priorityGameID:identity.gameID){[weak self]in
      guard let self,self.currentGameClose(identity),self.gameCloseState?.phase == .warmingLibrary else{return}
      self.gameCloseState?.phase = .fadingOut
      NSAnimationContext.runAnimationGroup({context in context.duration=0.15;context.timingFunction=CAMediaTimingFunction(name:.easeInEaseOut);self.canvas.animator().alphaValue=0},completionHandler:{[weak self]in
        MainActor.assumeIsolated{
          guard let self,self.currentGameClose(identity),self.gameCloseState?.phase == .fadingOut else{return}
          self.gameCloseState?.phase = .restoringLibrary
          self.resetGameSessionUIAfterExit(gameID:identity.gameID);self.canvas.interactionEnabled=false
          self.canvas.alphaValue=0;self.window.contentView=self.canvas;self.canvas.state=self.state;self.canvas.resumeGraphics()
          self.canvas.message=self.backgroundNotices.isEmpty ? message:message+loc(" · Nuove notifiche in Libreria → Notifiche")
          self.canvas.restoreVisibleLibrary{[weak self]in
            guard let self,self.currentGameClose(identity),self.gameCloseState?.phase == .restoringLibrary else{return}
            self.setSteamMaintenanceSuspended(false);self.canvas.renderDisplayTick();self.gameCloseState?.phase = .fadingIn
            NSAnimationContext.runAnimationGroup({context in context.duration=0.18;context.timingFunction=CAMediaTimingFunction(name:.easeInEaseOut);self.canvas.animator().alphaValue=1},completionHandler:{[weak self]in
              MainActor.assumeIsolated{
                guard let self,self.currentGameClose(identity),self.gameCloseState?.phase == .fadingIn else{return}
                self.activeGameSession=nil;self.gameCloseState=nil;self.canvas.alphaValue=1;self.canvas.interactionEnabled=true
                self.window.makeFirstResponder(self.canvas);self.dialogs.attach()
                if NSApp.isActive,self.window.isKeyWindow{self.window.makeKeyAndOrderFront(nil)}
              }
            })
          }
        }
      })
    }
  }

  @MainActor private func warmLibraryArtworkAfterSession(priorityGameID:String?=nil,completion:@escaping()->Void){
    var seen=Set<String>()
    let priority=priorityGameID.flatMap{id in state.games.first{$0.id==id}}.map{[state.configured($0)]} ?? []
    let games=(priority+canvas.gameplayViewportGames+Array(canvas.visibleGames.prefix(12))).filter{seen.insert($0.id).inserted}
    let profile=state.activeProfile,generation=activeGameSession?.generation
    canvas.artworkCache.restoreFirstViewport(games:games){[weak self]in
      guard let self,self.session?.running != true,self.state.activeProfile==profile,
        self.activeGameSession?.generation==generation,self.pendingLaunch==nil else{return}
      completion()
    }
  }
  @MainActor func restoreLibraryArtworkAfterSession(priorityGameID:String?=nil,completion:(()->Void)?=nil){
    let profile=state.activeProfile,generation=activeGameSession?.generation
    warmLibraryArtworkAfterSession(priorityGameID:priorityGameID){[weak self]in
      guard let self else{return}
      self.canvas.restoreVisibleLibrary{[weak self]in
        guard let self,self.session?.running != true,self.state.activeProfile==profile,
          self.activeGameSession?.generation==generation,self.pendingLaunch==nil else{return}
        self.setSteamMaintenanceSuspended(false);completion?()
      }
    }
  }

  /// Runs the real frontend/keeper/native-session lifecycle, without accounts or
  /// synthesized UI input. Logical window/resource state is not a visual/direct-display proof.
  func runBackgroundErrorProbe() {
    guard
      FileManager.default.fileExists(
        atPath: paths.root.appendingPathComponent(".ready-frontend-probe").path)
    else {
      FileHandle.standardError.write(Data("A marked synthetic --data-root is required.\n".utf8))
      NSApp.terminate(nil)
      return
    }
    var checks = [String: Bool]()
    window.makeKeyAndOrderFront(nil)
    canvas.refresh()
    canvas.renderDisplayTick()
    checks["initialCanvasAllocated"] = canvas.allocatedTextureBytes > 0
    // Exercise the new defensive teardown with an active internal panel and a
    // queued panel, not merely NSApp.modalWindow (which is intentionally nil).
    presentDialog(
      title: "Synthetic panel", message: "Retained as a notification during play",
      content: NSView(frame: NSRect(x: 0, y: 0, width: 120, height: 60)),
      actions: [.init("Chiudi", role: .cancel)]
    ) { _ in }
    dialogs.present(
      title: "Synthetic queued panel", message: "Queued notification during play",
      content:nil,
      actions: [.init("Chiudi", role: .cancel)]
    ) { _ in }
    checks["internalPanelPresentBeforeLaunch"] = dialogs.isPresenting && pages.isPresenting
    var started = false
    session.onFinish = { [weak self] message, _ in
      guard let self else { return }
      self.restoreLauncher(message)
      checks["realSessionStarted"] = started
      let graphics=self.canvas.graphicsRestoreSnapshot
      checks["returnRestoresCanvas"] = !graphics.suspended && (graphics.cpuChromeVisible || graphics.rendererReady)
      checks["returnRestoresWindowContent"] = self.window.contentView === self.canvas
      checks["returnRestoresKeyboardFocus"] = self.window.firstResponder === self.canvas
      checks["notificationRemainsAccessible"] = self.backgroundNotices.count == 3
      checks["interfaceCommandsRestoredAfterGame"] = self.validateMenuItem(
        NSMenuItem(title: "Settings", action: #selector(AppDelegate.settings), keyEquivalent: ""))
      let report: [String: Any] = [
        "passed": checks.values.allSatisfy { $0 }, "checks": checks,
        "scope":
          "actual AppDelegate + MetalCanvas + SessionManager + native keeper; logical resource/window state, no visual input or real game",
        "directToDisplayVerified": false, "visualVerificationPerformed": false,
      ]
      if let bytes = try? JSONSerialization.data(
        withJSONObject: report, options: [.sortedKeys, .prettyPrinted])
      {
        FileHandle.standardOutput.write(bytes)
      }
      NSApp.terminate(nil)
    }
    let variant = GameVariant(
      id: "native", platform: .macOS, architecture: .arm64,
      executable: "/bin/sleep", arguments: ["2"], installed: true)
    let game = Game(
      id: "frontend-lifecycle-probe", store: .local, storeID: "probe", title: "Synthetic session",
      variants: [variant])
    session.start(game: game, variant: variant, profile: state.activeProfile) {
      [weak self] result in
      guard let self else { return }
      switch result {
      case .success:
        started = true
        self.showError(LauncherError.failed("Synthetic background store failure"))
        checks["errorDoesNotCreateModal"] = NSApp.modalWindow == nil && !self.dialogs.isPresenting
        checks["activeAndQueuedPanelsDetachedDuringGame"] = !self.dialogs.isPresenting && !self.pages.isPresenting
        checks["errorDoesNotShowLauncher"] = !self.window.isVisible
        checks["errorDoesNotRestoreGPUTexture"] = self.canvas.allocatedTextureBytes == 0
        checks["errorIsDeferred"] = self.backgroundNotices.count == 3
        checks["interfaceCommandsDisabledDuringGame"] = !self.validateMenuItem(
          NSMenuItem(title: "Settings", action: #selector(AppDelegate.settings), keyEquivalent: ""))
      case .failure:
        FileHandle.standardError.write(Data("Synthetic session startup failed.\n".utf8))
        NSApp.terminate(nil)
      }
    }
  }
}

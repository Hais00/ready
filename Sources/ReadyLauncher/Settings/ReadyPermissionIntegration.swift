// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore

extension AppDelegate {
  @MainActor func showPermissionSettings(){
    guard onboarding == nil else { return }
    guard !maintenanceInProgress,pendingLaunch==nil else{return}
    beginSettingsSection(.privacy)
    let coordinator = permissionCoordinator
    coordinator.includeOptional = true
    coordinator.refresh()
    let view = ReadyPermissionView(coordinator:coordinator,startup:false)
    let properLaunch=ReadySystemPermissions.selfResponsible() != false
    permissionView=view
    view.canRequest={[weak self]in guard let self else{return false};return properLaunch && self.session?.running != true && self.pendingLaunch==nil && !self.maintenanceInProgress}
    view.requestBlockReason={properLaunch ? nil:loc("Apri Ready dal Finder o con Scripts/launch_ready.py prima di autorizzarla: questo avvio risulta attribuito a un’altra app.")}
    let finish:()->Void={[weak self]in
      guard let self else{return}
      coordinator.includeOptional = false
      coordinator.cancel()
      // A section change has already detached the view. Only the explicit
      // return-to-library button or first-run setup should take over navigation.
      let explicitReturn = self.permissionPageID.map(self.pages.isShowing) == true
      if let id=self.permissionPageID{self.pages.dismiss(id)}
      self.permissionPageID=nil;self.permissionView=nil;self.permissionRefreshTimer?.invalidate();self.permissionRefreshTimer=nil
      if explicitReturn { self.navigateToLibrary(preservingSelection:true) }
    }
    view.onContinue=finish
    coordinator.changed={[weak self,weak view]in
      guard let self,let view,self.pages.isDisplayingContent(view)else{return};view.update()
    }
    permissionPageID=pages.present(title:loc("Privacy e permessi"),
      message:loc("Puoi autorizzare Ready prima di avviare i giochi. I processi attribuiti a Ready possono riutilizzare i consensi; firma e sandbox di ogni gioco mantengono le proprie regole."),
      content:view,actions:[],onCancel:finish){_ in}
    if permissionActivationObserver==nil{
      permissionActivationObserver=NotificationCenter.default.addObserver(forName:NSApplication.didBecomeActiveNotification,object:nil,queue:.main){[weak self]_ in
        MainActor.assumeIsolated{
          guard let self,let view=self.permissionView,self.pages.isDisplayingContent(view)else{return}
          self.permissionCoordinator.refresh()
          if view.canRequest() { self.permissionCoordinator.recheckNetwork() }
        }
      }
    }
    permissionRefreshTimer?.invalidate()
    permissionRefreshTimer=Timer.scheduledTimer(withTimeInterval:1,repeats:true){[weak self,weak view]timer in
      MainActor.assumeIsolated{
        guard let self,let view,self.pages.isDisplayingContent(view)else{timer.invalidate();return}
        if NSApp.isActive,self.permissionCoordinator.requesting==nil{self.permissionCoordinator.refresh()}
      }
    }
    coordinator.refresh();view.update()
  }
  @MainActor func completeNormalStartupAfterPrivacy(externalDisplay: Bool = false){
    guard onboarding == nil, !normalStartupCompleted else{return};normalStartupCompleted=true
    let args=CommandLine.arguments
    if !externalDisplay, args.contains("--fullscreen"){ensureReadyLaunchFullscreen()}
    #if DEBUG
    if !externalDisplay, let index = args.firstIndex(of: "--exercise-linux-apple-requests") {
      guard args.contains("--data-root"), args.contains("--skip-permission-setup"),
            args.indices.contains(index + 1), let data = try? Data(contentsOf: URL(fileURLWithPath: args[index + 1])),
            let plans = try? JSONSerialization.jsonObject(with: data) as? [[String: Any]], !plans.isEmpty else {
        NSApp.terminate(nil)
        return
      }
      exerciseLinuxApple(plans[...])
      return
    }
    #endif
    controlPopover.prepareWiFi()
    controlPopover.prepareBluetooth()
    if steamNetwork == nil {
      refreshLocal()
      configureSteamNetwork()
    }
    startLibraryWatcher()
    #if DEBUG
    if !externalDisplay, let index = args.firstIndex(of: "--exercise-linux-guest-view") {
      if args.contains("--quit-linux-fixture-on-eof") {
        DispatchQueue.global(qos: .utility).async {
          _ = try? FileHandle.standardInput.readToEnd()
          DispatchQueue.main.async { NSApp.terminate(nil) }
        }
      }
      guard args.contains("--data-root"), args.indices.contains(index + 2),
            args[index + 1].hasPrefix("/"), args[index + 2].hasPrefix("/") else {
        showError(LauncherError.invalid(loc("La prova della finestra Linux richiede una radice dati, un socket privato e il percorso del guest host.")))
        return
      }
      do {
        let placement = HostedWindowPlacement(window: window)
        let windowNumber = window.windowNumber
        let sockets = URL(fileURLWithPath: args[index + 1])
        let presentation = HostedGamePresentationController(window: window, canvas: canvas, placement: placement,
          onFirstFrame: { [weak self] in
            DispatchQueue.main.async {
              guard let self, let controller = self.hostedPresentation, let session = self.session else { return }
              let fixture = SessionManager.LinuxPresentation(
                sockets: sockets, overlay: controller.presentationOverlay, releaseResidentFrames: {}, stop: {})
              session.exerciseLinuxPresentationControls(fixture) {
                controller.exerciseLinuxGuestOverlay(windowNumber: windowNumber, session: session)
              }
            }
          })
        try presentation.prepareLinuxGuest(socketDirectory: sockets,
                                           guestHost: URL(fileURLWithPath: args[index + 2]),
                                           requireGameFrame: args.contains("--exercise-linux-d3d11"))
        hostedWindowPlacement = placement
        hostedPresentation = presentation
      } catch { showError(error) }
      return
    }
    #endif
    startOpenPCISetup()
    guard let index = args.firstIndex(of: "--launch-installed-game"), args.indices.contains(index + 1) else { return }
    let profile = state.activeProfile
    let gameID = args[index + 1]
    let launch = { [weak self] in
      guard let self, self.state.activeProfile == profile,
            self.pendingLaunch == nil, !self.session.running else { return }
      guard let stored = self.state.games.first(where: { $0.id == gameID }),
            stored.profileIDs?.contains(profile) != false else {
        self.showError(LauncherError.unavailable(loc("Il gioco richiesto non è nella libreria del profilo.")))
        return
      }
      let game = self.state.configured(stored)
      guard let variant = game.currentVariant, variant.installed else {
        self.showError(LauncherError.unavailable(loc("La versione selezionata non è installata.")))
        return
      }
      self.launchGame(game, variant: variant)
      if externalDisplay {
        self.displayLibraryProbe?.installedLaunchGeneration = self.pendingLaunch ?? self.activeGameSession?.generation
      }
    }
    if externalDisplay {
      displayLibraryProbe?.whenResidentLibraryReady(launch)
    } else {
      DispatchQueue.main.async { launch() }
    }
  }
}

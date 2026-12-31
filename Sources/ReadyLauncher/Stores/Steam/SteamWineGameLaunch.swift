// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore

@MainActor private final class SteamWineAuthorizationHolder {
  var authorization:SteamGameAuthorization?
  func cancel(){authorization?.cancel();authorization=nil}
}

extension AppDelegate {
  @MainActor private func steamWinePreparationMessage(_ message:String) {
    canvas?.message=launchSplash != nil ? loc("Caricamento"):message
    if session?.running != true {canvas?.refresh()}
  }
  @MainActor func cancelSteamWineGamePreparation() {
    guard session?.running != true else{return}
    let previous=steamWinePreparation;steamWinePreparation=nil;previous?.cancel()
  }
  /// Authentication belongs to the shared profile client; this method never
  /// creates a second platform-specific login or consumes a grant before boot.
  @MainActor func prepareSteamWineGame(_ game:Game,variant:GameVariant,profile:UUID,launchID:UUID,
      ready:@escaping(SteamWineGamePreparing)->Void) {
    guard pendingLaunch==launchID,state.activeProfile==profile,game.store == .steam,variant.platform == .windows else{return}
    if let closing=steamWinePreparation {
      steamWinePreparation=nil
      closing.stop{[weak self]in guard let self,self.pendingLaunch==launchID,self.state.activeProfile==profile else{return};self.prepareSteamWineGame(game,variant:variant,profile:profile,launchID:launchID,ready:ready)}
      return
    }
    if steamNetwork==nil{configureSteamNetwork()}
    guard let network=steamNetwork else {
      pendingLaunch=nil;steamPreparationID=nil
      showError(LauncherError.unavailable(loc("Il servizio Steam centrale non è disponibile.")));return
    }
    guard steamAccountReady(network)else {
      steamPreparationID=launchID;steamWinePreparationMessage(loc("Attesa dell’accesso Steam…"))
      steamLaunchContinuation={[weak self]in self?.prepareSteamWineGame(game,variant:variant,profile:profile,launchID:launchID,ready:ready)}
      steamLaunchCancellation={[weak self]in
        guard let self,self.pendingLaunch==launchID else{return};self.pendingLaunch=nil;self.steamPreparationID=nil;self.finishLaunchSplash()
      }
      showSteamAccount();return
    }
    steamPreparationID=launchID;steamWinePreparationMessage(loc("Preparazione della sessione Steam Windows…"))
    residentServices.windowsGame(game,variant:variant){[weak self] result in
      guard let self,self.pendingLaunch==launchID,self.state.activeProfile==profile else {
        if case .success(let preparation)=result{preparation.cancel()};return
      }
      self.steamPreparationID=nil
      switch result {
      case .failure(let error):
        self.pendingLaunch=nil;self.showError(error)
      case .success(let preparation):
        let diagnostics = SteamWinePreparationDiagnostics(root: self.paths.root)
        preparation.onDiagnostic = { diagnostics?.record($0) }
        self.steamWinePreparation=preparation;ready(preparation)
      }
    }
  }
}

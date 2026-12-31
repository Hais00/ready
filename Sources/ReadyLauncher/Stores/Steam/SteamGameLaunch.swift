// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore

extension AppDelegate {
  @MainActor private func steamPreparationMessage(_ message:String) {
    canvas?.message=launchSplash != nil ? loc("Caricamento"):message
    // A background terminal callback must not recreate GPU work during play.
    if session?.running != true{canvas?.refresh()}
  }
  @MainActor private func nativeSteamPreparationFailureMessage(_ failure:SteamNativeGameSession.Failure,stopOrigin:String?=nil)->String {
    switch failure {
    case .stopped,.invalidated:return stopOrigin=="account_session_changed"
      ? loc("Preparazione Steam interrotta: la sessione dell’account è cambiata."):loc("Preparazione Steam interrotta.")
    case .grantUnavailable:return loc("L’autorizzazione locale non è più valida. Ripeti la preparazione del gioco.")
    case .unsupportedArchitecture:return loc("I componenti Steam selezionati non includono l’architettura di questo gioco macOS.")
    case .incompatibleSignature:return loc("La firma o l’isolamento di questa app non consente il collegamento Steam selezionato.")
    case .invalidSDK:return loc("L’SDK Steam non corrisponde all’installazione del gioco selezionata.")
    case .invalidGame,.invalidVariant,.invalidExecutable:return loc("Il gioco o la variante selezionata sono cambiati. Selezionali di nuovo.")
    case .invalidStateRoot:return loc("La cartella privata Steam di questo profilo non è disponibile.")
    case .hostSetupFailed:return loc("Non è stato possibile avviare il processo Steam nativo.")
    case .startupFailed:return loc("Il backend Steam nativo non ha completato l’avvio.")
    case .healthUnavailable,.alreadyHandedOff:return loc("Il collegamento alla sessione Steam non è disponibile.")
    }
  }
  @MainActor private func closeSteamPreparationHost(_ closing:SteamNativeGameSession) {
    closing.stop{[weak self,weak closing]in
      guard let self,let closing,self.steamNativeGame===closing else{return}
      // A newer preparation owns a cleanup waiter and must resume itself.
      guard self.steamPreparationID==nil else{return}
      self.steamNativeGame=nil
    }
  }
  @MainActor func cancelSteamGamePreparation() {
    cancelGameCloudLaunch()
    cancelSteamWineGamePreparation()
    let ownedPreparation = steamPreparationID != nil || steamLaunchContinuation != nil || steamGameAuthorization != nil || steamNativeGame != nil
    steamPreparationID = nil
    if ownedPreparation, session?.running != true {
      pendingLaunch = nil
      steamPreparationMessage(loc("Preparazione Steam annullata."))
    }
    steamLaunchContinuation = nil
    let cancelled = steamLaunchCancellation; steamLaunchCancellation = nil
    steamGameAuthorization?.cancel(); steamGameAuthorization = nil
    if session?.running != true,let closing=steamNativeGame{closeSteamPreparationHost(closing)}
    cancelled?()
  }
  @MainActor func steamAccountReady(_ network: any ReadySteamSessionHandling) -> Bool {
    network.accountReadyForGame()
  }
  @MainActor func prepareSteamGame(_ game:Game,variant:GameVariant,profile:UUID,launchID:UUID,
    ready:@escaping(SteamNativeGameSession)->Void) {
    guard pendingLaunch==launchID,state.activeProfile==profile,variant.platform == .macOS else{return}
    if steamNetwork==nil{configureSteamNetwork()}
    guard let network=steamNetwork else{pendingLaunch=nil;steamPreparationID=nil;showError(LauncherError.unavailable(loc("Servizio Steam non disponibile.")));return}
    guard steamAccountReady(network)else {
      steamPreparationID=launchID
      steamLaunchContinuation={[weak self]in self?.prepareSteamGame(game,variant:variant,profile:profile,launchID:launchID,ready:ready)}
      steamLaunchCancellation={[weak self]in guard let self,self.pendingLaunch==launchID else{return};self.pendingLaunch=nil;self.steamPreparationID=nil;self.finishLaunchSplash()}
      showSteamAccount();return
    }
    steamPreparationID=launchID;steamPreparationMessage(loc("Preparazione della sessione Steam…"))
    residentServices.nativeGame(game,variant:variant){[weak self] result in
      guard let self,self.pendingLaunch==launchID,self.state.activeProfile==profile else {
        if case .success(let lease)=result{lease.stop()};return
      }
      self.steamPreparationID=nil
      switch result {
      case .success(let lease):self.steamNativeGame=lease;ready(lease)
      case .failure(let error):
        self.pendingLaunch=nil
        if let failure=error as?SteamNativeGameSession.Failure {
          self.showError(LauncherError.unavailable(self.nativeSteamPreparationFailureMessage(failure)))
        }else{self.showError(error)}
      }
    }
  }
}

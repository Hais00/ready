// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import LauncherCore

extension AppDelegate {
  /// The Mac window can be ready before the Epic session. Resume through
  /// launchGame so the library lease, chosen executable and account are
  /// checked again, just as on a manual launch.
  @MainActor
  func waitForEpicLaunchCheck(game: Game, variant: GameVariant, profile: UUID, launchID: UUID) -> Bool {
    guard let network = epicNetwork, network.profile == profile,
          let check = network.connectionCheck else { return false }
    if ProcessInfo.processInfo.environment["READY_EPIC_VERIFY"] == "1" {
      FileHandle.standardError.write(Data("READY_EPIC_LAUNCH waiting_for_session=1\n".utf8))
    }
    check.whenFinished { [weak self, weak network] outcome in
      guard let self, self.pendingLaunch == launchID else { return }
      self.pendingLaunch = nil
      let measured = self.displayLibraryProbe?.installedLaunchGeneration == launchID
      if measured { self.displayLibraryProbe?.installedLaunchGeneration = nil }
      guard self.state.activeProfile == profile, let network, self.epicNetwork === network,
            outcome != .cancelled else {
        if self.launchSplashID == launchID { self.finishLaunchSplash() }
        return
      }
      guard case .verified(let generation) = outcome, network.generation == generation,
            network.state.online, !network.state.steamID.isEmpty else {
        self.showLaunchFailure(LauncherError.unavailable(loc("Accedi a Epic Games con il profilo attivo prima di avviare il gioco.")), gameID: game.id)
        return
      }
      guard let stored = self.state.games.first(where: { $0.id == game.id && $0.store == .epic }),
            stored.profileIDs?.contains(profile) != false else {
        self.showLaunchFailure(LauncherError.unavailable(loc("Il gioco richiesto non è nella libreria del profilo.")), gameID: game.id)
        return
      }
      let current = self.state.configured(stored)
      guard current.variants.contains(variant), variant.installed else {
        self.showLaunchFailure(LauncherError.unavailable(loc("La versione del gioco è cambiata durante la verifica di Epic.")), gameID: game.id)
        return
      }
      self.launchSplash?.prepareRetry()
      self.launchGame(current, variant: variant)
      if measured {
        self.displayLibraryProbe?.installedLaunchGeneration = self.pendingLaunch ?? self.activeGameSession?.generation
      }
      if self.launchSplashID == launchID, self.pendingLaunch == nil { self.finishLaunchSplash() }
    }
    return true
  }

  /// True when the launch waits for Epic's answer about the installed build, or stops
  /// because an update is required. It resumes through launchGame, like the session check.
  @MainActor
  func waitForEpicVersion(game: Game, variant: GameVariant, profile: UUID, launchID: UUID) -> Bool {
    // Versions are compared only through the native Epic engine.
    guard let updates = epicUpdates, updates.available else { return false }
    switch updates.launchCheck(game: game, variant: variant) {
    case .current?, .unverified?: return false
    case .outdated?, nil: break
    }
    canvas.showStatus(loc("Verifica degli aggiornamenti di %1$@ su Epic Games…", game.title))
    updates.verifyForLaunch(game: game, variant: variant) { [weak self] result in
      guard let self, self.pendingLaunch == launchID else { return }
      self.pendingLaunch = nil
      let measured = self.displayLibraryProbe?.installedLaunchGeneration == launchID
      if measured { self.displayLibraryProbe?.installedLaunchGeneration = nil }
      guard self.state.activeProfile == profile else {
        if self.launchSplashID == launchID { self.finishLaunchSplash() }
        return
      }
      switch result {
      case .outdated(let installed, let available):
        self.finishLaunchSplash()
        self.offerEpicUpdate(game: game, variant: variant, installed: installed, available: available)
        return
      case .unverified(let reason):
        self.canvas.showStatus(reason + " " + loc("Il gioco parte senza la verifica: online potrebbe chiedere un aggiornamento."))
      case .current:
        break
      }
      guard let stored = self.state.games.first(where: { $0.id == game.id && $0.store == .epic }),
            stored.profileIDs?.contains(profile) != false else {
        self.showLaunchFailure(LauncherError.unavailable(loc("Il gioco richiesto non è nella libreria del profilo.")), gameID: game.id)
        return
      }
      let current = self.state.configured(stored)
      guard current.variants.contains(variant), variant.installed else {
        self.showLaunchFailure(LauncherError.unavailable(loc("La versione del gioco è cambiata durante la verifica di Epic.")), gameID: game.id)
        return
      }
      self.launchSplash?.prepareRetry()
      self.launchGame(current, variant: variant)
      if measured {
        self.displayLibraryProbe?.installedLaunchGeneration = self.pendingLaunch ?? self.activeGameSession?.generation
      }
      if self.launchSplashID == launchID, self.pendingLaunch == nil { self.finishLaunchSplash() }
    }
    return true
  }

  @MainActor
  private func offerEpicUpdate(game: Game, variant: GameVariant, installed: String, available: String) {
    presentDialog(title: loc("Aggiornamento richiesto"),
      message: loc("Su Epic Games c’è una versione più recente di %1$@ (installata %2$@, disponibile %3$@). Aggiornalo prima di giocare: con la versione vecchia il gioco non può andare online.",
                   game.title, installed, available),
      actions: [.init(loc("Aggiorna"), role: .primary), .init(loc("Annulla"), role: .cancel)]) { [weak self] selection in
      guard let self, selection == 0 else { return }
      self.epicUpdates?.approveUpdate(game: game, variant: variant, available: available)
    }
  }
}

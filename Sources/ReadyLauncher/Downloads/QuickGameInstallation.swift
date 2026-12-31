// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore

enum GameInstallationAdmission {
  static func reserveFirstAvailable<T>(
    _ libraries: [StorageLibraryStatus], bytes: UInt64, reserve: (UUID) throws -> T
  ) throws -> T {
    guard !libraries.isEmpty else { throw StorageLibraryFailure.notFound }
    var last: Error = StorageLibraryFailure.insufficientSpace
    for library in libraries where library.availability == .online && library.availableBytes >= bytes {
      do { return try reserve(library.id) }
      catch let error as StorageLibraryFailure {
        switch error {
        case .insufficientSpace, .offline, .readOnly, .changedVolume: last = error
        default: throw error
        }
      }
    }
    throw last
  }
}

extension AppDelegate {
  @MainActor func cancelAutomaticInstallationRequests() {
    installationAfterSignIn = nil
    installChoice.close()
    let profile = state.activeProfile.uuidString
    let reset = gameDetailID.map { id in automaticInstallations.keys.contains { $0.hasPrefix(profile + "|" + id + "|") } } ?? false
    automaticInstallations.removeAll()
    if reset { gameDetailView?.setTransferStatus(nil) }
  }

  @MainActor func resumeInstallationAfterSignIn(store: Store, profile: UUID) {
    guard let pending = installationAfterSignIn, pending.store == store, pending.profile == profile,
      state.activeProfile == profile else { return }
    installationAfterSignIn = nil
    if activeAccountPopup?.store == store { activeAccountPopup?.dismiss() }
    pending.resume()
  }

  /// Without a target the player is asked for one first, in the same place
  /// (InstallChoiceFlow.swift). `plan` is what the store answered meanwhile.
  @MainActor func quickInstallGame(index: Int, variant: GameVariant, showDownloads: Bool = true,
                                   target: InstallPlace.Target? = nil, plan known: GameInstallPlan? = nil) {
    guard !maintenanceInProgress, session?.running != true, pendingLaunch == nil, state.games.indices.contains(index) else { return }
    let game = state.configured(state.games[index]), profile = state.activeProfile
    guard !variant.installed, game.profileIDs?.contains(profile) != false,
      game.variants.contains(where: { $0.id == variant.id && $0.platform == variant.platform && !$0.installed }) else { return }
    let managed = game.store == .steam || game.store == .epic
    let nativeEpicQueue = game.store == .epic
    let nativeSteamQueue = game.store == .steam
    let key = profile.uuidString + "|" + game.id + "|" + variant.platform.rawValue
    guard automaticInstallations[key] == nil else { return }
    if managed, readyDownloads == nil { configureSteamNetwork() }
    let downloads = readyDownloads
    if managed, downloads == nil {
      showError(LauncherError.failed(loc("Il gestore download non è pronto. Riprova l’installazione.")))
      return
    }
    if let existing = downloads?.snapshot.first(where: {
      $0.store == game.store && $0.gameID == game.storeID && $0.platform == variant.platform.rawValue &&
        $0.state != "cancelled" && ($0.state != "completed" || $0.needsLaunchResolution)
    }) {
      if existing.needsLaunchResolution { downloads?.repairPendingLaunches() }
      showReadyDownloads()
      return
    }
    guard let target else {
      chooseLibrary(for: game, variant: variant, showDownloads: showDownloads)
      return
    }

    let token = UUID(), registry = storageLibraries, diskQueue = storageWork
    automaticInstallations[key] = token
    let detail = gameDetailID == game.id ? gameDetailView : nil
    let current: () -> Bool = { [weak self] in
      guard let self else { return false }
      return self.state.activeProfile == profile && self.automaticInstallations[key] == token &&
        (!managed || self.readyDownloads === downloads)
    }
    let finish: (Error?) -> Void = { [weak self, weak detail] error in
      guard let self, self.automaticInstallations[key] == token else { return }
      self.automaticInstallations.removeValue(forKey: key)
      guard self.state.activeProfile == profile else { return }
      if self.gameDetailView === detail { detail?.setTransferStatus(nil) }
      if let error { self.showError(error) }
    }
    let restart: (UUID) -> Void = { [weak self] selected in
      guard let self, self.state.activeProfile == profile,
        let index = self.state.games.firstIndex(where: { $0.id == game.id }),
        let edition = self.state.configured(self.state.games[index]).variants.first(where: { $0.id == variant.id })
      else { return }
      self.quickInstallGame(index: index, variant: edition, showDownloads: showDownloads, target: .library(selected))
    }
    let request = known.flatMap { $0.serves(game, variant, profile: profile) ? $0 : nil }
      ?? GameInstallPlan(game: game, variant: variant, profile: profile, source: installPlanSource)
    // The same question again, with what went wrong. Everything else is an error.
    let refuse: (Error, String) -> Void = { [weak self] error, library in
      guard let reason = InstallChoiceReason(error, library: library) else { finish(error); return }
      finish(nil)
      self?.chooseLibrary(for: game, variant: variant, showDownloads: showDownloads, reason: reason, plan: request)
    }
    detail?.setTransferStatus(loc("Ricerca della libreria Ready…"))
    storageWork.async {
      var title = target.name ?? ""
      let chosen = Result { () -> StorageLibraryStatus in
        // A new library is made only now, on the disk that was chosen.
        let id = try target.resolve(registry)
        guard let library = try registry.list().first(where: { $0.id == id }) else { throw StorageLibraryFailure.notFound }
        title = InstallPlace.libraries([library], standardRoot: registry.standardRoot, mounts: []).first?.title ?? title
        switch library.availability {
        case .online: return library
        case .readOnly: throw StorageLibraryFailure.readOnly
        case .changedVolume: throw StorageLibraryFailure.changedVolume
        case .offline, .unavailable: throw StorageLibraryFailure.offline
        }
      }
      DispatchQueue.main.async { [weak self, weak detail] in
        guard let self, current() else { finish(nil); return }
        switch chosen {
        case .failure(let error): refuse(error, title)
        case .success(let library):
          let libraryID = library.id
          if case .library = target {} else { self.updateLibraryWatcherPaths() }
          detail?.setTransferStatus(loc("Verifica dei contenuti da scaricare…"))
          request.whenAnswered { [weak self, weak detail] info, plan, code in
            guard let self, current() else { finish(nil); return }
            if let code {
              finish(nil)
              if managed, ["authentication_required", "not_online", "auth_required", "credentials_missing"].contains(code) {
                if game.store == .epic { self.showEpicAccount() } else { self.showSteamAccount() }
                self.installationAfterSignIn = (game.store, profile, { [weak self] in
                  self?.showGameDetails(id: game.id)
                  restart(libraryID)
                })
              } else {
                self.showError(LauncherError.failed(loc("Impossibile verificare l’installazione (%1$@).", "\(code)")))
              }
              return
            }
            guard info.verified, info.status == "available", let bytes = GameInstallPlan.bytes(info, of: game.store),
              !managed || (plan?["verified"] == .bool(true) && plan?["platform"] == .string(variant.platform.rawValue))
            else {
              finish(LauncherError.failed(loc("Lo store non ha confermato il piano per questa versione (%1$@).", "\(info.reason ?? info.status)")))
              return
            }
            detail?.setTransferStatus(loc("Prenotazione dello spazio…"))
            self.storageWork.async {
              let reserved = Result { () -> (StorageReservation, URL) in
                let libraries = try registry.list().filter { $0.id == libraryID }
                return try GameInstallationAdmission.reserveFirstAvailable(libraries, bytes: bytes) { id in
                  let reservation = try registry.reserve(libraryID: id, store: game.store, gameID: game.storeID,
                    platform: variant.platform, bytes: bytes, profileID: profile, nativeEpicQueue: nativeEpicQueue, nativeSteamQueue: nativeSteamQueue)
                  do { return (reservation, try registry.installationURL(for: reservation)) }
                  catch { try? registry.release(reservationID: reservation.id); throw error }
                }
              }
              DispatchQueue.main.async { [weak self, weak detail] in
                guard let self, current() else {
                  if case .success(let pair) = reserved {
                    diskQueue.async { try? registry.release(reservationID: pair.0.id) }
                  }
                  finish(nil)
                  return
                }
                switch reserved {
                case .failure(let error): refuse(error, title)
                case .success(let (reservation, target)):
                  if managed, let downloads {
                    downloads.enqueue(game: game, variant: variant, installation: target,
                      reservationID: reservation.id, installPlan: plan) { [weak self, weak detail] result in
                      if case .failure = result { diskQueue.async { try? registry.release(reservationID: reservation.id) } }
                      guard let self, current() else { finish(nil); return }
                      switch result {
                      case .failure(let error): finish(error)
                      case .success:
                        let stillOnDetail = self.gameDetailView === detail
                        finish(nil)
                        if showDownloads && stillOnDetail { self.showReadyDownloads() }
                        else { self.refreshGameDetails() }
                      }
                    }
                  } else {
                    finish(nil)
                    self.performOtherStoreInstallation(game: game, variant: variant, profile: profile, base: target, reservation: reservation)
                  }
                }
              }
            }
          }
        }
      }
    }
  }
}

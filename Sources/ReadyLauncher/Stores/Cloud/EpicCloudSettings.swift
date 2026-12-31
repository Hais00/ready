// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore

extension AppDelegate {
  @MainActor func epicCloudStore(game: Game, variant: GameVariant, profile: UUID, account: String,
    linuxPrefix: LinuxWinePrefix?) -> GameCloudSyncStore {
    GameCloudSyncStore(root: paths.root, profile: profile, account: account, appID: game.storeID,
      variantID: variant.id, provider: .epic, platform: variant.platform.rawValue, linuxPrefix: linuxPrefix)
  }

  @MainActor func showEpicCloud(game: Game, variant: GameVariant, network: EpicClientSession) {
    let profile = state.activeProfile
    let account = network.state.steamID
    let generation = network.generation
    let store: GameCloudSyncStore
    let attached: SteamCloudBinding?
    do {
      store = epicCloudStore(game: game, variant: variant, profile: profile, account: account,
        linuxPrefix: try linuxCloudPrefix(game: game, variant: variant))
      attached = try store.load().first
    } catch { showError(error); return }
    let edition = store.linuxEdition ?? (variant.platform == .windows ? "Windows" : "macOS")
    let message = attached.map { loc("Cartella %1$@ associata", edition) + "\n\($0.localPath)" } ??
      loc("Scegli la cartella dedicata ai salvataggi della versione %1$@. La sincronizzazione si avvia prima e dopo ogni partita.", edition)
    let current: () -> Bool = { [weak self, weak network] in
      guard let self, let network else { return false }
      return self.epicNetwork === network && self.state.activeProfile == profile && network.generation == generation &&
        network.state.steamID == account && network.state.online &&
        self.session?.running != true && self.pendingLaunch == nil && !self.gameCloudFinishing && !self.maintenanceInProgress
    }
    let actions: [ReadyDialogAction] = [
      .init(loc("Scegli cartella…"), role: .primary), .init(loc("Disattiva"), enabled: attached != nil), .init(loc("Chiudi"), role: .cancel),
    ]
    dialogs.present(title: loc("Epic Cloud · %1$@", LibraryEntryPresentation.title(game)), message: message, content: nil,
      actions: actions) { [weak self] choice in
      guard let self, current() else { return }
      if choice == 1 {
        do {
          try store.bind(name: "saves", to: nil)
          self.canvas.showStatus(loc("Sincronizzazione Epic Cloud disattivata."))
          self.canvas.refresh()
        } catch { self.showError(error) }
        return
      }
      guard choice == 0 else { return }
      let panel = NSOpenPanel()
      panel.canChooseDirectories = true
      panel.canChooseFiles = false
      panel.canCreateDirectories = true
      panel.allowsMultipleSelection = false
      panel.title = loc("Cartella dei salvataggi Epic")
      panel.prompt = loc("Collega")
      panel.directoryURL = attached.map { URL(fileURLWithPath: $0.localPath, isDirectory: true) } ??
        store.linuxDrive?.appendingPathComponent("users", isDirectory: true)
      if store.linuxPrefix != nil {
        panel.message = loc("Scegli una sottocartella dei salvataggi nella cartella users o ProgramData di questo gioco.")
      }
      panel.beginSheetModal(for: self.window) { [weak self] response in
        guard let self, current(), response == .OK, let selected = panel.url else { return }
        do {
          let directory = selected.standardizedFileURL.resolvingSymlinksInPath()
          let home = FileManager.default.homeDirectoryForCurrentUser.resolvingSymlinksInPath()
          let data = self.paths.root.standardizedFileURL.resolvingSymlinksInPath()
          let install = try? variant.installationDirectory()
          let generalLocations = [home, home.appendingPathComponent("Library"), home.appendingPathComponent("Documents"),
            home.appendingPathComponent("Library/Application Support"), home.appendingPathComponent("Desktop")]
          guard SteamCloudLocal.isAbsolute(directory.path), directory != install,
            !generalLocations.contains(where: { $0.path == directory.path }),
            data.path != directory.path, !data.path.hasPrefix(directory.path + "/"),
            (try directory.resourceValues(forKeys: [.isDirectoryKey])).isDirectory == true
          else { throw LauncherError.invalid(loc("Scegli una sottocartella dedicata ai salvataggi del gioco.")) }
          try store.bind(name: "saves", to: directory.path)
          self.canvas.showStatus(loc("Sincronizzazione Epic Cloud attiva per la versione %1$@.", edition))
          self.canvas.refresh()
        } catch { self.showError(error) }
      }
    }
  }
}

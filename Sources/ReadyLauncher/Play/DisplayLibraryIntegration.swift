// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore

extension AppDelegate {
  @MainActor
  func observeDisplayHardware() -> Bool {
    let observer = ExternalGPUHardwareObserver()
    displayHardwareObserver = observer
    func hasGPU(_ devices: [ExternalGPUDeviceInfo]) -> Bool {
      devices.contains { $0.vendorID == 0x1002 || $0.vendorID == 0x10de }
    }
    let devices = observer.start { [weak self] devices in
      guard let self, hasGPU(devices), self.displayLibraryProbe?.isRunning != true else { return }
      self.pendingDisplayAttach?.cancel()
      let work = DispatchWorkItem { [weak self] in
        guard let self, let launch = self.displayLibraryLaunch,
          self.displayLibraryProbe?.isRunning != true, self.session?.running != true, self.pendingLaunch == nil,
          hasGPU(ExternalGPUMonitor.connectedHardware()) else { return }
        do { try self.startDisplayLibrary(launch) }
        catch { self.showError(error) }
      }
      self.pendingDisplayAttach = work
      // Two boxes switched on together do not arrive together: the saved card gets time to come first.
      let saved = DisplayOutputConfiguration.load()
      let wait = saved.gpu == nil || saved.card(in: devices) != nil ? 0.8 : 5
      DispatchQueue.main.asyncAfter(deadline: .now() + wait, execute: work)
    }
    return hasGPU(devices)
  }

  /// Ends the display library so that a title can open its card. `restoreDisplayLibrary` follows
  /// the title's end, or its failed start.
  @MainActor
  func releaseDisplayLibrary(then proceed: @escaping () -> Void) {
    guard let probe = displayLibraryProbe, probe.isRunning else { proceed(); return }
    pendingDisplayAttach?.cancel()
    if let launch = displayLibraryLaunch { releasedDisplayLibrary = launch }
    releasedLibraryRestarts = !probe.isResidentDisplay || probe.directLibrary
    displayLibraryLaunch = nil
    probe.stop(keepSpace: true) { [weak self, weak probe] in
      // A resident library completes from inside the call that ran it: let that return first.
      DispatchQueue.main.async {
        MainActor.assumeIsolated {
          guard let self else { return }
          if self.displayLibraryProbe === probe { self.displayLibraryProbe = nil }
          proceed()
        }
      }
    }
  }

  @MainActor
  func restoreDisplayLibrary() {
    guard let launch = releasedDisplayLibrary else { return }
    releasedDisplayLibrary = nil
    // Impostazioni › Schermo moved the library to the Mac during the game.
    guard !ReadyWineRoute.libraryNeedsNoCard else { return }
    guard releasedLibraryRestarts else {
      // A second LKL boot in one resident process is not supported.
      canvas.message += loc(" · Riapri Ready per tornare alla libreria sul monitor esterno")
      return
    }
    displayLibraryLaunch = launch
    do { try startDisplayLibrary(launch) }
    catch { showError(error) }
  }

  /// Impostazioni › Schermo applies while Ready runs. Before, the choice waited for Ready to reopen.
  @MainActor
  func observeDisplayRouting() {
    guard displayRoutingObservers.isEmpty else { return }
    displayRoutingObservers = [EngineVideoOutput.changed, StreamSettings.changed].map { name in
      NotificationCenter.default.addObserver(forName: name, object: nil, queue: .main) { [weak self] _ in
        // Not inside the settings control's action, which can run in the monitor's library loop.
        DispatchQueue.main.async { MainActor.assumeIsolated { self?.applyDisplayRouting() } }
      }
    }
  }

  /// The library goes where the settings say: onto the external card's monitor, back to the Mac,
  /// or restarted when the games' screen or transport changed (its owner is set up for them).
  /// With a game open, its end applies it.
  @MainActor
  func applyDisplayRouting() {
    if pendingLaunch != nil { displayRoutingDeferred = true; return }
    guard !displayRoutingSwitching, session?.running != true, !quittingResidentDisplay,
          releasedDisplayLibrary == nil else { return }
    displayRoutingDeferred = false
    let route = ResidentVideoRoute.current
    let wantsCard = !ReadyWineRoute.libraryNeedsNoCard
    if let probe = displayLibraryProbe, probe.isRunning {
      if wantsCard && displayLibraryRoute == route { return }
      // A second LKL boot in one resident process is not supported (restoreDisplayLibrary).
      guard !wantsCard || probe.directLibrary || !probe.isResidentDisplay else {
        canvas.showStatus(loc("Riapri Ready per applicare il nuovo schermo."))
        return
      }
      let launch = displayLibraryLaunch
      FileHandle.standardError.write(Data("READY_DISPLAY_ROUTING \(wantsCard ? "restart" : "mac")\n".utf8))
      displayRoutingSwitching = true
      pendingDisplayAttach?.cancel()
      displayLibraryLaunch = nil
      probe.stop(keepSpace: wantsCard) { [weak self, weak probe] in
        // A resident library completes from inside the call that ran it: let that return first.
        DispatchQueue.main.async {
          MainActor.assumeIsolated {
            guard let self else { return }
            if self.displayLibraryProbe === probe { self.displayLibraryProbe = nil }
            self.displayLibraryRoute = nil
            self.displayRoutingSwitching = false
            if wantsCard { self.displayLibraryLaunch = launch }
            self.applyDisplayRouting()
          }
        }
      }
      return
    }
    guard wantsCard else {
      displayLibraryLaunch = nil
      return
    }
    guard let launch = displayLibraryLaunch ?? DisplayLibraryLaunch.discover(arguments: CommandLine.arguments) else { return }
    displayLibraryLaunch = launch
    let present = !launch.automatic || ExternalGPUMonitor.connectedHardware().contains { $0.vendorID == 0x1002 || $0.vendorID == 0x10de }
    if launch.automatic && displayHardwareObserver == nil { _ = observeDisplayHardware() }
    guard present || launch.environment["READY_LINUX_GPU_PCI_ID"] != nil || launch.environment["READY_LINUX_GPU_VENDOR"] != nil else {
      canvas.showStatus(loc("Nessuna scheda esterna collegata: la libreria resta sul Mac."))
      return
    }
    FileHandle.standardError.write(Data("READY_DISPLAY_ROUTING monitor\n".utf8))
    do { try startDisplayLibrary(launch, initialSection: canvas.section == .settings ? settingsPageSection : nil) }
    catch { showError(error) }
  }

  @MainActor
  func usesDisplayLibraryGPU(game: Game, variant: GameVariant) -> Bool {
    guard variant.platform == .windows, activeRuntime().isInProcessEngine else { return false }
    var environment = SessionManager.developmentEngineOverrides
    EngineGPUChoice.load(profile: state.activeProfile, gameID: game.id).apply(to: &environment)
    return usesDisplayLibraryGPU(environment: environment)
  }

  @MainActor
  func usesDisplayLibraryGPU(environment: [String: String]) -> Bool {
    guard let probe = displayLibraryProbe, probe.isRunning, environment["READY_WINE_GPU"] != "0" else { return false }
    if let requested = environment["READY_LINUX_GPU_PCI_ID"].flatMap(UInt64.init) {
      return probe.gpuRegistryID.map { $0 == requested } ?? true
    }
    guard let vendor = DisplayLibraryProbe.vendorID(environment["READY_LINUX_GPU_VENDOR"]) else { return true }
    return probe.gpuVendor.map { $0 == vendor } ?? true
  }

  @MainActor
  func startDisplayLibrary(_ launch: DisplayLibraryLaunch, initialSection: SettingsPageSection? = nil,
    retrying: Bool = false) throws {
    var selectedLaunch = launch
    if !retrying {
      displayGPUAlternatives = []
      if launch.automatic, launch.environment["READY_LINUX_GPU_PCI_ID"] == nil,
        launch.environment["READY_LINUX_GPU_VENDOR"] == nil {
        let attached = EngineGPUChoice.supported(ExternalGPUMonitor.connectedHardware())
        if DisplayOutputConfiguration.load().card(in: attached) == nil {
          displayGPUAlternatives = attached.map(\.pciRegistryID).shuffled()
        }
      }
    }
    if !displayGPUAlternatives.isEmpty {
      let selected = displayGPUAlternatives.removeFirst()
      selectedLaunch = launch.choosingGPU(selected, hasAlternatives: !displayGPUAlternatives.isEmpty)
    }
    let placement = hostedWindowPlacement ?? HostedWindowPlacement(window: window)
    hostedWindowPlacement = placement
    let model = launch.mirror ? try DisplayLibraryState(canvas: canvas) : nil
    model?.detailContent = { [weak self] game, profile in
      guard let self, self.gameDetailID == game, let detail = self.gameDetailView,
            detail.profile == profile else { return nil }
      return .init(content: detail.displayContent, image: detail.displayHero, aspectFit: detail.displayHeroAspectFit)
    }
    model?.settingsListFocus = { [weak self] in self?.pages.settingsListFocus }
    model?.settingsSummary = { [weak self] in self?.pages.displayedSummary }
    model?.preferencesView = { [weak self] in self?.displayPreferencesView }
    model?.downloadsView = { [weak self] in self?.readyDownloadsView }
    model?.accountsView = { [weak self] in self?.accountSettingsView }
    model?.socialNavigationView = { [weak self] in self?.pages.displaySocialNavigation }
    model?.pageContent = { [weak self] in self?.pages.displayContent ?? (nil, "", "", [], nil) }
    model?.pageDocument = { [weak self] in (self?.pages.displayDocument, self?.pages.displayBackground) }
    model?.setupSurface = { [weak self] in (self?.activeAccountPopup?.inlineHost ?? self?.onboarding?.view)?.projection }
    model?.overlayView = { [weak self] in
      guard let self else { return nil }
      if let dialog = self.dialogs.displayOverlay { return (dialog, 0, nil) }
      if let popup = self.activeAccountPopup, popup.displayProjectionVisible { return (popup, 0, { popup.displayPanelFrame }) }
      if let popup = MetalInputPopup.presented { return (popup, 0, { popup.displayPanelFrame }) }
      if let options = self.gameDetailView?.displayOptions { return (options, 0, nil) }
      if self.canvas.section == .profiles || self.canvas.section == .importing ||
        (self.canvas.section == .utility && !(self.pages.displayContent.view is GameDetailView)),
        let page = self.pages.displaySurface {
        return (page, 0, nil)
      }
      return nil
    }
    let probe = DisplayLibraryProbe(window: window, placement: placement, library: model)
    probe.onLinuxFirstFrame = { [weak self, weak probe] launch in
      guard let self, self.displayLibraryProbe === probe, self.activeGameSession?.generation == launch else { return }
      self.hostedPresentation?.linuxResidentDidPresent()
      if probe?.installedLaunchGeneration == launch {
        probe?.installedLaunchGeneration = nil
        self.scheduleLinuxMeasurementEnd(launch)
      }
    }
    probe.onLinuxDisplayLost = { [weak self, weak probe] launch in
      guard let self, self.displayLibraryProbe === probe, self.activeGameSession?.generation == launch else { return }
      self.session?.failLinuxPresentation(generation: launch,
        error: LauncherError.failed(loc("La sessione Linux ha perso il monitor esterno di Ready.")))
    }
    probe.onResidentOverlayToggle = { [weak self] in self?.session?.overlayToggle() }
    model?.controlPopover = { [weak self] in self?.controlPopover.current }
    model?.sharingDisplay = { [weak self] in self?.webApps.displaySharing.sharing == true }
    model?.recording = { [weak self] in self?.recorder.indicator ?? .init() }
    probe.controllerCount = { [weak self] in self?.controllerService.controllers.count ?? 0 }
    probe.onControlInput = { [weak self] in
      self?.keyboard.physicalKey($0) == true || self?.controlPopover.controlInput($0) == true
    }
    probe.onPresentationChange = { [weak self, weak probe] in
      guard let self, let probe, self.displayLibraryProbe === probe else { return }
      self.canvas.externalLibraryActive = probe.rendersLibraryOnMonitor
      (self.activeAccountPopup?.inlineHost ?? self.onboarding?.view)?.route(scale:probe.rendersLibraryOnMonitor ? probe.interfaceScale : nil,
                                  viewport:probe.rendersLibraryOnMonitor ? probe.projectionViewport : nil)
      self.pages.projectionFactor = CGFloat(probe.interfaceFactor)
      self.pages.projectionViewport = probe.rendersLibraryOnMonitor ? probe.projectionViewport : nil
      self.webApps.updateRoute()
      self.activeAccountPopup?.updateLoginRoute()
      self.keyboard.verify()
      self.recorder.pictureSourceChanged()
    }
    probe.storeUsesKeyboard = { [weak self] event in self?.activeAccountPopup?.useLoginKeyboard(event) ?? false }
    probe.webUsesKeyboard = { [weak self] in self?.webApps.useNativeKeyboard($0) ?? false }
    probe.onWebPixels = { [weak self] in self?.webApps.useMemory(for: $0) }
    probe.webConsumesKey = { [weak self] in self?.webApps.consumeKey($0) ?? false }
    probe.onAction = { [weak self, weak probe] action in
      guard let self, let probe else { return }
      self.handleDisplayLibrary(action, mirror: probe)
    }
    if model != nil {
      dialogs.onDisplayProjectionChanged = { [weak self, weak probe] in
        if let self, self.displayLibraryProbe === probe, case .webApp = self.canvas.section {
          self.webApps.updateRoute()
        }
        probe?.scheduleLibraryRefresh()
      }
      pages.onDisplayProjectionChanged = { [weak self, weak probe] in
        DispatchQueue.main.async {
          guard let self, let probe, self.displayLibraryProbe === probe else { return }
          switch self.canvas.section {
          case .settings:
            probe.showSettingsSection(self.settingsPageSection)
          case .steamAccount: probe.showSocial()
          case .downloads: probe.showDownloads()
          case .library:
            if let page = self.gameSessionPage, self.pages.isDisplayingContent(page), self.canvas.showingSessionWidgets {
              probe.showSession(gameID: page.gameID)
            } else { probe.showLibrary() }
          case .webApp: probe.showWebApp()
          case .game:
            if let page = self.gameSessionPage, self.pages.isDisplayingContent(page) {
              probe.showSession(gameID: page.gameID)
            } else {
              probe.scheduleLibraryRefresh()
            }
          default: probe.scheduleLibraryRefresh()
          }
        }
      }
    }
    probe.onInventory = { [weak self, weak probe] inventory in
      self?.displayOutputSettingsView?.updateInventory(inventory)
      self?.webApps.updateRoute()
      probe?.scheduleLibraryRefresh()
    }
    probe.onConfigurationRejected = { [weak self] in
      self?.canvas.showStatus(loc("Cambio di modalità non riuscito. Riprova con una modalità supportata."))
    }
    probe.onServiceLoss = { [weak self, weak probe] in
      guard let self, let probe, self.displayLibraryProbe === probe else { return }
      let again = self.serviceLoss.map { -$0.timeIntervalSinceNow > 120 } ?? true
      self.serviceLoss = Date()
      probe.stop(keepSpace: again) { [weak self] in
        DispatchQueue.main.async {
          guard let self, self.displayLibraryProbe === probe else { return }
          self.displayLibraryProbe = nil
          guard again else {
            self.canvas.showStatus(loc("La scheda esterna si è interrotta di nuovo. Riapri Ready per usare il suo monitor."))
            return
          }
          let saved = DisplayOutputConfiguration.load(), attached = ExternalGPUMonitor.connectedHardware()
          guard saved.gpu != nil, saved.card(in: attached) == nil, !EngineGPUChoice.supported(attached).isEmpty else {
            do { try self.startDisplayLibrary(launch) } catch { self.showError(error) }
            return
          }
          // The saved card's box is off or restarts. If it comes back the hardware observer starts
          // the library on it, otherwise the other card takes over.
          let start = DispatchWorkItem { [weak self] in
            guard let self, self.displayLibraryLaunch != nil, self.displayLibraryProbe?.isRunning != true,
                  self.session?.running != true, self.pendingLaunch == nil else { return }
            do { try self.startDisplayLibrary(launch) } catch { self.showError(error) }
          }
          self.pendingDisplayAttach?.cancel()
          self.pendingDisplayAttach = start
          DispatchQueue.main.asyncAfter(deadline: .now() + 15, execute: start)
        }
      }
    }
    probe.onUnconnectedGPU = { [weak self, weak probe] in
      guard let self, self.displayLibraryProbe === probe, !self.displayGPUAlternatives.isEmpty,
        self.session?.running != true else { return false }
      do {
        try self.startDisplayLibrary(launch, initialSection: initialSection, retrying: true)
        return true
      } catch {
        self.showError(error)
        return false
      }
    }
    let startsInSettings = initialSection != nil || canvas.section == .settings
    if startsInSettings {
      probe.skipSelfTest = true
      probe.showSettingsSection(initialSection ?? settingsPageSection)
    }
    do {
      #if DEBUG
      try configureLinuxDisplayFixture(probe, launch: selectedLaunch)
      #endif
      try probe.start(selectedLaunch)
      displayLibraryProbe = probe
      probe.onPresentationChange?()
      displayLibraryRoute = ResidentVideoRoute.current
      if !startsInSettings, model != nil, launch.environment["READY_DISPLAY_LIBRARY_SELF_TEST"] == "1" {
        switch launch.environment["READY_DISPLAY_LIBRARY_TEST_START_PAGE"] {
        case "downloads":
          probe.skipSelfTest = true
          showReadyDownloads()
          readyDownloadsView?.onDisplayProjectionChanged = { [weak probe] in probe?.scheduleLibraryRefresh() }
          probe.showDownloads()
        case "social":
          probe.skipSelfTest = true
          showReadySocial()
          pages.layoutCurrentNow()
          probe.showSocial()
        default: break
        }
      }
    } catch {
      model?.close()
      throw error
    }
  }

  @MainActor
  func showDisplayOutputSettings() {
    guard !maintenanceInProgress, canNavigateInterfaceWhilePlaying else { return }
    beginSettingsSection(.display)
    let view = DisplayOutputSettingsView(devices: ExternalGPUMonitor.connectedHardware(),
      inventory: displayLibraryProbe?.outputInventory,
      running: displayLibraryProbe?.isRunning == true ? displayLibraryProbe?.gpuRegistryID : nil)
    displayOutputSettingsView = view
    view.bindOpenPCI(openPCIManager)
    view.screen = { [weak self] in
      guard let self, let canvas = self.canvas else { return nil }
      let probe = self.displayLibraryProbe
      return (probe?.rendersLibraryOnMonitor == true ? probe?.outputInventory?.monitor : nil, canvas.frame.size)
    }
    view.onChooseScale = { [weak self] in self?.chooseInterfaceScale($0) }
    view.onApply = { [weak self] configuration in
      guard let self, self.session?.running != true, self.pendingLaunch == nil else { return }
      let unchanged = configuration == DisplayOutputConfiguration.load()
      guard let launch = self.displayLibraryLaunch, let old = self.displayLibraryProbe, old.isRunning else {
        configuration.save()
        return
      }
      if old.isResidentDisplay {
        // A second LKL boot in one resident process is not supported.
        // Leave the adapter owner running while Qt changes its scanout.
        if let gpu = configuration.gpu, !ExternalGPUMonitor.connectedHardware().contains(where: {
          $0.pciRegistryID == old.gpuRegistryID && DisplayOutputConfiguration.key(for: $0) == gpu
        }) {
          configuration.save()
          self.canvas.showStatus(loc("Riapri Ready per usare la diversa scheda video selezionata."))
        } else if !unchanged, !old.reconfigure(configuration) {
          self.canvas.showStatus(loc("Attendi il completamento del cambio di uscita video."))
        }
        return
      }
      guard !unchanged else { return }
      configuration.save()
      old.stop(keepSpace: true) { [weak self, weak old] in
        guard let self, self.displayLibraryProbe === old else { return }
        self.displayLibraryProbe = nil
        do {
          try self.startDisplayLibrary(launch, initialSection: .display)
        } catch {
          self.hostedWindowPlacement?.restore()
          self.showError(error)
        }
      }
    }
    presentDialog(title: loc("Schermo"),
      message: loc("Configura monitor, PyroWave e latenza di presentazione."),
      content: view, actions: []) { _ in }
  }

  /// READY_GAME_MENU_TEST=AFTER,OPEN[,TIMES] in seconds, only for a title started from the command line:
  /// opens and closes the menu through the normal session controls, with either Wine profile.
  @MainActor func scheduleMenuTest(_ generation: UUID) {
    let part = (ProcessInfo.processInfo.environment["READY_GAME_MENU_TEST"] ?? "").split(separator: ",").compactMap { Double($0) }
    guard part.count >= 2, part.allSatisfy({ (1...600).contains($0) }), CommandLine.arguments.contains("--launch-installed-game") else { return }
    for round in 0..<Int(part.count > 2 ? part[2] : 1) {
      let opens = part[0] + Double(round) * (part[1] + 6)
      for (time, open) in [(opens, true), (opens + part[1], false)] {
        DispatchQueue.main.asyncAfter(deadline: .now() + time) { [weak self] in
          guard let self, self.activeGameSession?.generation == generation, self.session.running, !self.gameCloseActive,
                self.gameInterfaceVisible != open else { return }
          FileHandle.standardError.write(Data("READY_MENU_TEST open=\(open ? 1 : 0)\n".utf8))
          if open { self.session.overlayToggle() } else { self.session.resume() }
        }
      }
    }
  }

  // Private timed measurements use normal session controls, for Linux titles and Wine ARM
  // alike. Manual launches and a later generation must never inherit an earlier deadline.
  @MainActor func scheduleLinuxMeasurementEnd(_ generation: UUID) {
    let args = CommandLine.arguments
    let env = ProcessInfo.processInfo.environment
    guard env["READY_DISPLAY_LIBRARY_LINUX_FRAME_TRACE"] == "1",
          let seconds = Int(env["READY_DISPLAY_LIBRARY_LINUX_BENCH_SECONDS"] ?? ""), (80...3600).contains(seconds),
          let index = args.firstIndex(of: "--launch-installed-game"), args.indices.contains(index + 1),
          let identity = activeGameSession, identity.generation == generation, identity.gameID == args[index + 1]
    else { return }
    let overlay = env["READY_DISPLAY_LIBRARY_LINUX_BENCH_OVERLAY"] == "1"
    if overlay {
      DispatchQueue.main.asyncAfter(deadline: .now() + .seconds(seconds)) { [weak self] in
        guard let self, self.activeGameSession == identity, !self.gameCloseActive,
              self.session.running, !self.gameInterfaceVisible else { return }
        self.session.overlayToggle()
        DispatchQueue.main.asyncAfter(deadline: .now() + 4) { [weak self] in
          guard let self, self.activeGameSession == identity, !self.gameCloseActive,
                self.session.running, self.gameInterfaceVisible else { return }
          self.session.resume()
        }
      }
    }
    DispatchQueue.main.asyncAfter(deadline: .now() + .seconds(seconds + (overlay ? 10 : 0))) { [weak self] in
      guard let self, self.activeGameSession == identity, self.state.activeProfile == identity.profile else { return }
      self.requestGameClose(gameID: identity.gameID)
    }
  }

  @MainActor
  private func handleDisplayLibrary(_ action: DisplayLibraryAction, mirror: DisplayLibraryProbe) {
    if action.name == "store-login" {
      activeAccountPopup?.loginPointer(action.value)
      return
    }
    if let setup = activeAccountPopup?.inlineHost ?? onboarding?.view {
      if action.name == "setup", !dialogs.isPresenting {
        setup.input(action.value)
        return
      }
      guard ["modal-input","close-modal","keyboard-press","keyboard-close","text-focus","text-blur"].contains(action.name),
            activeAccountPopup != nil || dialogs.isPresenting else { return }
    }
    switch action.name {
    case "hub-tab":
      if let tab = LibraryTab(rawValue: action.value) { selectLibraryTab(tab) }
    case "hub-edge":
      guard canvas.section == .library, action.value == "first" || action.value == "last" else { return }
      let target = action.value == "first" ? canvas.libraryItems.first : canvas.libraryItems.last
      if let target { canvas.selectLibraryItem(target.id) }
    case "hub-letter":
      canvas.selectLetter(action.value)
    case "hub-select", "hub-primary", "hub-more", "hub-options":
      guard canvas.section == .library,
            let item = canvas.libraryItems.first(where: { $0.id == action.value }) else { return }
      canvas.selectLibraryItem(item.id)
      if action.name == "hub-primary" { self.action(item.primaryAction) }
      if action.name == "hub-more", let secondary = item.secondaryAction { self.action(secondary) }
      if action.name == "hub-options", let id = item.gameID { self.action(.gameOptions(id)) }
    case "install-focus": installChoice.focus(action.value)
    case "install-place": installChoice.pick(action.value)
    case "install-stop":
      if let stop = InstallChoice.Stop(rawValue: action.value) { installChoice.stand(at: stop) }
    case "install-here": installChoice.pickFocused()
    case "install-close": installChoice.close(returning: true)
    case "hub-sound":
      if action.value == "back" { ReadyInterfaceSounds.play(.back) }
      else if action.value == "movement" { ReadyInterfaceSounds.play(.movement) }
    case "resume":
      self.action(.resumeGame(action.value))
    case "session-resume":
      guard gameInterfaceVisible, !gameCloseActive, activeGameSession?.gameID == action.value else { return }
      session.resume()
    case "cancel-launch":
      guard launchSplash?.gameID == action.value else { return }
      launchSplash?.onCancel?()
    case "import":
      importGame()
      mirror.scheduleLibraryRefresh()
    case "profiles":
      profiles()
      mirror.scheduleLibraryRefresh()
    case "settings-back":
      guard canvas.section == .settings else { return }
      _ = pages.backFromSettings()
    case "settings-leave":
      guard canvas.section == .settings else { return }
      pages.exitSettings()
    case "back":
      ReadyInterfaceSounds.play(.back)
      navigateToLibrary(store: canvas.filter, preservingSelection: true)
      mirror.showLibrary()
    case "select":
      if let index = canvas.visibleGames.firstIndex(where: { $0.id == action.value }) {
        canvas.selected = index
        mirror.updateLibrary()
      }
    case "open":
      guard let index = canvas.visibleGames.firstIndex(where: { $0.id == action.value }) else { return }
      canvas.selected = index
      showGameDetails(id: action.value)
    case "options-list":
      guard canvas.visibleGames.contains(where: { $0.id == action.value }) else { return }
      gameOptions(action.value)
      mirror.scheduleLibraryRefresh()
    case "game-primary":
      guard gameDetailID == action.value, let detail = gameDetailView else {
        FileHandle.standardError.write(Data("READY_DISPLAY_PROBE game-primary ignored: detail not open for this game\n".utf8))
        return
      }
      let snapshot = detail.detailSnapshot
      FileHandle.standardError.write(Data("READY_DISPLAY_PROBE game-primary title=\(snapshot.primaryTitle) enabled=\(snapshot.primaryEnabled)\n".utf8))
      detail.activateDisplayPrimary()
    case "game-options":
      if gameDetailID == action.value { gameDetailView?.activateDisplayOptions() }
    case "web-open":
      if let service = webApps.resolve(action.value) { self.action(.webApp(service)) }
    case "web-control":
      if let command = WebAppAction(rawValue: action.value) { self.action(.webControl(command)) }
    case "web-media":
      if let command = WebMediaAction(rawValue: action.value) { self.action(.media(command)) }
      else if action.value.hasPrefix("seek:"), let fraction = Double(action.value.dropFirst(5)), fraction.isFinite {
        self.action(.mediaSeek(fraction))
      }
    case "web-media-source":
      self.action(.mediaSource(action.value))
    case "web-input":
      guard case .webApp = canvas.section, controlPopover.current == nil else { return }
      webApps.displayInput(action.value)
    case "control-pointer": controlPopover.externalPointer(action.value)
    case "text-focus":
      guard let field = MonitorTextField(action.value) else { return }
      keyboard.open(.monitor(staysOpen: field.staysOpen), field: field.kind, area: field.area)
    case "text-blur": keyboard.monitorFieldEnded()
    case "keyboard-press": keyboard.pointer(action.value)
    case "keyboard-close": keyboard.close()
    case "audio-controls", "bluetooth-controls", "wifi-controls":
      self.action(action.name == "audio-controls" ? .audioControls : action.name == "wifi-controls" ? .wifiControls : .bluetoothControls)
      if action.value == "focus" { controlPopover.guide() }
    case "web-stop-sharing": webApps.displaySharing.stop()
    case "record-toggle": pressRecording()
    case "social": selectSocialPage()
    case "social-tab":
      guard canvas.section == .steamAccount, pages.selectSocialTab(action.value) else { return }
      pages.layoutCurrentNow()
      if canvas.section == .steamAccount { mirror.showSocial() }
    case "downloads":
      showReadyDownloads()
      if let downloads = readyDownloadsView {
        downloads.onDisplayProjectionChanged = { [weak mirror] in mirror?.scheduleLibraryRefresh() }
        mirror.showDownloads()
      }
    case "download":
      guard canvas.section == .downloads else { return }
      let parts = action.value.split(separator: ":", maxSplits: 1)
      guard parts.count == 2, UUID(uuidString: String(parts[0])) != nil else { return }
      readyDownloadsView?.routeDisplayAction(jobID: String(parts[0]), actionID: String(parts[1]))
    case "downloads-scroll":
      guard canvas.section == .downloads, let position = Double(action.value), position.isFinite else { return }
      readyDownloadsView?.scrollFromDisplay(to: position)
    case "settings-tab":
      guard canvas.section == .settings else { return }
      _ = pages.selectSettingsTab(action.value)
      pages.layoutCurrentNow()
    case "store":
      guard canvas.section == .settings, settingsPageSection == .accounts,
        let store = Store(rawValue: action.value), store != .local else { return }
      showStoreAccountPopup(store: store)
      mirror.scheduleLibraryRefresh()
    case "close-modal":
      if dialogs.displayOverlay != nil { dialogs.cancelCurrent() }
      else if let popup = activeAccountPopup { popup.dismiss() }
      else if let popup = MetalInputPopup.presented { popup.cancelClicked() }
      else if gameDetailView?.dismissOptionsPopup() != true { pages.cancelCurrent() }
      mirror.scheduleLibraryRefresh()
    case "social-input":
      guard canvas.section == .steamAccount, !dialogs.isPresenting,
        let data = action.value.data(using:.utf8),
        let input = try? JSONDecoder().decode(DisplayPageInput.self,from:data) else { return }
      mirror.routeSocialControl(input)
      // A tab click can replace both projected views in this turn.
      if canvas.section == .steamAccount { pages.layoutCurrentNow() }
    case "page-input", "modal-input":
      guard let data = action.value.data(using: .utf8),
        let input = try? JSONDecoder().decode(DisplayPageInput.self, from: data) else { return }
      mirror.routePageControl(input, modal: action.name == "modal-input")
    case "settings":
      settings()
      if canvas.section == .settings { mirror.showSettingsSection(settingsPageSection) }
    case "preference":
      guard canvas.section == .settings, settingsPageSection == .overview else { return }
      displayPreferencesView?.toggleFromDisplay(action.value)
      mirror.updateLibrary()
    case "search":
      guard action.value.utf8.count <= 256 else { return }
      if canvas.section != .library { navigateToLibrary(preservingSelection:true) }
      if !action.value.isEmpty, canvas.libraryTab != .browse { canvas.switchLibrary(to:.browse, sound:false) }
      canvas.query = action.value
      canvas.selectFirstLibraryItem()
      canvas.refresh()
      syncHomeWidgets(canvas.selectedLibraryItem)
      mirror.showLibrary()
    default: break
    }
  }

}

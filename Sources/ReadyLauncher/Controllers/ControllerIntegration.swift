// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore
import ReadyInput

extension AppDelegate {
  /// One-shot command line modes draw or check something and quit: they must not
  /// take the controllers away from a Ready that is already running.
  private static let passiveModes = ["--preview", "--graphics-self-test", "--background-error-self-test", "--steam-auth-status"]

  func setupControllers() {
    MainActor.assumeIsolated {
      controllerService.onEvent = { [weak self] event in self?.receiveController(event) }
      controllerService.onShare = { [weak self] in
        guard let self, !self.permissionStartupActive else { return }
        self.toggleRecording()
      }
      wineWindowCardInputGate.onChange = { [weak self] in
        DispatchQueue.main.async { MainActor.assumeIsolated { self?.updateControllerFocus() } }
      }
      guard !isPassiveRun || ProcessInfo.processInfo.environment[READY_INPUT_SIMULATE_ENV]?.isEmpty == false else { return }
      controllerService.start(fallback: !isPassiveRun)
    }
  }
  var isPassiveRun: Bool { CommandLine.arguments.contains(where: Self.passiveModes.contains) }

  @MainActor func makeControllerService() -> ControllerService {
    ControllerService(store: ControllerStore(file: ControllerStore.location(paths), readOnly: isPassiveRun))
  }

  // MARK: Who has the controller

  /// The game has it unless something of Ready is on screen over it.
  @MainActor var controllerBelongsToGame: Bool {
    session?.running == true && !gameInterfaceVisible && !wineWindowCardInputGate.enabled && launchSplash == nil
  }
  @MainActor func updateControllerFocus() {
    if controllerBelongsToGame {
      keyboard.close()
      controlPopover.sharedBluetooth.stopSearching()
    }
    controllerService.setGameFocus(controllerBelongsToGame)
  }

  /// SessionManager: CHANGE nil when the session is over.
  @MainActor func controllerSessionChanged(_ change: ControllerService.Session?) {
    controllerFocusTimer?.invalidate()
    controllerFocusTimer = nil
    guard let change else {
      controllerService.endGame()
      updateControllerFocus()
      return
    }
    controllerService.beginGame(change)
    // Every change of focus is announced; this only corrects one that was missed,
    // because a pad that stays with the wrong side would be useless.
    let timer = Timer(timeInterval: 1, repeats: true) { [weak self] _ in
      MainActor.assumeIsolated { self?.updateControllerFocus() }
    }
    timer.tolerance = 0.5
    RunLoop.main.add(timer, forMode: .common)
    controllerFocusTimer = timer
    updateControllerFocus()
  }

  // MARK: Actions

  @MainActor private func receiveController(_ event: ControllerNavigator.Event) {
    defer { DispatchQueue.main.async { [weak self] in MainActor.assumeIsolated { self?.updateControllerFocus() } } }
    if keyboard.controller(event) { return }
    if let setup = activeAccountPopup?.inlineHost ?? onboarding?.view, !dialogs.isPresenting {
      guard NSApp.isActive else { return }
      switch event {
      case .move(.left), .move(.up), .previous: setup.move(-1)
      case .move(.right), .move(.down), .next: setup.move(1)
      case .activate: setup.performAction()
      case .cancel: setup.performAction(.back)
      default: break
      }
      return
    }
    let running = session?.running == true
    if NSApp.isActive, window.isKeyWindow, window.isOnActiveSpace {
      switch event {
      case .guide, .menu: if webApps.toggleOverlay() { return }
      default: break
      }
    }
    if case .webApp = canvas.section, !dialogs.isPresenting {
      guard NSApp.isActive, window.isKeyWindow, window.isOnActiveSpace else { return }
      switch event {
      case .guide, .menu: return
      case .cancel: webApps.controllerBack(); return
      case .settingsTab(let step): webApps.controllerToolbar(step < 0); return
      default: break
      }
    }
    let overGame = gameInterfaceVisible || wineWindowCardInputGate.enabled || launchSplash != nil
    switch event {
    case .guide: if running && launchSplash == nil { toggleGameOverlay() }
    case .menu: if running && launchSplash == nil { toggleGameOverlay() } else if !running { routeController(.profiles) }
    case _ where running && !overGame: break // GameController still reports the pads of a game that reads them itself
    case .move(.up): routeController(.move(.up))
    case .move(.down): routeController(.move(.down))
    case .move(.left): routeController(.move(.left))
    case .move(.right): routeController(.move(.right))
    case .activate: keyboard.pressing { routeController(.activate) }
    case .cancel: routeController(.cancel)
    case .north: toggleLibraryAlphabet()
    case .west: break // only the keyboard uses it
    case .previous: routeController(.previousStore)
    case .next: routeController(.nextStore)
    case .settingsTab(let step):
      guard NSApp.isActive, !dialogs.isPresenting, !maintenanceInProgress,
        controlPopover.current == nil, activeAccountPopup == nil, !permissionRequestInProgress,
        NSApp.modalWindow == nil, window.attachedSheet == nil,
        controllerSettingsView?.capturesController != true else { return }
      if displayLibraryProbe?.routeSettingsTab(step) == true { return }
      _ = pages.moveSettingsTab(step)
    }
  }

  @MainActor private func toggleGameOverlay() {
    guard NSApp.isActive, window.isKeyWindow, window.isOnActiveSpace else { return }
    session.overlayToggle()
  }

  @MainActor func routeController(_ action: ControllerNavigation.Action) {
    if let setup = activeAccountPopup?.inlineHost ?? onboarding?.view, !dialogs.isPresenting {
      switch action {
      case .move(.left), .move(.up), .previousStore: setup.move(-1)
      case .move(.right), .move(.down), .nextStore: setup.move(1)
      case .activate: setup.performAction()
      case .cancel: setup.performAction(.back)
      default: break
      }
      return
    }
    if let page = controllerSettingsView, page.window === window, page.capturesController, NSApp.isActive {
      _ = page.handleController(action) // the sticks are being measured: they must not move anything else
      return
    }
    if !canvas.externalLibraryActive && canNavigateInterfaceWhilePlaying && NSApp.isActive {
      switch action {
      case .cancel: ReadyInterfaceSounds.play(.back)
      case .move where webApps.controllerInContent: break
      case .move where canvas.section != .library || pages.isPresenting: ReadyInterfaceSounds.play(.movement)
      default: break
      }
    }
    if controlPopover.controller(action) { return }
    if !dialogs.isPresenting, NSApp.isActive, webApps.controller(action) { return }
    if !dialogs.isPresenting, activeAccountPopup == nil, NSApp.isActive,
       action == .previousStore || action == .nextStore,
       canvas.section == .library || (canvas.section == .settings && pages.showingSettingsList) {
      let step = action == .previousStore ? -1 : 1
      if displayLibraryProbe?.routeSettingsTab(step) == true { return }
      if canvas.section == .settings { _ = pages.moveSettingsTab(step) }
      else {
        canvas.beginNavigation()
        stepHeaderTab(step)
      }
      return
    }
    if canvas.headerTab == .social, !dialogs.isPresenting, NSApp.isActive, activeAccountPopup == nil,
       action == .previousStore || action == .nextStore {
      stepHeaderTab(action == .previousStore ? -1 : 1)
      return
    }
    if displayLibraryProbe?.routeController(action) == true { return }
    if NSApp.isActive, let menu=window.firstResponder as?MetalDropdownOverlay, menu.handleController(action) { return }
    if let splash = launchSplash, !splash.backgroundPreparation, splash.window === window, NSApp.isActive, !gameInterfaceVisible,
      hostedPresentation?.windowCardsVisible != true {
      _ = splash.handleController(action)
      return
    }
    if gameInterfaceVisible {
      _ = handleGameInterfaceController(action)
      return
    }
    if let presentation = hostedPresentation, NSApp.isActive, presentation.windowCardsVisible {
      switch action {
      case .move(.left), .previousStore: presentation.moveWineCard(-1)
      case .move(.right), .nextStore: presentation.moveWineCard(1)
      case .activate: presentation.enterWineCard()
      case .cancel: _ = launchSplash?.handleController(.cancel)
      default: break
      }
      return
    }
    if dialogs.isPresenting {
      guard canNavigateInterfaceWhilePlaying, NSApp.isActive else { return }
      dialogs.handleController(action)
      return
    }
    if pages.isPresenting {
      guard canNavigateInterfaceWhilePlaying, !maintenanceInProgress, NSApp.isActive else { return }
      if let page = controllerSettingsView, page.window === window, !pages.settingsNavigationFocused,
         page.handleController(action) { return }
      if let downloads = readyDownloadsView, downloads.handleController(action) { return }
      if let detail = gameDetailView, detail.window === window, detail.handleController(action) { return }
      if let install = installationPickerView, install.window === window, install.handleController(action) { return }
      if action == .profiles { profiles(); return }
      if action == .previousStore || action == .nextStore {
        if canvas.section != .settings { navigateToLibrary() }
        return
      }
      if action == .cancel {
        if !pages.backFromSettings() { ReadyInterfaceSounds.play(.back); navigateToLibrary(store: canvas.filter, preservingSelection: true) }
        return
      }
      if !pages.handleController(action) { canvas.handleShellController(action) }
      return
    }
    let modal = NSApp.modalWindow ?? window.attachedSheet
    switch ControllerNavigation.destination(
      running: session.running && !canNavigateInterfaceWhilePlaying, maintenance: maintenanceInProgress, active: NSApp.isActive,
      hasModal: modal != nil, authentication: authenticationSession != nil)
    {
    case .ignore: return
    case .modal:
      if let modal { ControllerNavigation.handleModal(action, window: modal) }
      return
    case .authentication:
      if action == .cancel { cancelAuthentication() }
      return
    case .library: break
    }
    if action == .profiles { profiles() }
    else { canvas.handleHomeNavigation(action) }
  }

  // MARK: Settings page

  @MainActor func showControllerSettings(onBack: (() -> Void)? = nil) {
    guard !gameCloseActive, !maintenanceInProgress, canNavigateInterfaceWhilePlaying else { return }
    beginSettingsSection(.controllers, onBack: onBack)
    let view = ControllerSettingsView(service: controllerService, state: controllerSettingsState)
    view.gameTitle = canvas.currentGameName
    view.onImport = { [weak self] in self?.importControllerProfile() }
    view.onExport = { [weak self] profile, calibration in self?.exportControllerProfile(profile, calibration) }
    view.onProjection = { [weak self] in
      guard let probe = self?.displayLibraryProbe, probe.isRunning else { return }
      probe.scheduleLibraryRefresh()
    }
    controllerSettingsView = view
    presentDialog(title: loc("Controller"),
      message: loc("Collegamento, risposta delle levette, pulsanti e profili per ogni gioco Windows."),
      content: view, actions: []) { _ in }
  }

  @MainActor private func importControllerProfile() {
    let downloads = FileManager.default.urls(for: .downloadsDirectory, in: .userDomainMask).first
      ?? FileManager.default.homeDirectoryForCurrentUser
    selectLocalFile(title: loc("Importa un profilo del controller"), prompt: loc("Importa"), directory: downloads, mode: .file) { [weak self] file in
      guard let self else { return }
      MainActor.assumeIsolated {
        let state = self.controllerSettingsState
        state.tab = .profiles
        if let file {
          do { state.notice = try self.importControllerProfile(file) }
          catch { state.notice = loc("Importazione non riuscita: %1$@", locError(error)) }
        }
        DispatchQueue.main.async { MainActor.assumeIsolated { self.showControllerSettings() } }
      }
    }
  }

  @MainActor private func importControllerProfile(_ file: URL) throws -> String {
    let size = try file.resourceValues(forKeys: [.fileSizeKey]).fileSize ?? 0
    guard size <= ControllerMapperFile.maximumSize else { throw ControllerMapperFile.Failure.unreadable }
    let profile = try ControllerMapperFile.read(Data(contentsOf: file), name: file.deletingPathExtension().lastPathComponent)
    return controllerService.adopt(profile, device: controllerService.device(key: controllerSettingsState.device) ?? controllerService.controllers.first,
      state: controllerSettingsState)
  }

  @MainActor private func exportControllerProfile(_ profile: ControllerProfile, _ calibration: ControllerCalibration?) {
    let downloads = FileManager.default.urls(for: .downloadsDirectory, in: .userDomainMask).first
      ?? FileManager.default.homeDirectoryForCurrentUser
    selectLocalFile(title: loc("Esporta “%1$@”", profile.name), prompt: loc("Esporta qui"), directory: downloads, mode: .directory) { [weak self] folder in
      guard let self else { return }
      MainActor.assumeIsolated {
        let state = self.controllerSettingsState
        state.tab = .profiles
        if let folder {
          do {
            let file = try ControllerMapperFile.export(profile, calibration: calibration, to: folder)
            state.notice = loc("Esportato in “%1$@”.", file.lastPathComponent)
          } catch { state.notice = loc("Esportazione non riuscita: %1$@", locError(error)) }
        }
        DispatchQueue.main.async { MainActor.assumeIsolated { self.showControllerSettings() } }
      }
    }
  }
}

extension ControllerService {
  /// Adds an imported profile and selects it. The calibration of the file is
  /// filed under DEVICE only when that pad has none of its own.
  func adopt(_ profile: ControllerProfile, device: ControllerDevice?, state: ControllerSettingsState) -> String {
    store.update { $0.add(profile) }
    state.family = profile.family
    state.profile = profile.id
    let name = store.library.profile(profile.id)?.name ?? profile.name
    var message = loc("Importato “%1$@” per %2$@.", name, profile.family.title)
    guard profile.importedCalibration != nil else { return message }
    if let device, device.family == profile.family {
      if calibration(device)?.isNeutral != false {
        useImportedCalibration(device, from: profile)
        message += " " + loc("Le misure del file ora sono quelle di questo controller.")
      } else {
        message += " " + loc("Questo controller tiene le sue misure; quelle del file si possono applicare nella scheda Calibrazione.")
      }
    } else {
      message += " " + loc("Le misure del file valgono per i controller di questo tipo non ancora calibrati.")
    }
    return message
  }
}

extension ControllerMapperFile {
  /// Never replaces a file that is already there.
  static func export(_ profile: ControllerProfile, calibration: ControllerCalibration?, to folder: URL) throws -> URL {
    let data = try write(profile, calibration: calibration)
    let allowed = CharacterSet.alphanumerics.union(CharacterSet(charactersIn: " -_().,"))
    let clean = String(profile.name.unicodeScalars.map { allowed.contains($0) ? Character($0) : "-" })
      .trimmingCharacters(in: CharacterSet(charactersIn: " ."))
    let base = clean.isEmpty ? "Profilo" : clean
    for number in 1...999 {
      let file = folder.appendingPathComponent(number == 1 ? base + ".json" : "\(base) \(number).json")
      do {
        try data.write(to: file, options: .withoutOverwriting)
        return file
      } catch CocoaError.fileWriteFileExists { continue }
    }
    throw CocoaError(.fileWriteFileExists)
  }
}

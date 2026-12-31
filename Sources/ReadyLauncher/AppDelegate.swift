// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import CoreImage
import LauncherCore
import Metal
import ReadyHostedView

final class ReadyWindow: NSWindow {
  let listFocus = ReadyListFocus()

  override func makeFirstResponder(_ responder: NSResponder?) -> Bool {
    guard super.makeFirstResponder(responder) else { return false }
    listFocus.focus(firstResponder)
    return true
  }

  weak var socialHeader: ReadySocialNavigation?
  var settingsKey: ((NSEvent) -> Bool)?
  var webAppKey: ((NSEvent) -> Bool)?
  /// The on-screen keyboard sees keys and clicks first.
  var keyboardInput: ((NSEvent) -> Bool)?
  var toggleGameHUD: ((NSEvent) -> Bool)?

  static func isGameHUDShortcut(_ event: NSEvent) -> Bool {
    let modifiers: NSEvent.ModifierFlags = [.control, .option, .shift, .command]
    return event.modifierFlags.intersection(modifiers) == [.control, .option]
      && event.charactersIgnoringModifiers?.lowercased() == "m"
  }
  override var canBecomeKey: Bool { true }
  override var canBecomeMain: Bool { true }
  override func sendEvent(_ event: NSEvent) {
    switch event.type {
    case .keyDown:
      if keyboardInput?(event) == true { return }
      if webAppKey?(event) == true { return }
      if Self.isGameHUDShortcut(event), toggleGameHUD?(event) == true { return }
      if settingsKey?(event) == true { return }
    case .keyUp:
      if event.keyCode == 49, webAppKey?(event) == true { return }
    case .mouseMoved, .leftMouseDragged, .rightMouseDragged, .otherMouseDragged,
         .leftMouseDown, .rightMouseDown, .otherMouseDown, .scrollWheel:
      if event.type == .leftMouseDown || event.type == .rightMouseDown { _ = keyboardInput?(event) }
      (contentView as? MetalCanvas)?.pointerInput()
      socialHeader?.trackPointer(event.locationInWindow)
      if event.type != .scrollWheel { listFocus.point(event.locationInWindow,in:self) }
    default: break
    }
    super.sendEvent(event)
    if event.type == .scrollWheel { listFocus.point(event.locationInWindow,in:self) }
  }
  override func cancelOperation(_ sender:Any?){
    guard !styleMask.contains(.fullScreen) else{return}
    super.cancelOperation(sender)
  }
}
final class AppDelegate: NSObject, NSApplicationDelegate, NSWindowDelegate, NSMenuItemValidation {
  let paths: LauncherPaths
  let project: URL
  var runtimeRoot: URL
  var repository: LibraryRepository!
  var state = LibraryState.initial()
  var window: ReadyWindow!
  var canvas: MetalCanvas!
  @MainActor lazy var controlPopover = ControlPopoverHost(self)
  @MainActor lazy var keyboard = KeyboardHost(self)
  @MainActor lazy var webApps = WebApps(app: self)
  @MainActor lazy var recorder = makeRecorder()
  @MainActor weak var recordingSettingsView: RecordingSettingsView?
  var session: SessionManager!
  var externalGPUControlRegistry: ExternalGPUControlRegistry?
  var externalGPUBackendCoordinator: ExternalGPUBackendCoordinator?
  var openPCISetup: OpenPCISetupCoordinator?
  var runtimeClientsConfigurationGeneration: UInt64 = 0
  let runtimeClientsConfigurationLock = NSLock()
  var runtimeClientsConfigurationClosing = false
  let backendOwnershipQueue = DispatchQueue(label: "ready.external-gpu.owner-reconfiguration")
  var backendOwnerBarrierHealthy = true
  @MainActor lazy var controllerService = makeControllerService()
  @MainActor lazy var controllerSettingsState = ControllerSettingsState()
  weak var controllerSettingsView: ControllerSettingsView?
  var controllerFocusTimer: Timer?
  let wineWindowCardInputGate=WineCardControllerGate()
  var storeClient: StoreClient!
  var steamAccounts: SteamAccountCoordinator!
  var steamNetwork: (any ReadySteamSessionHandling)?
  var steamAccountView: SteamAccountView?
  var epicNetwork: EpicClientSession?
  var xboxNetwork: XboxClientSession?
  var xboxAccess: (service: String, access: XboxAccountAccess)?
  var epicUpdates: ReadyEpicUpdates?
  var steamUpdates: ReadySteamUpdates?
  var accountSettingsView: AccountSettingsView?
  var activeAccountPopup: StoreAccountPopup?
  var epicLibrarySynced = false
  var epicSocial: ReadySocialCoordinator?
  var epicSocialAssets: ReadySocialAssets?
  var activeSocialStore: Store = .steam
  var readySocial:ReadySocialCoordinator?
  var readySocialAssets:ReadySocialAssets?
  var readySocialView:ReadySocialView?
  var readyRequestsView:ReadyRequestsView?
  var readyAddFriendView:ReadyAddFriendView?
  var socialOnlineAccessory:ReadySocialOnlineAccessory?
  var readyAchievementsView:ReadyAchievementsView?
  var achievementStateCache:ReadyAchievementCache?
  var gameAchievementsSidebar:ReadyAchievementsView?
  var pendingGameInvite:(invite:ReadyGameInvite,profile:UUID,account:String)?
  var steamGuardChallenge: String?
  var readyDownloads: ReadyDownloads?
  var readyDownloadsView: ReadyDownloadsView?
  var steamLibrary: SteamLibraryCoordinator?
  var gameDetailView: GameDetailView?
  var gameDetailID: String?
  var launchSplash: GameLaunchSplash?
  var launchSplashID: UUID?
  /// The launch that the player has just cancelled. Its end is not an error.
  var cancelledLaunch: UUID?
  var launchReturnGame: (id:String,profile:UUID)?
  var activeGameSession:ReadyGameSessionIdentity? {
    didSet {
      if oldValue?.generation != activeGameSession?.generation {
        PerformanceMonitor.shared.trackGame(activeGameSession != nil)
      }
    }
  }
  var gameCloseState:ReadyGameCloseState?
  var gameSessionPage:GameSessionPageView?
  var launcherReturnID:UUID?
  var steamGameAuthorization: SteamGameAuthorization?
  var steamNativeGame: SteamNativeGameSession?
  var steamWinePreparation: SteamWineSessionPreparation?
  @MainActor var gameCloudRun: GameCloudRun?
  @MainActor var gameCloudJob: GameCloudSyncJob?
  @MainActor var gameCloudQuit: (() -> Void)?
  @MainActor lazy var residentServices = ResidentSteamServices(app:self)
  var hostedPresentation:HostedGamePresentationController?
  var hostedWindowPlacement:HostedWindowPlacement?
  var displayLibraryProbe: DisplayLibraryProbe?
  private(set) var quittingResidentDisplay = false
  /// The "close the game and ready?" confirmation of a quit that arrived during a session.
  private var pendingQuitConfirmation: UUID?
  weak var displayPreferencesView: ReadyPreferencesView?
  weak var displayOutputSettingsView: DisplayOutputSettingsView?
  var displayLibraryLaunch: DisplayLibraryLaunch?
  var releasedDisplayLibrary: DisplayLibraryLaunch?
  var releasedLibraryRestarts = false
  var serviceLoss: Date?
  var displayHardwareObserver: ExternalGPUHardwareObserver?
  var pendingDisplayAttach: DispatchWorkItem?
  /// The screens the running library was started for (Impostazioni › Schermo).
  var displayLibraryRoute: ResidentVideoRoute?
  var displayRoutingObservers: [NSObjectProtocol] = []
  var displayRoutingSwitching = false
  var displayGPUAlternatives = [UInt64]()
  var steamLaunchContinuation: (() -> Void)?
  var steamLaunchCancellation: (() -> Void)?
  var steamAccountDialog: UUID?
  var steamPreparationID: UUID?
  var steamCatalogUpdate: DispatchWorkItem?
  var libraryWatcher: LibraryIntegrityWatcher?
  var integrityReconciliationInProgress = false
  var pendingIntegrityCheck = false
  var appActiveObserver: NSObjectProtocol?
  var volumeObservers = [NSObjectProtocol]()
  var unavailableLaunches = [String: String]()
  lazy var storageLibraries = StorageLibraryRepository(paths: paths)
  var storageReturnGameID: String?
  var installationPickerView: GameInstallationView?
  var installationPickerID: UUID?
  lazy var gameStorageSizes = GameStorageSizeService(directory: paths.root.appendingPathComponent("Storage",isDirectory:true))
  var gameStorageRequest = UUID()
  let storageWork = DispatchQueue(label:"app.ready.storage-operations",qos:.utility)
  var activeOtherStorageJobs=Set<String>()
  var automaticInstallations=[String:UUID]()
  @MainActor lazy var installChoice = InstallChoice()
  /// Replaced in the tests, which never look at the disks of this Mac.
  var installVolumes: () -> [InstallVolume] = InstallVolumes.available
  @MainActor lazy var installPlanSource: GameInstallPlan.Source = { [weak self] game, variant, receive in
    self?.requestGameStoragePlan(game: game, variant: variant, completion: receive)
  }
  @MainActor var installationAfterSignIn: (store: Store, profile: UUID, resume: () -> Void)?
  var steamConnectionDiagnosticSignature = ""
  var steamPlayingDiagnosticSignature = ""
  var socialPrivacyDiagnosticSignature = ""
  lazy var dialogs = ReadyDialogPresenter(window: { [weak self] in self?.window })
  lazy var pages: ReadyPagePresenter = {
    let presenter = ReadyPagePresenter(window: { [weak self] in self?.window }, host: { [weak self] in self?.canvas })
    presenter.onNeedsLanding = { [weak self] in self?.pageNeedsLanding() }
    presenter.canNavigate = { [weak self] in
      guard let self else { return false }
      return !self.maintenanceInProgress && !self.permissionStartupActive && !self.permissionRequestInProgress && self.canNavigateInterfaceWhilePlaying
    }
    return presenter
  }()
  var settingsPageSection: SettingsPageSection?
  @MainActor lazy var themeWriter = ReadyThemeWriter(root:paths.root)
  @MainActor weak var interfaceSettingsView: InterfaceSettingsView?
  /// The screen that Settings covers, or the library when there is none.
  var settingsBack: (() -> Void)?
  /// Shows again a page that its section alone does not identify.
  var pageReopening: (() -> Void)?
  @MainActor lazy var permissionCoordinator=ReadyPermissionCoordinator(backend:ReadySystemPermissions())
  var permissionView:ReadyPermissionView?
  var permissionPageID:UUID?
  var permissionActivationObserver:NSObjectProtocol?
  var permissionRefreshTimer:Timer?
  @MainActor var onboarding: ReadyOnboarding?
  var permissionStartupActive=false
  var normalStartupCompleted=false
  var permissionRequestInProgress:Bool{permissionView != nil && MainActor.assumeIsolated{permissionCoordinator.requesting != nil}}
  var pageNavigationTransition = false
  var qrDialog: UUID?
  var qrImage: NSImageView?
  var steamAuthDiagnostics: SteamAuthDiagnostics?
  var authenticationSession: UUID?
  var authenticationRequest: UUID?
  var steamAuthenticationRequest: UUID?
  var pendingLaunch: UUID?
  var displayRoutingDeferred = false
  var maintenanceInProgress = false
  var backgroundNotices = [String]()
  init(project: URL, runtimeRoot: URL? = nil, paths: LauncherPaths = LauncherPaths()) {
    self.project = project
    self.runtimeRoot = runtimeRoot ?? project.appendingPathComponent("Runtime")
    self.paths = paths
  }
  func applicationSupportsSecureRestorableState(_ app: NSApplication) -> Bool { true }

  func applicationDidFinishLaunching(_ notification: Notification) {
    MainActor.assumeIsolated {
      _ = ReadyWineProcess.inherited
      WineNetworkSettings.shared.start()
    }
    do {
      repository = LibraryRepository(paths: paths)
      state = try repository.load()
      state = try LegacyMigration.reconcileLibrary(state, paths: paths)
      if state.isMetricsHUDActive {
        PerformanceOverlaySettings.migrateLegacyHUD()
        state.metricsHUDEnabled = false
      }
      try repository.save(state)
    } catch { showError(error) }
    guard let device = MTLCreateSystemDefaultDevice() else {
      showError(LauncherError.unavailable(loc("Questo Mac non dispone di Metal.")))
      NSApp.terminate(nil)
      return
    }
    configureRuntimeClients()
    window = ReadyWindow(
      contentRect: NSRect(x: 0, y: 0, width: 1240, height: 760),
      styleMask: [.titled, .closable, .miniaturizable, .resizable, .fullSizeContentView],
      backing: .buffered, defer: false)
    window.title = "ready"
    window.titleVisibility = .hidden
    window.titlebarAppearsTransparent = true
    window.isOpaque = true
    window.backgroundColor = .black
    window.collectionBehavior = [.fullScreenPrimary,.fullScreenDisallowsTiling]
    window.minSize = NSSize(width: 900, height: 620)
    window.delegate = self
    window.toggleGameHUD = { [weak self] event in
      guard let self, self.session?.running == true, !self.gameCloseActive,
        !self.dialogs.isPresenting, NSApp.modalWindow == nil, self.window.attachedSheet == nil
      else { return false }
      if !event.isARepeat { PerformanceOverlaySettings.update { $0.showOnGame.toggle() } }
      return true
    }
    window.keyboardInput = { [weak self] event in
      MainActor.assumeIsolated {
        guard let keyboard = self?.keyboard, keyboard.isOpen else { return false }
        if event.type == .keyDown { return keyboard.physicalKey(event) }
        keyboard.physicalPointer(event)
        return false
      }
    }
    window.settingsKey = { [weak self] event in
      guard let self, self.canvas?.section == .settings || self.canvas?.section == .steamAccount, !self.dialogs.isPresenting,
        self.activeAccountPopup == nil, NSApp.modalWindow == nil, self.window.attachedSheet == nil,
        MainActor.assumeIsolated({ self.controlPopover.current == nil }) else { return false }
      if self.canvas?.section == .steamAccount { return self.pages.handleSocialKey(event) }
      return self.pages.handleSettingsKey(event)
    }
    let args = CommandLine.arguments
    let preview = args.firstIndex(of: "--preview").map { args.indices.contains($0+1) } ?? false
    var interactive = !preview && !args.contains("--steam-auth-status") &&
      !args.contains("--background-error-self-test") && !args.contains("--graphics-self-test")
    #if DEBUG
    if args.contains("--data-root") && args.contains("--skip-permission-setup") { interactive = false }
    #endif
    permissionStartupActive = interactive
    canvas = MetalCanvas(frame: NSRect(x: 0, y: 0, width: 1240, height: 760), device: device)
    canvas.setupActive = interactive
    canvas.theme = ReadySetupRecord.read(in:paths.root)?.color ?? .violet
    canvas.autoresizingMask = [.width, .height]
    canvas.interfaceFactor = MainActor.assumeIsolated { InterfaceScaleSettings.load().factor ?? 1 }
    canvas.state = state
    if LegacyMigration.requiresRecovery(paths: paths) {
      canvas.message = loc("Operazione sui dati interrotta · Apri Libreria → Dati e ripristino")
    }
    canvas.evaluationMode = activeRuntime().evaluationModeEnabled == true
    canvas.onAction = { [weak self] in self?.action($0) }
    MainActor.assumeIsolated { connectLibraryNavigation() }
    window.contentView = canvas
    dialogs.attach()
    window.center()
    setupMenu()
    setupControllers()

    if let index = args.firstIndex(of: "--steam-auth-status") {
      do {
        guard args.indices.contains(index + 1), args[index + 1].hasPrefix("/") else {
          throw LauncherError.invalid(loc("Percorso diagnostico dell’accesso non valido."))
        }
        let diagnostics = try SteamAuthDiagnostics(
          delegate: self, status: URL(fileURLWithPath: args[index + 1]))
        steamAuthDiagnostics = diagnostics
        try diagnostics.start()
      } catch { showError(error) }
      window.makeKeyAndOrderFront(nil)
      NSApp.activate(ignoringOtherApps: true)
      return
    }
    if args.contains("--background-error-self-test") {
      runBackgroundErrorProbe()
      return
    }
    if args.contains("--graphics-self-test") {
      window.makeKeyAndOrderFront(nil)
      DispatchQueue.main.asyncAfter(deadline: .now() + 0.4) { [self] in
        canvas.refresh()
        let before = canvas.allocatedTextureBytes
        let gpuBefore = device.currentAllocatedSize
        canvas.releaseGraphics()
        window.orderOut(nil)
        window.contentView = nil
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.3) { [self] in
          let after = canvas.allocatedTextureBytes
          let report: [String: Any] = [
            "canvasTextureBytesBefore": before, "canvasTextureBytesDuringGame": after,
            "gpuAllocatedBytesBefore": gpuBefore,
            "gpuAllocatedBytesAfter": device.currentAllocatedSize, "pass": before > 0 && after == 0,
            "directToDisplayVerified": false,
          ]
          if var data = try? JSONSerialization.data(
            withJSONObject: report, options: [.prettyPrinted, .sortedKeys])
          {
            data.append(0x0a)
            FileHandle.standardOutput.write(data)
          }
          NSApp.terminate(nil)
        }
      }
      return
    }
    if let i = args.firstIndex(of: "--preview"), args.indices.contains(i + 1) {
      if let size = ProcessInfo.processInfo.environment["READY_PREVIEW_SIZE"] {
        let pixels = size.split(separator: "x").compactMap { Int($0) }
        if pixels.count == 2, (900...3840).contains(pixels[0]), (620...2160).contains(pixels[1]) {
          canvas.setFrameSize(CGSize(width: pixels[0], height: pixels[1]))
        }
      }
      if let page = ProcessInfo.processInfo.environment["READY_PREVIEW_PAGE"] {
        MainActor.assumeIsolated {
          if let tab = LibraryTab(rawValue:page) { canvas.switchLibrary(to:tab, sound:false) }
          else if page.hasPrefix("game:") { showGameDetails(id: String(page.dropFirst(5))) }
          else if page == "settings" { settings() }
          else if page == "downloads" { showReadyDownloads() }
          else if page == "social" { showReadySocial() }
          else if page == "browser" { webApps.open(.browser) }
          else if page == "store:gog" || page == "store:amazon" {
            showAccountSettings()
            showStoreAccountPopup(store: page == "store:gog" ? .gog : .amazon)
          }
          else if let section = SettingsPageSection(rawValue: page) { openSettingsSection(section) }
          pages.layoutCurrentNow()
        }
      }
      let output = URL(fileURLWithPath: args[i + 1])
      let save = { [self] in
        do {
          let popup = MainActor.assumeIsolated { activeAccountPopup }
          try canvas.writePreview(output, presentedView: pages.displaySurface, popup: popup)
          print("Preview saved: \(output.path)")
        } catch { print(error.localizedDescription) }
        NSApp.terminate(nil)
      }
      if let value = ProcessInfo.processInfo.environment["READY_PREVIEW_SETTLE_SECONDS"],
        let delay = Double(value), delay.isFinite, (0...5).contains(delay), delay > 0 {
        canvas.prepareLibraryArtwork(preview:true)
        DispatchQueue.main.asyncAfter(deadline: .now() + delay) { save() }
      } else {
        save()
      }
      return
    }
    MainActor.assumeIsolated {
      if interactive {
        onboarding = ReadyOnboarding(self)
        onboarding?.begin()
      }
    }
    window.makeKeyAndOrderFront(nil)
    MainActor.assumeIsolated { _ = window.makeFirstResponder(onboarding?.view ?? canvas as NSView) }
    NSApp.activate(ignoringOtherApps: true)
    MainActor.assumeIsolated{
      ReadyInterfaceSounds.prepare()
      AnswerWatch.shared.start()
      observeDisplayRouting()
      // With Wine in a process of its own, Ready never opens the card.
      if (onboarding == nil || onboarding?.view.projection != nil),
         !ReadyWineRoute.libraryNeedsNoCard, let launch = DisplayLibraryLaunch.discover(arguments: args) {
        if DisplayLibraryProbe.recoverOnMac(launch) {
          canvas.showStatus(loc("La sessione video esterna si è interrotta. Ready resta sul Mac per questo avvio. Riapri Ready per riprovare con la eGPU."))
          if onboarding == nil { completeNormalStartupAfterPrivacy() }
          return
        }
        displayLibraryLaunch = launch
        let present = launch.automatic ? observeDisplayHardware() : true
        if present || launch.environment["READY_LINUX_GPU_PCI_ID"] != nil || launch.environment["READY_LINUX_GPU_VENDOR"] != nil {
          do {
            try startDisplayLibrary(launch)
            #if DEBUG
            if args.contains("--exercise-resident-idle-quit"), args.contains("--data-root"),
               args.contains("--display-library"), args.contains("--skip-permission-setup") {
              DispatchQueue.main.asyncAfter(deadline: .now() + 6) { [weak self] in
                guard let self, self.displayLibraryProbe?.isResidentDisplay == true,
                      self.pendingLaunch == nil, !self.session.running else { return }
                FileHandle.standardError.write(Data("READY_RESIDENT_IDLE_QUIT requested=1\n".utf8))
                NSApp.terminate(nil)
              }
            }
            #endif
            if onboarding == nil && launch.automatic && launch.environment["READY_DISPLAY_LIBRARY_SECONDS"] == nil {
              completeNormalStartupAfterPrivacy(externalDisplay: true)
            }
            return
          } catch { showError(error) }
        }
      }
      if onboarding == nil { completeNormalStartupAfterPrivacy() }
    }
  }
  func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool {
    return !CommandLine.arguments.contains("--graphics-self-test") && !session.running
      && !maintenanceInProgress
  }
  func windowShouldClose(_ sender: NSWindow) -> Bool {
    if MainActor.assumeIsolated({gameDetailView?.dismissOptionsPopup()==true}){return false}
    if gameCloseActive{return false}
    if let splash=launchSplash,splash.window===window,let cancel=splash.onCancel{cancel();return false}
    if hostedPresentation != nil,session?.running==true{
      if let identity=activeGameSession{MainActor.assumeIsolated{_=requestGameClose(gameID:identity.gameID)}}else{session.quit(origin:.windowClose)}
      return false
    }
    if dialogs.isPresenting {
      dialogs.cancelCurrent()
      return false
    }
    return !maintenanceInProgress && !MainActor.assumeIsolated { gameCloudFinishing }
  }
  func windowWillClose(_ notification: Notification) {
    if (notification.object as? NSWindow) === window {
      MainActor.assumeIsolated {
        finishLaunchSplash()
        if session?.running == true {
          // SessionManager reaps Wine and drains the external frame lease
          // before it stops/destroys the host callback context.
          session.quit(origin:.windowClose)
        } else {
          hostedPresentation?.stop(preserveFullscreen:false)
          hostedWindowPlacement?.restore();hostedWindowPlacement=nil
        }
      }
      pageNavigationTransition = true
      pages.cancelCurrent()
      _ = pages.detachForSession()
      pageNavigationTransition = false
      cancelAuthentication()
      MainActor.assumeIsolated { cancelSteamGamePreparation() }
    }
  }
  func applicationWillTerminate(_ notification: Notification) {
    defer { WineNetworkPolicyFile.shared.removeFileAtExit() }
    PerformanceMonitor.shared.finishMeasurements()
    MainActor.assumeIsolated {
      onboarding?.cancel(); onboarding = nil
      themeWriter.flush()
      recorder.finishBeforeExit()
      webApps.reset()
      DisplayLibraryProbe.quitInOrder()
      openPCISetup?.stop()
      pendingDisplayAttach?.cancel()
      displayHardwareObserver?.stop()
    }
    runtimeClientsConfigurationLock.lock()
    runtimeClientsConfigurationClosing = true
    runtimeClientsConfigurationGeneration &+= 1
    runtimeClientsConfigurationLock.unlock()
    if let externalGPUBackendCoordinator {
      let stopped = DispatchSemaphore(value: 0)
      var stopSucceeded = false
      externalGPUBackendCoordinator.stop { didStop in
        stopSucceeded = didStop
        stopped.signal()
      }
      let completed = stopped.wait(timeout: .now() + 6) == .success
      if completed && stopSucceeded {
        self.externalGPUBackendCoordinator = nil
        externalGPUControlRegistry = nil
      }
    } else if let externalGPUControlRegistry {
      let stopped = DispatchSemaphore(value: 0)
      externalGPUControlRegistry.stop { stopped.signal() }
      _ = stopped.wait(timeout: .now() + 3)
      self.externalGPUControlRegistry = nil
    }
    libraryWatcher?.stop(); libraryWatcher = nil
    for observer in volumeObservers { NSWorkspace.shared.notificationCenter.removeObserver(observer) }
    volumeObservers.removeAll()
    if let obs = appActiveObserver { NotificationCenter.default.removeObserver(obs); appActiveObserver = nil }
    permissionRefreshTimer?.invalidate();permissionRefreshTimer=nil
    if let observer=permissionActivationObserver{NotificationCenter.default.removeObserver(observer);permissionActivationObserver=nil}
    steamCatalogUpdate?.cancel();steamCatalogUpdate=nil
    if let repository{try? repository.save(state)}
    MainActor.assumeIsolated {
      controllerFocusTimer?.invalidate()
      controllerService.stop()
      finishLaunchSplash()
      hostedPresentation?.stop(preserveFullscreen:false)
      hostedWindowPlacement?.restore();hostedWindowPlacement=nil
    }
  }
  func cancelAuthentication(closePanel: Bool = true) {
    authenticationSession = nil
    if let request = steamAuthenticationRequest {
      MainActor.assumeIsolated { steamAccounts?.cancel(request) }
    }
    steamAuthenticationRequest = nil
    if let request = authenticationRequest { storeClient?.cancel(request) }
    authenticationRequest = nil
    if closePanel {
      if let id = qrDialog { dismissDialog(id) }
      qrDialog = nil
      qrImage = nil
    }
  }
  func applicationShouldTerminate(_ sender: NSApplication) -> NSApplication.TerminateReply {
    if quittingResidentDisplay { return .terminateCancel }
    if maintenanceInProgress {
      showError(
        LauncherError.failed(loc("Attendi il termine dell’operazione sui dati prima di chiudere ready."))
      )
      return .terminateCancel
    }
    if dialogs.isPresenting { return .terminateCancel }
    if MainActor.assumeIsolated({ gameCloudFinishing && deferQuitForGameCloud(sender) }) {
      return .terminateLater
    }
    if session?.running == true {
      let hosted=MainActor.assumeIsolated{hostedPresentation?.active==true}
      if !hosted{window.contentView = canvas}
      window.makeKeyAndOrderFront(nil)
      // A quit Apple event can arrive while the fullscreen game Space is
      // inactive. Bring this exact app forward so its close confirmation
      // remains reachable instead of waiting behind a hidden window.
      _ = NSRunningApplication.current.activate(options: [.activateAllWindows])
      if pendingQuitConfirmation != nil { return .terminateCancel }
      pendingQuitConfirmation = presentDialog(
        title: loc("Chiudere il gioco e ready?"), message: loc("La sessione in corso verrà terminata."),
        actions: [.init(loc("Chiudi sessione"), role: .destructive), .init(loc("Annulla"), role: .cancel)]
      ) { [weak self] choice in
        guard let self else {
          NSApp.reply(toApplicationShouldTerminate: false)
          return
        }
        self.pendingQuitConfirmation = nil
        if choice == 0 {
          self.releasedDisplayLibrary = nil
          MainActor.assumeIsolated { self.recorder.stop() }
          let waitingForCloud = MainActor.assumeIsolated { self.deferQuitForGameCloud(sender) }
          self.session.quit()
          self.storeClient?.cancelAll()
          if !waitingForCloud {
            sender.reply(toApplicationShouldTerminate: true)
          }
        } else {
          if !hosted {
            self.window.orderOut(nil)
            self.window.contentView = nil
          }
          NSApp.reply(toApplicationShouldTerminate: false)
        }
      }
      return .terminateLater
    }
    // The resident Qt loop is embedded in AppKit's main thread. Returning
    // terminateLater here starts a nested AppKit wait which prevents Qt
    // from processing its own quit. Unwind first, then ask AppKit to quit
    // after the owner has returned and released the adapter.
    if let probe = displayLibraryProbe, MainActor.assumeIsolated({ probe.isResidentDisplay }) {
      quittingResidentDisplay = true
      MainActor.assumeIsolated {
        recorder.stop()
        pendingDisplayAttach?.cancel()
        displayHardwareObserver?.stop()
        displayLibraryLaunch = nil
        probe.stop { [weak self] in
          DispatchQueue.main.async {
            guard let self else { return }
            self.quittingResidentDisplay = false
            sender.terminate(nil)
          }
        }
      }
      return .terminateCancel
    }
    MainActor.assumeIsolated { recorder.stop() }
    storeClient?.cancelAll()
    pageNavigationTransition = true
    pages.cancelCurrent()
    _ = pages.detachForSession()
    pageNavigationTransition = false
    MainActor.assumeIsolated { cancelSteamGamePreparation();residentServices.reset() }
    MainActor.assumeIsolated { readyDownloads?.stop() }
    MainActor.assumeIsolated { steamLibrary?.stop(); steamLibrary=nil; steamNetwork?.stop(); xboxNetwork?.stop() }
    if let probe = displayLibraryProbe, MainActor.assumeIsolated({ probe.isRunning }) {
      MainActor.assumeIsolated { probe.stop { sender.reply(toApplicationShouldTerminate: true) } }
      return .terminateLater
    }
    return .terminateNow
  }
  func windowDidResignKey(_ notification: Notification) {
    MainActor.assumeIsolated { controlPopover.windowLostFocus() }
  }
  func windowDidResize(_ notification: Notification) {
    MainActor.assumeIsolated {
      if hostedPresentation?.active==true{hostedPresentation?.resize()}else{canvas?.refresh()}
      controlPopover.present()
      displayLibraryProbe?.scheduleLibraryRefresh()
    }
  }
  @MainActor func ensureReadyLaunchFullscreen(){
    guard let window else{return}
    let placement=hostedWindowPlacement ?? HostedWindowPlacement(window:window)
    hostedWindowPlacement=placement;placement.beginForLaunch()
  }
  func windowDidFailToEnterFullScreen(_ window:NSWindow) {
    guard window === self.window else{return}
    MainActor.assumeIsolated{hostedWindowPlacement?.failedToEnter()}
  }
  func windowDidFailToExitFullScreen(_ window:NSWindow) {
    guard window === self.window else{return}
    MainActor.assumeIsolated{
      hostedWindowPlacement?.failedToExit()
      hostedPresentation?.fullscreenTransitionFailed()
    }
  }
  // Called only at initial startup or while every session/store operation is idle.
  func configureRuntimeClients() {
    MainActor.assumeIsolated { cancelGameCloudForAccountChange();abandonGameCloseUI();finishLaunchSplash();steamLibrary?.stop();steamLibrary=nil;steamNetwork?.stop();steamNetwork = nil }
    let previousCoordinator = externalGPUBackendCoordinator
    let previousRegistry = externalGPUControlRegistry
    previousCoordinator?.cancelPendingStart()
    runtimeClientsConfigurationLock.lock()
    guard !runtimeClientsConfigurationClosing else {
      runtimeClientsConfigurationLock.unlock()
      return
    }
    runtimeClientsConfigurationGeneration &+= 1
    let configurationGeneration = runtimeClientsConfigurationGeneration
    runtimeClientsConfigurationLock.unlock()
    let usesInProcessEngine = activeRuntime().isInProcessEngine
    let externalGPUControlRegistry = ExternalGPUControlRegistry(
      paths: paths, startImmediately: false, backendLifecycleManaged: true)
    let backendCoordinator = ExternalGPUBackendCoordinator(
      paths: paths, controlRegistry: externalGPUControlRegistry)
    self.externalGPUControlRegistry = externalGPUControlRegistry
    self.externalGPUBackendCoordinator = backendCoordinator
    backendOwnershipQueue.async {
      [weak self, weak backendCoordinator, weak externalGPUControlRegistry] in
      guard let self, self.backendOwnerBarrierHealthy else {
        externalGPUControlRegistry?.backendLifecycleDidFail(
          loc("A previous external GPU backend owner did not stop; no new owner was started."))
        backendCoordinator?.stop()
        return
      }
      var stopped = true
      if let previousCoordinator {
        let semaphore = DispatchSemaphore(value: 0)
        var result = false
        previousCoordinator.stop { result = $0; semaphore.signal() }
        stopped = semaphore.wait(timeout: .now() + 6) == .success && result
      } else if let previousRegistry {
        let semaphore = DispatchSemaphore(value: 0)
        previousRegistry.stop { semaphore.signal() }
        stopped = semaphore.wait(timeout: .now() + 6) == .success
      }
      self.backendOwnerBarrierHealthy = stopped
      self.runtimeClientsConfigurationLock.lock()
      let isCurrent = !self.runtimeClientsConfigurationClosing
        && self.runtimeClientsConfigurationGeneration == configurationGeneration
      self.runtimeClientsConfigurationLock.unlock()
      guard stopped, isCurrent else {
        if !stopped {
          externalGPUControlRegistry?.backendLifecycleDidFail(
            loc("A previous external GPU backend owner did not stop; no new owner was started."))
        } else {
          backendCoordinator?.stop()
        }
        return
      }
      guard !usesInProcessEngine else { return }
      backendCoordinator?.start { [weak self] in
        guard let self else { return false }
        self.runtimeClientsConfigurationLock.lock()
        defer { self.runtimeClientsConfigurationLock.unlock() }
        return !self.runtimeClientsConfigurationClosing
          && self.runtimeClientsConfigurationGeneration == configurationGeneration
      }
    }
    session = SessionManager(paths: paths, project: project, runtimeRoot: runtimeRoot)
    session.externalGPURequestResolver = { [weak externalGPUControlRegistry] selection in
      guard let registry = externalGPUControlRegistry else {
        throw LauncherError.unavailable(loc("Il servizio GPU esterna non è disponibile."))
      }
      return try registry.executionRequest(for: selection)
    }
    session.nativeWindowRefresh = { [weak self] in
      let screen = self?.window?.screen ?? NSScreen.main
      return UInt32(max(1, screen?.maximumFramesPerSecond ?? 60))
    }
    session.nativeMonitorActive = { [weak self] registry in
      guard let probe = self?.displayLibraryProbe else { return false }
      return probe.directLibrary && probe.hasResidentOutput && !probe.macLibrary && probe.gpuRegistryID == registry
    }
    session.nativeCardAvailable = { [weak self] registry in
      guard let self else { return false }
      guard let probe = self.displayLibraryProbe, probe.isRunning else { return true }
      return probe.gpuRegistryID.map { $0 != registry } ?? false
    }
    session.preparePresentation = {[weak self] game,variant,sessionID,completion in
      guard let self else{completion(.failure(LauncherError.failed(loc("Finestra del launcher non disponibile."))));return}
      MainActor.assumeIsolated{self.prepareHostedGamePresentation(game:game,variant:variant,sessionID:sessionID,completion:completion)}
    }
    let presentationDataRoot=paths.root
    session.prepareWineMedia={runtime,prefix in
      guard let media=try WineMediaRuntimeBinding.load(stateRoot:presentationDataRoot,runtime:runtime)else{return ([:],[])}
      try media.prepare(prefix:prefix)
      return (media.environment,[media.root])
    }
    session.validateWinePresentation = {variant,runtime,plan in
      var roots=try WineHostedRuntimeBinding.load(stateRoot:presentationDataRoot,runtime:runtime,plan:plan,variant:variant,
        provisionIfMissing:true).sessionCodeReadRoots
      if let media=try WineMediaRuntimeBinding.load(stateRoot:presentationDataRoot,runtime:runtime){roots.append(media.root)}
      return roots
    }
    session.prepareWinePresentation = {[weak self] game,variant,sessionID,plan,completion in
      guard let self else{completion(.failure(LauncherError.failed(loc("Finestra del launcher non disponibile."))));return}
      MainActor.assumeIsolated{self.prepareWineHostedGamePresentation(game:game,variant:variant,sessionID:sessionID,plan:plan,completion:completion)}
    }
    session.prepareWineExternalFramePresentation = {[weak self] game,variant,sessionID,plan,frameUploadLease,completion in
      guard let self else{completion(.failure(LauncherError.failed(loc("Finestra del launcher non disponibile."))));return}
      MainActor.assumeIsolated {
        self.prepareWineHostedGamePresentation(
          game:game,variant:variant,sessionID:sessionID,plan:plan,
          frameUploadLease:frameUploadLease,completion:completion)
      }
    }
    // The actual callback/client factory is installed into SessionManager's
    // existing output-lease hooks. Its admission/config resolvers deliberately
    // remain unavailable until a trusted provider inventory and same-device
    // native WSI presenter are installed; uploader acceptance is not scanout.
    ReadyAppleExternalOutputProviderFactory.unavailable.install(into: session)
    session.prepareLinuxPresentation = { [weak self] game, profile in
      guard let self else { throw LauncherError.unavailable(loc("La finestra di Ready non è disponibile.")) }
      return try MainActor.assumeIsolated { try self.prepareLinuxGamePresentation(game: game, profile: profile) }
    }
    session.onControllerSession = { [weak self] change in
      MainActor.assumeIsolated { self?.controllerSessionChanged(change) }
    }
    session.onWillLaunch = { [weak self] in
      MainActor.assumeIsolated { self?.beginPreparedGameLaunch() }
    }
    session.onPreparationStatus = { [weak self] text in self?.launchSplash?.setPreparationStatus(text) }
    let boundSession=session!
    session.onFinish = { [weak self,weak boundSession] message, reason in
      guard let self,let boundSession,self.session===boundSession else{return}
      self.steamNativeGame?.stop();self.steamNativeGame=nil
      self.steamWinePreparation=nil
      MainActor.assumeIsolated{self.readyDownloads?.setGameplayActive(false,pauseDownloads:self.state.downloadsPauseForGameEnabled)}
      let exiting = self.activeGameSession
      // A failure is in the game's own button, not in the band under the library too.
      self.restoreLauncher(reason == .processExited ? message : "")
      if reason != .processExited, let exiting, exiting.profile == self.state.activeProfile {
        self.showLaunchFailure(LauncherError.failed(message), gameID: exiting.gameID, keepingEarlier: true)
      }
      MainActor.assumeIsolated {
        self.displayLibraryProbe?.setGameSessionActive(false)
        self.restoreDisplayLibrary()
        self.applyDisplayRouting()
      }
      // The genuine SDK owner stays alive to consume pipe/process teardown and
      // publish its updated running set. Platform/account changes still reap it.
      MainActor.assumeIsolated {
        self.residentServices.resumeAfterGame()
        if reason == .pciDeviceRemoved {
          if self.gameCloudRun?.identity == exiting { self.gameCloudRun = nil }
          self.finishGameCloudQuit()
        } else {
          self.synchronizeGameCloudAfterExit(exiting)
        }
      }
      // A quit asked during the session waits on its confirmation. The session it was about
      // has ended (the game closed, or was stopped): the quit goes on, after the game's cloud
      // synchronization as "Chiudi sessione" would.
      if let confirmation = self.pendingQuitConfirmation {
        self.pendingQuitConfirmation = nil
        self.dismissDialog(confirmation)
        self.releasedDisplayLibrary = nil
        let waitingForCloud = MainActor.assumeIsolated { self.deferQuitForGameCloud(NSApp) }
        self.storeClient?.cancelAll()
        if !waitingForCloud { NSApp.reply(toApplicationShouldTerminate: true) }
      }
    }
    MainActor.assumeIsolated {
      if let steamAccounts { for profile in state.profiles { steamAccounts.cancel(profile: profile.id) } }
    }
    storeClient?.cancelAll()
    storeClient = StoreClient(project: project, stateRoot: paths.root, runtimeRoot: runtimeRoot)
    MainActor.assumeIsolated {
      steamAccounts = SteamAccountCoordinator(
        client: storeClient,
        activeSession: { [weak self] in self?.steamNetwork }
      )
    }
  }

  func setupMenu() {
    let menu = NSMenu()
    let app = NSMenuItem()
    menu.addItem(app)
    app.submenu = NSMenu()
    app.submenu?.addItem(
      withTitle: loc("Esci da ready"), action: #selector(NSApplication.terminate(_:)), keyEquivalent: "q"
    )
    let library = NSMenuItem(title: loc("Libreria"), action: nil, keyEquivalent: "")
    menu.addItem(library)
    library.submenu = NSMenu()
    for (name, key, selector) in [
      (loc("Importa gioco…"), "o", #selector(importGame)), (loc("Cerca…"), "f", #selector(search)),
      (loc("Verifica integrità ed esistenza giochi…"), "", #selector(manualLibraryIntegrityCheck)),
      (loc("Profili…"), "u", #selector(profiles)), (loc("Impostazioni"), ",", #selector(settings)),
      (loc("Browser"), "l", #selector(openBrowser)),
      (loc("Notifiche…"), "", #selector(showNotifications)),
    ] {
      let item = library.submenu!.addItem(withTitle: name, action: selector, keyEquivalent: key)
      item.target = self
    }
    // Only existing migrations need an entry point for recovery.
    if LegacyMigration.requiresRecovery(paths:paths) ||
        FileManager.default.fileExists(atPath:paths.legacyPrefix.path) ||
        LegacyMigration.loadPlan(paths:paths)?.status == "copied-awaiting-real-validation-original-retained" {
      library.submenu!.addItem(withTitle:loc("Dati e ripristino…"),action:#selector(dataMaintenance),keyEquivalent:"").target = self
    }
    library.submenu!.addItem(.separator())
    let recording = library.submenu!.addItem(
      withTitle: loc("Avvia registrazione"), action: #selector(toggleRecording), keyEquivalent: "r")
    recording.keyEquivalentModifierMask = [.command, .control]
    recording.target = self
    let stopShare = library.submenu!.addItem(withTitle: loc("Interrompi condivisione"),
      action: #selector(stopBrowserShare), keyEquivalent: "s")
    stopShare.keyEquivalentModifierMask = [.command, .control]
    stopShare.target = self
    let steam=NSMenuItem(title:"Steam",action:nil,keyEquivalent:"");menu.addItem(steam);steam.submenu=NSMenu()
    for(name,selector)in [(loc("Account, amici e attività…"),#selector(steamAccountAction)),(loc("Download…"),#selector(readyDownloadsAction)),(loc("Riconnetti"),#selector(steamReconnectAction)),(loc("Modalità offline"),#selector(steamOfflineAction))] {
      steam.submenu?.addItem(withTitle:name,action:selector,keyEquivalent:"").target=self
    }
    let w = NSMenuItem(title: loc("Finestra"), action: nil, keyEquivalent: "")
    menu.addItem(w)
    w.submenu = NSMenu()
    let f = w.submenu!.addItem(
      withTitle: loc("Schermo intero"), action: #selector(toggleFullscreen), keyEquivalent: "f")
    f.keyEquivalentModifierMask = [.command, .control]
    f.target = self
    let size = w.submenu!.addItem(
      withTitle: loc("Dimensione interfaccia automatica"), action: #selector(automaticInterfaceScale), keyEquivalent: "0")
    size.keyEquivalentModifierMask = [.command, .option]
    size.target = self
    NSApp.mainMenu = menu
  }
  func validateMenuItem(_ item: NSMenuItem) -> Bool {
    if permissionStartupActive && item.target === self { return false }
    if item.action == #selector(stopBrowserShare) {
      return MainActor.assumeIsolated { webApps.displaySharing.sharing }
    }
    if item.action == #selector(toggleRecording) {
      let indicator = MainActor.assumeIsolated { recorder.indicator }
      item.title = indicator.until != nil ? loc("Annulla registrazione")
        : indicator.recording ? loc("Termina registrazione") : loc("Avvia registrazione")
      return indicator.enabled
    }
    let busy =
      session?.running == true || gameCloseActive || maintenanceInProgress || permissionStartupActive || permissionRequestInProgress || pendingLaunch != nil
      || dialogs.isPresenting
    let interfaceActions: [Selector] = [
      #selector(importGame), #selector(search), #selector(manualLibraryIntegrityCheck), #selector(profiles),
      #selector(settings), #selector(dataMaintenance),
      #selector(showNotifications), #selector(openBrowser),
      #selector(toggleFullscreen),
      #selector(steamAccountAction),#selector(readyDownloadsAction),#selector(steamReconnectAction),#selector(steamOfflineAction),
    ]
    if let action = item.action, interfaceActions.contains(action) {
      if action == #selector(toggleFullscreen),MainActor.assumeIsolated({hostedPresentation?.active==true}){return true}
      if action == #selector(profiles), authenticationSession != nil { return false }
      return !busy
    }
    return true
  }
  func action(_ action: CanvasAction) {
    guard !gameCloseActive,!maintenanceInProgress,!permissionStartupActive,!permissionRequestInProgress,!dialogs.isPresenting else{return}
    switch action {
    case .libraryTab(let tab): MainActor.assumeIsolated { selectLibraryTab(tab) }
    case .libraryItem(let id): MainActor.assumeIsolated { canvas.selectLibraryItem(id) }
    case .libraryLetter(let letter): MainActor.assumeIsolated { canvas.selectLetter(letter) }
    case .primaryGame(let id): MainActor.assumeIsolated { activateLibraryGame(id) }
    case .installPlace(let id): MainActor.assumeIsolated { installChoice.pick(id) }
    case .installHere: MainActor.assumeIsolated { installChoice.pickFocused() }
    case .installBack:
      MainActor.assumeIsolated {
        ReadyInterfaceSounds.play(.back)
        installChoice.close(returning: true)
      }
    case .cancelGameLaunch(let id):
      MainActor.assumeIsolated {
        if let splash = launchSplash, splash.gameID == id, splash.backgroundPreparation { splash.onCancel?() }
      }
    case .closeWebApp(let web): MainActor.assumeIsolated { webApps.close(web) }
    case .removeWebApp(let web): MainActor.assumeIsolated { webApps.confirmRemoval(web) }
    case .game(let id): MainActor.assumeIsolated { showGameDetails(id: id) }
    case .gameOptions(let id): gameOptions(id)
    case .resumeGame(let id):
      guard session.running,canvas.runningGames.contains(where:{$0.id==id}) else{return}
      MainActor.assumeIsolated { openRunningGameFromHome(gameID:id) }
    case .store:
      MainActor.assumeIsolated { selectLibraryTab(.browse) }
    case .webApp(let service): MainActor.assumeIsolated { webApps.open(service) }
    case .webControl(let command): MainActor.assumeIsolated { webApps.perform(command) }
    case .media(let action): MainActor.assumeIsolated { webApps.media(action) }
    case .mediaSeek(let fraction):
      MainActor.assumeIsolated {
        if let playback = canvas.webApps.playback, playback.duration > 0 {
          webApps.seekMedia(to: min(1, max(0, fraction)) * playback.duration)
        }
      }
    case .mediaSource(let id):
      MainActor.assumeIsolated {
        canvas.mediaPickerOpen = false
        webApps.selectMediaSource(id)
      }
    case .mediaSources: MainActor.assumeIsolated { canvas.mediaPickerOpen.toggle() }
    case .profiles: profiles()
    case .importGame: importGame()
    case .settings: settings()
    case .audioControls: MainActor.assumeIsolated { controlPopover.toggle(.audio, guided: canvas.navigating) }
    case .bluetoothControls: MainActor.assumeIsolated { controlPopover.toggle(.bluetooth, guided: canvas.navigating) }
    case .wifiControls: MainActor.assumeIsolated { controlPopover.toggle(.wifi, guided: canvas.navigating) }
    case .record: MainActor.assumeIsolated { pressRecording() }
    case .steamAccount: MainActor.assumeIsolated { selectSocialPage() }
    case .downloads: MainActor.assumeIsolated { showReadyDownloads() }
    case .search: search()
    case .fullscreen: toggleFullscreen()
    case .refresh:
      if canvas.section == .settings { openSettingsSection(settingsPageSection) }
      else if canvas.section == .steamAccount { _ = MainActor.assumeIsolated { steamNetwork?.request("snapshot") { _ in } } }
      else if canvas.section == .downloads { MainActor.assumeIsolated { readyDownloads?.restore() } }
      else { refreshLocal() }
    }
  }
  @objc func stopBrowserShare() { MainActor.assumeIsolated { webApps.displaySharing.stop() } }
  @objc func openBrowser() { action(.webApp(.browser)) }
  @objc func toggleFullscreen() {
    let restored=MainActor.assumeIsolated { () -> Bool in
      guard let placement=hostedWindowPlacement,placement.isFullscreenOrEntering else{return false}
      if let hostedPresentation{hostedPresentation.leaveFullscreen()}else{placement.restore()}
      return true
    }
    if !restored{window.toggleFullScreen(nil)}
  }
  @objc func steamAccountAction(){MainActor.assumeIsolated{showReadySocial()}}
  @objc func readyDownloadsAction(){MainActor.assumeIsolated{showReadyDownloads()}}
  @objc func steamReconnectAction(){MainActor.assumeIsolated{if steamNetwork==nil{configureSteamNetwork()};steamNetwork?.reconnect()}}
  @objc func steamOfflineAction(){MainActor.assumeIsolated{steamNetwork?.goOffline()}}
  func refreshLocal() {
    guard !maintenanceInProgress else { return }
    do {
      for var item in try LocalDiscovery.steamLibraries() {
        if let index = state.games.firstIndex(where: { $0.id == item.id }) {
          var existing = state.games[index]
          let known = existing.variants.filter(\.installed)
          for installed in item.variants where !known.contains(where: { $0.platform == installed.platform }) {
            if let j = existing.variants.firstIndex(where: { $0.id == installed.id }) {
              existing.variants[j] = installed
            } else {
              existing.variants.append(installed)
            }
          }
          if existing.profileIDs == nil { existing.profileIDs = [state.activeProfile] }
          state.games[index] = existing
        } else {
          item.profileIDs = [state.activeProfile]
          state.games.append(item)
        }
      }
      try persist()
      MainActor.assumeIsolated {
        if self.epicNetwork?.state.online == true && !self.epicLibrarySynced {
          self.epicLibrarySynced = true
          self.syncStore(.epic, profile: self.state.activeProfile)
        }
      }
    } catch {
      canvas.showErrorNotice(locError(error))
      canvas.refresh()
    }
  }
  func persist() throws {
    try repository.save(state)
    if canvas != nil { MainActor.assumeIsolated { webApps.activateProfile() } }
    canvas.state = state
    canvas.refresh()
    MainActor.assumeIsolated { displayLibraryProbe?.updateLibrary() }
  }
  @objc func importGame() {
    guard !maintenanceInProgress, !dialogs.isPresenting else { return }
    beginPage(.importing)
    let profile = state.activeProfile
    let initialDirectory = ProcessInfo.processInfo.environment["READY_DISPLAY_LIBRARY_TEST_IMPORT_DIR"]
      .map { URL(fileURLWithPath: $0, isDirectory: true) } ?? FileManager.default.homeDirectoryForCurrentUser
    selectLocalFile(
      title: loc("Importa un’app macOS o un eseguibile Windows"), prompt: loc("Importa"),
      directory: initialDirectory, mode: .file
    ) { [weak self] url in
      guard let self, let url else { return }
      do {
        guard !self.maintenanceInProgress, !self.session.running, self.pendingLaunch == nil,
          self.state.activeProfile == profile
        else { throw LauncherError.busy }
        var game = try LocalDiscovery.importGame(url)
        let importedExecutable = URL(fileURLWithPath: game.storeID).resolvingSymlinksInPath()
        if let existing = self.state.games.firstIndex(where: {
          $0.store == .local
            && URL(fileURLWithPath: $0.storeID).resolvingSymlinksInPath() == importedExecutable
        }) {
          let previous = self.state.games[existing]
          game.id = previous.id
          game.profileIDs = previous.profileIDs.map { Array(Set($0 + [profile])) }
          game.lastPlayed = previous.lastPlayed
          game.engine = previous.engine
          game.selectedVariant = previous.selectedVariant
          game.saveRules = previous.saveRules
          self.state.games[existing] = game
        } else {
          game.profileIDs = [profile]
          self.state.games.append(game)
        }
        self.canvas.filter = nil
        self.canvas.query = ""
        try self.persist()
        self.canvas.selected = self.canvas.visibleGames.firstIndex(where: { $0.id == game.id }) ?? 0
        self.canvas.refresh()
      } catch { self.showError(error) }
    }
  }
  @objc func search() {
    beginPage(.utility)
    let input = NSTextField(frame: NSRect(x: 0, y: 0, width: 540, height: 28))
    input.stringValue = canvas.query
    input.placeholderString = loc("Titolo del gioco")
    presentDialog(
      title: loc("Cerca nella libreria"), message: "", content: input,
      actions: [.init(loc("Cerca"), role: .primary), .init(loc("Annulla"), role: .cancel)]
    ) { [weak self] choice in
      guard let self, choice == 0 else { return }
      self.navigateToLibrary(preservingSelection:true)
      self.canvas.switchLibrary(to:.browse)
      self.canvas.query = input.stringValue
      MainActor.assumeIsolated {
        self.canvas.selectFirstLibraryItem()
        self.displayLibraryProbe?.showLibrary()
      }
      self.canvas.refresh()
    }
  }
  @objc func profiles() {
    guard authenticationSession == nil, canNavigateInterfaceWhilePlaying, pendingLaunch == nil,
      !maintenanceInProgress
    else {
      showError(
        LauncherError.unavailable(loc("Completa le operazioni in corso prima di cambiare profilo.")))
      return
    }
    beginPage(.profiles)
    let profiles = state.profiles
    let pick = NSPopUpButton(frame: NSRect(x: 0, y: 0, width: 540, height: 30))
    pick.addItems(withTitles: profiles.map { $0.name })
    pick.selectItem(at: profiles.firstIndex { $0.id == state.activeProfile } ?? 0)
    presentDialog(
      title: loc("Profili ready"),
      message:
        loc("Ogni gioco Windows ha un ambiente isolato per questo profilo. Motori e installazioni restano condivisi."),
      content: pick,
      actions: [
        .init(loc("Seleziona"), role: .primary), .init(loc("Nuovo profilo")), .init(loc("Annulla"), role: .cancel),
      ]
    ) { [weak self] choice in
      guard let self, choice == 0 || choice == 1 else { return }
      guard self.authenticationSession == nil, !self.session.running, self.pendingLaunch == nil,
        !self.maintenanceInProgress
      else {
        self.showError(LauncherError.busy)
        return
      }
      if choice == 0 {
        guard profiles.indices.contains(pick.indexOfSelectedItem),
          self.state.profiles.contains(where: { $0.id == profiles[pick.indexOfSelectedItem].id })
        else { return }
        MainActor.assumeIsolated { self.steamAccounts.cancel(profile: self.state.activeProfile) }
        if self.state.activeProfile != profiles[pick.indexOfSelectedItem].id {
          MainActor.assumeIsolated { self.webApps.reset() }
        }
        self.state.activeProfile = profiles[pick.indexOfSelectedItem].id
        MainActor.assumeIsolated { self.configureSteamNetwork() }
        do { try self.persist() } catch { self.showError(error) }
      } else {
        let input = NSTextField(frame: NSRect(x: 0, y: 0, width: 540, height: 28))
        input.placeholderString = loc("Nome del profilo")
        self.presentDialog(
          title: loc("Nuovo profilo"), message: "", content: input,
          actions: [.init(loc("Crea"), role: .primary), .init(loc("Annulla"), role: .cancel)]
        ) { [weak self] choice in
          guard let self, choice == 0 else { return }
          guard self.authenticationSession == nil, !self.session.running, self.pendingLaunch == nil,
            !self.maintenanceInProgress
          else {
            self.showError(LauncherError.busy)
            return
          }
          let name = input.stringValue.trimmingCharacters(in: .whitespacesAndNewlines)
          guard !name.isEmpty else {
            self.showError(LauncherError.invalid(loc("Inserisci il nome del profilo.")))
            return
          }
          let profile = Profile(name: name)
          MainActor.assumeIsolated { self.steamAccounts.cancel(profile: self.state.activeProfile) }
          self.state.profiles.append(profile)
          MainActor.assumeIsolated { self.webApps.reset() }
          self.state.activeProfile = profile.id
          MainActor.assumeIsolated { self.configureSteamNetwork() }
          do { try self.persist() } catch { self.showError(error) }
        }
      }
    }
  }
  func activateGame(_ id: String) {
    guard let index = state.games.firstIndex(where: { $0.id == id }) else { return }
    let game = state.configured(state.games[index])
    guard let variant = game.currentVariant else {
      gameOptions(id, advanced: false)
      return
    }
    if variant.installed {
      launchGame(game, variant: variant)
    } else if game.variants.count == 1 {
      installGame(index: index, variant: variant)
    } else {
      gameOptions(id, advanced: false)
    }
  }
  func gameOptions(_ id: String, advanced: Bool = true) {
    if advanced{
      MainActor.assumeIsolated{
        guard !maintenanceInProgress,pendingLaunch==nil,authenticationSession==nil else{return}
        if gameDetailID != id || gameDetailView?.window !== window{showGameDetails(id:id);pages.layoutCurrentNow()}
        if let detail=gameDetailView,gameDetailID==id{showGameOptionsPopup(id:id,detail:detail)}
      }
      return
    }
    guard !maintenanceInProgress,session?.running != true else { return }
    guard let index = state.games.firstIndex(where: { $0.id == id }) else { return }
    var game = state.configured(state.games[index])
    let preferenceKey = GamePreferences.key(profile: state.activeProfile, gameID: game.id)
    let profile = state.activeProfile
    var detail =
      advanced
      ? loc("Opzioni avanzate. Il percorso automatico usa solo combinazioni disponibili e verificate.")
      : loc("Scegli la versione da installare. Il launcher prepara automaticamente il suo ambiente.")
    let host = NSView(frame: NSRect(x: 0, y: 0, width: 470, height: advanced ? 126 : 34))
    let version = NSPopUpButton(frame: NSRect(x: 0, y: advanced ? 90 : 4, width: 470, height: 28))
    let engine = NSPopUpButton(frame: NSRect(x: 0, y: 47, width: 470, height: 28))
    let controller = NSPopUpButton(frame: NSRect(x: 0, y: 4, width: 470, height: 28))
    controller.addItems(withTitles: ControllerInputMode.allCases.map { $0.title })
    controller.selectItem(
      at: ControllerInputMode.allCases.firstIndex(of: game.controllerInputMode ?? .automatic) ?? 0)
    if advanced {
      detail +=
        "\n" + loc("Controller per questo profilo, dal prossimo avvio. Automatico rispetta le DLL XInput note del gioco; Forza richiede i builtin Wine senza modificare i file.")
    }
    version.addItems(
      withTitles: game.variants.map {
        $0.title + ($0.installed ? loc(" · installato") : loc(" · da installare"))
      })
    if let preferred = game.currentVariant,
      let i = game.variants.firstIndex(where: { $0.id == preferred.id })
    {
      version.selectItem(at: i)
    }
    let engineOptions:[GraphicsEngine]=[.automatic,.vulkanKosmic,.d3dMetal]
    engine.addItems(withTitles: engineOptions.map { $0.title })
    engine.selectItem(at: engineOptions.firstIndex(of: game.engine) ?? 0)
    host.addSubview(version)
    if advanced {
      host.addSubview(engine)
      host.addSubview(controller)
    }
    presentDialog(
      title: game.title, message: detail, content: host,
      actions: [
        .init(
          game.currentVariant?.installed == false ? loc("Installa") : loc("Gioca"), role: .primary,
          enabled: !game.variants.isEmpty),
        .init(advanced ? loc("Salva opzioni") : loc("Opzioni avanzate…")), .init(loc("Annulla"), role: .cancel),
      ]
    ) { [weak self] result in
      guard let self, result == 0 || result == 1 else { return }
      guard !self.maintenanceInProgress, !self.session.running, self.pendingLaunch == nil,
        self.authenticationSession == nil, self.state.activeProfile == profile,
        let index = self.state.games.firstIndex(where: { $0.id == id })
      else {
        self.showError(LauncherError.busy)
        return
      }
      if !advanced, result == 1 {
        self.gameOptions(id, advanced: true)
        return
      }
      guard game.variants.indices.contains(version.indexOfSelectedItem),
        engineOptions.indices.contains(engine.indexOfSelectedItem),
        ControllerInputMode.allCases.indices.contains(controller.indexOfSelectedItem)
      else {
        self.showError(LauncherError.unavailable(loc("Nessuna versione disponibile.")))
        return
      }
      let chosen = game.variants[version.indexOfSelectedItem]
      let current = self.state.configured(self.state.games[index])
      guard let currentVariant = current.variants.first(where: { $0.id == chosen.id }),
        currentVariant == chosen
      else {
        self.showError(
          LauncherError.unavailable(
            loc("La versione del gioco è cambiata. Riapri le opzioni prima di continuare.")))
        return
      }
      game = current
      game.engine = engineOptions[engine.indexOfSelectedItem]
      if advanced {
        game.controllerInputMode = ControllerInputMode.allCases[controller.indexOfSelectedItem]
      }
      guard game.variants.indices.contains(version.indexOfSelectedItem) else {
        self.showError(
          LauncherError.unavailable(
            loc("Nessun eseguibile verificato. Importa la versione installata o collega lo store.")))
        return
      }
      game.selectedVariant = currentVariant.id
      if self.state.gamePreferences == nil { self.state.gamePreferences = [:] }
      let scopedVariants = self.state.gamePreferences?[preferenceKey]?.variants
      let launchParameters = self.state.gamePreferences?[preferenceKey]?.launchParameters
      self.state.gamePreferences?[preferenceKey] = GamePreferences(
        engine: game.engine, selectedVariant: game.selectedVariant,
        variants: scopedVariants, controllerInputMode: game.controllerInputMode,
        launchParameters: launchParameters)
      try? self.persist()
      if result == 0 {
        if !currentVariant.installed {
          self.installGame(index: index, variant: currentVariant)
          return
        }
        self.launchGame(game, variant: currentVariant)

      }
    }
  }
  @MainActor private func chooseWineForDetectedTitle(_ game: Game, _ variant: GameVariant) -> Bool {
    let profile = state.activeProfile
    guard ReadyLinuxWineProfile.isPackaged, ReadyWineBackendChoice.canChoose(profile, game, variant),
          ReadyWineBackendChoice.load(profile, game, variant) == nil,
          activeRuntime().isInProcessEngine else { return false }
    let backends = ReadyWineBackendChoice.allCases
    dialogs.present(title: loc("Quale Wine vuoi usare per %1$@?", "\(LibraryEntryPresentation.title(game))"),
      message: loc("Ready ha rilevato Easy Anti-Cheat. Scegli Wine Linux x64 solo se l’editore ha abilitato EAC Linux v1. ") +
        loc("EAC v2 non è supportato. Puoi cambiare questa scelta in Opzioni › Grafica."),
      content: nil, actions: backends.map { ReadyDialogAction($0.title) } + [.init(loc("Annulla"), role: .cancel)]) {
      [weak self] index in
      guard let self, backends.indices.contains(index), self.state.activeProfile == profile,
        let current = self.state.games.first(where: { $0.id == game.id }),
        current.profileIDs?.contains(profile) != false else { return }
      let updated = self.state.configured(current)
      guard updated.variants.contains(variant) else {
        self.showError(LauncherError.invalid(loc("La versione del gioco è cambiata. Verifica l’installazione.")))
        return
      }
      backends[index].save(profile, updated, variant)
      self.launchGame(updated, variant: variant)
    }
    return true
  }

  func launchGame(_ game: Game, variant: GameVariant) {
    guard !quittingResidentDisplay else { return }
    FileHandle.standardError.write(Data("READY_LAUNCH request game=\(game.id) close=\(gameCloseActive) permission=\(permissionStartupActive || permissionRequestInProgress)\n".utf8))
    guard !gameCloseActive,!permissionStartupActive,!permissionRequestInProgress else{return}
    guard authenticationSession == nil else {
      showLaunchFailure(
        LauncherError.unavailable(
          loc("Completa o annulla l’accesso allo store prima di avviare un gioco.")), gameID: game.id)
      return
    }
    guard !session.running, pendingLaunch == nil, !maintenanceInProgress,
      !MainActor.assumeIsolated({ gameCloudFinishing }) else {
      FileHandle.standardError.write(Data(("READY_LAUNCH busy session=\(session.running) pending=\(pendingLaunch != nil) " +
        "maintenance=\(maintenanceInProgress) cloud=\(MainActor.assumeIsolated { gameCloudFinishing })\n").utf8))
      showLaunchFailure(LauncherError.busy, gameID: game.id, passing: true)
      return
    }
    MainActor.assumeIsolated { controlPopover.sharedBluetooth.stopSearching() }
    if MainActor.assumeIsolated({ chooseWineForDetectedTitle(game, variant) }) { return }
    let launchID = UUID(), profile = state.activeProfile
    // The press gets its answer now. The checks read the game's disk and Ready's, and a disk in use
    // elsewhere can take seconds for them: they stay off the main thread, which has the pad to serve.
    pendingLaunch = launchID
    MainActor.assumeIsolated { showLaunchSplash(game: game, variant: variant, launchID: launchID) }
    let check = MainActor.assumeIsolated { launchCheck(game: game, variant: variant, launchID: launchID) }
    let began = clock_gettime_nsec_np(CLOCK_UPTIME_RAW)
    DispatchQueue.global(qos: .userInteractive).async { [weak self] in
      let result = Result { try check() }
      let ms = (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - began) / 1_000_000
      FileHandle.standardError.write(Data("READY_LAUNCH checked game=\(game.id) ms=\(ms)\n".utf8))
      DispatchQueue.main.async { [weak self] in
        guard let self, self.pendingLaunch == launchID else { return } // Cancelled meanwhile.
        guard self.state.activeProfile == profile else {
          self.pendingLaunch = nil
          MainActor.assumeIsolated { if self.launchSplashID == launchID { self.finishLaunchSplash() } }
          return
        }
        switch result {
        case .success(let checked):
          self.continueLaunch(checked.game, variant: variant, launchID: launchID, linuxWine: checked.linuxWine)
        case .failure(let error): self.refuseLaunch(error, gameID: game.id)
        }
      }
    }
  }

  /// Nothing has started yet: only the answer to the press has to go.
  private func refuseLaunch(_ error: Error, gameID: String) {
    pendingLaunch = nil
    showLaunchFailure(error, gameID: gameID)
  }

  /// What a launch has to know from the disks before it begins. What belongs to the main thread is read here.
  @MainActor private func launchCheck(game: Game, variant: GameVariant, launchID: UUID) ->
    () throws -> (game: Game, linuxWine: ReadyLinuxWineProfile?) {
    let libraries = storageLibraries, paths = paths, runtimeRoot = runtimeRoot, profile = state.activeProfile
    let isLinuxTitle = ReadyLinuxWineProfile.isPackaged && ReadyLinuxWineProfile.applies(to: game, variant: variant)
    let backend = isLinuxTitle ? ReadyWineBackendChoice.load(state.activeProfile, game, variant) : nil
    var mode: ReadyLinuxDisplayMode?, cardMissing = false, drawsOnCard = false
    if backend == .linuxV1 {
      var gpu = SessionManager.developmentEngineOverrides
      EngineGPUChoice.load(profile: state.activeProfile, gameID: game.id).apply(to: &gpu)
      // The Mac screen's mode. A card's monitor brings its own once Wine has opened it.
      let route = ReadyWineRoute.linuxTitle(profile: state.activeProfile, game: game, root: paths.root)
      mode = route.map { ReadyWineProcess.mode(for: window, route: $0) }
      drawsOnCard = route?.card != nil
      cardMissing = gpu["READY_WINE_GPU"] == "1" && mode == nil
    }
    readAhead(game: game, variant: variant, linux: backend == .linuxV1 ? (mode == nil ? .apple : .vulkan) : nil)
    return {
      try libraries.validateLaunch(variant)
      var linuxWine: ReadyLinuxWineProfile?
      if isLinuxTitle, RuntimeConfiguration.load(
        FrontendSupportPaths.configuration(paths: paths, runtimeRoot: runtimeRoot)).isInProcessEngine {
        guard let backend else {
          throw LauncherError.invalid(loc("Verifica l’installazione per confermare il launcher originale."))
        }
        if backend == .linuxV1 {
          guard !cardMissing else {
            throw LauncherError.unavailable(loc("La GPU esterna scelta per questo gioco non è collegata."))
          }
          linuxWine = try ReadyLinuxWineProfile.select(game: game, variant: variant, generation: launchID, mode: mode)
          do { try linuxWine?.adoptUserFiles(paths: paths, profile: profile) } catch where drawsOnCard {
            // The card's prefix starts empty, as it did before the Apple GPU had this one too.
            FileHandle.standardError.write(Data("READY_LAUNCH user files not copied: \(error)\n".utf8))
          }
          if game.store == .steam, linuxWine?.runsInProcess != true {
            throw LauncherError.unavailable(loc("Per Steam su Wine Linux serve il modulo residente con una sessione condivisa."))
          }
        }
      }
      if variant.platform == .windows, variant.executable?.hasPrefix(paths.legacyPrefix.path + "/") == true {
        throw LauncherError.unavailable(
          loc("Migra prima i vecchi dati da Dati e ripristino: la sorgente originale resta conservata."))
      }
      var game = game
      PEImports.annotate(&game, variant: variant)
      return (game, linuxWine)
    }
  }

  @MainActor private func readAhead(game: Game, variant: GameVariant, linux: LinuxWinePrefix?) {
    guard variant.platform == .windows, Bundle.main.bundleURL.pathExtension == "app" else { return }
    let contents = Bundle.main.bundleURL.appendingPathComponent("Contents", isDirectory: true).resolvingSymlinksInPath()
    let wine: LaunchMemory.Wine = linux == nil ? .mac : .linux, profile = state.activeProfile
    let prefix = linux.map { paths.root.appendingPathComponent(
      LinuxWinePrefix.home(profile: profile, store: game.store, appID: game.storeID) + "/" + $0.rawValue) }
      ?? paths.prefix(profile: profile, gameID: game.id)
    LaunchMemory.shared.ahead(.init(game: game.id, wine: wine,
      trees: LaunchMemory.trees(wine, contents: contents, prefix: prefix, program: variant.executable.map { URL(fileURLWithPath: $0) }),
      version: LaunchMemory.version(contents)))
  }

  private func continueLaunch(_ game: Game, variant: GameVariant, launchID: UUID, linuxWine: ReadyLinuxWineProfile?) {
    let profile = state.activeProfile
    // Keep the Epic authorization attached to the verified account through
    // save prompts, guest preparation and the final handoff.
    let requiresEpicSession = game.store == .epic
    let epicLaunchAccount: (session: EpicClientSession, generation: UUID, account: String)? = MainActor.assumeIsolated {
      guard requiresEpicSession else { return nil }
      guard let session = epicNetwork, session.profile == profile, session.state.online,
            !session.state.steamID.isEmpty else { return nil }
      return (session, session.generation, session.state.steamID)
    }
    if requiresEpicSession, epicLaunchAccount == nil {
      let waiting = MainActor.assumeIsolated {
        waitForEpicLaunchCheck(game: game, variant: variant, profile: profile, launchID: launchID)
      }
      if waiting { return }
      refuseLaunch(LauncherError.unavailable(loc("Accedi a Epic Games con il profilo attivo prima di avviare il gioco.")), gameID: game.id)
      return
    }
    // An Epic title starts only once Epic has confirmed that the installed build is the current one.
    if game.store == .epic, epicLaunchAccount != nil,
       MainActor.assumeIsolated({ waitForEpicVersion(game: game, variant: variant, profile: profile, launchID: launchID) }) {
      return
    }
    let epicSessionCurrent = { [weak self] () -> Bool in
      guard let epicLaunchAccount else { return true }
      guard let self, self.pendingLaunch == launchID, self.state.activeProfile == profile else { return false }
      let matches = MainActor.assumeIsolated {
        self.epicNetwork === epicLaunchAccount.session && epicLaunchAccount.session.generation == epicLaunchAccount.generation &&
          epicLaunchAccount.session.state.online && epicLaunchAccount.session.state.steamID == epicLaunchAccount.account
      }
      guard matches else {
        self.pendingLaunch = nil
        MainActor.assumeIsolated { self.cancelGameCloudLaunch() }
        self.showLaunchFailure(LauncherError.unavailable(loc("L’account Epic è cambiato durante la preparazione del gioco.")), gameID: game.id)
        return false
      }
      return true
    }
    var joinArguments=[String]()
    var joinSelection:(invite:ReadyGameInvite,profile:UUID,account:String)?
    if game.store == .steam,let pending=pendingGameInvite,pending.profile==profile,pending.invite.appID.map(String.init)==game.storeID {
      if pending.invite.expired||pending.account != MainActor.assumeIsolated({steamNetwork?.state.steamID}){
        pendingGameInvite=nil
      }else{
        do{joinArguments=try ReadyJoinArguments.make(lobby:pending.invite.lobbyID,connect:pending.invite.connectString);joinSelection=pending}
        catch{pendingGameInvite=nil;refuseLaunch(LauncherError.invalid(loc("Il formato dell’invito non è utilizzabile da questo gioco.")),gameID:game.id);return}
      }
    }
    let plannedJoin=joinSelection,resolvedJoinArguments=joinArguments
    launchReturnGame=nil
    var steamLease: SteamGameSessionLease?
    var winePreparation: SteamWineGamePreparing?
    var epicOwnershipToken: Data?
    let launchNow: ([String], [String: String]) -> Void = {
      [weak self] extraArguments, extraEnvironment in
      guard let self, self.pendingLaunch == launchID, self.state.activeProfile == profile, epicSessionCurrent() else {
        return
      }
      if let plannedJoin {
        let valid=MainActor.assumeIsolated{self.state.activeProfile==plannedJoin.profile&&self.steamNetwork?.state.steamID==plannedJoin.account}
          && !plannedJoin.invite.expired&&self.pendingGameInvite?.invite.id==plannedJoin.invite.id
        guard valid else{
          self.pendingGameInvite=nil;self.pendingLaunch=nil
          MainActor.assumeIsolated{self.cancelSteamGamePreparation();winePreparation?.cancel();steamLease?.stop()}
          self.showLaunchFailure(LauncherError.invalid(loc("L’invito non è più valido. Puoi avviare normalmente il gioco dalla libreria.")),gameID:game.id);return
        }
      }
      self.pendingLaunch = nil
      self.canvas.message = loc("Caricamento")
      self.canvas.refresh()
      self.activeGameSession=ReadyGameSessionIdentity(generation:launchID,gameID:game.id,profile:profile)
      self.session.start(
        game: game, variant: variant, profile: profile, launchArguments: extraArguments+resolvedJoinArguments,
        launchEnvironment: extraEnvironment, steamSession: steamLease, winePreparation: winePreparation,
        epicOwnershipToken: epicOwnershipToken, linuxWine: linuxWine
      ) { [weak self] result in
        guard let self else { return }
        switch result {
        case .success:
          if let plannedJoin,self.pendingGameInvite?.invite.id==plannedJoin.invite.id{self.pendingGameInvite=nil}
          // Normal exit returns to Library. Only explicit loading cancellation
          // records launchReturnGame, including cancellation after spawn.
          MainActor.assumeIsolated {
            if self.hostedPresentation?.active != true {
              self.finishLaunchSplash()
            }
          }
          MainActor.assumeIsolated { self.scheduleMenuTest(launchID) }
          self.canvas.runningGames=[ReadyShellRunningGame(id:game.id,title:LibraryEntryPresentation.title(game))]
          self.canvas.showStatus("")
          // The hosted producer can still be waiting for its first frame.
          if let i = self.state.games.firstIndex(where: { $0.id == game.id }) {
            self.state.games[i].lastPlayed = Date()
            var metadata=self.state.games[i].metadata ?? [:],activity:[String:JSONValue]=[:]
            if case .object(let values)=metadata["readyLastPlayedByProfile"]{activity=values}
            activity[profile.uuidString] = .number(Date().timeIntervalSince1970)
            metadata["readyLastPlayedByProfile"] = .object(activity);self.state.games[i].metadata=metadata
            try? self.repository.save(self.state)
          }
        case .failure(let error):
          MainActor.assumeIsolated {
            if linuxWine != nil, self.activeGameSession?.generation == launchID {
              self.displayLibraryProbe?.setGameSessionActive(false)
            }
            self.restoreDisplayLibrary()
            self.applyDisplayRouting()
          }
          if self.activeGameSession?.generation==launchID{self.activeGameSession=nil}
          MainActor.assumeIsolated{if self.session.running != true{self.readyDownloads?.setGameplayActive(false,pauseDownloads:self.state.downloadsPauseForGameEnabled)}}
          self.steamNativeGame?.stop(); self.steamNativeGame = nil
          self.steamWinePreparation=nil
          MainActor.assumeIsolated {
            if self.gameCloudRun?.identity.generation == launchID { self.gameCloudRun = nil }
            self.finishGameCloudQuit()
          }
          if let destination=self.launchReturnGame,destination.id==game.id,destination.profile==profile {
            self.restoreLauncher(loc("Avvio annullato."))
            return
          }
          MainActor.assumeIsolated{self.restoreLibraryArtworkAfterSession()}
          self.window.contentView = self.canvas
          self.canvas.resumeGraphics()
          self.window.makeKeyAndOrderFront(nil)
          MainActor.assumeIsolated { self.resumeLaunchSplash() }
          if self.cancelledLaunch == launchID {
            // The player stopped it. There is nothing to report.
            self.cancelledLaunch = nil
            MainActor.assumeIsolated {
              if self.launchSplashID == launchID { self.finishLaunchSplash(animatedChrome: false) }
              self.canvas.showStatus("")
              self.launchFailuresChanged()
            }
            return
          }
          // A presentation that failed has already said why it stopped the session.
          self.showLaunchFailure(error, gameID: game.id, keepingEarlier: true)
        }
      }
    }
    let launch: ([String], [String: String]) -> Void = {[weak self] arguments,environment in
      guard let self,self.pendingLaunch==launchID,self.state.activeProfile==profile else{return}
      MainActor.assumeIsolated {
        let proceed = {[weak self] in
          guard let self,self.pendingLaunch==launchID,self.state.activeProfile==profile else{return}
          let run = {
            MainActor.assumeIsolated {
              guard self.pendingLaunch == launchID, self.state.activeProfile == profile else { return }
              // With the card in a service of its own, the library stays and the game joins it.
              guard self.usesDisplayLibraryGPU(game: game, variant: variant), self.displayLibraryProbe?.directLibrary != true else {
                launchNow(arguments, environment)
                return
              }
              self.releaseDisplayLibrary {
                launchNow(arguments, environment)
                // The launch can be cancelled meanwhile. Then no session ends to restore it.
                if self.activeGameSession?.generation != launchID { self.restoreDisplayLibrary() }
              }
            }
          }
          let start = {
            if variant.platform == .windows, game.store != .steam {
              self.residentServices.pauseWindowsForLegacyGame { run() }
            } else {
              run()
            }
          }
          if game.store == .steam {
            self.synchronizeGameCloudBeforeLaunch(game: game, variant: variant, profile: profile,
              launchID: launchID, linuxPrefix: linuxWine?.prefixKind, proceed: start)
          } else {
            start()
          }
        }
        // Tile launches do not wait for a visual transition. A legacy hero
        // transition can still hold its own callback until it finishes.
        if let splash=self.launchSplash{ splash.afterHeroExpansion(proceed) }else{proceed()}
      }
    }
    func prepareStoreAndLaunch() {
      guard pendingLaunch == launchID, state.activeProfile == profile else { return }
      if game.store == .steam {
        MainActor.assumeIsolated {
          if variant.platform == .windows {
            prepareSteamWineGame(game,variant:variant,profile:profile,launchID:launchID){preparation in
              winePreparation=preparation
              launch([],[:])
            }
          }else{
            prepareSteamGame(game, variant: variant, profile: profile, launchID: launchID) { host in
              steamLease = host
              launch([], [:])
            }
          }
        }
      } else if game.store == .epic {
        MainActor.assumeIsolated {
          // Mint the short-lived Epic launch authorization after save prompts and transfers.
          synchronizeGameCloudBeforeLaunch(game: game, variant: variant, profile: profile,
            launchID: launchID, linuxPrefix: linuxWine?.prefixKind) { [weak self] in
            guard let self, self.pendingLaunch == launchID, self.state.activeProfile == profile, epicSessionCurrent() else { return }
            self.canvas.message = loc("Caricamento")
            self.canvas.refresh()
            var options: [String: Any] = [
              "gameID": game.storeID, "platform": variant.platform.rawValue,
              "metadata": game.metadata?.mapValues { $0.foundation } ?? [:],
            ]
            if let root = try? variant.installationDirectory() { options["installDir"] = root.path }
            if let epicLaunchAccount { options["expectedAccount"] = epicLaunchAccount.account }
            self.storeClient.request(operation: "launch_info", store: .epic, profile: profile, options: options) { [weak self] event in
              guard let self, self.pendingLaunch == launchID, self.state.activeProfile == profile, epicSessionCurrent() else { return }
              if event["type"] as? String == "result" {
                if let encoded = event["ownershipToken"] as? String {
                  guard encoded.utf8.count <= 87_384, let token = Data(base64Encoded: encoded),
                    !token.isEmpty, token.count <= 65_536 else {
                    self.pendingLaunch = nil
                    MainActor.assumeIsolated { self.cancelGameCloudLaunch() }
                    self.showLaunchFailure(LauncherError.invalid(loc("Epic ha restituito una prova di acquisto non valida.")), gameID: game.id)
                    return
                  }
                  epicOwnershipToken = token
                }
                launch(event["arguments"] as? [String] ?? [], event["environment"] as? [String: String] ?? [:])
              } else if event["type"] as? String == "error" {
                self.pendingLaunch = nil
                MainActor.assumeIsolated { self.cancelGameCloudLaunch() }
                self.showLaunchFailure(LauncherError.failed(event["message"] as? String ?? loc("Preparazione avvio non riuscita")), gameID: game.id)
              }
            }
          }
        }
      } else {
        launch([], [:])
      }
    }
    prepareStoreAndLaunch()
  }
  @objc func settings() {
    let open = canvas?.section == .settings ? settingsPageSection : nil
    let list: () -> Void = { [weak self] in self?.showSettingsList(focusing: open ?? .overview) }
    if open == nil || !pages.changeSettings(list) { list() }
  }

  func showGeneralSettings() {
    MainActor.assumeIsolated{
    guard !gameCloseActive,!maintenanceInProgress, canNavigateInterfaceWhilePlaying else { return }
    beginSettingsSection(.overview)
    let prefs = ReadyPreferencesView(downloadsEnabled: state.downloadsPauseForGameEnabled)
    displayPreferencesView = prefs
    prefs.onDownloadsChange = { [weak self, weak prefs] enabled in
      guard let self else { return }
      let previous = self.state.pauseDownloadsDuringGame
      self.state.pauseDownloadsDuringGame = enabled
      do {
        try self.persist()
        self.readyDownloads?.setGameplayActive(self.session.running, pauseDownloads: enabled)
      } catch {
        self.state.pauseDownloadsDuringGame = previous
        prefs?.setDownloadsEnabled(self.state.downloadsPauseForGameEnabled)
        self.showError(error)
      }
    }
    presentDialog(
      title: loc("Preferenze di Ready"), message: "", content: prefs,
      actions: []
    ) { _ in }
    }
  }
  func broadcastMetricsSettings() {
    let rec = self.state.isMetricsRecordingActive
    let modeVal: UInt32 = rec ? 1 : 0
    ReadyMetricsSetMode(ReadyMetricsMode(modeVal))
    let info: [String: Any] = [
      "mode": NSNumber(value: modeVal),
      "recording": NSNumber(value: rec)
    ]
    DistributedNotificationCenter.default().postNotificationName(
      NSNotification.Name("app.ready.metrics.mode-changed"),
      object: nil,
      userInfo: info,
      deliverImmediately: true
    )
  }
  func connectStore() {
    MainActor.assumeIsolated {
      showAccountSettings()
    }
  }
  func syncStore(_ store: Store, profile: UUID) {
    if store == .steam {
      guard profile == state.activeProfile else { return }
      MainActor.assumeIsolated { syncSteamLibrary() }
      return
    }
    canvas.message = loc("Sincronizzazione %1$@…", "\(store.title)")
    canvas.refresh()
    let receive: ([String:Any])->Void = { [weak self] event in
      guard let self else { return }
      if event["type"] as? String == "error" {
        self.showError(
          LauncherError.failed(event["message"] as? String ?? loc("Sincronizzazione non riuscita")))
        return
      }
      guard let raw = event["games"], let data = try? JSONSerialization.data(withJSONObject: raw),
        let incoming = try? JSONDecoder().decode([Game].self, from: data)
      else { return }
      for var game in incoming {
        game.controllerInputMode = nil  // Only owned per-profile preferences select input policy.
        if let index = self.state.games.firstIndex(where: { $0.id == game.id }) {
          let old = self.state.games[index]
          game.engine = old.engine
          game.lastPlayed = old.lastPlayed
          game.selectedVariant = old.selectedVariant
          game.profileIDs = Array(Set((old.profileIDs ?? []) + [profile]))
          for installed in old.variants where installed.installed {
            if let v = game.variants.firstIndex(where: { $0.platform == installed.platform }) {
              game.variants[v] = installed
            } else {
              game.variants.append(installed)
            }
          }
          self.state.games[index] = game
        } else {
          game.profileIDs = [profile]
          self.state.games.append(game)
        }
      }
      self.canvas.showStatus("")
      try? self.persist()
      self.canvas.artworkCache.prepare(games: self.canvas.allProfileGames, visibleGameIDs: self.canvas.visibleGames.prefix(24).map(\.id))
      self.canvas.refresh()
      if store == .epic {
        MainActor.assumeIsolated {
          self.readyDownloads?.repairPendingLaunches()
          self.repairEpicLibraryCache()
        }
      }
    }
    if store == .steam {
      MainActor.assumeIsolated { requestSteamLibrary(profile:profile,event:receive) }
    } else { storeClient.request(operation:"library",store:store,profile:profile,event:receive) }
  }
  func installGame(index:Int,variant:GameVariant,showDownloads:Bool=true){
    MainActor.assumeIsolated { quickInstallGame(index:index,variant:variant,showDownloads:showDownloads) }
  }
  func showError(_ error: Error) {
    // What stops a launch while its tile is loading belongs to that game.
    if let splash = launchSplash, splash.backgroundPreparation, pendingLaunch == nil,
       session?.running != true, !gameCloseActive {
      showLaunchFailure(error, gameID: splash.gameID)
      return
    }
    FileHandle.standardError.write(Data("READY_LAUNCH error=\(error.localizedDescription)\n".utf8))
    // A background store callback must not recreate a composited dialog or steal
    // focus while the game owns presentation and the launcher has released its GPU work.
    if gameCloseActive || (session?.running == true && !gameInterfaceVisible) {
      let message = locError(error)
      if !backgroundNotices.contains(message) {
        backgroundNotices.append(message)
        if backgroundNotices.count > 8 { backgroundNotices.removeFirst() }
      }
      return
    }
    canvas?.showErrorNotice(locError(error))
    if let splash = launchSplash, !splash.backgroundPreparation {
      MainActor.assumeIsolated { resumeLaunchSplash() }
      splash.showError(locError(error))
      MainActor.assumeIsolated { displayLibraryProbe?.finishLaunchMotion() }
      return
    }
    if pages.isPresenting { pages.showNotice(locError(error)); return }
    presentDialog(
      title: loc("Operazione non riuscita"), message: locError(error),
      actions: [.init(loc("Chiudi"), role: .cancel)]
    ) { _ in }
  }
  @objc func showNotifications() {
    guard session?.running != true, !maintenanceInProgress, pendingLaunch == nil else { return }
    beginPage(.utility)
    let notices = backgroundNotices
    presentDialog(
      title: loc("Notifiche"),
      message: notices.isEmpty ? loc("Nessuna notifica in attesa.") : notices.joined(separator: "\n\n"),
      actions: [.init(loc("Chiudi"), role: .cancel)]
    ) { [weak self] _ in self?.backgroundNotices.removeAll { notices.contains($0) } }
  }

}

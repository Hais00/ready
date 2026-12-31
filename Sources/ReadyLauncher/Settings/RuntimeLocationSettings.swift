// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore

/// Where the in-process engine shows a Windows game (Impostazioni › Schermo).
/// SessionManager turns it into READY_VULKAN_PRESENT; "auto" lets the engine choose.
enum EngineVideoOutput: String, CaseIterable {
  case automatic = "auto"
  case mac = "mac"
  case monitor = "monitor"

  static let preferenceKey = "engineVideoOutput"
  static let libraryKey = "ready.libraryVideoOutput"
  static let hdrKey = "ready.externalLibraryHDR"
  static func hdrRequested(environment: [String: String], defaults: UserDefaults = .standard) -> Bool {
    DisplayColorSettings.Control.hdr.read(from: environment, defaults: defaults) != 0
  }
  /// Posted after either choice changes: Ready moves the library at once (DisplayLibraryIntegration).
  static let changed = Notification.Name("ReadyEngineVideoOutputChanged")
  static var library: EngineVideoOutput {
    UserDefaults.standard.string(forKey: libraryKey).flatMap(EngineVideoOutput.init(rawValue:)) ?? .automatic
  }

  static var current: EngineVideoOutput {
    UserDefaults.standard.string(forKey: preferenceKey).flatMap(EngineVideoOutput.init(rawValue:)) ?? .automatic
  }

  var title: String {
    switch self {
    case .automatic: return loc("Automatica")
    case .mac: return loc("Finestra del Mac")
    case .monitor: return loc("Monitor della GPU")
    }
  }
}

/// Monitor selection is independent of which GPU renders the game.
struct ResidentVideoRoute: Equatable {
  let macLibrary: Bool
  let macGame: Bool
  let transport: StreamSettings.Return
  init(library: EngineVideoOutput, game: EngineVideoOutput, stream: StreamSettings.Return) {
    macGame = game == .mac || (game == .automatic && library == .mac)
    macLibrary = library == .mac || (library == .automatic && macGame)
    transport = stream
  }
  static var current: Self {
    Self(library: .library, game: .current, stream: StreamSettings.load().transport)
  }
}

// MARK: - Metal-Themed Runtime Location Settings View
@MainActor
final class RuntimeLocationSettingsView: NSView, ReadyDialogContentSizing {
  var maximumViewportHeight: CGFloat { 480 }

  var onChooseFolder: (() -> Void)?
  var onResetDefault: (() -> Void)?
  var onRestorePrevious: (() -> Void)?

  private let locationCard = MetalCard()
  private let locationTitle = NSTextField(labelWithString: loc("Posizione Motori Windows"))
  private let originBadge = MetalStatusBadge(text: loc("● Predefinita"))
  private let pathLabel = NSTextField(labelWithString: "")
  private let configLabel = NSTextField(wrappingLabelWithString: "")

  private let statusCard = MetalCard()
  private let statusTitle = NSTextField(labelWithString: loc("Disponibilità Componenti"))
  private let wineBadge = MetalStatusBadge(text: loc("● Wine Presente"))
  private let toolsBadge = MetalStatusBadge(text: loc("● Strumenti Store"))
  private let noteLabel = NSTextField(wrappingLabelWithString: "")

  private let actionsCard = MetalCard()
  private var chooseButton: PopupButton!
  private var defaultButton: PopupButton!
  private var restoreButton: PopupButton!

  init(runtimeRoot: URL, configPath: URL, origin: String, validation: RuntimeLocationStore.Validation?, hasPrevious: Bool, issue: String?) {
    super.init(frame: NSRect(x: 0, y: 0, width: 680, height: 306))
    wantsLayer = true

    // Location Card
    locationTitle.font = .systemFont(ofSize: 15, weight: .bold)
    locationTitle.textColor = .white
    locationTitle.isSelectable = false
    locationCard.addSubview(locationTitle)

    let isEnv = origin == "environment"
    let isBundled = origin == "bundle"
    let originText = isBundled ? loc("● Incluso in Ready") : isEnv ? loc("● Da ambiente (READY_RUNTIME_ROOT)") : loc("● Posizione attiva")
    originBadge.update(text: originText)
    locationCard.addSubview(originBadge)

    pathLabel.stringValue = runtimeRoot.path
    pathLabel.font = .monospacedSystemFont(ofSize: 12, weight: .regular)
    pathLabel.textColor = NSColor(white: 0.90, alpha: 1.0)
    pathLabel.lineBreakMode = .byTruncatingMiddle
    pathLabel.isSelectable = false
    locationCard.addSubview(pathLabel)

    configLabel.stringValue = loc("Configurazione: %1$@", configPath.path)
    configLabel.font = .systemFont(ofSize: 11, weight: .regular)
    configLabel.textColor = ReadyControlStyle.note
    configLabel.lineBreakMode = .byTruncatingMiddle
    configLabel.isSelectable = false
    locationCard.addSubview(configLabel)
    addSubview(locationCard)

    // Status Card
    statusTitle.font = .systemFont(ofSize: 15, weight: .bold)
    statusTitle.textColor = .white
    statusTitle.isSelectable = false
    statusCard.addSubview(statusTitle)

    if let val = validation {
      if val.windowsAvailable {
        wineBadge.update(text: loc("● Wine Pronto"))
      } else {
        wineBadge.update(text: loc("○ Wine Assente"))
      }
      if val.storeToolsAvailable {
        toolsBadge.update(text: loc("● Strumenti Store"))
      } else {
        toolsBadge.update(text: loc("○ Strumenti Non Trovati"))
      }
    } else {
      wineBadge.update(text: loc("○ Non Verificato"))
      toolsBadge.update(text: loc("○ Non Disponibile"))
    }
    statusCard.addSubview(wineBadge)
    statusCard.addSubview(toolsBadge)

    var noteText = loc("I motori e gli strumenti restano nella loro posizione. La cartella centrale contiene runtime.json e le definizioni condivise.")
    if let issue, !issue.isEmpty {
      noteText += "\n" + loc("Nota: %1$@", issue)
    }
    noteLabel.stringValue = noteText
    noteLabel.font = .systemFont(ofSize: 12, weight: .regular)
    noteLabel.textColor = ReadyControlStyle.note
    noteLabel.isSelectable = false
    statusCard.addSubview(noteLabel)
    addSubview(statusCard)

    // Actions Card
    chooseButton = PopupButton(title: loc("Scegli cartella…"), style: .primary, target: self, action: #selector(chooseClicked))
    chooseButton.isEnabled = !isBundled
    actionsCard.addSubview(chooseButton)

    defaultButton = PopupButton(title: loc("Usa predefinita"), style: .normal, target: self, action: #selector(defaultClicked))
    defaultButton.isEnabled = !isBundled
    actionsCard.addSubview(defaultButton)

    restoreButton = PopupButton(title: loc("Ripristina precedente"), style: .normal, target: self, action: #selector(restoreClicked))
    restoreButton.isEnabled = hasPrevious && !isBundled
    actionsCard.addSubview(restoreButton)
    addSubview(actionsCard)
  }

  required init?(coder: NSCoder) { fatalError("init(coder:) not implemented") }
  override var isFlipped: Bool { true }

  @objc private func chooseClicked() { onChooseFolder?() }
  @objc private func defaultClicked() { onResetDefault?() }
  @objc private func restoreClicked() { onRestorePrevious?() }

  override func layout() {
    super.layout()
    let w = bounds.width
    let gap: CGFloat = 12

    // Card 1: Location
    let card1H: CGFloat = 100
    locationCard.frame = NSRect(x: 0, y: 0, width: w, height: card1H)
    locationTitle.frame = NSRect(x: 16, y: 14, width: 220, height: 22)
    let origin = min(originBadge.fittingWidth, max(0, w - 260))
    originBadge.frame = NSRect(x: w - 16 - origin, y: 14, width: origin, height: 22)
    pathLabel.frame = NSRect(x: 16, y: 44, width: w - 32, height: 20)
    configLabel.frame = NSRect(x: 16, y: 68, width: w - 32, height: 18)

    // Card 2: Status
    let card2Y = card1H + gap
    let card2H: CGFloat = 110
    statusCard.frame = NSRect(x: 0, y: card2Y, width: w, height: card2H)
    statusTitle.frame = NSRect(x: 16, y: 14, width: 220, height: 22)
    let tools = toolsBadge.fittingWidth, wine = wineBadge.fittingWidth
    toolsBadge.frame = NSRect(x: w - 16 - tools, y: 14, width: tools, height: 22)
    wineBadge.frame = NSRect(x: toolsBadge.frame.minX - 8 - wine, y: 14, width: wine, height: 22)
    noteLabel.frame = NSRect(x: 16, y: 44, width: w - 32, height: 54)

    // Actions
    let card3Y = card2Y + card2H + gap
    let card3H: CGFloat = 64
    actionsCard.frame = NSRect(x: 0, y: card3Y, width: w, height: card3H)
    let gapBetweenButtons: CGFloat = 12
    let btnW = min(200, max(0, (w - 32 - 2 * gapBetweenButtons) / 3))
    let btnH: CGFloat = 34
    let btnY: CGFloat = 15
    chooseButton.frame = NSRect(x: 16, y: btnY, width: btnW, height: btnH)
    defaultButton.frame = NSRect(x: 16 + btnW + gapBetweenButtons, y: btnY, width: btnW, height: btnH)
    restoreButton.frame = NSRect(x: 16 + (btnW + gapBetweenButtons) * 2, y: btnY, width: btnW, height: btnH)

    let totalH = card3Y + card3H + 8
    if abs(totalH - frame.height) > 1 {
      super.setFrameSize(NSSize(width: w, height: totalH))
      NotificationCenter.default.post(name: .readyDialogContentLayoutChanged, object: self)
    }
  }
}

// MARK: - AppDelegate Extension for Runtime Location
extension AppDelegate {
  private func ensureRuntimeLocationIdle() throws {
    guard !maintenanceInProgress, !session.running, pendingLaunch == nil,
      authenticationSession == nil, !storeClient.hasActiveRequests
    else { throw LauncherError.busy }
  }

  func showRuntimeLocationSettings(onBack: @escaping () -> Void) {
    MainActor.assumeIsolated {
      guard !maintenanceInProgress, canNavigateInterfaceWhilePlaying, pendingLaunch == nil,
        authenticationSession == nil
      else {
        showError(
          LauncherError.unavailable(
            loc("Attendi il termine delle operazioni in corso prima di cambiare la posizione dei motori."))
        )
        return
      }
      // B and "Indietro" return to storage; the arrow leaves Settings.
      beginSettingsSection(.storage)
      pages.nestSettings(onBack)
      let location = FrontendSupportPaths(paths: paths)
      let config = FrontendSupportPaths.configuration(paths: paths, runtimeRoot: runtimeRoot)
      let validation = try? RuntimeLocationStore.validate(runtimeRoot)

      let view = RuntimeLocationSettingsView(
        runtimeRoot: runtimeRoot,
        configPath: config,
        origin: location.runtimeLocationOrigin,
        validation: validation,
        hasPrevious: RuntimeLocationStore.hasPrevious(paths: paths),
        issue: location.runtimeLocationIssue
      )
      let reload = { [weak self] in self?.showRuntimeLocationSettings(onBack: onBack) }

      view.onChooseFolder = { [weak self] in
        guard let self else { return }
        self.selectLocalFile(
          title: loc("Cartella dei motori condivisi"), prompt: loc("Usa questa cartella"),
          directory: self.runtimeRoot, mode: .directory
        ) { [weak self] selected in
          guard let self, let selected else { reload(); return }
          self.applyRuntimeLocation(choice: 0, selected: selected)
          reload()
        }
      }

      view.onResetDefault = { [weak self] in
        self?.applyRuntimeLocation(choice: 1)
        reload()
      }

      view.onRestorePrevious = { [weak self] in
        self?.applyRuntimeLocation(choice: 2)
        reload()
      }

      presentDialog(
        title: loc("Motori condivisi"),
        message: loc("Gestisci la posizione di runtime.json e dei motori Wine condivisi utilizzati per l’esecuzione dei giochi Windows."),
        content: view,
        actions: [.init(loc("Indietro"), role: .cancel)]
      ) { _ in }
    }
  }

  private func applyRuntimeLocation(choice: Int, selected: URL? = nil) {
    do {
      try ensureRuntimeLocationIdle()
      if choice == 0, let selected {
        try RuntimeLocationStore.set(selected, paths: paths)
      } else if choice == 1 {
        try RuntimeLocationStore.reset(paths: paths)
      } else if choice == 2 {
        try RuntimeLocationStore.restorePrevious(paths: paths)
      } else {
        return
      }
      let location = FrontendSupportPaths(paths: paths)
      runtimeRoot = FrontendSupportPaths(paths: paths).runtimeRoot
      configureRuntimeClients()
      MainActor.assumeIsolated { configureSteamNetwork() }
      canvas.evaluationMode = activeRuntime().evaluationModeEnabled == true
      canvas.message =
        location.runtimeLocationOrigin == "environment"
        ? loc("Posizione salvata · READY_RUNTIME_ROOT resta attiva nell’ambiente")
        : loc("Posizione dei motori aggiornata")
      canvas.refresh()
    } catch { showError(error) }
  }
}

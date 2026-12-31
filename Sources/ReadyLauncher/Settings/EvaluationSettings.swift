// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore

// MARK: - Metal-Themed Evaluation Settings View
@MainActor
final class EvaluationSettingsView: NSView, ReadyDialogContentSizing {
  var maximumViewportHeight: CGFloat { 420 }

  var onToggleEvaluation: (() -> Void)?
  var onReadLicenses: (() -> Void)?

  private let statusCard = MetalCard()
  private let statusTitle = NSTextField(labelWithString: loc("Stato Runtime Apple Toolkit"))
  private let statusBadge = MetalStatusBadge(text: loc("○ Standard"))
  private let statusDesc = NSTextField(wrappingLabelWithString: "")

  private let legalCard = MetalCard()
  private let legalTitle = NSTextField(labelWithString: loc("Informazioni legali e sviluppo"))
  private let legalDesc = NSTextField(wrappingLabelWithString: "")

  private let actionsCard = MetalCard()
  private var actionButton: PopupButton!
  private var licensesButton: PopupButton!

  init(isEvaluationActive: Bool) {
    super.init(frame: NSRect(x: 0, y: 0, width: 680, height: 320))
    wantsLayer = true

    // Card 1: Status
    statusTitle.font = .systemFont(ofSize: 15, weight: .bold)
    statusTitle.textColor = .white
    statusTitle.isSelectable = false
    statusCard.addSubview(statusTitle)

    let badgeText = isEvaluationActive ? loc("● Valutazione Attiva") : loc("○ Modalità Standard")
    statusBadge.update(text: badgeText)
    statusCard.addSubview(statusBadge)

    statusDesc.stringValue = isEvaluationActive
      ? loc("Il toolkit Apple per valutazione locale è attualmente abilitato nel runtime. Gli ambienti di gioco utilizzeranno questi componenti per l’esecuzione e la diagnostica.")
      : loc("Ready è configurato con il motore standard open source. Puoi attivare la modalità toolkit Apple per testare e valutare le prestazioni dei giochi sul Mac.")
    statusDesc.font = .systemFont(ofSize: 12, weight: .regular)
    statusDesc.textColor = NSColor(white: 0.88, alpha: 1.0)
    statusDesc.isSelectable = false
    statusCard.addSubview(statusDesc)
    addSubview(statusCard)

    // Card 2: Legal
    legalTitle.font = .systemFont(ofSize: 14, weight: .bold)
    legalTitle.textColor = .white
    legalTitle.isSelectable = false
    legalCard.addSubview(legalTitle)

    legalDesc.stringValue = loc("Questa modalità serve a sviluppare e valutare porting sul Mac e richiede i componenti e i diritti d’uso previsti da Apple. I componenti proprietari sono esterni al progetto open source. L’attivazione non concede una licenza e non autorizza il gioco ordinario o la redistribuzione.")
    legalDesc.font = .systemFont(ofSize: 11, weight: .regular)
    legalDesc.textColor = ReadyControlStyle.note
    legalDesc.isSelectable = false
    legalCard.addSubview(legalDesc)
    addSubview(legalCard)

    // Card 3: Actions
    actionButton = PopupButton(
      title: isEvaluationActive ? loc("Ripristina configurazione standard") : loc("Usa per valutazione locale"),
      style: .primary,
      target: self,
      action: #selector(toggleClicked)
    )
    actionsCard.addSubview(actionButton)

    licensesButton = PopupButton(
      title: loc("Leggi documentazione licenze"),
      style: .normal,
      target: self,
      action: #selector(licensesClicked)
    )
    actionsCard.addSubview(licensesButton)
    addSubview(actionsCard)
  }

  required init?(coder: NSCoder) { fatalError("init(coder:) not implemented") }
  override var isFlipped: Bool { true }

  @objc private func toggleClicked() { onToggleEvaluation?() }
  @objc private func licensesClicked() { onReadLicenses?() }

  override func layout() {
    super.layout()
    let w = bounds.width
    let gap: CGFloat = 12

    // Card 1
    let card1H: CGFloat = 90
    statusCard.frame = NSRect(x: 0, y: 0, width: w, height: card1H)
    statusTitle.frame = NSRect(x: 16, y: 14, width: 260, height: 22)
    statusBadge.frame = NSRect(x: w - 16 - statusBadge.fittingWidth, y: 14, width: statusBadge.fittingWidth, height: 22)
    statusDesc.frame = NSRect(x: 16, y: 42, width: w - 32, height: 38)

    // Card 2
    let card2Y = card1H + gap
    let card2H: CGFloat = 86
    legalCard.frame = NSRect(x: 0, y: card2Y, width: w, height: card2H)
    legalTitle.frame = NSRect(x: 16, y: 12, width: w - 32, height: 20)
    legalDesc.frame = NSRect(x: 16, y: 34, width: w - 32, height: 44)

    // Card 3
    let card3Y = card2Y + card2H + gap
    let card3H: CGFloat = 62
    actionsCard.frame = NSRect(x: 0, y: card3Y, width: w, height: card3H)
    let btnH: CGFloat = 34
    let btnY: CGFloat = 14
    actionButton.frame = NSRect(x: 16, y: btnY, width: 250, height: btnH)
    licensesButton.frame = NSRect(x: 276, y: btnY, width: 220, height: btnH)

    let totalH = card3Y + card3H + 8
    if abs(totalH - frame.height) > 1 {
      super.setFrameSize(NSSize(width: w, height: totalH))
      NotificationCenter.default.post(name: .readyDialogContentLayoutChanged, object: self)
    }
  }
}

// MARK: - AppDelegate Extension for Evaluation Settings
extension AppDelegate {
  func activeRuntime() -> RuntimeConfiguration {
    RuntimeConfiguration.load(
      FrontendSupportPaths.configuration(paths: paths, runtimeRoot: runtimeRoot))
  }

  @objc func evaluationSettings() {
    MainActor.assumeIsolated {
      guard !maintenanceInProgress, canNavigateInterfaceWhilePlaying, pendingLaunch == nil,
        authenticationSession == nil, (!storeClient.hasActiveRequests || gameInterfaceVisible)
      else {
        showError(
          LauncherError.unavailable(
            loc("Attendi il termine delle operazioni in corso prima di cambiare runtime.")))
        return
      }
      beginPage(.utility)
      // Ready's own engine takes D3DMetal by itself; the evaluation mode belongs to the older runtimes.
      if activeRuntime().isInProcessEngine {
        d3dMetalSettings()
        return
      }
      let restoring =
        activeRuntime().evaluationModeEnabled == true || EvaluationMode.hasRestorePoint(paths: paths)

      let view = EvaluationSettingsView(isEvaluationActive: restoring)
      let reload = { [weak self] in self?.evaluationSettings() }

      view.onReadLicenses = { [weak self] in
        guard let self else { return }
        NSWorkspace.shared.open(self.project.appendingPathComponent("Docs/LICENSES.md"))
      }

      view.onToggleEvaluation = { [weak self] in
        guard let self else { return }
        guard !self.maintenanceInProgress, self.session?.running != true,
          self.pendingLaunch == nil, self.authenticationSession == nil,
          self.storeClient?.hasActiveRequests != true
        else {
          self.showError(LauncherError.unavailable(loc("Attendi il termine delle operazioni in corso prima di cambiare runtime.")))
          return
        }
        let currentRestoring = self.activeRuntime().evaluationModeEnabled == true
          || EvaluationMode.hasRestorePoint(paths: self.paths)
        guard currentRestoring == restoring else {
          self.showError(LauncherError.unavailable(loc("La configurazione è cambiata. Riapri le impostazioni di valutazione prima di continuare.")))
          return
        }
        do {
          if restoring {
            try EvaluationMode.restore(paths: self.paths)
          } else {
            try EvaluationMode.enable(
              fragment: self.runtimeRoot.appendingPathComponent("evaluation-runtime.json"), paths: self.paths)
          }
          self.canvas.evaluationMode = self.activeRuntime().evaluationModeEnabled == true
          self.canvas.message = self.canvas.evaluationMode
            ? loc("Valutazione locale attiva · componenti Apple esterni con licenza separata")
            : loc("Configurazione precedente ripristinata")
          self.canvas.refresh()
          reload()
        } catch {
          self.showError(error)
        }
      }

      presentDialog(
        title: loc("Toolkit Apple"),
        message: loc("Configurazione e verifica della modalità di valutazione porting con Game Porting Toolkit."),
        content: view,
        actions: [.init(loc("Chiudi"), role: .cancel)]
      ) { _ in }
    }
  }
}

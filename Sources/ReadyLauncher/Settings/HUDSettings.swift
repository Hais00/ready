// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore

@MainActor
final class ReadyHUDSettingsView: NSView, ReadyDialogContentSizing {
  nonisolated var maximumViewportHeight: CGFloat { 620 }
  let customize: PerformanceCustomizeView
  private let cardRecording = MetalCard()
  private let rowRecording = MetalSettingRow(
    title: loc("Registra sessione delle prestazioni su disco (.jsonl)"),
    description: loc("Salva un log delle prestazioni a 1 Hz nella cartella dati di Ready.")
  )
  private let measurement: MetalSettingRow?
  var onRecordingChange: ((Bool) -> Void)?

  init(recordingEnabled: Bool, customize: PerformanceCustomizeView, defaults: UserDefaults = .standard) {
    self.customize = customize
    // This separate, high-resolution diagnostic is available only on a Mac
    // with an explicitly configured output directory.
    if defaults.string(forKey: FrameMeasurementPlan.rootKey) != nil {
      let row = MetalSettingRow(
        title: loc("Misurazione automatica di Rocket League"),
        description: loc("Dal prossimo avvio del gioco, salva i tempi dei fotogrammi e un rapporto locale anche con l’HUD nascosto."),
        isOn: FrameMeasurementPlan.enabled(in: defaults))
      row.onToggle = { defaults.set($0, forKey: FrameMeasurementPlan.enabledKey) }
      measurement = row
    } else {
      measurement = nil
    }
    super.init(frame: NSRect(x: 0, y: 0, width: 900, height: 620))
    addSubview(customize)
    customize.onHeightChange = { [weak self] in
      guard let self else { return }
      self.needsLayout = true
      NotificationCenter.default.post(name: .readyDialogContentLayoutChanged, object: self)
    }
    rowRecording.toggle.isOn = recordingEnabled
    rowRecording.onToggle = { [weak self] value in self?.onRecordingChange?(value) }
    cardRecording.addSubview(rowRecording)
    if let measurement { cardRecording.addSubview(measurement) }
    addSubview(cardRecording)
  }

  required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }
  override var isFlipped: Bool { true }

  func setRecordingEnabled(_ value: Bool) {
    rowRecording.onToggle = nil
    rowRecording.toggle.setOn(value)
    rowRecording.onToggle = { [weak self] value in self?.onRecordingChange?(value) }
  }

  override func layout() {
    super.layout()
    let height = customize.preferredHeight(for: bounds.width)
    customize.frame = NSRect(x: 0, y: 0, width: bounds.width, height: height)
    cardRecording.frame = NSRect(x: 0, y: height + 12, width: bounds.width, height: measurement == nil ? 72 : 144)
    rowRecording.frame = NSRect(x: 0, y: 0, width: bounds.width, height: 72)
    measurement?.frame = NSRect(x: 0, y: 72, width: bounds.width, height: 72)
    if abs(frame.height - cardRecording.frame.maxY) > 1 {
      super.setFrameSize(NSSize(width: bounds.width, height: cardRecording.frame.maxY))
      NotificationCenter.default.post(name: .readyDialogContentLayoutChanged, object: self)
    }
  }
}

extension AppDelegate {
  @MainActor
  func showHUDSettings() {
    guard !gameCloseActive, !maintenanceInProgress,
      canNavigateInterfaceWhilePlaying
    else { return }
    beginSettingsSection(.hud)
    let customize = PerformanceCustomizeView(showsStreamControls: false, showsUnavailableSensors: true)
    let view = ReadyHUDSettingsView(
      recordingEnabled: state.isMetricsRecordingActive, customize: customize)
    customize.onHelperStatusLoaded = { [weak self,weak view] in
      guard let self, let view, self.pages.projectionViewport != nil,
            self.pages.isDisplayingContent(view) else { return }
      self.pages.layoutCurrentNow()
      self.pages.onDisplayProjectionChanged?()
    }
    view.onRecordingChange = { [weak self, weak view] enabled in
      guard let self else { return }
      let previous = self.state.metricsRecordingEnabled
      self.state.metricsRecordingEnabled = enabled
      do {
        try self.persist()
        self.broadcastMetricsSettings()
      } catch {
        self.state.metricsRecordingEnabled = previous
        view?.setRecordingEnabled(self.state.isMetricsRecordingActive)
        self.showError(error)
      }
    }
    presentDialog(
      title: loc("HUD"),
      message: loc("Scegli quali contatori mostrare durante il gioco e personalizza il loro aspetto."),
      content: view, actions: []
    ) { _ in }
  }
}

// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore

@MainActor
final class ReadyPerformanceSettingsView: NSView, ReadyDialogContentSizing {
  nonisolated var maximumViewportHeight: CGFloat { 620 }
  private let tuning: GPUTuningView

  init(tuning: GPUTuningView? = nil) {
    self.tuning = tuning ?? GPUTuningView(place: .settings)
    super.init(frame: NSRect(x: 0, y: 0, width: 900, height: 620))
    addSubview(self.tuning)
    self.tuning.onHeightChange = { [weak self] in self?.needsLayout = true }
  }

  required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }
  override var isFlipped: Bool { true }

  override func layout() {
    super.layout()
    let width = bounds.width
    let height = tuning.preferredHeight(for: width)
    tuning.frame = NSRect(x: 0, y: 0, width: width, height: height)
    if abs(frame.height - height) > 1 {
      super.setFrameSize(NSSize(width: width, height: height))
      NotificationCenter.default.post(name: .readyDialogContentLayoutChanged, object: self)
    }
  }
}

extension AppDelegate {
  @MainActor func showPerformanceSettings() {
    guard !gameCloseActive, !maintenanceInProgress,
      canNavigateInterfaceWhilePlaying else { return }
    beginSettingsSection(.performance)
    presentDialog(title: loc("Prestazioni"),
      message: loc("Gestisci i profili GPU, l’overclock e la modalità a bassa latenza."),
      content: ReadyPerformanceSettingsView(), actions: []) { _ in }
  }
}

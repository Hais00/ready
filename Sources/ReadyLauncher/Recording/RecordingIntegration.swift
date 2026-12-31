// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore

@MainActor private final class RecordingHost: ScreenRecorderHost {
  private weak var app: AppDelegate?
  init(_ app: AppDelegate) { self.app = app }
  var recordingWindow: NSWindow? { app?.window }
  /// Ready empties and hides its window for a game that it cannot show inside.
  var gameOwnsItsWindow: Bool { app?.session?.running == true && app?.window?.contentView == nil }
  var pictureIsOnExternalMonitor: Bool { app?.displayLibraryProbe?.rendersLibraryOnMonitor == true }
}

extension AppDelegate {
  @MainActor func makeRecorder() -> ScreenRecorder {
    let recorder = ScreenRecorder(host: RecordingHost(self))
    recorder.externalStream = { [weak self] in
      guard let probe = self?.displayLibraryProbe, probe.rendersLibraryOnMonitor else { return nil }
      guard let service = probe.webGPUService, let launch = ExternalCardRecorder.Launch(service: service.socket) else {
        throw RecordingError(loc("Questa scheda esterna non può ancora registrare l’immagine del suo monitor."))
      }
      return try await ExternalCardRecorder.open(launch)
    }
    recorder.onChange = { [weak self] in self?.recordingChanged() }
    recorder.onFailure = { [weak self] in self?.showError(LauncherError.failed($0)) }
    recorder.onNotice = { [weak self] in self?.recordingNotice($0) }
    recorder.onFinished = { [weak self] files in
      guard let self, let file = files.last, case .idle = self.recorder.state else { return }
      let name = file.deletingPathExtension().lastPathComponent
      if let missing = self.recorder.missing {
        self.canvas?.showErrorNotice(loc("Registrazione salvata: %1$@. Mancano %2$@ fotogrammi su %3$@: il codificatore video non ha tenuto il passo. Scegli HEVC o meno fotogrammi al secondo.",
          name, "\(missing.dropped)", "\(missing.of)"))
      } else { self.canvas?.showStatus(loc("Registrazione salvata: %1$@", name)) }
    }
    return recorder
  }

  /// The menu, its shortcut and the Share button of a controller.
  @objc func toggleRecording() { MainActor.assumeIsolated { recorder.toggle() } }

  /// The button of either header.
  @MainActor func pressRecording() { recorder.press() }

  /// The header in Qt gets the indicator with the next state.
  @MainActor private func recordingChanged() {
    canvas?.recording = recorder.indicator
    displayLibraryProbe?.scheduleLibraryRefresh()
    recordingSettingsView?.update()
  }

  @MainActor private func recordingNotice(_ notice: ScreenRecorder.Notice) {
    let text: String
    switch notice {
    case .soundPermission:
      text = loc("La registrazione non contiene il suono dei giochi e delle app web: autorizza Ready in Impostazioni › Privacy.")
    case .windowPermission:
      text = loc("Questo gioco usa una finestra propria: per registrarla autorizza Ready in Impostazioni › Privacy.")
      // The consent of Ready's permission page. macOS asks once; a later grant is noticed while recording.
      if ReadySystemPermissions.selfResponsible() != false { permissionCoordinator.requestOne(.screenCapture) }
    }
    if session?.running == true, !gameInterfaceVisible {
      if !backgroundNotices.contains(text) { backgroundNotices.append(text) }
    } else {
      canvas?.showErrorNotice(text)
      displayLibraryProbe?.scheduleLibraryRefresh()
    }
  }

  @MainActor func showRecordingSettings() {
    guard !gameCloseActive, !maintenanceInProgress, canNavigateInterfaceWhilePlaying else { return }
    beginSettingsSection(.recording)
    let view = RecordingSettingsView(permissions: permissionCoordinator.backend)
    recordingSettingsView = view
    view.onChooseFolder = { [weak self] in
      guard let self else { return }
      self.selectLocalFile(title: loc("Cartella delle registrazioni"), prompt: loc("Usa questa cartella"),
        directory: RecordingSettings.load().directory.deletingLastPathComponent(), mode: .directory) { [weak self] url in
        if let url {
          var settings = RecordingSettings.load()
          settings.folder = url.path
          settings.save()
        }
        MainActor.assumeIsolated { self?.showRecordingSettings() }
      }
    }
    view.onPermissions = { [weak self] in self?.showPermissionSettings() }
    presentDialog(title: loc("Registrazione"),
      message: loc("Ready registra la libreria, i giochi e le app web, sul Mac o sul monitor esterno. Avvia e ferma con ⌃⌘R o con il tasto Condividi del controller."),
      content: view, actions: []) { _ in }
  }
}

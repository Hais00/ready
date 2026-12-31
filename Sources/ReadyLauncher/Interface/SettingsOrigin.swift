// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore

/// Settings opens above another screen. The arrow in its header has a single
/// purpose: put that screen back, whatever was opened inside Settings since.
extension AppDelegate {
  /// Read before the page underneath is taken away. Nil is the library, which
  /// keeps its own tab and tile.
  func screenBeneathSettings() -> (() -> Void)? {
    switch canvas.section {
    case .library, .game, .importing, .settings: return nil
    default: if let pageReopening { return pageReopening }
    }
    switch canvas.section {
    case .steamAccount:
      let tab = pages.displayContent.selected
      return { [weak self] in
        MainActor.assumeIsolated {
          switch tab {
          case "requests": self?.showReadyRequests()
          case "add": self?.showReadyAddFriend()
          default: self?.showReadySocial()
          }
        }
      }
    case .webApp(let service):
      return { [weak self] in MainActor.assumeIsolated { self?.webApps.open(service) } }
    case .downloads:
      return { [weak self] in MainActor.assumeIsolated { self?.showReadyDownloads() } }
    case .profiles:
      return { [weak self] in self?.profiles() }
    case .utility:
      guard let id = gameDetailID else { return nil }
      return { [weak self] in MainActor.assumeIsolated { self?.showGameDetails(id: id) } }
    case .library, .game, .importing, .settings:
      return nil
    }
  }

  /// A game can be removed, or a session can end, while Settings is open. The
  /// arrow then leads to the library instead of doing nothing.
  func returnFromSettings(_ origin: (() -> Void)?) {
    origin?()
    if canvas.section == .settings { navigateToLibrary(preservingSelection: true) }
  }
}

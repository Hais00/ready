// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore

enum SettingsPageSection: String, CaseIterable {
  case overview, accounts, storage, network, display, interface, performance, hud, recording, controllers, privacy
  var symbol: String {
    switch self {
    case .overview: return "slider.horizontal.3"
    case .accounts: return "person.crop.circle"
    case .storage: return "internaldrive"
    case .network: return "network"
    case .display: return "display"
    case .interface: return "paintpalette"
    case .performance: return "speedometer"
    case .hud: return "chart.bar"
    case .recording: return "record.circle"
    case .controllers: return "gamecontroller"
    case .privacy: return "hand.raised"
    }
  }

  var title: String {
    switch self {
    case .overview: return loc("Generali")
    case .accounts: return loc("Account")
    case .storage: return loc("Archiviazione")
    case .network: return loc("Rete")
    case .display: return loc("Schermo")
    case .interface: return loc("Interfaccia")
    case .performance: return loc("Prestazioni")
    case .hud: return loc("HUD")
    case .recording: return loc("Registrazione")
    case .controllers: return loc("Controller")
    case .privacy: return loc("Privacy")
    }
  }
}

extension AppDelegate {
  func beginPage(_ section: CanvasSection, settingsBack: (() -> Void)? = nil,
                 settingsFocus: SettingsPageSection? = nil) {
    guard canvas != nil,!permissionRequestInProgress,canNavigateInterfaceWhilePlaying else { return }
    if section != .settings {
      self.settingsBack=nil
      pages.leaveSettings()
    } else if let settingsBack {
      self.settingsBack=settingsBack
    } else if canvas.section != .settings {
      self.settingsBack=screenBeneathSettings()
    }
    pageReopening = nil
    let previousTransition = pageNavigationTransition
    pageNavigationTransition = true
    pages.cancelCurrent()
    if let sessionPage = gameSessionPage, !pages.isDisplayingContent(sessionPage) {
      MainActor.assumeIsolated { sessionPage.finish() }
      gameSessionPage = nil
    }
    if authenticationSession != nil { cancelAuthentication() }
    pageNavigationTransition = previousTransition
    canvas.socialNavigationVisible = false
    canvas.section = section
    canvas.pageTitle = section == .steamAccount ? loc("Social") : nil
    let back: () -> Void = { [weak self] in self?.navigateToLibrary(preservingSelection:true) }
    switch section {
    case .settings:
      let origin = self.settingsBack
      pages.configureNavigation(title: "", tabs: SettingsPageSection.allCases.map { item in
        ReadyPageTab(id: item.rawValue, title: item.title, action: { [weak self] in self?.openSettingsSection(item) })
      }, selected: settingsPageSection?.rawValue, onBack:{ [weak self] in self?.returnFromSettings(origin) }, settings:true,
         settingsFocus:settingsFocus?.rawValue)
    case .steamAccount:
      pages.configureNavigation(title: loc("Social"), tabs: [
        ReadyPageTab(id: "friends", title: loc("Amici e chat"), action: { [weak self] in MainActor.assumeIsolated { self?.showReadySocial() } }),
      ], selected: "friends", onBack: back)
    case .downloads:
      pages.configureNavigation(title: loc("Download"), tabs: [], selected: nil, onBack: back)
    case .profiles:
      pages.configureNavigation(title: loc("Profili"), tabs: [], selected: nil, onBack: back)
    case .utility, .importing:
      pages.configureNavigation(title: loc("Libreria"), tabs: [], selected: nil, onBack: back)
    case .webApp(let service):
      canvas.pageTitle = service.title
      pages.configureNavigation(title: "", tabs: [], selected: nil, onBack: back)
    case .library,.game: break
    }
    canvas.refresh()
  }
  func showSettingsList(focusing section: SettingsPageSection = .overview) {
    guard canvas != nil, !gameCloseActive, !maintenanceInProgress, !permissionRequestInProgress,
          canNavigateInterfaceWhilePlaying else { return }
    settingsPageSection = nil
    beginPage(.settings, settingsFocus:section)
    // The category list is a real destination, with no hidden preferences
    // view or subscriptions to a detail that has not been opened yet.
    pages.present(title:"",message:"",content:nil,actions:[]) { _ in }
    pages.layoutCurrentNow()
  }

  func beginSettingsSection(_ section: SettingsPageSection, onBack: (() -> Void)? = nil) {
    settingsPageSection = section
    beginPage(.settings, settingsBack: onBack)
  }
  func openSettingsSection(_ section: SettingsPageSection?) {
    guard !maintenanceInProgress, canNavigateInterfaceWhilePlaying else { return }
    switch section {
    case nil: showSettingsList(focusing:pages.settingsListFocus.flatMap(SettingsPageSection.init(rawValue:)) ?? .overview)
    case .overview: showGeneralSettings()
    case .accounts: MainActor.assumeIsolated { showAccountSettings() }
    case .storage: MainActor.assumeIsolated { showStorageSettings() }
    case .network: MainActor.assumeIsolated { showWineNetworkSettings() }
    case .display: MainActor.assumeIsolated { showDisplayOutputSettings() }
    case .interface: MainActor.assumeIsolated { showInterfaceSettings() }
    case .performance: MainActor.assumeIsolated { showPerformanceSettings() }
    case .hud: MainActor.assumeIsolated { showHUDSettings() }
    case .recording: MainActor.assumeIsolated { showRecordingSettings() }
    case .controllers: MainActor.assumeIsolated { showControllerSettings() }
    case .privacy: MainActor.assumeIsolated{showPermissionSettings()}
    }
  }
  func navigateToLibrary(store: Store? = nil, preservingSelection: Bool = false) {
    guard canvas != nil,canNavigateInterfaceWhilePlaying else { return }
    pageNavigationTransition = true
    settingsBack=nil
    pages.leaveSettings()
    pages.cancelCurrent()
    _ = pages.detachForSession()
    cancelAuthentication()
    pageNavigationTransition = false
    canvas.section = .library
    canvas.filter = nil
    canvas.pageTitle=nil
    if !preservingSelection { canvas.switchLibrary(to:.home, sound:false) }
    if gameInterfaceVisible{canvas.restoreInterfaceLibraryArtwork()}
    window?.makeFirstResponder(canvas)
    canvas.refresh()
    MainActor.assumeIsolated {
      if canvas.showingSessionWidgets { syncHomeWidgets(canvas.selectedLibraryItem) }
      else { displayLibraryProbe?.showLibrary() }
    }
  }
  func pageNeedsLanding() {
    guard !pageNavigationTransition, canvas != nil, canNavigateInterfaceWhilePlaying,
      !maintenanceInProgress, !pages.isPresenting else { return }
    if canvas.section == .settings { openSettingsSection(settingsPageSection) }
    else { navigateToLibrary(store: canvas.filter, preservingSelection: true) }
  }
  func isPresentationShowing(_ id: UUID) -> Bool { pages.isShowing(id) || dialogs.isShowing(id) }
  func setPresentationActionEnabled(_ id: UUID, index: Int, enabled: Bool) {
    if pages.isShowing(id) { pages.setActionEnabled(id,index:index,enabled:enabled) }
    else { dialogs.setActionEnabled(id,index:index,enabled:enabled) }
  }
  func activatePresentationPrimary(_ id: UUID) {
    if pages.isShowing(id) { pages.activatePrimary(id) }
    else { dialogs.activatePrimary(id) }
  }
}

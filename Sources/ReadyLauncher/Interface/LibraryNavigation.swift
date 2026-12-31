// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore

extension AppDelegate {
  @MainActor func connectLibraryNavigation() {
    webApps.activateProfile()
    connectInstallChoice()
    pages.onStepHeader = { [weak self] step in MainActor.assumeIsolated { self?.stepHeaderTab(step) } }
    canvas.onHubChange = { [weak self] in self?.displayLibraryProbe?.scheduleLibraryRefresh() }
    canvas.onHomeWidgets = { [weak self] in
      guard let self, let panel = self.gameSessionPage, self.pages.isDisplayingContent(panel) else { return }
      ReadyInterfaceSounds.play(.movement)
      panel.focusInitial()
    }
    canvas.onHomeSelection = { [weak self] item in self?.syncHomeWidgets(item) }
    window.webAppKey = { [weak self] event in
      guard let self else { return false }
      if MainActor.assumeIsolated({ self.webApps.handleOverlayKey(event) }) { return true }
      guard event.type == .keyDown, case .webApp = self.canvas.section, !self.dialogs.isPresenting,
            NSApp.modalWindow == nil, self.window.attachedSheet == nil else { return false }
      if MainActor.assumeIsolated({ self.webApps.handleShortcut(event) }) { return true }
      guard event.keyCode == 53 else { return false }
      if !event.isARepeat { self.webApps.leaveForHome() }
      return true
    }
  }

  @MainActor func syncHomeWidgets(_ item: LibraryHubItem?) {
    guard !gameCloseActive, gameInterfaceVisible, canvas.section == .library else { return }
    if canvas.showingSessionWidgets, let id = item?.gameID {
      showGameSessionPage(gameID:id)
    } else if let page = gameSessionPage, pages.isDisplayingContent(page) {
      pageNavigationTransition = true
      _ = pages.detachForSession()
      pageNavigationTransition = false
      page.finish()
      gameSessionPage = nil
      window.makeFirstResponder(canvas)
      displayLibraryProbe?.showLibrary()
    }
  }

  @MainActor func selectLibraryTab(_ tab: LibraryTab) {
    guard !gameCloseActive, canNavigateInterfaceWhilePlaying, !dialogs.isPresenting, !maintenanceInProgress,
          !permissionRequestInProgress, authenticationSession == nil else { return }
    let fromPage = canvas.section != .library && canvas.headerTab == nil
    controlPopover.close()
    if case .webApp = canvas.section { webApps.returnToHome() }
    if canvas.section != .library { navigateToLibrary(preservingSelection:true) }
    if fromPage && canvas.libraryTab == tab { ReadyInterfaceSounds.play(.back) }
    canvas.switchLibrary(to:tab)
    if !canvas.showingSessionWidgets { displayLibraryProbe?.showLibrary() }
    window.makeFirstResponder(canvas)
    canvas.refresh()
  }

  /// The header's Social. On that page it returns to the first section.
  @MainActor func selectSocialPage() {
    guard !gameCloseActive else { return }
    if canvas.headerTab == .social, pages.selectSocialTab("friends") { return }
    showReadySocial()
    guard canvas.headerTab == .social else { return }
    ReadyInterfaceSounds.play(.movement)
    guard let displayLibraryProbe else { return }
    pages.layoutCurrentNow()
    displayLibraryProbe.showSocial()
  }

  /// The bumpers and Page Up or Down walk the header from left to right, with
  /// the sections of Social in their place, and start again after the last.
  @MainActor func stepHeaderTab(_ step: Int) {
    switch canvas.headerTab {
    case .home where step > 0: selectLibraryTab(.browse)
    case .browse where step < 0: selectLibraryTab(.home)
    case .home, .browse: selectSocialPage()
    case .social: if !pages.moveSocialTab(step) { selectLibraryTab(step > 0 ? .home : .browse) }
    case nil: break
    }
  }

  /// Y or Triangle: from the shelf of Browse to its alphabet, and back.
  @MainActor func toggleLibraryAlphabet() {
    guard NSApp.isActive, canvas.showsAlphabet, !gameCloseActive, !dialogs.isPresenting, !maintenanceInProgress,
          controlPopover.current == nil, activeAccountPopup == nil, !permissionRequestInProgress,
          authenticationSession == nil, NSApp.modalWindow == nil, window.attachedSheet == nil else { return }
    if displayLibraryProbe?.routeAlphabet() == true { return }
    canvas.toggleAlphabet()
  }

  /// Resolve a merged tile back to the installation owned by this profile.
  /// The same store/update/launch checks used by the detail page apply here.
  @MainActor func activateLibraryGame(_ id: String) {
    guard canvas.section == .library, !gameCloseActive, !installChoice.isOpen(on: .shelf) else { return }
    guard pendingLaunch == nil, !session.running, !gameCloudFinishing else {
      showLaunchFailure(LauncherError.busy, gameID: id, passing: true)
      return
    }
    guard let entry = canvas.libraryItems.first(where: { $0.gameID == id }),
          let index = entry.gameIndex, canvas.visibleGames.indices.contains(index) else { return }
    let game = canvas.visibleGames[index]
    let variant = game.currentVariant.flatMap { $0.installed ? $0 : nil }
      ?? game.variants.first(where: \.installed) ?? game.currentVariant
    guard let variant else { showGameDetails(id:id); return }
    let (source, selected) = GameDeduplication.resolveLaunchTarget(for: id, variant: variant, in: state.games)
    guard let source, let selected, source.profileIDs?.contains(state.activeProfile) != false else {
      showGameDetails(id:id); return
    }
    if selected.installed {
      let configured = state.configured(source)
      if source.store == .epic, let updates = epicUpdates,
         let available = updates.pendingUpdate(storeID:source.storeID, platform:selected.platform) {
        updates.approveUpdate(game:configured,variant:selected,available:available)
      } else {
        launchGame(configured,variant:selected)
      }
    } else {
      let editions = GameDetailView.installableEditions(of: game)
      if editions.count > 1 { chooseEdition(of: game, editions: editions) { [weak self] in self?.installLibraryGame(id, $0) } }
      else { installLibraryGame(id, editions.first ?? variant) }
    }
  }

  @MainActor private func installLibraryGame(_ id: String, _ variant: GameVariant) {
    let (source, selected) = GameDeduplication.resolveLaunchTarget(for: id, variant: variant, in: state.games)
    guard let source, let selected, let index = state.games.firstIndex(where: { $0.id == source.id }) else { return }
    installGame(index: index, variant: selected, showDownloads: false)
  }
}

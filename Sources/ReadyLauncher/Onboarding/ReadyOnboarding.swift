// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore

/// Only a normal interactive launch enters this flow. The same coordinator
/// survives a display handoff. No completion flag can replace either check.
@MainActor final class ReadyOnboarding {
  typealias Screen = ReadySetupScreen
  private unowned let app: AppDelegate
  let view: ReadySetupView
  private let first: Bool
  private let needsColor: Bool
  private let helper: ReadyStartupHelper
  private let toolkit: D3DMetalInstallation
  private var permissionChecksBegan = false
  private var permissions: ReadyPermissionCoordinator { app.permissionCoordinator }
  private var result: ReadyHelperCheck?
  private var validating = false
  private var token = UUID()
  private var timer: Timer?
  private var activation: NSObjectProtocol?
  private var artworkDeadline = 0.0
  private var lastProbe = 0.0
  private var lastLANCheck = 0.0
  private var prepared = false

  init(_ app: AppDelegate, helper: ReadyStartupHelper? = nil, toolkit: D3DMetalInstallation? = nil) {
    self.helper = helper ?? ReadyStartupHelper()
    self.toolkit = toolkit ?? .shared
    self.app = app
    let setup = ReadySetupRecord.read(in:app.paths.root)
    first = setup == nil
    needsColor = setup?.color == nil
    app.canvas.theme = setup?.color ?? .violet
    view = ReadySetupView(canvas:app.canvas, initial:first ? Self.welcome : .loading(loc("Verifica dell’helper…"),0.08))
  }

  private static var welcome: Screen { Screen(step:.welcome,exit:true) }

  func begin() {
    app.permissionStartupActive = true
    app.canvas.interactionEnabled = false
    app.canvas.setupActive = true
    app.canvas.addSubview(view, positioned: .above, relativeTo: nil)
    view.accept = { [weak self] in self?.handle($0) }
    view.notify = { [weak self] name in self?.app.displayLibraryProbe?.setupFrame(name) }
    view.geometryChanged = { [weak self] in self?.app.displayLibraryProbe?.scheduleLibraryRefresh() }
    view.begin()
    _ = app.window.makeFirstResponder(view)
    activation = NotificationCenter.default.addObserver(forName:NSApplication.didBecomeActiveNotification,object:nil,queue:.main) { [weak self] _ in
      MainActor.assumeIsolated { self?.checkOnReturn() }
    }
    let timer = Timer(timeInterval:0.85,repeats:true) { [weak self] _ in
      MainActor.assumeIsolated { self?.tick() }
    }
    self.timer = timer
    RunLoop.main.add(timer,forMode:.common)
    toolkit.onChange = { [weak self] in
      guard let self, self.view.screen.step == .toolkit else { return }
      self.showToolkit()
    }
    if !first {
      installToolkit()
      later(0.35) { $0.checkHelper(install:true) }
    }
  }

  /// Behind the other steps. A start that finds no network leaves it to the next one.
  private func installToolkit() {
    if toolkit.state == .absent { toolkit.start(notices:D3DMetalToolkit.notices(in:app.project)) }
  }

  private func later(_ seconds: Double, _ action: @escaping (ReadyOnboarding) -> Void) {
    let current = token
    DispatchQueue.main.asyncAfter(deadline:.now()+seconds) { [weak self] in
      guard let self, self.token == current, !self.view.leaving else { return }
      action(self)
    }
  }
  private func show(_ screen: Screen, back: Bool = false) {
    if screen.step != view.screen.step { token = UUID() }
    view.show(screen,backwards:back)
  }
  private func tick() {
    guard !view.leaving, !validating, NSApp.isActive, app.activeAccountPopup == nil else { return }
    switch view.screen.step {
    case .helper:
      if result == .approval { checkHelper(install:false) }
    case .permissions:
      if permissions.requesting == nil {
        permissions.refresh()
        let now = CACurrentMediaTime()
        if !permissions.sequenceActive && permissions.states[.localNetwork] == .denied && now-lastLANCheck >= 8 {
          lastLANCheck = now
          permissions.recheckNetwork()
        }
        permissions.presentNextStartupPrompt(
          foreground: (app.window.isKeyWindow || view.usesMonitor) && NSApp.modalWindow == nil &&
            app.window.attachedSheet == nil && !app.dialogs.isPresenting,
          now: CACurrentMediaTime())
      }
    case .accounts: showAccounts()
    case .driver:
      if CACurrentMediaTime()-lastProbe > 4 { lastProbe=CACurrentMediaTime(); app.openPCIManager.refreshStatus() }
    default: break
    }
  }

  private func checkOnReturn() {
    guard !view.leaving, !validating else { return }
    switch view.screen.step {
    case .helper: checkHelper(install:false)
    case .permissions:
      if permissions.sequenceActive { permissions.refresh() }
      else if permissions.requesting == nil { checkPermissions(enter:false) }
    case .driver: app.openPCIManager.refreshStatus()
    default: break
    }
  }
  private func checkHelper(install: Bool, advance: Bool = false) {
    guard !validating else { return }
    validating = true
    let current = token
    helper.check(installIfMissing:install) { [weak self] answer in
      guard let self, current == self.token else { return }
      self.validating = false
      self.result = answer
      if answer.isReady && (advance || (!self.first && self.view.screen.step == .checking)) {
        self.checkPermissions(enter:true)
      } else {
        self.showHelper()
      }
    }
  }
  private func showHelper(back: Bool = false) {
    let ready = result?.isReady == true
    let approval = result == .approval
    let label = ready ? loc("Attivo") : approval ? loc("Apri Impostazioni") : loc("Riprova")
    let detail = result?.message ?? loc("Installazione dell’helper…")
    let row = Screen.Row(title:loc("Helper di Ready"),symbol:"gearshape.2",value:result == nil ? loc("Verifica…") : label,
                         action:approval ? .approve : .retry,done:ready,enabled:!ready && result != nil && !validating)
    show(Screen(step:.helper,title:loc("Servizio di sistema"),note:detail,rows:[row],
                next:ready,back:result != nil,exit:!first),back:back)
  }
  private func checkPermissions(enter: Bool) {
    permissionChecksBegan = true
    guard !validating, permissions.requesting == nil else { return }
    validating = true
    if enter {
      if first || view.screen.step == .permissions { showPermissions() }
      else { show(.loading(loc("Verifica dei permessi…"),0.41)) }
    }
    let current = token
    permissions.changed = { [weak self] in
      guard let self,self.view.screen.step == .permissions else { return }
      self.showPermissions()
    }
    permissions.checkRequirements { [weak self] ok in
      guard let self, current == self.token else { return }
      self.validating = false
      if !self.first && ok && self.view.screen.step == .checking { self.afterChecks() }
      else {
        self.showPermissions()
        if !ok && ReadySystemPermissions.selfResponsible() != false {
          self.permissions.queueStartupPrompts()
        }
      }
    }
  }
  private func showPermissions(back: Bool = false) {
    let allowed = ReadySystemPermissions.selfResponsible() != false
    let rows = permissions.requiredPermissions.map { item -> Screen.Row in
      let state = permissions.states[item] ?? .unknown
      let detail: String
      if permissions.requesting == item { detail = loc("Verifica…") }
      else {
        switch state {
        case .authorized: detail = state.title
        case .unknown: detail = loc("Consenti")
        case .unavailable: detail = loc("Riprova")
        case .waiting,.denied,.restricted: detail = loc("Apri Impostazioni")
        }
      }
      return Screen.Row(title:item.title,symbol:item.setupSymbol,value:detail,action:.permission(item),
                        done:state == .authorized,
                        enabled:allowed && state != .authorized && permissions.requesting == nil && !validating &&
                          (!permissions.sequenceActive || permissions.awaiting == item))
    }
    let note = allowed ? loc("Autorizza tutti i permessi")
      : loc("Apri Ready dal Finder o con Scripts/launch_ready.py prima di autorizzarla: questo avvio risulta attribuito a un’altra app.")
    show(Screen(step:.permissions,title:loc("Permessi di macOS"),note:note,rows:rows,
                next:allowed && !validating && permissions.requirementsMet,back:!validating && permissions.requesting == nil,
                exit:!first),back:back)
  }
  private func showAccounts(back: Bool = false) {
    if app.steamNetwork == nil {
      // Let the slide enter the compositor before restoring store state.
      DispatchQueue.main.async { [weak self] in
        guard let self, self.view.screen.step == .accounts, self.app.steamNetwork == nil else { return }
        self.app.configureSteamNetwork()
      }
    }
    let rows = [Store.steam,.epic,.xbox].map { store in
      Screen.Row.account(store,displayName:app.onboardingAccountName(store))
    }
    show(Screen(step:.accounts,title:loc("I tuoi account"),note:loc("Collega i negozi per caricare i tuoi giochi. Per ora Xbox collega solo l’account. Puoi farlo anche più tardi dalle impostazioni."),rows:rows),back:back)
  }
  private func showToolkit(back: Bool = false) {
    let value: String
    var note = loc("Ready installa D3DMetal di Apple per i giochi Direct3D 11 e 12. Usandolo ne accetti la licenza.")
    switch toolkit.state {
    case .installing(let part): value = loc("Download · %1$@ %","\(Int(part*20)*5)")
    case .installed: value = loc("Installato")
    case .unavailable,.absent,.declined:
      value = toolkit.failure == nil ? loc("Installa") : loc("Riprova")
      if let error = toolkit.failure {
        note = [loc("Non riesco a installare D3DMetal."),locError(error),loc("Puoi continuare: Ready riproverà al prossimo avvio.")].joined(separator:" ")
      }
    }
    var installing = false
    if case .installing = toolkit.state { installing = true }
    let done = toolkit.state == .installed
    show(Screen(step:.toolkit,title:loc("GPU Apple"),note:note,
                rows:[.init(title:"D3DMetal",symbol:"gamecontroller",value:value,action:.toolkit,done:done,enabled:!done && !installing),
                      .init(title:loc("Licenza di Apple"),symbol:"doc.text",value:loc("Apri"),action:.license)]),back:back)
  }
  private func openDriver() {
    let manager = app.openPCIManager
    manager.onStatusChanged = { [weak self] in
      guard let self,self.view.screen.step == .driver else { return }
      self.showDriver()
    }
    showDriver()
    manager.refreshStatus()
  }
  private func showDriver(back: Bool = false) {
    let manager = app.openPCIManager
    let detail = manager.status.detail
    let row = Screen.Row(title:"OpenPCI",symbol:"display.2",value:manager.canInstall ? loc("Installa") : detail,
                         action:.install,done:manager.installed,enabled:manager.canInstall)
    let text = loc("Per usare una GPU esterna puoi installare l’estensione OpenPCI. Puoi gestirla anche dalle impostazioni.")
    show(Screen(step:.driver,title:loc("GPU esterna"),note:manager.canInstall && !detail.isEmpty ? text + " " + detail : text,
                rows:[row],next:!manager.busy,back:!manager.busy),back:back)
  }

  private func handle(_ action: Screen.Action) {
    guard !validating,!view.leaving,app.activeAccountPopup == nil,!app.dialogs.isPresenting else { return }
    if action == .back {
      if view.screen.exit { NSApp.terminate(nil); return }
      switch view.screen.step {
      case .helper: show(Self.welcome,back:true)
      case .permissions: permissions.cancel(); showHelper(back:true)
      case .accounts: permissions.refresh();showPermissions(back:true)
      case .toolkit: showAccounts(back:true)
      case .driver: if toolkit.state == .unavailable { showAccounts(back:true) } else { showToolkit(back:true) }
      case .colors: showDriver(back:true)
      default: break
      }
      return
    }
    switch (view.screen.step,action) {
    case (.welcome,.next),(.helper,.retry):
      installToolkit()
      result = nil;showHelper();checkHelper(install:true)
    case (.helper,.approve): SystemSensorsProvider.openApprovalSettings()
    case (.helper,.next):
      guard result?.isReady == true else { return }
      checkHelper(install:false, advance:true)
    case (.permissions,.permission(let item)): permissions.resolve(item)
    case (.permissions,.next):
      permissions.refresh()
      guard permissions.requirementsMet else { return }
      if first { showAccounts() } else { afterChecks() }
    case (.accounts,.account(let store)):
      guard app.onboardingAccountName(store) == nil else { showAccounts(); return }
      app.showOnboardingAccount(store) { [weak self] in
        guard let self,self.view.screen.step == .signIn else { return }
        self.showAccounts(back:true)
        _ = self.app.window.makeFirstResponder(self.view)
      }
    case (.accounts,.next): if toolkit.state == .unavailable { openDriver() } else { showToolkit() }
    case (.toolkit,.toolkit): toolkit.start(notices:D3DMetalToolkit.notices(in:app.project))
    case (.toolkit,.license): NSWorkspace.shared.open(D3DMetalToolkit.notices(in:app.project).appendingPathComponent("License.rtf"))
    case (.toolkit,.next): openDriver()
    case (.driver,.install): app.openPCIManager.install()
    case (.driver,.next): afterChecks()
    case (.colors,.color(let color)): view.choose(color)
    case (.colors,.next),(.saveError,.next): saveColor()
    default: break
    }
  }

  private func afterChecks() {
    // A previous setup without a color goes directly to this last step.
    if needsColor { show(Screen(step:.colors,title:loc("Scegli il colore"),exit:!first)) }
    else { prepare() }
  }

  /// Before the library, whose preparation can take minutes on a slow line: nobody goes through the setup twice.
  private func saveColor() {
    do { try ReadySetupRecord.complete(in:app.paths.root,color:view.selection) }
    catch {
      show(Screen(step:.saveError,title:loc("Configurazione non salvata"),note:locError(error),exit:true,retry:true))
      return
    }
    prepare()
  }
  private func prepare() {
    show(.loading(loc("Preparazione della libreria…"),0.62,covers:true))
    later(0.02) { $0.prepareContents() }
  }
  private func prepareContents() {
    if !prepared {
      prepared = true
      app.refreshLocal()
      if app.steamNetwork == nil { app.configureSteamNetwork() }
    }
    if first { app.canvas.switchLibrary(to:.browse,sound:false) }
    artworkDeadline = CACurrentMediaTime() + 5
    later(0.25) { $0.warmCovers() }
  }
  private func warmCovers() {
    let catalog = app.canvas.visibleGames
    let browse = app.canvas.libraryTab == .browse ? app.canvas.libraryItems :
      LibraryHubItem.list(tab:.browse,games:catalog,running:[],open:[],loading:nil,preferred:nil,query:"")
    let games = browse.prefix(12).compactMap { $0.gameIndex.map { catalog[$0] } }
    if games.isEmpty, (app.onboardingAccountName(.steam) != nil || app.onboardingAccountName(.epic) != nil),
       CACurrentMediaTime() < artworkDeadline {
      later(0.25) { $0.warmCovers() }
      return
    }
    let cache = app.canvas.artworkCache
    cache.warmStartupCards(games)
    func wait(_ owner: ReadyOnboarding) {
      let pending = cache.pendingStartupCards(games)
      let ratio = 1 - Double(pending)/Double(max(1,games.count))
      owner.show(.loading(loc("Preparazione delle copertine…"),0.68 + ratio*0.25,covers:true))
      if pending > 0 && CACurrentMediaTime() < owner.artworkDeadline {
        owner.later(0.12, wait)
      } else { owner.finishToolkit(by:CACurrentMediaTime() + 120) }
    }
    wait(self)
  }
  /// The library waits for the download while it moves. A slow one goes on behind it.
  func finishToolkit(by deadline: Double) {
    let now = CACurrentMediaTime()
    guard case .installing(let part) = toolkit.state, now < deadline, now-toolkit.moved < 5 else { verifyBeforeOpening(); return }
    show(.loading(loc("Download di D3DMetal · %1$@ %","\(Int(part*20)*5)"),0.93 + part*0.05,covers:true))
    later(0.2) { $0.finishToolkit(by:deadline) }
  }
  private func verifyBeforeOpening() {
    validating = true
    let current = token
    helper.check(installIfMissing:false) { [weak self] status in
      guard let self,self.token == current else { return }
      self.result = status
      guard status.isReady else { self.validating = false; self.showHelper(); return }
      self.permissions.checkRequirements { [weak self] success in
        guard let self,self.token == current else { return }
        self.validating = false
        guard success else {
          self.showPermissions()
          if ReadySystemPermissions.selfResponsible() != false { self.permissions.queueStartupPrompts() }
          return
        }
        self.show(.loading(loc("Libreria pronta"),1,covers:true))
        self.later(0.42) { $0.finish() }
      }
    }
  }
  private func finish() {
    guard !view.leaving else { return }
    stopObserving()
    app.canvas.theme = view.selection
    app.canvas.setupActive = false
    app.canvas.refresh()
    app.canvas.animateHomeEntrance(start:CACurrentMediaTime(),duration:0.38)
    view.leave()
    app.displayLibraryProbe?.showLibrary()
    DispatchQueue.main.asyncAfter(deadline:.now()+0.4) { [weak self] in
      guard let self,self.app.onboarding === self else { return }
      self.view.stop()
      self.app.onboarding = nil
      self.app.permissionStartupActive = false
      self.app.canvas.interactionEnabled = true
      _ = self.app.window.makeFirstResponder(self.app.canvas)
      self.app.displayLibraryProbe?.showLibrary()
      self.app.completeNormalStartupAfterPrivacy(externalDisplay:self.app.displayLibraryProbe?.rendersLibraryOnMonitor == true)
    }
  }
  private func stopObserving() {
    token = UUID()
    if let activation { NotificationCenter.default.removeObserver(activation);self.activation = nil }
    timer?.invalidate();timer = nil
    app.openPCISetup?.onStatusChanged = nil
    toolkit.onChange = nil
    if permissionChecksBegan {
      permissions.changed = nil
      permissions.cancel()
    }
  }
  func cancel() { stopObserving();view.account?.dismiss();view.stop() }
}

extension ReadyPermission {
  var setupSymbol: String {
    switch self {
    case .localNetwork: return "network"
    case .wifiLocation: return "location"
    case .bluetooth: return "wave.3.right"
    case .microphone: return "mic"
    case .camera: return "camera"
    case .documents: return "folder"
    case .accessibility: return "accessibility"
    case .screenCapture: return "rectangle.dashed.badge.record"
    case .systemAudio: return "speaker.wave.2"
    case .inputMonitoring: return "keyboard"
    }
  }
}

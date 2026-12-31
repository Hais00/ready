// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import CoreImage
import LauncherCore
import WebKit

// MARK: - Store account presentation. Steam, Epic and Xbox use the inline setup layout.
@MainActor
final class StoreAccountPopup: NSView {
  let store: Store
  var dismissWhenConnected = false
  private weak var appDelegate: AppDelegate?
  var onDismiss: (() -> Void)?
  var onDisplayProjectionChanged: (() -> Void)?

  private let backdrop = NSView()
  private let panel = ReadyPanelView()

  // Header
  private let iconView = NSImageView()
  private let titleLabel = NSTextField(labelWithString: "")
  private let subtitleLabel = NSTextField(labelWithString: "")
  private var closeButton: PopupButton!
  private let separator = NSView()

  // Disconnected (QR Login) UI
  private let disconnectedContainer = ReadyFlippedView()
  private let qrContainer = StoreLoginContent()
  private let qrImageView = NSImageView()
  private let instructionLabel = NSTextField(wrappingLabelWithString: "")
  private let statusLabel = NSTextField(wrappingLabelWithString: "")
  private let browserContainer = StoreLoginContent()
  private var browser: (any StoreBrowserLogin)?
  private var systemLogin: MicrosoftSystemLogin?
  /// Ends the attempt in the session that opened the page, also after a change of profile.
  private var abandonLogin: (() -> Void)?
  /// macOS opens its sign-in window on the Mac. A person in front of the card's monitor may not see it.
  lazy var signsInOnMonitor: () -> Bool = { [weak self] in
    self?.appDelegate?.displayLibraryProbe?.rendersLibraryOnMonitor == true
  }
  private var browserTimeout: DispatchWorkItem?
  private var awaitingVerification = false
  private let mirror = StoreLoginMirror()
  private var qrBitmap: CGImage?
  private var reconnectButton: PopupButton!
  private var cancelQRButton: PopupButton!

  // Connected (Session Management) UI
  private let connectedContainer = ReadyFlippedView()
  private let accountNameLabel = NSTextField(labelWithString: "")
  private let accountDetailLabel = NSTextField(wrappingLabelWithString: "")
  private let privacyBadge = ReadyFlippedView()
  private let privacyLabel = NSTextField(wrappingLabelWithString: "")
  private var syncButton: PopupButton!
  private var offlineButton: PopupButton!
  private var reconnectSessionButton: PopupButton!
  private var logoutButton: PopupButton!
  private var closeSessionButton: PopupButton!

  // Upcoming UI
  private let upcomingContainer = ReadyFlippedView()
  private let upcomingTitle = NSTextField(labelWithString: "")
  private let upcomingDesc = NSTextField(wrappingLabelWithString: "")
  private var upcomingCloseButton: PopupButton!

  private var isOnline: Bool = false
  private var isDismissing: Bool = false
  var displayProjectionVisible: Bool { superview != nil && !isDismissing }
  var displayPanelFrame: CGRect { panel.frame }
  private var currentPanelHeight: CGFloat = 490

  init(store: Store, appDelegate: AppDelegate) {
    self.store = store
    self.appDelegate = appDelegate
    super.init(frame: .zero)

    wantsLayer = true
    appearance = NSAppearance(named: .darkAqua)
    autoresizingMask = [.width, .height]
    layer?.zPosition = 2000

    setupBackdrop()
    setupPanel()
    setupHeader()
    setupDisconnectedUI()
    setupConnectedUI()
    setupUpcomingUI()

    updateStoreIdentity()
  }

  required init?(coder: NSCoder) { fatalError("init(coder:) not implemented") }
  override var isFlipped: Bool { true }

  private func setupBackdrop() {
    backdrop.wantsLayer = true
    backdrop.layer?.backgroundColor = ReadyControlStyle.shade.cgColor
    backdrop.autoresizingMask = [.width, .height]
    addSubview(backdrop)
  }

  private func setupPanel() {
    addSubview(panel)
  }

  private func setupHeader() {
    iconView.image = StoreIconRenderer.icon(for: store, size: NSSize(width: 44, height: 44))
    iconView.imageScaling = .scaleProportionallyUpOrDown
    panel.addSubview(iconView)

    titleLabel.font = .systemFont(ofSize: 18, weight: .bold)
    titleLabel.textColor = .white
    titleLabel.isSelectable = false
    panel.addSubview(titleLabel)

    subtitleLabel.font = .systemFont(ofSize: 12, weight: .medium)
    subtitleLabel.textColor = ReadyControlStyle.note
    subtitleLabel.isSelectable = false
    panel.addSubview(subtitleLabel)

    closeButton = PopupButton(title: "✕", style: .normal, target: self, action: #selector(closeClicked))
    closeButton.font = .systemFont(ofSize: 14, weight: .bold)
    panel.addSubview(closeButton)

    separator.wantsLayer = true
    separator.layer?.backgroundColor = ReadyControlStyle.line.cgColor
    panel.addSubview(separator)
  }

  private func setupDisconnectedUI() {
    disconnectedContainer.wantsLayer = true
    panel.addSubview(disconnectedContainer)

    qrContainer.wantsLayer = true
    qrContainer.layer?.cornerRadius = 14
    qrContainer.layer?.backgroundColor = NSColor.white.cgColor
    qrContainer.layer?.borderWidth = 1.0
    qrContainer.layer?.borderColor = NSColor(white: 1.0, alpha: 0.3).cgColor
    qrContainer.isHidden = true
    disconnectedContainer.addSubview(qrContainer)

    qrImageView.imageScaling = .scaleProportionallyUpOrDown
    qrImageView.setAccessibilityLabel(loc("Codice QR di accesso %1$@", store.title))
    qrContainer.addSubview(qrImageView)

    browserContainer.isHidden = true
    disconnectedContainer.addSubview(browserContainer)

    instructionLabel.font = .systemFont(ofSize: 12, weight: .regular)
    instructionLabel.textColor = ReadyControlStyle.note
    instructionLabel.alignment = .center
    instructionLabel.isSelectable = false
    disconnectedContainer.addSubview(instructionLabel)

    statusLabel.font = .systemFont(ofSize: 12, weight: .medium)
    statusLabel.textColor = .white
    statusLabel.alignment = .center
    statusLabel.isSelectable = false
    disconnectedContainer.addSubview(statusLabel)

    reconnectButton = PopupButton(title: loc("Riconnetti"), style: .normal, target: self, action: #selector(reconnectClicked))
    disconnectedContainer.addSubview(reconnectButton)

    cancelQRButton = PopupButton(title: loc("Chiudi"), style: .normal, target: self, action: #selector(closeClicked))
    disconnectedContainer.addSubview(cancelQRButton)
  }

  private func setupConnectedUI() {
    connectedContainer.wantsLayer = true
    connectedContainer.isHidden = true
    panel.addSubview(connectedContainer)

    accountNameLabel.font = .systemFont(ofSize: 20, weight: .bold)
    accountNameLabel.textColor = .white
    accountNameLabel.isSelectable = false
    connectedContainer.addSubview(accountNameLabel)

    accountDetailLabel.font = .systemFont(ofSize: 13, weight: .medium)
    accountDetailLabel.textColor = ReadyControlStyle.note
    accountDetailLabel.isSelectable = false
    connectedContainer.addSubview(accountDetailLabel)

    privacyBadge.wantsLayer = true
    privacyBadge.layer?.cornerRadius = ReadyControlStyle.radius
    privacyBadge.layer?.backgroundColor = NSColor(white: 1, alpha: 0.05).cgColor
    privacyBadge.layer?.borderColor = ReadyControlStyle.line.cgColor
    privacyBadge.layer?.borderWidth = 1.0
    connectedContainer.addSubview(privacyBadge)

    privacyLabel.font = .systemFont(ofSize: 11, weight: .regular)
    privacyLabel.textColor = ReadyControlStyle.note
    privacyLabel.isSelectable = false
    privacyLabel.stringValue = store == .xbox
      ? loc("La sessione di questo profilo è conservata solo nel Portachiavi di questo Mac.")
      : loc("Le credenziali sono conservate esclusivamente in un file locale cifrato di Ready per questo profilo (zero Portachiavi).")
    privacyBadge.addSubview(privacyLabel)

    syncButton = PopupButton(title: loc("Sincronizza libreria"), style: .primary, target: self, action: #selector(syncClicked))
    connectedContainer.addSubview(syncButton)

    offlineButton = PopupButton(title: loc("Modalità offline"), style: .normal, target: self, action: #selector(offlineClicked))
    connectedContainer.addSubview(offlineButton)

    reconnectSessionButton = PopupButton(title: loc("Riconnetti"), style: .normal, target: self, action: #selector(reconnectClicked))
    connectedContainer.addSubview(reconnectSessionButton)

    logoutButton = PopupButton(title: loc("Esci dall’account"), style: .destructive, target: self, action: #selector(logoutClicked))
    connectedContainer.addSubview(logoutButton)

    closeSessionButton = PopupButton(title: loc("Chiudi"), style: .normal, target: self, action: #selector(closeClicked))
    connectedContainer.addSubview(closeSessionButton)
  }

  private func setupUpcomingUI() {
    upcomingContainer.wantsLayer = true
    upcomingContainer.isHidden = true
    panel.addSubview(upcomingContainer)

    upcomingTitle.font = .systemFont(ofSize: 16, weight: .bold)
    upcomingTitle.textColor = .white
    upcomingTitle.alignment = .center
    upcomingTitle.isSelectable = false
    upcomingContainer.addSubview(upcomingTitle)

    upcomingDesc.font = .systemFont(ofSize: 13, weight: .regular)
    upcomingDesc.textColor = ReadyControlStyle.note
    upcomingDesc.alignment = .center
    upcomingDesc.isSelectable = false
    upcomingContainer.addSubview(upcomingDesc)

    upcomingCloseButton = PopupButton(title: loc("Chiudi"), style: .normal, target: self, action: #selector(closeClicked))
    upcomingContainer.addSubview(upcomingCloseButton)
  }

  private func updateStoreIdentity() {
    titleLabel.stringValue = loc("Account %1$@", store.title)
    if store == .xbox {
      instructionLabel.stringValue = loc("Completa l’accesso nella finestra di Microsoft.")
    } else if store == .epic {
      instructionLabel.stringValue = loc("Completa l’accesso a Epic Games in Ready.")
    } else if store == .steam {
      instructionLabel.stringValue = loc("Inquadra il codice QR con l’app Steam sul tuo smartphone per autorizzare l’accesso.")
    }
  }

  // MARK: Embedded presentation for Steam, Epic Games and Xbox

  /// The store's own web page asks for the account. Steam uses Ready's fields and a QR code.
  var usesSignInPage: Bool { store == .epic || store == .xbox }

  private(set) weak var inlineHost: ReadySetupView?
  private var ownsHost = false
  let fields = ReadyLoginFields()
  private(set) var guardPrompt: ReadyGuardPrompt?
  private(set) var choosingGuard = false
  private(set) var qrScanned = false
  private var guardChallenge: String? { guardPrompt?.id }
  var canSubmit: Bool {
    !submitting && !choosingGuard && !qrScanned && guardPrompt?.method != .confirmation
  }
  var onlyBack: Bool {
    signedIn || (usesSignInPage && !loginRetry) || choosingGuard || qrScanned || guardPrompt?.method == .confirmation
  }
  private(set) var submitting = false
  private var renewingQR: DispatchWorkItem?
  private var accountProfile: UUID?
  private var automaticRenewals = 0
  var signedIn: Bool { isOnline }
  var loginName: String { accountNameLabel.stringValue }
  var loginMessage: String { statusLabel.stringValue }
  var loginQR: CGImage? { qrBitmap }
  var loginBrowser: WKWebView? { browser?.view }
  var loginHostName: String { subtitleLabel.stringValue }
  var loginRetry: Bool {
    usesSignInPage && browser == nil && !submitting && !awaitingVerification && !(store == .xbox && xbox?.checkingConnection == true)
  }
  private var xbox: XboxClientSession? { appDelegate?.xboxNetwork }
  /// The session on this Mac can be removed also while the account is not connected.
  var removesStoredSession: Bool { store == .xbox && !signedIn && loginRetry && xbox?.hasStoredSession == true }
  var submitTitle: String {
    if store == .epic { return loc("Riprova") }
    if store == .xbox { return xbox?.canReconnect == true ? loc("Riconnetti") : loc("Accedi") }
    return guardChallenge == nil ? loc("Accedi") : loc("Conferma codice")
  }

  func presentInline(in host: ReadySetupView, ownsHost: Bool) {
    guard let app = appDelegate else { return }
    self.ownsHost = ownsHost
    inlineHost = host
    accountProfile = app.state.activeProfile
    dismissWhenConnected = app.onboardingAccountName(store) == nil
    fields.submit = { [weak host] in host?.performAction(.next) }
    host.account = self
    host.show(.init(step:.signIn))
    host.loginChanged()
    _ = host.window?.makeFirstResponder(host)
  }

  func inlineAction(_ action: ReadySetupScreen.Action) {
    guard !isDismissing, let app = appDelegate, let host = inlineHost,
          app.activeAccountPopup === self, app.state.activeProfile == accountProfile else { return }
    switch action {
    case .back where choosingGuard:
      choosingGuard = false
      syncGuardFields()
    case .back: dismiss()
    case .field(let field):
      guard canSubmit else { return }
      fields.focus(field)
    case .guardOptions:
      guard let prompt = guardPrompt, !prompt.alternatives.isEmpty, !submitting else { return }
      choosingGuard = true
      syncGuardFields()
    case .guardMethod(let method):
      guard store == .steam, choosingGuard, !submitting, let prompt = guardPrompt,
            prompt.alternatives.contains(method), let session = app.steamNetwork,
            session.profile == accountProfile else { return }
      submitting = true
      statusLabel.stringValue = loc("Verifica…")
      session.request("select_guard_method",options:["method":method.rawValue,"challengeID":prompt.id]) { [weak self] reply in
        guard let self, !self.isDismissing, self.guardPrompt == prompt,
              reply["type"] as? String == "error" else { return }
        self.submitting = false
        self.choosingGuard = false
        self.statusLabel.stringValue = loc("Metodo non disponibile. Riprova.")
        self.syncGuardFields()
        self.inlineHost?.loginChanged()
      }
    case .newQR:
      guard store == .steam, !isOnline, !submitting else { return }
      _ = host.window?.makeFirstResponder(host)
      host.resetLoginFocus()
      fields.password.stringValue = ""
      fields.code.stringValue = ""
      guardPrompt = nil
      choosingGuard = false
      submitting = false
      automaticRenewals = 0
      requestAuthentication()
    case .next:
      guard !isOnline, canSubmit else { return }
      if usesSignInPage {
        guard loginRetry else { return }
        if store == .xbox, let xbox, xbox.canReconnect { xbox.reconnect() } else { requestAuthentication() }
        return
      }
      guard let session = app.steamNetwork, session.profile == accountProfile else { return }
      if let challenge = guardChallenge {
        let code = fields.code.stringValue.trimmingCharacters(in:.whitespacesAndNewlines)
        guard (5...8).contains(code.utf8.count), code.utf8.allSatisfy({
          (48...57).contains($0) || (65...90).contains($0) || (97...122).contains($0)
        }) else {
          statusLabel.stringValue = loc("Codice non valido. Riprova.")
          fields.focus(.guardCode)
          host.loginChanged()
          return
        }
        _ = host.window?.makeFirstResponder(host)
        fields.code.stringValue = ""
        submitting = true
        statusLabel.stringValue = loc("Verifica…")
        session.submitGuard(challengeID:challenge,code:code)
      } else {
        let user = fields.username.stringValue.trimmingCharacters(in:.whitespacesAndNewlines)
        let password = fields.password.stringValue
        guard !user.isEmpty, !password.isEmpty else {
          statusLabel.stringValue = loc("Inserisci nome account e password, oppure usa il QR.")
          fields.focus(user.isEmpty ? .username : .password)
          return
        }
        _ = host.window?.makeFirstResponder(host)
        fields.password.stringValue = ""
        renewingQR?.cancel()
        submitting = true
        showAuthenticationStatus(loc("Accesso a %1$@…",store.title))
        session.authenticate(method:"password",username:user,password:password)
      }
    case .sync where isOnline: syncClicked()
    case .reconnect where isOnline: reconnectClicked()
    case .offline where isOnline: offlineClicked()
    case .signOut where isOnline || removesStoredSession:
      dismissWhenConnected = true
      logoutClicked()
    default: return
    }
    host.loginChanged()
  }

  private func syncGuardFields() {
    guard let host = inlineHost else { return }
    _ = host.window?.makeFirstResponder(host)
    fields.code.stringValue = ""
    if guardPrompt?.method.needsCode == true && !choosingGuard {
      fields.show(in:host,guardOnly:true)
      fields.code.isEnabled = !submitting
      fields.focus(.guardCode)
    } else {
      fields.hide()
    }
    host.resetLoginFocus()
  }

  private func scheduleQRRefresh() {
    guard store == .steam, inlineHost != nil, !submitting, !isOnline, guardChallenge == nil else { return }
    renewingQR?.cancel()
    // ReadySteam supplies replacements during polling. Only renew an
    // expired attempt, without interrupting a pending phone confirmation.
    let work = DispatchWorkItem { [weak self] in
      guard let self, let app = self.appDelegate, !self.isDismissing,
            self.inlineHost != nil, app.activeAccountPopup === self,
            app.state.activeProfile == self.accountProfile,
            self.guardChallenge == nil, !self.submitting, !self.isOnline else { return }
      self.requestAuthentication()
    }
    renewingQR = work
    DispatchQueue.main.asyncAfter(deadline:.now()+0.5,execute:work)
  }

  private func detachInline(_ host: ReadySetupView) {
    inlineHost = nil
    fields.clear()
    host.account = nil
    if ownsHost {
      host.stop()
      if let app = appDelegate {
        _ = app.window.makeFirstResponder(app.accountSettingsView ?? app.canvas as NSView)
        app.canvas.refresh()
      }
    }
    onDismiss?()
  }

  // MARK: - Presentation and Dismissal
  func present(in window: NSWindow) {
    guard let host = window.contentView?.interfaceStage(zPosition: 2000) else { return }
    frame = host.bounds
    autoresizingMask = [.width, .height]
    alphaValue = 0
    host.addSubview(self)
    window.makeFirstResponder(self)

    NSAnimationContext.runAnimationGroup { ctx in
      ctx.duration = 0.18
      self.animator().alphaValue = 1.0
    }
  }

  func dismiss() {
    defer { inlineHost?.loginChanged(); onDisplayProjectionChanged?() }
    guard !isDismissing else { return }
    isDismissing = true
    renewingQR?.cancel()
    closeBrowser()
    qrImageView.image = nil
    qrBitmap = nil
    mirror.stop()
    if let app = appDelegate, app.activeAccountPopup === self, !isOnline {
      if store == .steam { app.steamNetwork?.cancelAuthentication() }
      if store == .epic { app.epicNetwork?.cancelAuthentication() }
      if store == .xbox { app.xboxNetwork?.cancelAuthentication() }
    }
    if let host = inlineHost { detachInline(host); return }
    NSAnimationContext.runAnimationGroup({ ctx in
      ctx.duration = 0.15
      self.animator().alphaValue = 0
    }, completionHandler: { [weak self] in
      MainActor.assumeIsolated {
        self?.removeFromSuperview()
        self?.onDismiss?()
      }
    })
  }

  override func keyDown(with event: NSEvent) {
    if event.keyCode == 53 { // ESC
      dismiss()
    } else {
      super.keyDown(with: event)
    }
  }

  override func mouseDown(with event: NSEvent) {
    let loc = convert(event.locationInWindow, from: nil)
    if !panel.frame.contains(loc) {
      dismiss()
    }
  }

  // MARK: - Event Handling
  func handleAuthEvent(_ event: [String: Any]) {
    defer { inlineHost?.loginChanged(); onDisplayProjectionChanged?() }
    guard !isDismissing else { return }
    switch event["type"] as? String {
    case "epic_browser_authorization":
      guard store == .epic, let value = event["url"] as? String,
            let request = EpicBrowserRequest(value),
            let seconds = event["expiresIn"] as? Int, (5...1800).contains(seconds),
            let network = appDelegate?.epicNetwork, let attempt = network.browserAttempt else {
        submitting = false
        showAuthenticationStatus(loc("Epic Games ha restituito un indirizzo di accesso non valido."))
        return
      }
      openEpic(request, network: network, attempt: attempt, seconds: seconds)

    case "xbox_sign_in":
      guard store == .xbox, let url = event["url"] as? URL, let scheme = event["callbackScheme"] as? String,
            let seconds = event["expiresIn"] as? TimeInterval,
            let network = appDelegate?.xboxNetwork, let attempt = network.signInAttempt else { return }
      openXbox(XboxSignInPage(attempt: attempt, url: url, callbackScheme: scheme, expiresIn: seconds), network: network)

    case "qr":
      guard store == .steam, !submitting, guardChallenge == nil else { return }
      renewingQR?.cancel()
      automaticRenewals = 0
      guard let value = event["url"] as? String,
            value.utf8.count <= 8192, let url = URL(string: value),
            url.scheme == "https", url.host?.isEmpty == false,
            let filter = CIFilter(name: "CIQRCodeGenerator") else {
        showAuthenticationStatus(loc("Il servizio ha restituito un codice QR non valido. Premi Riconnetti per riprovare."))
        return
      }
      filter.setValue(Data(value.utf8), forKey: "inputMessage")
      guard let symbol = filter.outputImage else {
        showAuthenticationStatus(loc("Impossibile generare il codice QR. Premi Riconnetti per riprovare."))
        return
      }
      let extent = symbol.extent.insetBy(dx: -4, dy: -4)
      let output = symbol.composited(over: CIImage(color: .white)).cropped(to: extent)
        .transformed(by: CGAffineTransform(scaleX: 8, y: 8))
      guard let cg = CIContext(options: [.useSoftwareRenderer: true]).createCGImage(output, from: output.extent) else {
        showAuthenticationStatus(loc("Impossibile visualizzare il codice QR. Premi Riconnetti per riprovare."))
        return
      }

      qrImageView.image = NSImage(cgImage: cg, size: NSSize(width: 200, height: 200))
      qrBitmap = cg
      qrContainer.isHidden = false
      statusLabel.stringValue = loc("In attesa di scansione dallo smartphone…")
      instructionLabel.stringValue = loc("Inquadra il codice QR con l’app Steam sul tuo smartphone per accedere.")
      needsLayout = true
      updateLoginRoute()

    case "qr_scanned":
      guard store == .steam, !isOnline, !submitting, guardPrompt == nil, let image = qrBitmap else { return }
      renewingQR?.cancel()
      qrScanned = true
      submitting = true
      if let host = inlineHost {
        _ = host.window?.makeFirstResponder(host)
        host.resetLoginFocus()
      }
      fields.password.stringValue = ""
      fields.username.isEnabled = false
      fields.password.isEnabled = false
      qrBitmap = ReadyQRProgress.blurred(image)
      qrImageView.image = nil
      statusLabel.stringValue = loc("QR riconosciuto. Conferma l’accesso nell’app Steam.")

    case "guard":
      guard store == .steam, !isOnline, !qrScanned, let prompt = ReadyGuardPrompt(event) else { return }
      renewingQR?.cancel()
      guardPrompt = prompt
      choosingGuard = false
      submitting = false
      fields.password.stringValue = ""
      showAuthenticationStatus(event["previousIncorrect"] as? Bool == true
        ? loc("Codice non valido. Riprova.") : "")
      syncGuardFields()

    case "error":
      let code = event["code"] as? String
      if store == .steam, inlineHost != nil, !submitting, guardChallenge == nil,
         ["timeout","auth_expired","auth_timeout"].contains(code ?? ""), automaticRenewals < 2 {
        automaticRenewals += 1
        showAuthenticationStatus(loc("Richiesta del codice QR a %1$@…",store.title))
        scheduleQRRefresh()
        return
      }
      submitting = false
      guardPrompt = nil
      choosingGuard = false
      if store == .xbox {
        showAuthenticationStatus(XboxMessages.failure(code ?? ""))
        return
      }
      if store == .steam && inlineHost != nil {
        if let host = inlineHost { _ = host.window?.makeFirstResponder(host) }
        fields.code.stringValue = ""
        inlineHost?.resetLoginFocus()
        showAuthenticationStatus(code == "rate_limited" ? loc("Troppi tentativi. Riprova più tardi.") :
          code == "steam_login_failed" ? loc("Accesso non riuscito. Controlla i dati e riprova.") :
          loc("Accesso non riuscito. Riprova."))
        return
      }
      if store == .epic, code == "oauth_configuration_required" || code == "oauth_unavailable" {
        showAuthenticationStatus(loc("L’accesso nativo Epic Games non è disponibile in questa installazione."))
      } else if store == .epic, code == "auth_expired" {
        showAuthenticationStatus(loc("Il codice Epic Games è scaduto. Premi Riconnetti per generarne un altro."))
      } else {
        showAuthenticationStatus(code == "service_unavailable"
          ? loc("Il servizio di accesso a %1$@ non è disponibile.", store.title)
          : loc("%1$@ non ha completato la richiesta di accesso. Premi Riconnetti per riprovare.", store.title))
      }

    default:
      break
    }
  }

  private func showAuthenticationStatus(_ message: String) {
    qrScanned = false
    closeBrowser()
    mirror.stop()
    qrBitmap = nil
    qrImageView.image = nil
    qrContainer.isHidden = true
    instructionLabel.stringValue = ""
    statusLabel.stringValue = message
    needsLayout = true
  }

  func beginAuthenticationIfNeeded(state: SteamClientState) {
    awaitingVerification = !state.online
    update(state: state)
  }

  func requestAuthentication() {
    guard !isDismissing else { return }
    awaitingVerification = false
    submitting = usesSignInPage
    defer { inlineHost?.loginChanged() }
    showAuthenticationStatus(store == .steam ? loc("Richiesta del codice QR a %1$@…", store.title)
                             : loc("Accesso a %1$@…", store.title))
    if store == .steam, let app = appDelegate {
      if app.steamNetwork == nil && !app.session.running { app.configureSteamNetwork() }
      if let network = app.steamNetwork {
        app.steamGuardChallenge = nil
        network.authenticate()
        return
      }
    } else if store == .epic, let network = appDelegate?.epicNetwork {
      network.authenticate()
      return
    } else if store == .xbox, let network = appDelegate?.xboxNetwork {
      network.authenticate()
      return
    }
    showAuthenticationStatus(loc("Il servizio di accesso a %1$@ non è installato o non è disponibile.", store.title))
  }

  func update(state: SteamClientState) {
    defer { inlineHost?.loginChanged(); onDisplayProjectionChanged?() }
    guard !isDismissing else { return }
    isOnline = state.online
    if state.online {
      renewingQR?.cancel()
      guardPrompt = nil
      choosingGuard = false
      submitting = false
      awaitingVerification = false
      showAuthenticationStatus("")
      if dismissWhenConnected { dismiss(); return }
      let displayName = state.displayName.isEmpty ? (state.accountName.isEmpty ? store.title : state.accountName) : state.displayName
      accountNameLabel.stringValue = displayName
      accountDetailLabel.stringValue = loc("● Connesso · %1$@", state.accountName.isEmpty ? store.title : state.accountName)
      subtitleLabel.stringValue = loc("● Connesso")
      if store == .xbox { statusLabel.stringValue = XboxMessages.service(appDelegate?.xboxNetwork?.service) }

      disconnectedContainer.isHidden = true
      connectedContainer.isHidden = false
      upcomingContainer.isHidden = true
      currentPanelHeight = 350
    } else {
      let verifying = store == .epic && appDelegate?.epicNetwork?.checkingNativeConnection == true
        || store == .xbox && appDelegate?.xboxNetwork?.checkingConnection == true
      if browser == nil {
        subtitleLabel.stringValue = verifying ? loc("Verifica dell’accesso in corso…") : loc("○ Non connesso")
      }
      if store == .xbox, !submitting {
        // A lost connection is not a reason to sign in again.
        if xbox?.canReconnect == true { awaitingVerification = false }
        if verifying { showAuthenticationStatus(loc("Verifica dell’accesso in corso…")) }
        else if !state.reason.isEmpty { showAuthenticationStatus(XboxMessages.failure(state.reason)) }
      }

      disconnectedContainer.isHidden = false
      connectedContainer.isHidden = true
      upcomingContainer.isHidden = true
      currentPanelHeight = 490
      if awaitingVerification && !verifying { requestAuthentication() }
    }
    needsLayout = true
  }

  func updateUpcoming(store: Store) {
    defer { inlineHost?.loginChanged(); onDisplayProjectionChanged?() }
    disconnectedContainer.isHidden = true
    connectedContainer.isHidden = true
    upcomingContainer.isHidden = false

    subtitleLabel.stringValue = loc("In arrivo")

    upcomingTitle.stringValue = loc("Supporto %1$@ in arrivo", store.title)
    if store == .gog {
      upcomingDesc.stringValue = loc("L’integrazione con GOG Galaxy è in fase di implementazione. Ti permetterà di scaricare e sincronizzare i tuoi giochi senza DRM direttamente da Ready.")
    } else {
      upcomingDesc.stringValue = loc("La gestione e sincronizzazione automatica dei titoli di %1$@ è prevista per le prossime release di Ready.", store.title)
    }
    currentPanelHeight = 240
    needsLayout = true
  }

  // MARK: - Actions
  @objc private func closeClicked() { dismiss() }

  private func openEpic(_ request: EpicBrowserRequest, network: EpicClientSession, attempt: UUID, seconds: Int) {
    showAuthenticationStatus("")
    let login = EpicBrowserLogin(request: request) { [weak self, weak network] code in
      guard let self, let app = self.appDelegate, !self.isDismissing,
            let network, app.activeAccountPopup === self, app.epicNetwork === network,
            app.state.activeProfile == network.profile, network.browserAttempt == attempt else { return }
      guard let code else { self.failBrowser(); return }
      self.showAuthenticationStatus(loc("Verifica del codice Epic Games in corso…"))
      self.onDisplayProjectionChanged?()
      self.inlineHost?.loginChanged()
      network.submitBrowserAuthorization(code, attempt: attempt)
    }
    login.onReceiving = { [weak self] in
      guard let self else { return }
      self.mirror.stop()
      self.statusLabel.stringValue = loc("Verifica del codice Epic Games in corso…")
      self.inlineHost?.loginChanged()
      self.onDisplayProjectionChanged?()
    }
    abandonLogin = { [weak network] in network?.cancelAuthentication() }
    show(login, host: request.login.host ?? "www.epicgames.com", seconds: Double(seconds))
  }

  private func openXbox(_ page: XboxSignInPage, network: XboxClientSession) {
    let answer: (MicrosoftLoginResult) -> Void = { [weak self, weak network] result in
      guard let self, let app = self.appDelegate, !self.isDismissing, let network,
            app.activeAccountPopup === self, app.xboxNetwork === network,
            app.state.activeProfile == network.profile, network.signInAttempt == page.attempt else { return }
      if case .callback(let url) = result {
        self.showAuthenticationStatus(loc("Verifica dell’account Microsoft in corso…"))
        network.submit(callback: url, attempt: page.attempt)
      } else {
        network.cancelAuthentication()
        self.submitting = false
        self.showAuthenticationStatus(result == .cancelled ? loc("Accesso annullato.") : XboxMessages.failure("network_error"))
      }
      self.inlineHost?.loginChanged()
      self.onDisplayProjectionChanged?()
    }
    if signsInOnMonitor() {
      showAuthenticationStatus("")
      abandonLogin = { [weak network] in network?.cancelAuthentication() }
      show(MicrosoftBrowserLogin(page: page, result: answer), host: page.url.host ?? "", seconds: page.expiresIn)
      return
    }
    guard let window = inlineHost?.window ?? window else { answer(.failed); return }
    showAuthenticationStatus(loc("Completa l’accesso nella finestra di Microsoft."))
    let login = MicrosoftSystemLogin(page: page, window: window, result: answer)
    systemLogin = login
    abandonLogin = { [weak network] in network?.cancelAuthentication() }
    expireLogin(after: page.expiresIn)
    login.start()
  }

  private func expireLogin(after seconds: TimeInterval) {
    let expire = DispatchWorkItem { [weak self] in self?.failBrowser() }
    browserTimeout = expire
    DispatchQueue.main.asyncAfter(deadline: .now() + seconds, execute: expire)
  }

  private func show(_ login: any StoreBrowserLogin, host page: String, seconds: TimeInterval) {
    browser = login
    login.onHost = { [weak self] host in
      self?.subtitleLabel.stringValue = host
      self?.inlineHost?.loginChanged()
      self?.onDisplayProjectionChanged?()
    }
    expireLogin(after: seconds)
    browserContainer.isHidden = false
    reconnectButton.isHidden = true
    subtitleLabel.stringValue = page
    if let host = inlineHost {
      login.view.wantsLayer = true
      login.view.layer?.zPosition = 12
      host.addSubview(login.view)
      host.loginChanged()
    } else { browserContainer.addSubview(login.view) }
    needsLayout = true
    layoutSubtreeIfNeeded()
    updateLoginRoute()
    (inlineHost?.window ?? window)?.makeFirstResponder(login.view)
    login.start()
  }

  private func closeBrowser() {
    browserTimeout?.cancel()
    browserTimeout = nil
    browser?.stop()
    browser = nil
    systemLogin?.stop()
    systemLogin = nil
    abandonLogin = nil
    browserContainer.isHidden = true
    reconnectButton.isHidden = false
  }

  private func failBrowser() {
    guard browser != nil || systemLogin != nil else { return }
    abandonLogin?()
    submitting = false
    defer { inlineHost?.loginChanged() }
    showAuthenticationStatus(store == .xbox ? XboxMessages.failure("authorization_expired")
      : loc("Accesso a Epic Games interrotto. Premi Riconnetti per riprovare."))
    onDisplayProjectionChanged?()
  }

  var displayLogin: StoreLoginDisplay? {
    guard !isDismissing, let target = browser?.view ?? (qrBitmap == nil ? nil : qrImageView as NSView?),
          !target.isHiddenOrHasHiddenAncestor else { return nil }
    if let host = inlineHost {
      guard browser != nil else { return nil } // QR is part of the private setup frame.
      return mirror.display(in:host.browserRect,interactive:true)
    }
    return mirror.display(in: convert(target.bounds, from: target), interactive: browser != nil)
  }

  func updateLoginRoute() {
    guard !isDismissing, let app = appDelegate, app.activeAccountPopup === self,
          let probe = app.displayLibraryProbe, probe.rendersLibraryOnMonitor else {
      mirror.stop()
      return
    }
    mirror.onChange = { [weak self] in self?.onDisplayProjectionChanged?() }
    mirror.send = { [weak probe] name in probe?.storeLoginFrame(name) }
    if let login = browser, !login.view.isHidden {
      mirror.show(login.view)
    } else if inlineHost != nil {
      mirror.stop()
    } else if let qrBitmap {
      mirror.show(qrBitmap)
    } else {
      mirror.stop()
    }
  }

  func useLoginKeyboard(_ event: NSEvent) -> Bool {
    if inlineHost != nil, fields.active != nil { return true }
    guard !isDismissing, let window = inlineHost?.window ?? window, let view = browser?.view, !view.isHidden else { return false }
    if event.keyCode == 53 { return false }
    if window.firstResponder !== view, (window.firstResponder as? NSView)?.isDescendant(of: view) != true {
      window.makeFirstResponder(view)
    }
    mirror.wake()
    return true
  }

  func loginPointer(_ value: String) {
    guard let view = browser?.view, !isDismissing, !view.isHidden else { return }
    mirror.pointer(value, view: view)
  }

  @objc private func reconnectClicked() {
    if !isOnline {
      requestAuthentication()
    } else {
      switch store {
      case .epic: appDelegate?.epicNetwork?.reconnect()
      case .xbox: appDelegate?.xboxNetwork?.reconnect()
      default: appDelegate?.steamNetwork?.reconnect()
      }
      statusLabel.stringValue = loc("Tentativo di riconnessione in corso…")
    }
  }

  @objc private func syncClicked() {
    if store == .epic {
      if let profile = appDelegate?.state.activeProfile {
        appDelegate?.syncStore(.epic, profile: profile)
      }
    } else if store == .steam {
      appDelegate?.syncSteamLibrary()
    }
    statusLabel.stringValue = loc("Sincronizzazione della libreria avviata.")
    accountDetailLabel.stringValue = loc("● Connesso · Sincronizzazione in corso…")
  }

  @objc private func offlineClicked() {
    switch store {
    case .epic: appDelegate?.epicNetwork?.goOffline()
    case .xbox: appDelegate?.xboxNetwork?.goOffline()
    default: appDelegate?.steamNetwork?.goOffline()
    }
    dismiss()
  }

  @objc private func logoutClicked() {
    guard let app = appDelegate else { return }
    let profile = app.state.activeProfile
    if store == .epic {
      app.epicLibrarySynced = false
      app.epicNetwork?.logout()
      app.epicNetwork?.authenticate()
    } else if store == .xbox {
      // A new page would open the browser right after the sign-out. It waits for "Accedi".
      app.xboxNetwork?.logout()
      statusLabel.stringValue = loc("Account scollegato. La sessione è stata rimossa da questo Mac.")
    } else {
      app.pendingLaunch = nil
      app.cancelSteamGamePreparation(); app.finishLaunchSplash()
      app.steamGameAuthorization?.cancel(); app.steamNativeGame?.stop()
      app.readyDownloads?.stop(); app.steamLibrary?.stop()
      SteamLibraryMerge.clearRemoteMembership(in: &app.state, profile: profile); try? app.persist()
      app.steamNetwork?.logout()
      app.steamAccounts.signOut(profile: profile)
      app.steamGuardChallenge = nil
      app.steamNetwork?.authenticate()
    }
    app.accountSettingsView?.updateCards()
    update(state: SteamClientState())
  }

  // MARK: - Layout
  override func layout() {
    super.layout()
    backdrop.frame = bounds

    let panelW: CGFloat = browser == nil ? 460 : min(840, max(320, bounds.width - 32))
    let panelH = browser == nil ? currentPanelHeight : min(750, max(360, bounds.height - 32))
    let px = max(10, (bounds.width - panelW) / 2)
    let py = max(10, (bounds.height - panelH) / 2)
    panel.frame = NSRect(x: px, y: py, width: panelW, height: panelH)

    // Header
    iconView.frame = NSRect(x: 20, y: 16, width: 44, height: 44)
    titleLabel.frame = NSRect(x: 74, y: 18, width: panelW - 130, height: 22)
    subtitleLabel.frame = NSRect(x: 74, y: 40, width: panelW - 130, height: 18)
    closeButton.frame = NSRect(x: panelW - 48, y: 18, width: 28, height: 28)
    separator.frame = NSRect(x: 20, y: 68, width: panelW - 40, height: 1)

    let contentY: CGFloat = 78
    let contentH = panelH - contentY

    // Disconnected Container
    disconnectedContainer.frame = NSRect(x: 0, y: contentY, width: panelW, height: contentH)
    let qrBoxSize: CGFloat = 210
    qrContainer.frame = NSRect(x: (panelW - qrBoxSize) / 2, y: 8, width: qrBoxSize, height: qrBoxSize)
    qrImageView.frame = NSRect(x: 5, y: 5, width: 200, height: 200)

    let instY: CGFloat = 230
    instructionLabel.frame = NSRect(x: 20, y: instY, width: panelW - 40, height: 36)
    statusLabel.frame = NSRect(x: 20, y: qrContainer.isHidden ? 26 : instY + 40, width: panelW - 40, height: 36)
    browserContainer.frame = NSRect(x: 16, y: 0, width: panelW - 32, height: contentH - 58)
    if inlineHost == nil, let view = browser?.view, view.frame != browserContainer.bounds {
      view.frame = browserContainer.bounds
      updateLoginRoute()
      onDisplayProjectionChanged?()
    }

    let btnY = contentH - 46
    reconnectButton.frame = NSRect(x: 20, y: btnY, width: 110, height: 32)
    cancelQRButton.frame = NSRect(x: panelW - 120, y: btnY, width: 100, height: 32)

    // Connected Container
    connectedContainer.frame = NSRect(x: 0, y: contentY, width: panelW, height: contentH)
    accountNameLabel.frame = NSRect(x: 24, y: 12, width: panelW - 48, height: 26)
    accountDetailLabel.frame = NSRect(x: 24, y: 40, width: panelW - 48, height: 18)

    privacyBadge.frame = NSRect(x: 20, y: 68, width: panelW - 40, height: 44)
    privacyLabel.frame = NSRect(x: 12, y: 4, width: panelW - 64, height: 36)

    let row1Y: CGFloat = 126
    let halfBtnW = (panelW - 40 - 10) / 2
    syncButton.frame = NSRect(x: 20, y: row1Y, width: halfBtnW, height: 34)
    offlineButton.frame = NSRect(x: 20 + halfBtnW + 10, y: row1Y, width: halfBtnW, height: 34)

    let row2Y: CGFloat = 168
    reconnectSessionButton.frame = NSRect(x: 20, y: row2Y, width: halfBtnW, height: 34)
    logoutButton.frame = NSRect(x: 20 + halfBtnW + 10, y: row2Y, width: halfBtnW, height: 34)

    closeSessionButton.frame = NSRect(x: (panelW - 120) / 2, y: 216, width: 120, height: 32)

    // Upcoming Container
    upcomingContainer.frame = NSRect(x: 0, y: contentY, width: panelW, height: contentH)
    upcomingTitle.frame = NSRect(x: 20, y: 16, width: panelW - 40, height: 22)
    upcomingDesc.frame = NSRect(x: 30, y: 44, width: panelW - 60, height: 52)
    upcomingCloseButton.frame = NSRect(x: (panelW - 110) / 2, y: 110, width: 110, height: 32)
  }
}


// MARK: - Inline store pages
// The native editors stay in the window on a display handoff. No editor,
// password, QR URL or WebKit document is serialized in the library model.
@MainActor final class ReadyLoginFields: NSObject, NSTextFieldDelegate {
  typealias Field = ReadySetupScreen.LoginField
  let username = NSTextField()
  let password = NSSecureTextField()
  let code = NSSecureTextField()
  weak var host: ReadySetupView?
  var submit: (() -> Void)?
  private(set) var active: Field?

  override init() {
    super.init()
    for field in [username,password,code] {
      field.isBordered = false
      field.drawsBackground = false
      field.isBezeled = false
      field.textColor = .white
      field.focusRingType = .none
      field.font = NSFont.systemFont(ofSize:20,weight:.medium)
      field.usesSingleLineMode = true
      field.cell?.isScrollable = true
      field.wantsLayer = true
      field.layer?.zPosition = 12
      field.delegate = self
    }
    username.setAccessibilityLabel(loc("Nome account"))
    password.setAccessibilityLabel(loc("Password"))
    code.alignment = .center
    code.setAccessibilityLabel(loc("Codice di verifica 2FA / Steam Guard"))
  }

  func editor(_ field: Field) -> NSTextField {
    switch field {
    case .username: return username
    case .password: return password
    case .guardCode: return code
    }
  }

  func hide() {
    for field in [username,password,code] { field.isHidden = true }
    active = nil
  }

  func show(in parent: ReadySetupView, guardOnly: Bool) {
    host = parent
    for field in [username,password,code] {
      if field.superview !== parent { parent.addSubview(field) }
      let hidden = (field === code) != guardOnly
      if field.isHidden != hidden { field.isHidden = hidden }
    }
  }

  func focus(_ field: Field) {
    let target = editor(field)
    guard !target.isHidden, target.isEnabled else { return }
    guard host?.window?.makeFirstResponder(target) == true else { return }
    active = field
    host?.loginChanged()
  }

  func clear() {
    if [username,password,code].contains(where: { $0.currentEditor() != nil }) {
      host?.window?.makeFirstResponder(host)
    }
    active = nil
    for field in [username,password,code] {
      field.stringValue = ""
      field.removeFromSuperview()
    }
    host = nil
    submit = nil
  }

  func controlTextDidBeginEditing(_ notification: Notification) {
    guard let field = notification.object as? NSTextField else { return }
    active = field === username ? .username : field === password ? .password : .guardCode
    host?.loginChanged()
  }
  func controlTextDidChange(_ notification: Notification) { host?.loginChanged() }
  func controlTextDidEndEditing(_ notification: Notification) { active = nil; host?.loginChanged() }

  func control(_ control: NSControl, textView: NSTextView, doCommandBy selector: Selector) -> Bool {
    switch selector {
    case #selector(NSResponder.insertNewline(_:)):
      if control === username { focus(.password) } else { submit?() }
    case #selector(NSResponder.insertTab(_:)):
      if control === username { focus(.password) } else { host?.focusLoginButton(.next) }
    case #selector(NSResponder.insertBacktab(_:)):
      if control === password { focus(.username) } else { host?.focusLoginButton(.back) }
    case #selector(NSResponder.cancelOperation(_:)): host?.performAction(.back)
    default: return false
    }
    return true
  }
}

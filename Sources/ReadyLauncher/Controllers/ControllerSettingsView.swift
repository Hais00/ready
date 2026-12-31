// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore
import ReadyInput

/// What the controller page shows; it survives the page, which other pages
/// (the file browser, the library) replace and bring back.
@MainActor final class ControllerSettingsState {
  enum Tab: Int, CaseIterable {
    case overview, sticks, triggers, buttons, feedback, calibration, latency, profiles
    var title: String {
      switch self {
      case .overview: loc("Panoramica")
      case .sticks: loc("Levette")
      case .triggers: loc("Grilletti")
      case .buttons: loc("Pulsanti")
      case .feedback: loc("Vibrazione e luci")
      case .calibration: loc("Calibrazione")
      case .latency: loc("Latenza")
      case .profiles: loc("Profili")
      }
    }
  }
  var tab = Tab.overview
  /// Its key: a pad that reconnects gets another identifier.
  var device: String?
  /// Used while no controller is connected.
  var family = ControllerFamily.dualSense
  var profile: UUID?
  var stick = 0
  var open = Set<String>()
  var includesCenter = false, includesFlick = false
  var notice = ""
}

/// Impostazioni › Controller.
@MainActor final class ControllerSettingsView: NSView, ReadyDialogContentSizing {
  nonisolated var maximumViewportHeight: CGFloat { 620 }

  let service: ControllerService
  let state: ControllerSettingsState
  var gameTitle: String?
  var onImport: (() -> Void)?
  var onExport: ((ControllerProfile, ControllerCalibration?) -> Void)?
  /// The external display mirrors this page: asked for a new copy, a few times a second.
  var onProjection: (() -> Void)?
  private lazy var calibration: ControllerCalibrationPanel = {
    let panel = ControllerCalibrationPanel(service: service, state: state,
      device: { [weak self] in self?.device }, profile: { [weak self] in self?.profile ?? ControllerProfile(name: "", family: .generic) })
    panel.onChange = { [weak self] in
      if self?.calibration.wizard != nil { self?.setFocus(nil) }
      self?.reload()
    }
    return panel
  }()

  private var header = [ControllerRow]()
  private var tabs: ControllerButtonsRow!
  private var cards = [ControllerCard]()
  private var shownTab: ControllerSettingsState.Tab?
  private var shownLabels: ControllerLabels?
  private var shownDevices = [UInt64]()
  private var focus: ControllerRow?
  private let hint = ControllerStyle.label(size: 11, color: ControllerStyle.dim)

  // Live parts
  private let preview = ControllerPreviewView()
  private let stickPreview = ControllerPreviewView(buttons: false)
  private let response = NSImageView()
  private var drawnTuning: StickTuning?
  private var displayLink: CADisplayLink?
  private var slowTick: TimeInterval = 0, projectionTick: TimeInterval = 0, mapTick: TimeInterval = 0
  private var latency = ready_controller_latency()
  private var observers = [NSObjectProtocol]()
  private var building = false

  init(service: ControllerService, state: ControllerSettingsState) {
    self.service = service
    self.state = state
    super.init(frame: NSRect(x: 0, y: 0, width: 900, height: 600))
    appearance = NSAppearance(named: .darkAqua)
    addSubview(hint)
    response.imageScaling = .scaleProportionallyUpOrDown
    let center = NotificationCenter.default
    for name in [ControllerService.changed, ControllerStore.changed] {
      observers.append(center.addObserver(forName: name, object: nil, queue: .main) { [weak self] _ in
        MainActor.assumeIsolated { self?.reload() }
      })
    }
  }
  required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }
  deinit { observers.forEach(NotificationCenter.default.removeObserver) }
  override var isFlipped: Bool { true }

  override func viewDidMoveToWindow() {
    super.viewDidMoveToWindow()
    if window != nil {
      // Rows are made here and not before: a page opened during a game locks the
      // controls it finds, and these may change while the game runs.
      reload()
      guard displayLink == nil else { return }
      let link = displayLink(target: self, selector: #selector(refreshLive))
      link.add(to: .main, forMode: .common)
      displayLink = link
    } else {
      close()
    }
  }

  func close() {
    displayLink?.invalidate()
    displayLink = nil
    calibration.close()
    service.edit(profile: nil)
  }

  // MARK: What is edited

  var device: ControllerDevice? { service.device(key: state.device) ?? service.controllers.first }
  var family: ControllerFamily { device?.family ?? state.family }
  var labels: ControllerLabels { device?.labels ?? ControllerLabels(state.family) }
  var profiles: [ControllerProfile] { service.store.library.profiles(family) }
  var profile: ControllerProfile {
    if let chosen = service.store.library.profile(state.profile), chosen.family == family { return chosen }
    return service.store.library.profile(family, game: service.session?.key)
  }

  func edit(_ change: (inout ControllerProfile) -> Void) {
    let id = profile.id
    service.store.update { library in
      library.ensureProfile(family)
      guard let index = library.profiles.firstIndex(where: { $0.id == id }) else { return }
      change(&library.profiles[index])
    }
  }
  private func editStick(_ change: (inout StickTuning) -> Void) { edit { change(&$0[state.stick]) } }
  private var tuning: StickTuning { profile[state.stick] }

  func choose(profile id: UUID) {
    state.profile = id
    if let session = service.session {
      // In a game, choosing a profile also makes it the game's own.
      service.store.update { library in
        var assignment = library.games[session.key] ?? GameControllerAssignment()
        assignment.disabled = false
        assignment.title = gameTitle ?? assignment.title
        assignment.profiles[family.rawValue] = id == library.defaultProfile(family).id ? nil : id
        library.assign(assignment, game: session.key)
      }
    }
    reload()
  }

  func select(tab: ControllerSettingsState.Tab) {
    guard wizard?.isActive != true else { return }
    state.tab = tab
    reload()
  }

  // MARK: Building

  func reload() {
    guard !building, window != nil else { return }
    building = true
    defer { building = false }
    if service.store.library.profiles(family).isEmpty { service.store.update { $0.ensureProfile(family) } }
    // Outside games the pad runs the profile on screen, so that every change is felt at once.
    service.edit(profile: service.session == nil ? profile.id : nil)
    let devices = service.controllers.map(\.id)
    if header.isEmpty || shownDevices != devices || shownLabels != labels {
      buildHeader()
    }
    if shownTab != state.tab || shownLabels != labels || shownDevices != devices || cards.isEmpty {
      let keepsFocus = focus.map { header.contains($0) } ?? false
      cards.forEach { $0.removeFromSuperview() }
      cards = build(state.tab)
      cards.forEach(addSubview)
      if !keepsFocus, focus != nil { setFocus(nil) }
      shownTab = state.tab
      shownLabels = labels
      shownDevices = devices
      drawnTuning = nil
    }
    for row in header { row.isHidden = !row.visible(); if !row.isHidden { row.refresh() } }
    cards.forEach { $0.refresh() }
    let labels = labels
    hint.stringValue = loc("Con il controller: su e giù scelgono la voce, sinistra e destra la cambiano, %1$@ conferma, %2$@ e %3$@ cambiano scheda, %4$@ torna indietro.",
      "\(labels.confirm)", "\(labels.previousTab)", "\(labels.nextTab)", "\(labels.back)")
    preview.configure(labels: labels, profile: profile)
    stickPreview.configure(labels: labels, profile: profile)
    drawStill()
    if let focus, focus.isHiddenOrHasHiddenAncestor || !focus.focusable { setFocus(nil) }
    arrange()
    onProjection?()
  }

  private func buildHeader() {
    header.forEach { $0.removeFromSuperview() }
    var rows = [ControllerRow]()
    if service.controllers.isEmpty {
      rows.append(ControllerTextRow(size: 13, color: ControllerStyle.text) { [weak self] in
        if let failure = self?.service.failure { return loc("Il servizio dei controller non è partito (%1$@). Riavvia Ready.", "\(failure)") }
        return loc("Nessun controller collegato. Collegalo con il cavo, oppure abbinalo dal pannello Bluetooth, in alto accanto al Wi-Fi. I profili si possono già preparare.")
      })
      let families = ControllerFamily.allCases
      rows.append(ControllerChoiceRow(loc("Tipo di controller"), items: { families.map(\.title) },
        get: { [weak self] in families.firstIndex(of: self?.state.family ?? .dualSense) ?? 0 },
        set: { [weak self] in self?.state.family = families[$0]; self?.state.profile = nil; self?.reload() }))
    } else {
      rows.append(ControllerButtonsRow(service.controllers.map { device in
        var item = ControllerButtonsRow.Item(device.name) { [weak self] in
          guard let self, self.wizard?.isActive != true else { return }
          self.state.device = device.key
          self.state.profile = nil
          self.reload()
        }
        item.title = { [weak self] in
          let now = self?.service.device(device.id) ?? device
          let several = (self?.service.controllers.filter { $0.pad >= 0 }.count ?? 0) > 1
          return now.name + (now.pad > 0 || (several && now.pad == 0) ? loc(" · Giocatore %1$@", "\(now.pad + 1)") : "")
        }
        item.style = { [weak self] in self?.device?.id == device.id ? .primary : .normal }
        return item
      }))
      rows.append(ControllerTextRow { [weak self] in self?.statusText ?? "" })
    }
    rows.append(ControllerChoiceRow(loc("Profilo"), detail: "", items: { [weak self] in
      guard let self else { return [] }
      let standard = self.service.store.library.defaultProfile(self.family).id
      return self.profiles.map { $0.name + ($0.id == standard ? loc(" · predefinito") : "") }
    }, get: { [weak self] in self?.profiles.firstIndex { $0.id == self?.profile.id } ?? 0 },
      set: { [weak self] index in
        guard let self, self.profiles.indices.contains(index) else { return }
        self.choose(profile: self.profiles[index].id)
      }))
    (rows.last as? ControllerSettingRow)?.detailText = { [weak self] in
      guard let self else { return "" }
      if self.service.session != nil { return loc("Scelto qui vale per “%1$@”. Le modifiche arrivano subito al gioco.", self.gameTitle ?? loc("questo gioco")) }
      return loc("Le modifiche si sentono subito sul controller e si salvano da sole.")
    }
    tabs = ControllerButtonsRow(ControllerSettingsState.Tab.allCases.map { tab in
      var item = ControllerButtonsRow.Item(tab.title) { [weak self] in self?.select(tab: tab) }
      item.style = { [weak self] in self?.state.tab == tab ? .primary : .normal }
      return item
    })
    for case let buttons as ControllerButtonsRow in rows + [tabs] { buttons.inset = 0 }
    tabs.visible = { [weak self] in self?.wizard?.isActive != true }
    rows.append(tabs)
    header = rows
    header.forEach(addSubview)
  }

  var statusText: String { device.map { service.statusText($0) } ?? "" }
  private var accessDetail: String {
    guard let device else { return "" }
    if service.isSimulated(device) { return loc("Controller simulato da Ready per le prove: non esiste un dispositivo fisico.") }
    switch device.access {
    case .denied:
      return String(format: loc("macOS non lascia leggere questo controller (errore %08x). Controlla Impostazioni di Sistema › Privacy e sicurezza › Monitoraggio input, poi ricollegalo."), UInt32(bitPattern: device.error))
    case .shared:
      if !service.store.library.exclusiveAccess {
        return loc("Accesso condiviso: Ready legge il controller insieme a macOS, che lo tiene collegato. L’audio del controller funziona e la frequenza è quella del controller. Anche le altre app ricevono i comandi.")
      }
      if !service.exclusive { return loc("Ready ha restituito i controller a macOS per l’app o il gioco in primo piano.") }
      return String(format: loc("macOS non ha concesso l’uso riservato (errore %08x): anche altre app ricevono gli stessi comandi. Chiudi i programmi che usano il controller, per esempio Steam, e ricollegalo."), UInt32(bitPattern: device.error))
    case .exclusive:
      if device.mode == .usb {
        return loc("In esclusiva tramite l’helper di Ready: il controller è letto via USB a 1000 Hz e solo Ready lo vede. L’audio del controller resta spento finché Ready lo tiene.")
      }
      let seized = device.confirmed
        ? loc("macOS conferma: i comandi arrivano solo a Ready. Gli altri programmi vedono il controller collegato ma non ricevono nulla.")
        : loc("Ready ha chiesto l’uso riservato, ma macOS non dice se gli altri programmi ricevono ancora i comandi.")
      return device.fallback.isEmpty ? seized : loc("%1$@ Niente 1000 Hz: %2$@", seized, device.fallback)
    }
  }

  private func fold(_ key: String, _ title: String, _ detail: String) -> ControllerFoldRow {
    ControllerFoldRow(title, detail: detail, get: { [weak self] in self?.state.open.contains(key) ?? false },
      set: { [weak self] open in
        if open { self?.state.open.insert(key) } else { self?.state.open.remove(key) }
        self?.reload()
      })
  }
  /// Rows shown only while the group KEY is open.
  private func inside(_ key: String, _ rows: [ControllerRow]) -> [ControllerRow] {
    for row in rows {
      let own = row.visible
      row.visible = { [weak self] in self?.state.open.contains(key) == true && own() }
    }
    return rows
  }
  private func slider(
    _ title: String, _ detail: String, help: String? = nil, _ path: WritableKeyPath<StickTuning, Float>,
    _ range: ClosedRange<Double>, step: Double = 0.01, format: @escaping (Double) -> String = ControllerSliderRow.decimal
  ) -> ControllerSliderRow {
    ControllerSliderRow(title, detail: detail, help: help, range: range, step: step, format: format,
      get: { [weak self] in Double(self?.tuning[keyPath: path] ?? 0) },
      set: { [weak self] value in self?.editStick { $0[keyPath: path] = Float(value) } })
  }
  private func toggle(_ title: String, _ detail: String, help: String? = nil, _ path: WritableKeyPath<StickTuning, Bool>) -> ControllerToggleRow {
    ControllerToggleRow(title, detail: detail, help: help,
      get: { [weak self] in self?.tuning[keyPath: path] ?? false },
      set: { [weak self] value in self?.editStick { $0[keyPath: path] = value } })
  }
  private func profileToggle(_ title: String, _ detail: String, _ path: WritableKeyPath<ControllerProfile, Bool>) -> ControllerToggleRow {
    ControllerToggleRow(title, detail: detail, get: { [weak self] in self?.profile[keyPath: path] ?? false },
      set: { [weak self] value in self?.edit { $0[keyPath: path] = value } })
  }

  private func build(_ tab: ControllerSettingsState.Tab) -> [ControllerCard] {
    switch tab {
    case .overview: return overviewCards()
    case .sticks: return stickCards()
    case .triggers: return triggerCards()
    case .buttons: return buttonCards()
    case .feedback: return feedbackCards()
    case .calibration: return calibrationCards()
    case .latency: return latencyCards()
    case .profiles: return profileCards()
    }
  }

  private func overviewCards() -> [ControllerCard] {
    let live = ControllerCard(loc("Prova dal vivo"), [
      ControllerViewRow(preview) { [weak self] in self?.preview.height($0) ?? 0 },
      ControllerTextRow(size: 11) { loc("Il cerchio bianco è ciò che riceve il gioco con questo profilo, il punto scuro è la posizione fisica della leva.") },
    ])
    live.visible = { [weak self] in self?.device != nil }
    let kinds = VirtualController.allCases
    let identity = ControllerChoiceRow(loc("Il gioco vede un controller"), items: { kinds.map(\.title) },
      get: { [weak self] in kinds.firstIndex(of: self?.profile.identity ?? .xbox360) ?? 0 },
      set: { [weak self] index in self?.edit { $0.identity = kinds[index] } })
    identity.detailText = { [weak self] in self?.profile.identity.detail ?? "" }
    let player = ControllerChoiceRow(loc("Giocatore"), detail: loc("L’ordine in cui i giochi vedono i controller. Se il posto è occupato i due si scambiano. Un controller che si ricollega prende il primo posto libero."),
      items: { (1...Int(READY_INPUT_PADS)).map { loc("Giocatore %1$@", "\($0)") } },
      get: { [weak self] in max(0, self?.device?.pad ?? 0) },
      set: { [weak self] pad in if let self, let device = self.device { self.service.assign(device, pad: pad) } })
    // Alone a pad is always player 1; the choice shows up when there is something to order, or to undo.
    player.visible = { [weak self] in
      guard let self, let device = self.device, device.pad >= 0 else { return false }
      return device.pad > 0 || self.service.controllers.filter { $0.pad >= 0 }.count > 1
    }
    let access = ControllerTextRow { [weak self] in self?.accessDetail ?? "" }
    access.visible = { [weak self] in self?.device != nil }
    let background = ControllerToggleRow(loc("Restituisci i controller quando usi altre app"),
      detail: loc("Con l’accesso esclusivo: se Ready è in secondo piano e nessun gioco è aperto, i controller tornano a macOS."),
      get: { [weak self] in self?.service.store.library.releasesInBackground ?? true },
      set: { [weak self] in self?.service.setReleasesInBackground($0) })
    background.visible = { [weak self] in self?.service.store.library.exclusiveAccess == true }
    return [
      live,
      ControllerCard(loc("Nei giochi"), [
        identity, player,
        ControllerButtonsRow([
          .init(loc("Calibra le levette…")) { [weak self] in self?.select(tab: .calibration) },
          .init(loc("Regola le levette…")) { [weak self] in self?.select(tab: .sticks) },
        ]),
      ]),
      ControllerCard(loc("Accesso al controller"), [
        access,
        ControllerToggleRow(loc("Accesso esclusivo ai controller"),
          detail: loc("Spento: Ready legge i controller insieme a macOS, anche nei giochi; l’audio del controller funziona. ")
            + loc("Acceso: i comandi arrivano solo a Ready. DualSense e DualShock 4 collegati via USB passano all’helper di Ready, ")
            + loc("che li legge a 1000 Hz: l’audio del controller resta spento finché sono in esclusiva. ")
            + loc("Gli altri controller e quelli via Bluetooth sono riservati senza aumentare la frequenza."),
          get: { [weak self] in self?.service.store.library.exclusiveAccess ?? false },
          set: { [weak self] in self?.service.setExclusiveAccess($0) }),
        background,
      ]),
    ]
  }

  private func stickChoice() -> ControllerButtonsRow {
    func side(_ index: Int, _ title: String) -> ControllerButtonsRow.Item {
      var item = ControllerButtonsRow.Item(title) { [weak self] in self?.state.stick = index; self?.reload() }
      item.style = { [weak self] in self?.state.stick == index ? .primary : .normal }
      return item
    }
    var copy = ControllerButtonsRow.Item("") { [weak self] in
      guard let self else { return }
      let from = self.state.stick
      self.edit { $0[1 - from] = $0[from] }
    }
    copy.title = { [weak self] in self?.state.stick == 0 ? loc("Copia sulla destra") : loc("Copia sulla sinistra") }
    copy.enabled = { [weak self] in self.map { $0.profile.left != $0.profile.right } ?? false }
    return ControllerButtonsRow([side(0, loc("Leva sinistra")), side(1, loc("Leva destra")), copy,
      .init(loc("Valori iniziali")) { [weak self] in self?.editStick { $0 = StickTuning() } }])
  }

  private func stickCards() -> [ControllerCard] {
    let shapes: [(DeadzoneShape, String, String)] = [
      (.none, loc("Nessuna"), loc("La leva arriva al gioco senza zona morta. Se ha un po’ di deriva, il personaggio si muove da solo.")),
      (.radial, loc("Radiale (cerchio)"), loc("Elimina la deriva in ogni direzione senza cambiare l’angolo. È la scelta giusta per quasi tutti i giochi.")),
      (.axial, loc("Per assi (croce)"), loc("Azzera ogni asse sotto la soglia: vicino agli assi il movimento resta orizzontale o verticale. Adatta ai menu, scomoda per mirare.")),
    ]
    let curves: [(ResponseCurve, String, String)] = [
      (.linear, loc("Lineare"), loc("Risposta 1:1, la più diretta.")),
      (.squared, loc("Quadratica"), loc("Più precisione vicino al centro, utile per mirare.")),
      (.aggressive, loc("Aggressiva"), loc("Risposta più forte appena si muove la leva.")),
    ]
    // Two choices of old profiles do the same as another one: shown while in use, not offered.
    let shapeList: () -> [(DeadzoneShape, String, String)] = { [weak self] in
      self?.tuning.shape == .square ? shapes + [(.square, loc("Quadrata"), loc("Dal profilo importato. Si comporta come “Per assi”."))] : shapes
    }
    let curveList: () -> [(ResponseCurve, String, String)] = { [weak self] in
      self?.tuning.curve == .wide ? curves + [(.wide, loc("Ampia"), loc("Dal profilo importato. Si comporta come “Lineare”."))] : curves
    }
    let shape = ControllerChoiceRow(loc("Forma della zona morta"), items: { shapeList().map(\.1) },
      get: { [weak self] in self.flatMap { view in shapeList().firstIndex { $0.0 == view.tuning.shape } } ?? 1 },
      set: { [weak self] index in let value = shapeList()[index].0; self?.editStick { $0.shape = value } })
    shape.detailText = { [weak self] in self.flatMap { view in shapeList().first { $0.0 == view.tuning.shape }?.2 } ?? "" }
    let curve = ControllerChoiceRow(loc("Curva di risposta"), items: { curveList().map(\.1) },
      get: { [weak self] in self.flatMap { view in curveList().firstIndex { $0.0 == view.tuning.curve } } ?? 0 },
      set: { [weak self] index in let value = curveList()[index].0; self?.editStick { $0.curve = value } })
    curve.detailText = { [weak self] in self.flatMap { view in curveList().first { $0.0 == view.tuning.curve }?.2 } ?? "" }
    let size = slider(loc("Dimensione della zona morta"), loc("Parte della corsa trattata come leva ferma. Troppo bassa: deriva. Troppo alta: si perdono i movimenti fini."),
      help: loc("Raggio da 0 a 1 entro il quale il segnale è considerato rumore e azzerato."), \.deadzone, 0...0.5)
    size.visible = { [weak self] in self?.tuning.shape != DeadzoneShape.none }

    let amplification = ControllerSliderRow(loc("Amplificazione"),
      detail: "", help: loc("Moltiplica il raggio subito prima dell’uscita, senza curve e senza memoria; oltre 1 satura mantenendo la direzione."),
      range: 0...4, step: 0.05, format: ControllerSliderRow.percent,
      get: { [weak self] in Double((self?.tuning.radialGain ?? 1) - 1) },
      set: { [weak self] value in self?.editStick { $0.radialGain = Float(1 + value) } })
    amplification.detailText = { [weak self] in
      let gain = Double(self?.tuning.radialGain ?? 1)
      return loc("Guadagno %1$@: il gioco riceve il massimo al %2$@ % della corsa.", ControllerSliderRow.decimal(gain), "\(wholeNumber(100 / max(0.01, gain)))")
    }
    let raw = ControllerToggleRow(loc("Modalità grezza"), detail: loc("Ignora calibrazione, zone morte, curve e filtri di entrambe le leve."),
      get: { [weak self] in self?.profile.raw ?? false }, set: { [weak self] value in self?.edit { $0.raw = value } })
    let returning = slider(loc("Ritorno al centro"), loc("Sopra zero la leva torna al centro più in fretta, sotto zero più dolcemente. Zero: nessuna modifica."), \.returnAggressiveness, -1...1, step: 0.05)

    let smoothingFactor = slider(loc("Forza del filtro anti-rumore"), loc("0 quasi nessun filtro, 1 filtro forte."), \.smoothingFactor, 0...1, step: 0.05)
    smoothingFactor.visible = { [weak self] in self?.tuning.smoothing ?? false }
    let angularStrength = slider(loc("Forza del filtro angolare"), loc("Valori alti stabilizzano di più, ma la leva sembra meno diretta."), \.angularFilterStrength, 0...1, step: 0.05)
    let angularAdaptive = toggle(loc("Filtro angolare adattivo"), loc("Si alleggerisce nei cambi rapidi di direzione, così ritarda meno."), \.angularFilterAdaptive)
    for row in [angularStrength, angularAdaptive] as [ControllerRow] { row.visible = { [weak self] in self?.tuning.angularFilter ?? false } }

    let missing = ControllerTextRow(weight: .semibold, color: ControllerStyle.text) { loc("Per questa leva mancano le misure di andata e ritorno: aggiungi il terzo passo nella scheda Calibrazione. Fino ad allora queste voci non hanno effetto.") }
    missing.visible = { [weak self] in self?.measured?.flickCalibrated != true }
    let magnitude = slider(loc("Intensità in distanza"), loc("Quanta della correzione misurata entra nelle tabelle. Vale dalla prossima calibrazione di andata e ritorno."), \.bidirectionalStrength, 0...1, step: 0.05)
    let angular = slider(loc("Intensità per direzione"), loc("Quanta della correzione misurata entra nelle tabelle. Vale dalla prossima calibrazione di andata e ritorno."), \.bidirectionalAngularStrength, 0...1, step: 0.05)

    let live = ControllerViewRow(stickPreview) { [weak self] in self?.stickPreview.height($0) ?? 0 }
    return [
      ControllerCard("", [stickChoice(), live]),
      ControllerCard(loc("Essenziali"), [shape, size, curve,
        slider(loc("Sensibilità"), loc("1 è il valore originale. Sopra 1 la risposta cresce prima, sotto 1 il centro è più fine; a fine corsa resta il 100 %."), \.sensitivity, 0.25...5, step: 0.05),
        ControllerViewRow(response) { _ in 170 },
        ControllerTextRow(size: 11) { loc("Dalla corsa fisica (in basso) a ciò che riceve il gioco (in alto). La linea tratteggiata è la risposta 1:1.") },
      ]),
      ControllerCard("", [fold("range", loc("Corsa e precisione"), loc("Anti zona morta, bordo, amplificazione e aggancio agli assi. Nessuna di queste voci aggiunge ritardo."))] + inside("range", [
        slider(loc("Anti zona morta"), loc("Spinta minima appena la leva esce dalla zona morta: supera quella che il gioco applica per conto suo."), \.antiDeadzone, 0...0.5),
        toggle(loc("Uscita scalata"), loc("Dopo la zona morta il movimento riparte da zero invece di saltare."),
          help: loc("Rimappa la corsa rimasta sull’intervallo completo: senza, uscendo dalla zona morta il valore salta per esempio da 0 a 0,10."), \.scaled),
        slider(loc("Zona esterna"), loc("Con 0,10 il gioco riceve il massimo già al 90 % della corsa. Utile se la leva non arriva in fondo."), \.outerDeadzone, 0...0.5),
        toggle(loc("Zona esterna naturale"), loc("Attiva: centro quasi 1:1 e recupero progressivo verso il bordo. Spenta: recupero lineare."), \.naturalOuterCurve),
        amplification,
        slider(loc("Aggancio agli assi"), loc("Entro questi gradi la direzione si raddrizza su orizzontale o verticale."), \.angleSnapping, 0...20, step: 1) { "\(wholeNumber($0))°" },
        slider(loc("Compensazione del gioco meccanico"), loc("Spinta iniziale fissa per levette consumate. Lascia 0 per la massima precisione."), \.backlash, 0...0.2),
        returning,
        toggle(loc("Espansione automatica"), loc("Annota nella calibrazione fin dove arriva la leva mentre giochi. Non cambia la risposta di una leva calibrata: se non arriva al 100 % ripeti la calibrazione o usa la zona esterna."), \.autoExpand),
      ])),
      ControllerCard("", [fold("filters", loc("Filtri"), loc("Rendono stabile un segnale che trema, ma aggiungono un piccolo ritardo. Spenti se la leva è in buono stato."))] + inside("filters", [
        toggle(loc("Filtro anti-rumore"), loc("Media i campioni: meno tremolio, un po’ di ritardo in più."), \.smoothing), smoothingFactor,
        toggle(loc("Filtro angolare"), loc("Riduce le ondulazioni di direzione nei movimenti rapidi e in diagonale, senza toccare la distanza dal centro."), \.angularFilter),
        angularStrength, angularAdaptive,
      ])),
      ControllerCard("", [fold("flick", loc("Andata e ritorno"), loc("Corregge una leva che risponde in modo diverso quando va verso il bordo e quando torna."))] + inside("flick", [
        missing,
        toggle(loc("Compensa in distanza"), loc("Usa le misure fatte in base a quanto la leva è lontana dal centro."), \.bidirectional), magnitude,
        toggle(loc("Compensa per direzione"), loc("Usa le misure fatte per settore, diagonali comprese."), \.bidirectionalAngular), angular,
      ])),
      ControllerCard("", [raw]),
    ]
  }

  private var measured: StickCalibration? {
    let own = device.flatMap { service.calibration($0) }.flatMap { $0.isNeutral ? nil : $0 }
    return (own ?? profile.importedCalibration)?[state.stick]
  }

  private func triggerCards() -> [ControllerCard] {
    func part(_ title: String, _ detail: String, _ path: WritableKeyPath<ControllerProfile, [Float]>, _ side: Int, _ range: ClosedRange<Double>) -> ControllerSliderRow {
      ControllerSliderRow(title, detail: detail, range: range, step: 0.01, format: ControllerSliderRow.percent,
        get: { [weak self] in Double(self?.profile[keyPath: path][side] ?? 0) },
        set: { [weak self] value in self?.edit { $0[keyPath: path][side] = Float(value) } })
    }
    func side(_ index: Int, _ title: String) -> ControllerCard {
      ControllerCard(title, [
        part(loc("Zona morta"), loc("Inizio della corsa che non conta."), \.triggerDeadzone, index, 0...0.5),
        part(loc("Premuto del tutto a"), loc("Punto della corsa in cui il gioco riceve già il 100 %. Abbassalo per sparare prima."), \.triggerRange, index, 0.1...1),
      ])
    }
    let live = ControllerCard(loc("Prova dal vivo"), [ControllerViewRow(preview) { [weak self] in self?.preview.height($0) ?? 0 }])
    live.visible = { [weak self] in self?.device != nil }
    let copy = ControllerCard("", [ControllerButtonsRow([
      .init(loc("Copia il sinistro sul destro")) { [weak self] in self?.edit { $0.triggerDeadzone[1] = $0.triggerDeadzone[0]; $0.triggerRange[1] = $0.triggerRange[0] } },
      .init(loc("Valori iniziali")) { [weak self] in self?.edit { $0.triggerDeadzone = [0, 0]; $0.triggerRange = [1, 1] } },
    ])])
    let adaptive = profileToggle(loc("Grilletti adattivi"), loc("Il gioco può comandare la resistenza dei grilletti. Serve il controller virtuale DualSense."), \.adaptiveTriggers)
    let effects = ControllerCard(loc("Effetti"), [adaptive, ControllerButtonsRow([
      .init(loc("Prova la resistenza"), enabled: { [weak self] in self?.device != nil }) { [weak self] in
        if let self, let device = self.device { self.service.testTriggers(device) }
      }])])
    effects.visible = { [weak self] in self.map { $0.device?.has(READY_CAP_ADAPTIVE_TRIGGER) ?? ($0.family == .dualSense) } ?? false }
    return [live, side(0, labels.triggers.left), side(1, labels.triggers.right), copy, effects]
  }

  private func buttonCards() -> [ControllerCard] {
    let rows: [ControllerRow] = ControllerButtonName.all(labels).map { button in
      ControllerChoiceRow(button.title, width: 220, items: { [weak self] in
        ControllerButtonName.targets(self?.profile.identity ?? .xbox360).map(\.title) + [loc("Nessuno")]
      }, get: { [weak self] in
        guard let self else { return 0 }
        let targets = ControllerButtonName.targets(self.profile.identity)
        let value = self.profile.remap[button.bit] ?? UInt8(button.bit)
        return targets.firstIndex { $0.bit == Int(value) } ?? targets.count
      }, set: { [weak self] index in
        guard let self else { return }
        let targets = ControllerButtonName.targets(self.profile.identity)
        let value = targets.indices.contains(index) ? UInt8(targets[index].bit) : ControllerProfile.noButton
        self.edit { $0.remap[button.bit] = value == UInt8(button.bit) ? nil : value }
      })
    }
    return [
      ControllerCard(loc("Cosa riceve il gioco"), [
        ControllerTextRow { loc("A sinistra il pulsante che premi, a destra quello che arriva al gioco. Anche i menu di Ready seguono questa scelta.") },
        ControllerButtonsRow([.init(loc("Ripristina tutti"), enabled: { [weak self] in self?.profile.remap.isEmpty == false }) { [weak self] in self?.edit { $0.remap = [:] } }]),
      ] + rows),
    ]
  }

  private static let colors: [(String, [UInt8])] = [
    (loc("Blu"), [0, 64, 255]), (loc("Azzurro"), [0, 170, 255]), (loc("Verde"), [0, 220, 80]), (loc("Giallo"), [255, 190, 0]),
    (loc("Arancione"), [255, 90, 0]), (loc("Rosso"), [255, 20, 20]), (loc("Viola"), [150, 40, 255]), (loc("Bianco"), [255, 255, 255]), (loc("Spenta"), [0, 0, 0]),
  ]

  private func feedbackCards() -> [ControllerCard] {
    let vibration = ControllerCard(loc("Vibrazione"), [
      ControllerSliderRow(loc("Intensità"), detail: loc("0 spegne la vibrazione nei giochi."), range: 0...1, step: 0.05, format: ControllerSliderRow.percent,
        get: { [weak self] in Double(self?.profile.rumble ?? 1) }, set: { [weak self] value in self?.edit { $0.rumble = Float(value) } }),
      ControllerButtonsRow([.init(loc("Prova la vibrazione"), enabled: { [weak self] in self?.device?.has(READY_CAP_RUMBLE) ?? false }) { [weak self] in
        if let self, let device = self.device { self.service.testRumble(device) }
      }]),
    ])
    let colors = Self.colors
    let color = ControllerChoiceRow(loc("Colore della barra luminosa"), detail: loc("Usato quando il gioco non ne sceglie uno."),
      items: { [weak self] in colors.map(\.0) + (colors.contains { $0.1 == self?.profile.lightbar } ? [] : [loc("Personalizzato")]) },
      get: { [weak self] in colors.firstIndex { $0.1 == self?.profile.lightbar } ?? colors.count },
      set: { [weak self] index in if colors.indices.contains(index) { self?.edit { $0.lightbar = colors[index].1 } } })
    let channels = [loc("Rosso"), loc("Verde"), loc("Blu")].enumerated().map { channel, name in
      ControllerSliderRow(name, detail: "", range: 0...255, step: 5, format: { "\(wholeNumber($0))" },
        get: { [weak self] in Double(self?.profile.lightbar[channel] ?? 0) },
        set: { [weak self] value in self?.edit { $0.lightbar[channel] = UInt8(min(255, max(0, value))) } })
    }
    let light = ControllerCard(loc("Luce"), [color, profileToggle(loc("Il gioco può cambiarla"), loc("I giochi per DualShock 4 e DualSense scelgono il colore da soli."), \.lightbarFromGame),
      fold("color", loc("Colore preciso"), loc("Le tre componenti della luce."))] + inside("color", channels))
    light.visible = { [weak self] in self.map { $0.device?.has(READY_CAP_LIGHTBAR) ?? ($0.family == .dualSense || $0.family == .dualShock4) } ?? false }
    let sensors = ControllerCard(loc("Sensori"), [
      profileToggle(loc("Movimento"), loc("Giroscopio e accelerometro per i giochi che li usano."), \.motion),
      profileToggle(loc("Touchpad"), loc("Posizione delle dita per i giochi che la usano. Il clic resta un pulsante."), \.touchpad),
      ControllerTextRow(size: 11) { loc("Arrivano al gioco solo con il controller virtuale DualShock 4 o DualSense.") },
    ])
    sensors.visible = { [weak self] in self.map { $0.device?.has(READY_CAP_MOTION) ?? ($0.family == .dualSense || $0.family == .dualShock4) } ?? false }
    return [vibration, light, sensors]
  }

  // MARK: Calibration

  private func calibrationCards() -> [ControllerCard] { [calibration.makeCard()] }

  var wizard: ControllerCalibrationWizard? { calibration.wizard }
  func startWizard() { calibration.start() }

  private func drawStill() {
    if state.tab == .sticks, drawnTuning != tuning {
      drawnTuning = tuning
      response.image = ControllerDrawing.response(tuning, size: NSSize(width: 340, height: 170))
    }
    if state.tab == .calibration { calibration.draw() }
  }

  // MARK: Latency

  private func latencyCards() -> [ControllerCard] {
    func time(_ value: Float) -> String {
      value <= 0 ? "—" : value < 1000 ? "\(wholeNumber(Double(value))) µs" : ControllerSliderRow.decimal(Double(value) / 1000) + " ms"
    }
    func line(_ title: String, _ detail: String, _ value: @escaping () -> String) -> ControllerSettingRow {
      let label = ControllerStyle.label(size: 13, weight: .semibold)
      label.alignment = .right
      let row = ControllerReadingRow(title, detail: detail, help: nil, control: label, size: NSSize(width: 220, height: 18))
      row.onRefresh = { let text = value(); if label.stringValue != text { label.stringValue = text } }
      return row
    }
    func pair(_ average: KeyPath<ready_controller_latency, Float>, _ peak: KeyPath<ready_controller_latency, Float>) -> () -> String {
      { [weak self] in
        guard let l = self?.latency, l.count > 0, l[keyPath: average] > 0 else { return "—" }
        return loc("%1$@ · picco %2$@", time(l[keyPath: average]), time(l[keyPath: peak]))
      }
    }
    return [ControllerCard(loc("Dal controller al gioco"), [
      ControllerTextRow { [weak self] in
        guard let self, self.device != nil else { return loc("Collega un controller per misurare.") }
        return self.latency.count == 0 ? loc("In attesa dei primi campioni: muovi una leva.") : loc("%1$@ campioni. Media e valore peggiore dall’ultimo azzeramento.", "\(self.latency.count)")
      },
      line(loc("Frequenza misurata"), loc("Quante volte al secondo il controller invia i suoi dati.")) { [weak self] in
        guard let l = self?.latency, l.report_rate > 0 else { return "—" }
        return "\(wholeNumber(Double(l.report_rate))) Hz"
      },
      line(loc("Intervallo fra due invii"), loc("Dipende dal controller e dal collegamento."), pair(\.interval_average, \.interval_peak)),
      line(loc("Da macOS a Ready"), loc("Dall’arrivo del dato nel sistema a Ready."), pair(\.hid_average, \.hid_peak)),
      line(loc("Elaborazione"), loc("Calibrazione, profilo e pubblicazione per i giochi."), pair(\.process_average, \.process_peak)),
      line(loc("Lettura del gioco"), loc("Da quando il dato è pronto a quando il gioco lo legge. Si misura con un gioco Windows aperto e dipende da quanto spesso il gioco guarda il controller."), pair(\.consume_average, \.consume_peak)),
      ControllerButtonsRow([.init(loc("Azzera le misure"), enabled: { [weak self] in self?.device != nil }) { [weak self] in
        if let self, let device = self.device { self.service.backend?.resetLatency(device.id); self.latency = ready_controller_latency(); self.reload() }
      }]),
    ])]
  }

  // MARK: Profiles

  static let suggestedNames = [loc("Preciso"), loc("Reattivo"), loc("Sparatutto"), loc("Corse"), loc("Sport"), loc("Picchiaduro"), loc("Piattaforme"), loc("Volo"), loc("Rilassato")]

  private func create(_ base: ControllerProfile, name: String) {
    var fresh = base
    fresh.id = UUID()
    fresh.name = name
    service.store.update { $0.add(fresh) }
    choose(profile: fresh.id)
  }

  private func profileCards() -> [ControllerCard] {
    let names = Self.suggestedNames
    let name = ControllerFieldRow(loc("Nome"), detail: "", get: { [weak self] in self?.profile.name ?? "" }, set: { [weak self] value in
      guard let self else { return }
      let id = self.profile.id, family = self.family
      let free = self.service.store.library.freeName(value.isEmpty ? self.profile.name : value, family: family, except: id)
      self.edit { $0.name = free }
    })
    let suggested = ControllerChoiceRow(loc("Nomi pronti"), detail: loc("Per dare un nome senza tastiera."), items: { [loc("Scegli…")] + names },
      get: { [weak self] in (names.firstIndex(of: self?.profile.name ?? "") ?? -1) + 1 },
      set: { [weak self] index in
        guard let self, index > 0 else { return }
        let free = self.service.store.library.freeName(names[index - 1], family: self.family, except: self.profile.id)
        self.edit { $0.name = free }
      })
    let isDefault: () -> Bool = { [weak self] in
      guard let self else { return true }
      return self.service.store.library.defaultProfile(self.family).id == self.profile.id
    }
    let notice = ControllerTextRow(weight: .semibold, color: ControllerStyle.text) { [weak self] in self?.state.notice ?? "" }
    let manage = ControllerCard(loc("Profilo"), [
      notice, name, suggested,
      ControllerButtonsRow([
        .init(loc("Usa come predefinito"), enabled: { !isDefault() }) { [weak self] in
          guard let self else { return }
          let id = self.profile.id, family = self.family.rawValue
          self.service.store.update { $0.defaults[family] = id }
        },
        .init(loc("Nuovo")) { [weak self] in if let self { self.create(ControllerProfile(name: "", family: self.family), name: loc("Profilo")) } },
        .init(loc("Duplica")) { [weak self] in if let self { self.create(self.profile, name: self.profile.name + loc(" copia")) } },
        .init(loc("Valori iniziali")) { [weak self] in self?.edit { $0.reset() } },
        .init(loc("Elimina"), style: .destructive, enabled: { [weak self] in (self?.profiles.count ?? 0) > 1 }) { [weak self] in
          guard let self else { return }
          let id = self.profile.id
          self.state.profile = nil
          self.service.store.update { $0.remove(id) }
          self.reload()
        },
      ]),
      ControllerTextRow(size: 11) { [weak self] in
        guard let self else { return "" }
        return loc("Il profilo predefinito vale per tutti i controller di tipo %1$@ e per i giochi senza una scelta propria. Le modifiche si salvano da sole; per tenere anche la versione attuale premi prima Duplica.", "\(self.family.title)")
      },
    ])
    let files = ControllerCard(loc("File"), [
      ControllerButtonsRow([
        .init(loc("Importa…")) { [weak self] in self?.onImport?() },
        .init(loc("Esporta…")) { [weak self] in
          guard let self else { return }
          self.onExport?(self.profile, self.device.flatMap { self.service.calibration($0) })
        },
      ]),
      ControllerTextRow(size: 11) { loc("Il formato è quello dei profili di DualSense Mapper per Windows, calibrazione compresa: i file passano da un programma all’altro.") },
    ])
    let games = service.store.library.games.filter { !$0.value.isDefault }.sorted { $0.value.title < $1.value.title }
    let rows: [ControllerRow] = games.prefix(40).map { key, _ in gameRow(key) }
    let used = ControllerCard(loc("Giochi con una scelta propria"), rows.isEmpty
      ? [ControllerTextRow { loc("Nessuno. Scegli un profilo per un gioco nelle sue Opzioni, alla voce Controller.") }] : rows)
    return [manage, files, used]
  }

  private func gameRow(_ key: String) -> ControllerRow {
    let title = service.store.library.games[key]?.title ?? ""
    return ControllerChoiceRow(title.isEmpty ? loc("Gioco") : title, items: { [weak self] in
      [loc("Predefinito"), loc("Controller disattivato")] + (self?.profiles.map(\.name) ?? [])
    }, get: { [weak self] in
      guard let self, let assignment = self.service.store.library.games[key] else { return 0 }
      if assignment.disabled { return 1 }
      return assignment.profiles[self.family.rawValue].flatMap { id in self.profiles.firstIndex { $0.id == id } }.map { $0 + 2 } ?? 0
    }, set: { [weak self] index in
      guard let self else { return }
      var assignment = self.service.store.library.games[key] ?? GameControllerAssignment()
      assignment.title = title
      assignment.disabled = index == 1
      let chosen = index >= 2 && self.profiles.indices.contains(index - 2) ? self.profiles[index - 2].id : nil
      if index != 1 { assignment.profiles[self.family.rawValue] = chosen }
      self.service.store.update { $0.assign(assignment, game: key) }
    })
  }

  // MARK: Live

  /// Called at the refresh of the screen, only while the page is on it.
  @objc func refreshLive() {
    let now = ProcessInfo.processInfo.systemUptime
    let live = device.flatMap { service.backend?.latest($0.id) }
    switch state.tab {
    case .overview, .triggers: preview.show(live)
    case .sticks: stickPreview.show(live)
    case .calibration:
      if now - mapTick >= 1.0 / 30, calibration.update() {
        mapTick = now
        cards.forEach { $0.refresh() }
      }
    case .latency:
      if now - mapTick >= 0.25 {
        mapTick = now
        if let device { latency = service.backend?.latency(device.id) ?? ready_controller_latency() }
        cards.forEach { $0.refresh() }
      }
    case .buttons, .feedback, .profiles: break
    }
    if now - slowTick >= 1 {
      slowTick = now
      service.refresh() // battery and rate have no event of their own
    }
    if let onProjection, now - projectionTick >= 0.12, [.overview, .triggers, .sticks, .calibration, .latency].contains(state.tab) {
      projectionTick = now
      onProjection()
    }
  }

  // MARK: Controller

  /// The sticks belong to the wizard: no page behind this one may react to them.
  var capturesController: Bool { wizard?.isActive ?? false }

  private var rows: [ControllerRow] {
    (header + cards.filter { !$0.isHidden }.flatMap(\.rows)).filter { !$0.isHidden && $0.focusable && $0.frame.height > 0 }
  }
  var focusedRow: ControllerRow? { focus }

  private func setFocus(_ row: ControllerRow?) {
    focus?.focused = false
    focus = row
    row?.focused = true
    guard let row else { return }
    _ = row.scrollToVisible(row.bounds.insetBy(dx: 0, dy: -12))
  }

  /// False: the page around this view handles the action.
  func handleController(_ action: ControllerNavigation.Action) -> Bool {
    if calibration.handleController(action) { return true }
    if window?.firstResponder is NSText, action == .cancel || action == .activate {
      window?.makeFirstResponder(self)
      return true
    }
    let rows = rows
    switch action {
    case .previousStore, .nextStore:
      let all = ControllerSettingsState.Tab.allCases
      select(tab: all[max(0, min(all.count - 1, state.tab.rawValue + (action == .nextStore ? 1 : -1)))])
      return true
    case .cancel:
      // A first press leaves the settings and goes back to the tabs.
      if let focus, !header.contains(focus), let tabs { setFocus(tabs); tabs.select(state.tab.rawValue); return true }
      return false
    case .profiles: return false
    case .activate:
      guard let focus else { return false }
      focus.activate()
      return true
    case .move(let direction):
      guard let focus, let index = rows.firstIndex(where: { $0 === focus }) else {
        guard direction == .down, let first = rows.first else { return false }
        window?.makeFirstResponder(self)
        setFocus(first)
        return true
      }
      switch direction {
      case .left: return focus.adjust(-1) || true
      case .right: return focus.adjust(1) || true
      case .up:
        guard index > 0 else { setFocus(nil); return false }
        setFocus(rows[index - 1])
      case .down: setFocus(rows[min(rows.count - 1, index + 1)])
      }
      if self.focus === tabs { tabs.select(state.tab.rawValue) }
      return true
    }
  }
  override var acceptsFirstResponder: Bool { true }
  override func mouseDown(with event: NSEvent) { setFocus(nil); window?.makeFirstResponder(self) }
  override func keyDown(with event: NSEvent) {
    switch event.keyCode {
    case 123 where focus != nil: _ = handleController(.move(.left))
    case 124 where focus != nil: _ = handleController(.move(.right))
    case 125: _ = handleController(.move(.down))
    case 126: _ = handleController(.move(.up))
    case 36, 49: if !handleController(.activate) { super.keyDown(with: event) }
    default: super.keyDown(with: event)
    }
  }

  // MARK: Layout

  private var arranged = NSSize.zero
  private func arrange() {
    let width = bounds.width
    guard width > 0 else { return }
    var y: CGFloat = 0
    for row in header where !row.isHidden {
      let height = row.height(width)
      row.frame = NSRect(x: 0, y: y, width: width, height: height)
      row.needsLayout = true
      y += height + 4
    }
    y += 6
    for card in cards where !card.isHidden {
      let height = card.arrange(width)
      card.frame = NSRect(x: 0, y: y, width: width, height: height)
      y += height + 10
    }
    hint.isHidden = wizard != nil // it shows its own keys
    let hintHeight = hint.isHidden ? 0 : ControllerStyle.height(hint, width: width - 20)
    hint.frame = NSRect(x: 10, y: y, width: width - 20, height: hintHeight)
    y += hintHeight + 8
    if abs(y - frame.height) > 1 {
      super.setFrameSize(NSSize(width: width, height: y))
      NotificationCenter.default.post(name: .readyDialogContentLayoutChanged, object: self)
    }
    arranged = bounds.size
  }
  override func layout() {
    super.layout()
    if arranged != bounds.size { arrange() }
  }
}

/// A reading: nothing to change, so the focus skips it.
@MainActor final class ControllerReadingRow: ControllerSettingRow {
  override var focusable: Bool { false }
}

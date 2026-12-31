// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore

// MARK: - Metal-Themed Permission Card Row
@MainActor
private final class MetalPermissionCardRow: MetalCard {
  let permission: ReadyPermission
  let titleLabel = NSTextField(labelWithString: "")
  let descLabel = NSTextField(wrappingLabelWithString: "")
  let statusBadge = MetalStatusBadge(text: "")
  let actionButton = PopupButton(title: loc("Autorizza"), style: .normal)

  init(permission: ReadyPermission) {
    self.permission = permission
    super.init(cornerRadius: 12)

    titleLabel.stringValue = permission.title
    titleLabel.font = .systemFont(ofSize: 15, weight: .bold)
    titleLabel.textColor = .white
    titleLabel.isSelectable = false
    addSubview(titleLabel)

    descLabel.stringValue = permission.explanation
    descLabel.font = .systemFont(ofSize: 12, weight: .regular)
    descLabel.textColor = ReadyControlStyle.note
    descLabel.isSelectable = false
    addSubview(descLabel)

    addSubview(statusBadge)
    addSubview(actionButton)
  }

  required init?(coder: NSCoder) { fatalError("init(coder:) not implemented") }

  func update(state: ReadyPermissionState, requesting: Bool, allowed: Bool, busy: Bool, sequenceActive: Bool, awaiting: ReadyPermission?) {
    let text: String
    if requesting {
      text = loc("Richiesta in corso…")
    } else {
      switch state {
      case .authorized:
        text = loc("● Autorizzato")
      case .denied:
        text = loc("○ Negato")
      case .waiting:
        text = loc("○ In attesa di consenso")
      case .restricted:
        text = loc("✕ Limitato da macOS")
      case .unavailable:
        text = loc("○ Non verificabile ora")
      case .unknown:
        text = loc("○ Da verificare")
      }
    }
    statusBadge.update(text: text)

    let btnTitle = state == .authorized ? loc("Autorizzato") : ((state == .denied || state == .waiting) ? loc("Impostazioni") : loc("Autorizza"))
    actionButton.title = btnTitle
    actionButton.isEnabled = allowed && !busy && (!sequenceActive || awaiting == permission) && state != .authorized && state != .restricted
  }

  override func layout() {
    super.layout()
    let w = bounds.width, h = bounds.height
    let btnW: CGFloat = 130
    let btnH: CGFloat = 32
    actionButton.frame = NSRect(x: w - btnW - 14, y: (h - btnH) / 2, width: btnW, height: btnH)

    let textW = w - btnW - 40
    titleLabel.sizeToFit()
    let badgeW = min(statusBadge.fittingWidth, textW)
    let titleW = min(titleLabel.frame.width, textW - badgeW - 10)
    titleLabel.frame = NSRect(x: 14, y: 12, width: titleW, height: 20)
    statusBadge.frame = NSRect(x: titleLabel.frame.maxX + 8, y: 12, width: badgeW, height: 20)

    descLabel.frame = NSRect(x: 14, y: 34, width: textW, height: max(20, h - 42))
  }
}

// MARK: - Metal-Themed Privacy & Permissions View
@MainActor
final class ReadyPermissionView: NSView, ReadyDialogContentSizing, ReadyPageCancellationPolicy {
  nonisolated var canCancelPage: Bool { MainActor.assumeIsolated { coordinator.requesting == nil } }
  nonisolated var maximumViewportHeight: CGFloat { 900 }
  private let startup: Bool
  let coordinator: ReadyPermissionCoordinator
  var canRequest: () -> Bool = { true }
  var requestBlockReason: () -> String? = { nil }
  var onContinue: (() -> Void)?

  private let summaryCard = MetalCard()
  private let summary = NSTextField(wrappingLabelWithString: "")
  private var rows: [ReadyPermission: MetalPermissionCardRow] = [:]

  private let actionsCard = MetalCard()
  private let allButton = PopupButton(title: loc("Autorizza in sequenza"), style: .primary)
  private let refreshButton = PopupButton(title: loc("Verifica stato"), style: .normal)
  private let skipButton = PopupButton(title: loc("Salta questo"), style: .normal)
  private let doneButton = PopupButton(title: loc("Continua"), style: .normal)

  private let noteCard = MetalCard()
  private let note = NSTextField(wrappingLabelWithString: "")

  init(coordinator: ReadyPermissionCoordinator, startup: Bool) {
    self.coordinator = coordinator
    self.startup = startup
    super.init(frame: NSRect(x: 0, y: 0, width: 700, height: 680))
    wantsLayer = true

    // Summary Card
    summary.textColor = NSColor(white: 0.88, alpha: 1.0)
    summary.font = .systemFont(ofSize: 13, weight: .regular)
    summary.isSelectable = false
    summaryCard.addSubview(summary)
    addSubview(summaryCard)

    // Permission Rows
    for permission in ReadyPermission.allCases {
      let row = MetalPermissionCardRow(permission: permission)
      row.actionButton.target = self
      row.actionButton.action = #selector(permissionClicked(_:))
      row.actionButton.tag = ReadyPermission.allCases.firstIndex(of: permission)!
      addSubview(row)
      rows[permission] = row
    }

    // Actions Card
    allButton.target = self
    allButton.action = #selector(authorize)
    actionsCard.addSubview(allButton)

    refreshButton.target = self
    refreshButton.action = #selector(refresh)
    actionsCard.addSubview(refreshButton)

    skipButton.target = self
    skipButton.action = #selector(skipCurrent)
    actionsCard.addSubview(skipButton)

    doneButton.target = self
    doneButton.action = #selector(finish)
    doneButton.title = startup ? loc("Continua in Ready") : loc("Torna alla libreria")
    actionsCard.addSubview(doneButton)
    addSubview(actionsCard)

    // Note Card
    note.stringValue = loc("Autorizza tutti i permessi richiesti. Se macOS non aggiorna lo stato dopo il consenso, riapri Ready.")
    note.textColor = ReadyControlStyle.note
    note.font = .systemFont(ofSize: 11, weight: .regular)
    note.isSelectable = false
    noteCard.addSubview(note)
    addSubview(noteCard)

    update()
  }

  required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }
  override var isFlipped: Bool { true }
  override var acceptsFirstResponder: Bool { true }

  func update() {
    let allowed = canRequest(), busy = coordinator.requesting != nil
    if !allowed {
      summary.stringValue = requestBlockReason() ?? loc("Chiudi il gioco prima di richiedere nuovi consensi. Puoi comunque verificarne lo stato.")
    } else if let item = coordinator.requesting ?? coordinator.awaiting {
      summary.stringValue = loc("Richiesta a macOS: %1$@. Attendi la risposta al dialogo di sistema.", item.title)
    } else if coordinator.backend.locationServicesOff && !startup {
      summary.stringValue = loc("Disattivata sul Mac") + " · " + ReadyPermission.wifiLocation.title
    } else if let guidance = coordinator.setupGuidance {
      summary.stringValue = guidance
    } else {
      summary.stringValue = loc("Le richieste non aprono dispositivi e non avviano registrazioni. Ready condivide i consensi con i processi attribuiti da macOS.")
    }

    for permission in ReadyPermission.allCases {
      let state = coordinator.states[permission] ?? .unknown
      rows[permission]?.update(
        state: state,
        requesting: coordinator.requesting == permission,
        allowed: allowed,
        busy: busy,
        sequenceActive: coordinator.sequenceActive,
        awaiting: coordinator.awaiting
      )
    }

    allButton.isEnabled = allowed && !busy && !coordinator.sequenceActive
    refreshButton.isEnabled = !busy
    skipButton.isHidden = startup || coordinator.awaiting == nil
    skipButton.isEnabled = allowed && !busy
    doneButton.isEnabled = !busy && (!startup || coordinator.requirementsMet)

    needsLayout = true
    NotificationCenter.default.post(name: .readyDialogContentLayoutChanged, object: self)
  }

  @objc private func permissionClicked(_ button: NSButton) {
    guard canRequest(), ReadyPermission.allCases.indices.contains(button.tag) else { return }
    let item = ReadyPermission.allCases[button.tag], state = coordinator.states[item]
    if state == .denied || state == .waiting {
      coordinator.backend.openSettings(item)
    } else {
      coordinator.requestOne(item)
    }
  }

  @objc private func authorize() { guard canRequest() else { return }; coordinator.startSequence() }
  @objc private func refresh() { coordinator.refresh() }
  @objc private func skipCurrent() { coordinator.skipWaiting() }
  @objc private func finish() {
    guard !startup || coordinator.requirementsMet else { return }
    onContinue?()
  }

  override func layout() {
    super.layout()
    let w = bounds.width
    let gap: CGFloat = 10
    var currentY: CGFloat = 0

    // Summary Card
    let sumH: CGFloat = 52
    summaryCard.frame = NSRect(x: 0, y: currentY, width: w, height: sumH)
    summary.frame = NSRect(x: 14, y: 8, width: w - 28, height: sumH - 16)
    currentY += sumH + gap

    // Rows
    let rowH: CGFloat = 72
    for permission in ReadyPermission.allCases {
      if let row = rows[permission] {
        row.frame = NSRect(x: 0, y: currentY, width: w, height: rowH)
        currentY += rowH + gap
      }
    }

    // Actions Card
    let actH: CGFloat = 56
    actionsCard.frame = NSRect(x: 0, y: currentY, width: w, height: actH)
    let btnH: CGFloat = 34
    let btnY: CGFloat = 11
    allButton.frame = NSRect(x: 14, y: btnY, width: 165, height: btnH)
    refreshButton.frame = NSRect(x: 187, y: btnY, width: 115, height: btnH)

    if !skipButton.isHidden {
      skipButton.frame = NSRect(x: 310, y: btnY, width: 110, height: btnH)
    }
    doneButton.frame = NSRect(x: w - 164, y: btnY, width: 150, height: btnH)
    currentY += actH + gap

    // Note Card
    let noteH: CGFloat = 60
    noteCard.frame = NSRect(x: 0, y: currentY, width: w, height: noteH)
    note.frame = NSRect(x: 14, y: 8, width: w - 28, height: noteH - 16)
    currentY += noteH + 8

    if abs(currentY - frame.height) > 1 {
      super.setFrameSize(NSSize(width: w, height: currentY))
      NotificationCenter.default.post(name: .readyDialogContentLayoutChanged, object: self)
    }
  }
}

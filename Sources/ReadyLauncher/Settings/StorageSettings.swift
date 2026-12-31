// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore

// MARK: - Metal-Themed Storage Library Card
@MainActor
final class StorageLibraryCardView: MetalCard {
  let record: StorageLibraryRecord
  var onRename: (() -> Void)?
  var onDefault: (() -> Void)?
  var onRemove: (() -> Void)?

  private let titleLabel = NSTextField(labelWithString: "")
  private let defaultBadge = MetalStatusBadge(text: loc("● Predefinita"))
  private let statusBadge = MetalStatusBadge(text: loc("● Disponibile"))
  private let pathLabel = NSTextField(labelWithString: "")
  private let capacityLabel = NSTextField(labelWithString: "")
  private let progressBar = MetalProgressBar()
  private let detailLabel = NSTextField(wrappingLabelWithString: "")

  private var renameButton: PopupButton!
  private var defaultButton: PopupButton!
  private var removeButton: PopupButton!

  init(status: StorageLibraryStatus, sessionReadOnly: Bool) {
    self.record = status.library
    super.init(cornerRadius: 14)

    // Title
    titleLabel.stringValue = record.name
    titleLabel.font = .systemFont(ofSize: 16, weight: .bold)
    titleLabel.textColor = .white
    titleLabel.isSelectable = false
    addSubview(titleLabel)

    // Default badge
    defaultBadge.isHidden = !status.isDefault
    addSubview(defaultBadge)

    // Availability badge
    let availText: String
    switch status.availability {
    case .online:
      availText = loc("● Disponibile")
    case .offline:
      availText = loc("○ Non collegato")
    case .changedVolume:
      availText = loc("⚠ Volume modificato")
    case .readOnly:
      availText = loc("● Sola lettura")
    case .unavailable:
      availText = loc("✕ Non disponibile")
    }
    statusBadge.update(text: availText)
    addSubview(statusBadge)

    // Path
    pathLabel.stringValue = record.rootPath
    pathLabel.font = .monospacedSystemFont(ofSize: 11, weight: .regular)
    pathLabel.textColor = ReadyControlStyle.note
    pathLabel.lineBreakMode = .byTruncatingMiddle
    pathLabel.isSelectable = false
    addSubview(pathLabel)

    // Capacity & Progress Bar
    let freeFmt = ByteCountFormatter.string(fromByteCount: Int64(min(status.freeBytes, UInt64(Int64.max))), countStyle: .file)
    let totalFmt = ByteCountFormatter.string(fromByteCount: Int64(min(status.totalBytes, UInt64(Int64.max))), countStyle: .file)
    capacityLabel.stringValue = loc("%1$@ liberi di %2$@", freeFmt, totalFmt)
    capacityLabel.font = .systemFont(ofSize: 12, weight: .medium)
    capacityLabel.textColor = NSColor(white: 0.88, alpha: 1.0)
    capacityLabel.isSelectable = false
    addSubview(capacityLabel)

    let usedRatio = status.totalBytes > 0 ? Double(status.totalBytes - status.freeBytes) / Double(status.totalBytes) : 0.0
    progressBar.progress = usedRatio
    addSubview(progressBar)

    // Detail (reserved / unplanned)
    var extra = ""
    if status.reservedBytes > 0 {
      let reservedFmt = ByteCountFormatter.string(fromByteCount: Int64(min(status.reservedBytes, UInt64(Int64.max))), countStyle: .file)
      extra += loc("%1$@ prenotati da installazioni attive", reservedFmt)
    }
    if status.unplannedReservations > 0 {
      if !extra.isEmpty { extra += " · " }
      extra += loc("Calcolo spazio in corso: %1$@", "\(status.unplannedReservations)")
    }
    detailLabel.stringValue = extra
    detailLabel.font = .systemFont(ofSize: 11, weight: .regular)
    detailLabel.textColor = ReadyControlStyle.note
    detailLabel.isSelectable = false
    addSubview(detailLabel)

    // Action buttons
    renameButton = PopupButton(title: loc("Rinomina"), style: .normal, target: self, action: #selector(renameClicked))
    renameButton.isEnabled = !sessionReadOnly
    addSubview(renameButton)

    defaultButton = PopupButton(title: status.isDefault ? loc("Predefinita") : loc("Imposta predefinita"), style: .normal, target: self, action: #selector(defaultClicked))
    defaultButton.isEnabled = !sessionReadOnly && !status.isDefault
    addSubview(defaultButton)

    removeButton = PopupButton(title: loc("Rimuovi voce"), style: .destructive, target: self, action: #selector(removeClicked))
    removeButton.isEnabled = !sessionReadOnly && !status.isStandard
    if status.isStandard { removeButton.toolTip = loc("Ready mantiene sempre la libreria standard sul Mac.") }
    addSubview(removeButton)
  }

  required init?(coder: NSCoder) { fatalError("init(coder:) not implemented") }

  @objc private func renameClicked() { onRename?() }
  @objc private func defaultClicked() { onDefault?() }
  @objc private func removeClicked() { onRemove?() }

  override func layout() {
    super.layout()
    let w = bounds.width

    let narrow = w < 400
    let contentWidth = max(0, w - 32)
    let headerBottom: CGFloat = narrow ? 65 : 38
    titleLabel.lineBreakMode = .byTruncatingTail
    titleLabel.sizeToFit()
    let titleWidth = narrow ? contentWidth : min(titleLabel.frame.width, max(0, w - 240))
    titleLabel.frame = NSRect(x: 16, y: 14, width: titleWidth, height: 22)

    var badgeX = narrow ? 16 : titleLabel.frame.maxX + 8
    let badgeY: CGFloat = narrow ? 39 : 14
    if !defaultBadge.isHidden {
      defaultBadge.frame = NSRect(x: badgeX, y: badgeY, width: defaultBadge.fittingWidth, height: 20)
      badgeX = defaultBadge.frame.maxX + 6
    }
    statusBadge.frame = NSRect(x: badgeX, y: badgeY, width: min(statusBadge.fittingWidth, max(0, w - badgeX - 16)), height: 20)

    pathLabel.frame = NSRect(x: 16, y: headerBottom, width: contentWidth, height: 16)
    capacityLabel.frame = NSRect(x: 16, y: headerBottom + 22, width: contentWidth, height: 18)
    progressBar.frame = NSRect(x: 16, y: headerBottom + 44, width: contentWidth, height: 6)

    let hasDetail = !detailLabel.stringValue.isEmpty
    detailLabel.frame = NSRect(x: 16, y: headerBottom + 54, width: contentWidth, height: hasDetail ? 16 : 0)

    let buttonY = headerBottom + (hasDetail ? 78 : 64)
    let buttonHeight: CGFloat = 30
    if narrow {
      let gap: CGFloat = 6
      let buttonWidth = max(0, floor((contentWidth - gap * 2) / 3))
      let buttons = [renameButton, defaultButton, removeButton].compactMap { $0 }
      for (index, button) in buttons.enumerated() {
        button.frame = NSRect(x: 16 + CGFloat(index) * (buttonWidth + gap), y: buttonY,
                              width: buttonWidth, height: buttonHeight)
      }
    } else {
      renameButton.frame = NSRect(x: 16, y: buttonY, width: 90, height: buttonHeight)
      defaultButton.frame = NSRect(x: 114, y: buttonY, width: max(145, defaultButton.titleWidth), height: buttonHeight)
      let removeWidth = max(100, removeButton.titleWidth)
      removeButton.frame = NSRect(x: w - 16 - removeWidth, y: buttonY, width: removeWidth, height: buttonHeight)
    }
  }

  func preferredHeight(for width: CGFloat) -> CGFloat {
    let extra: CGFloat = width < 400 ? 27 : 0
    return (detailLabel.stringValue.isEmpty ? 144 : 158) + extra
  }
}

// MARK: - Metal-Themed Storage Settings View
@MainActor
final class StorageSettingsView: NSView, ReadyDialogContentSizing {
  var maximumViewportHeight: CGFloat { 700 }
  var sessionReadOnly = false
  var onRename: ((StorageLibraryRecord) -> Void)?
  var onDefault: ((StorageLibraryRecord) -> Void)?
  var onRemove: ((StorageLibraryRecord) -> Void)?

  private var cardViews: [StorageLibraryCardView] = []
  private let emptyCard = MetalCard()
  private let messageLabel = NSTextField(wrappingLabelWithString: "")

  override init(frame: NSRect) {
    super.init(frame: frame)
    wantsLayer = true

    messageLabel.font = .systemFont(ofSize: 13, weight: .regular)
    messageLabel.textColor = ReadyControlStyle.note
    messageLabel.alignment = .center
    messageLabel.isSelectable = false
    emptyCard.addSubview(messageLabel)
    addSubview(emptyCard)

    setMessage(loc("Controllo delle cartelle e dei volumi…"))
  }

  required init?(coder: NSCoder) { fatalError("init(coder:) has not been implemented") }
  override var isFlipped: Bool { true }

  private func clear() {
    cardViews.forEach { $0.removeFromSuperview() }
    cardViews.removeAll()
  }

  func setMessage(_ text: String) {
    clear()
    emptyCard.isHidden = false
    messageLabel.stringValue = text
    needsLayout = true
    resized()
  }

  func update(_ statuses: [StorageLibraryStatus]) {
    clear()
    if statuses.isEmpty {
      setMessage(loc("Nessuna cartella giochi configurata. Aggiungi una cartella esistente: i file presenti non verranno spostati o cancellati."))
      return
    }

    emptyCard.isHidden = true
    for status in statuses {
      let card = StorageLibraryCardView(status: status, sessionReadOnly: sessionReadOnly)
      let record = status.library
      card.onRename = { [weak self] in self?.onRename?(record) }
      card.onDefault = { [weak self] in self?.onDefault?(record) }
      card.onRemove = { [weak self] in self?.onRemove?(record) }
      addSubview(card)
      cardViews.append(card)
    }
    needsLayout = true
    resized()
  }

  private func resized() {
    NotificationCenter.default.post(name: .readyDialogContentLayoutChanged, object: self)
  }

  override func layout() {
    super.layout()
    let w = bounds.width
    if !emptyCard.isHidden {
      emptyCard.frame = NSRect(x: 0, y: 0, width: w, height: 100)
      messageLabel.frame = NSRect(x: 20, y: 30, width: w - 40, height: 40)
      if abs(100 - frame.height) > 1 {
        super.setFrameSize(NSSize(width: w, height: 100))
        resized()
      }
      return
    }

    var currentY: CGFloat = 0
    let gap: CGFloat = 12
    for card in cardViews {
      let cardH = card.preferredHeight(for: w)
      card.frame = NSRect(x: 0, y: currentY, width: w, height: cardH)
      currentY += cardH + gap
    }

    let totalH = max(100, currentY)
    if abs(totalH - frame.height) > 1 {
      super.setFrameSize(NSSize(width: w, height: totalH))
      resized()
    }
  }
}

// MARK: - AppDelegate Extension for Storage Settings
extension AppDelegate {
  @MainActor func showStorageSettings(returnToGameID: String? = nil, onReturn: (() -> Void)? = nil) {
    guard !maintenanceInProgress, canNavigateInterfaceWhilePlaying else { return }
    var returned = false
    let leave: () -> Void = { [weak self] in
      guard !returned else { return }
      returned = true
      if let onReturn { onReturn() }
      else if let returnToGameID { self?.showGameDetails(id: returnToGameID) }
      else { self?.settings() }
    }
    beginSettingsSection(.storage, onBack: onReturn != nil || returnToGameID != nil ? leave : nil)

    let view = StorageSettingsView(frame: NSRect(x: 0, y: 0, width: 680, height: 220))
    view.sessionReadOnly = session.running
    let reload: () -> Void = { [weak self] in
      self?.showStorageSettings(returnToGameID: returnToGameID, onReturn: onReturn)
    }

    view.onRename = { [weak self] record in
      guard let self, let window = self.window else { return }
      let popup = MetalInputPopup(
        title: loc("Rinomina cartella giochi"),
        message: loc("Modifica il nome mostrato all’interno di Ready per questa libreria."),
        initialValue: record.name,
        placeholder: loc("Nome cartella")
      )
      popup.onSave = { [weak self] newName in
        let trimmed = newName.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmed.isEmpty else { return }
        self?.changeStorage(returnToGameID: returnToGameID, onReturn: onReturn) {
          try $0.rename(id: record.id, name: trimmed)
        }
      }
      popup.onCancel = { reload() }
      popup.present(in: window)
      self.displayLibraryProbe?.scheduleLibraryRefresh()
    }

    view.onDefault = { [weak self] record in
      self?.changeStorage(returnToGameID: returnToGameID, onReturn: onReturn) { try $0.setDefault(id: record.id) }
    }

    view.onRemove = { [weak self] record in
      self?.presentDialog(
        title: loc("Rimuovere questa voce?"),
        message: loc("I giochi e tutti i file della cartella rimarranno sul disco. Le installazioni in corso impediscono la rimozione."),
        actions: [.init(loc("Rimuovi voce"), role: .destructive), .init(loc("Annulla"), role: .cancel)]
      ) { [weak self] choice in
        if choice == 0 {
          self?.changeStorage(returnToGameID: returnToGameID, onReturn: onReturn) { try $0.remove(id: record.id) }
        } else {
          reload()
        }
      }
    }

    let page = presentDialog(
      title: loc("Archiviazione"),
      message: loc("Ready usa la libreria predefinita e, se il disco è scollegato, la cartella Ready Games sul Mac. I salvataggi restano separati per profilo."),
      content: view,
      actions: [.init(loc("Aggiungi cartella…"), role: .primary),
                .init(loc("Aggiornamenti Epic Games…")),
                .init(loc("Aggiornamenti Steam…")),
                .init(loc("Cartella dei motori condivisi"))]
    ) { [weak self] choice in
      guard let self else { return }
      if choice == 0 {
        self.selectLocalFile(title: loc("Aggiungi una cartella giochi"), prompt: loc("Usa questa cartella"), directory: FileManager.default.homeDirectoryForCurrentUser, mode: .directory) { [weak self] root in
          guard let self else { return }
          guard let root else { reload(); return }
          self.changeStorage(returnToGameID: returnToGameID, onReturn: onReturn) { _ = try $0.add(root: root) }
        }
      } else if choice == 1 {
        self.showEpicUpdateSettings(onBack: reload)
      } else if choice == 2 {
        self.showSteamUpdateSettings(onBack: reload)
      } else if choice == 3 {
        self.showRuntimeLocationSettings(onBack: reload)
      }
    }

    let repository = storageLibraries
    DispatchQueue.global(qos: .utility).async {
      let result = Result { try repository.installationLibraries() }
      DispatchQueue.main.async { [weak self, weak view] in
        MainActor.assumeIsolated {
          guard let self, self.pages.isShowing(page), let view else { return }
          switch result {
          case .success(let statuses): view.update(statuses)
          case .failure(let error): view.setMessage(locError(error))
          }
        }
      }
    }
  }

  @MainActor private func changeStorage(returnToGameID: String?, onReturn: (() -> Void)?, _ change: @escaping (StorageLibraryRepository) throws -> Void) {
    guard !maintenanceInProgress, session?.running != true, pendingLaunch == nil else { return }
    let repository = storageLibraries
    DispatchQueue.global(qos: .utility).async {
      let result = Result { try change(repository) }
      DispatchQueue.main.async { [weak self] in
        MainActor.assumeIsolated {
          guard let self else { return }
          self.showStorageSettings(returnToGameID: returnToGameID, onReturn: onReturn)
          if case .failure(let error) = result {
            self.showError(error)
          } else {
            self.updateLibraryWatcherPaths()
          }
        }
      }
    }
  }
}

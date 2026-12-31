// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore

// MARK: - Metal-Themed Data Maintenance View
@MainActor
final class DataMaintenanceView: NSView, ReadyDialogContentSizing {
  var maximumViewportHeight: CGFloat { 460 }

  var onOpenProfileFolder: (() -> Void)?
  var onArchiveProfile: (() -> Void)?
  var onRestoreProfile: (() -> Void)?

  private let prefixCard = MetalCard()
  private let prefixTitle = NSTextField(labelWithString: loc("Ambiente Windows del Profilo"))
  private let statusBadge = MetalStatusBadge(text: loc("● Condiviso e attivo"))
  private let retainedBadge = MetalStatusBadge(text: loc("● Ambienti: 0"))
  private let prefixDesc = NSTextField(wrappingLabelWithString: "")

  private let actionsCard = MetalCard()
  private var openFolderButton: PopupButton!
  private var archiveRestoreButton: PopupButton!

  init(archived: Bool, retainedCount: Int, conflictsCount: Int, unmergedRegistries: Bool) {
    super.init(frame: NSRect(x: 0, y: 0, width: 680, height: 260))
    wantsLayer = true

    // Prefix Card
    prefixTitle.font = .systemFont(ofSize: 15, weight: .bold)
    prefixTitle.textColor = .white
    prefixTitle.isSelectable = false
    prefixCard.addSubview(prefixTitle)

    let statusText = archived ? loc("○ Archiviato") : loc("● Condiviso e attivo")
    statusBadge.update(text: statusText)
    prefixCard.addSubview(statusBadge)

    retainedBadge.update(text: loc("● Conservati: %1$@", "\(retainedCount)"))
    prefixCard.addSubview(retainedBadge)

    var desc = archived
      ? loc("L’ambiente Windows condiviso è archiviato. Ripristinalo per riavviare i giochi Windows. Installazioni e dati personali sono conservati.")
      : loc("I giochi Windows di questo profilo condividono registro, dipendenze e AppData. Gli altri profili hanno ambienti separati. Conflitti personali conservati separatamente: %1$@.", "\(conflictsCount)")
    if unmergedRegistries {
      desc += "\n" + loc("I registri degli ambienti secondari non sono stati uniti automaticamente: i relativi giochi possono richiedere la riconfigurazione delle dipendenze.")
    }
    prefixDesc.stringValue = desc
    prefixDesc.font = .systemFont(ofSize: 12, weight: .regular)
    prefixDesc.textColor = NSColor(white: 0.88, alpha: 1.0)
    prefixDesc.isSelectable = false
    prefixCard.addSubview(prefixDesc)
    addSubview(prefixCard)

    // Actions Card
    openFolderButton = PopupButton(title: loc("Apri dati del profilo"), style: archived ? .normal : .primary, target: self, action: #selector(openFolderClicked))
    actionsCard.addSubview(openFolderButton)

    archiveRestoreButton = PopupButton(
      title: archived ? loc("Ripristina ambiente") : loc("Archivia ambiente…"),
      style: archived ? .primary : .destructive,
      target: self,
      action: #selector(archiveRestoreClicked)
    )
    actionsCard.addSubview(archiveRestoreButton)
    addSubview(actionsCard)
  }

  required init?(coder: NSCoder) { fatalError("init(coder:) not implemented") }
  override var isFlipped: Bool { true }

  @objc private func openFolderClicked() { onOpenProfileFolder?() }
  @objc private func archiveRestoreClicked() {
    if archiveRestoreButton.title == loc("Ripristina ambiente") {
      onRestoreProfile?()
    } else {
      onArchiveProfile?()
    }
  }

  override func layout() {
    super.layout()
    let w = bounds.width
    let gap: CGFloat = 12

    let card1H: CGFloat = 120
    prefixCard.frame = NSRect(x: 0, y: 0, width: w, height: card1H)
    prefixTitle.frame = NSRect(x: 16, y: 14, width: 230, height: 22)
    let retained = retainedBadge.fittingWidth, status = statusBadge.fittingWidth
    retainedBadge.frame = NSRect(x: w - 16 - retained, y: 14, width: retained, height: 22)
    statusBadge.frame = NSRect(x: retainedBadge.frame.minX - 8 - status, y: 14, width: status, height: 22)
    prefixDesc.frame = NSRect(x: 16, y: 44, width: w - 32, height: 66)

    let card2Y = card1H + gap
    let card2H: CGFloat = 62
    actionsCard.frame = NSRect(x: 0, y: card2Y, width: w, height: card2H)
    let btnH: CGFloat = 34
    let btnY: CGFloat = 14
    openFolderButton.frame = NSRect(x: 16, y: btnY, width: 180, height: btnH)
    archiveRestoreButton.frame = NSRect(x: 208, y: btnY, width: 180, height: btnH)

    let totalH = card2Y + card2H + 8
    if abs(totalH - frame.height) > 1 {
      super.setFrameSize(NSSize(width: w, height: totalH))
      NotificationCenter.default.post(name: .readyDialogContentLayoutChanged, object: self)
    }
  }
}

// MARK: - Metal-Themed Profile Picker View (Replaces NSPopUpButton)
@MainActor
final class MetalProfilePickerView: NSView, ReadyDialogContentSizing {
  var maximumViewportHeight: CGFloat { 280 }
  var onSelectProfile: ((Profile) -> Void)?

  private let card = MetalCard()
  private let titleLabel = NSTextField(labelWithString: loc("Seleziona il profilo di destinazione"))
  private var buttons: [PopupButton] = []
  private let profiles: [Profile]

  init(profiles: [Profile]) {
    self.profiles = profiles
    super.init(frame: NSRect(x: 0, y: 0, width: 500, height: 160))
    wantsLayer = true

    titleLabel.font = .systemFont(ofSize: 14, weight: .bold)
    titleLabel.textColor = .white
    titleLabel.isSelectable = false
    card.addSubview(titleLabel)

    for (index, profile) in profiles.enumerated() {
      let btn = PopupButton(title: loc("Profilo: %1$@", profile.name), style: .normal)
      btn.tag = index
      btn.action = #selector(profileClicked(_:))
      btn.target = self
      card.addSubview(btn)
      buttons.append(btn)
    }
    addSubview(card)
  }

  required init?(coder: NSCoder) { fatalError("init(coder:) not implemented") }
  override var isFlipped: Bool { true }

  @objc private func profileClicked(_ sender: PopupButton) {
    if profiles.indices.contains(sender.tag) {
      onSelectProfile?(profiles[sender.tag])
    }
  }

  override func layout() {
    super.layout()
    let w = bounds.width
    let cardH = CGFloat(48 + buttons.count * 40)
    card.frame = NSRect(x: 0, y: 0, width: w, height: cardH)
    titleLabel.frame = NSRect(x: 16, y: 12, width: w - 32, height: 20)

    var btnY: CGFloat = 40
    for btn in buttons {
      btn.frame = NSRect(x: 16, y: btnY, width: w - 32, height: 32)
      btnY += 38
    }

    if abs(cardH - frame.height) > 1 {
      super.setFrameSize(NSSize(width: w, height: cardH))
      NotificationCenter.default.post(name: .readyDialogContentLayoutChanged, object: self)
    }
  }
}

// MARK: - Maintenance Operation Enum
private enum MaintenanceOperation {
  case recover
  case bind(LegacyMigrationPlan, LibraryState)
  case rollback(LegacyMigrationPlan, LibraryState)
  case migrate(Profile, [Game], LibraryState)
  case archiveProfile(UUID)
  case restoreProfile(UUID)

  func execute(paths: LauncherPaths) throws -> (LibraryState?, String) {
    switch self {
    case .archiveProfile(let profile):
      _ = try ProfilePrefixMigration.archiveForRollback(paths: paths, profile: profile)
      return (nil, loc("Ambiente Windows archiviato. Installazioni, ambienti precedenti e dati personali conservati. Puoi ripristinarlo da questa pagina."))
    case .restoreProfile(let profile):
      try ProfilePrefixMigration.restoreArchived(paths: paths, profile: profile)
      return (nil, loc("Ambiente Windows del profilo ripristinato."))
    case .recover:
      let restoringRollback = LegacyMigration.recoveryKind(paths: paths) == "rollback"
      _ = try LegacyMigration.recoverInterrupted(paths: paths)
      return (
        nil,
        restoringRollback
          ? loc("Annullamento interrotto recuperato: copie migrate ripristinate, originali e dati personali conservati.")
          : loc("Copie parziali archiviate. Puoi ripetere la migrazione; originali e dati personali conservati.")
      )
    case .bind(let plan, let library):
      let rebound = try LegacyMigration.bindLibrary(library, plan: plan, paths: paths)
      try LibraryRepository(paths: paths).save(rebound)
      return (
        rebound,
        loc("Installazioni collegate al profilo proprietario. Verifica giochi e salvataggi; originale conservato.")
      )
    case .rollback(let plan, let library):
      _ = try LegacyMigration.rollback(plan, paths: paths)
      let updated = LegacyMigration.libraryAfterRollback(library, plan: plan)
      try LibraryRepository(paths: paths).save(updated)
      return (
        updated, loc("Migrazione annullata. Copie archiviate, originali e dati personali conservati.")
      )
    case .migrate(let profile, let games, let library):
      guard let plan = try LegacyMigration.prepare(paths: paths, profile: profile.id, games: games)
      else {
        throw LauncherError.unavailable(loc("Il vecchio ambiente non è più disponibile."))
      }
      let backup = paths.root.appendingPathComponent(
        "Migration/Plans/" + plan.id.uuidString + "/library-before.json")
      try AtomicFile.writePrivate(JSONEncoder().encode(library), to: backup)
      let copied = try LegacyMigration.execute(plan, paths: paths)
      let updated = try LegacyMigration.bindLibrary(library, plan: copied, paths: paths)
      try LibraryRepository(paths: paths).save(updated)
      return (
        updated,
        loc("Copie create per %1$@. Verifica ogni gioco e salvataggio; originale e ripristino conservati.", profile.name)
      )
    }
  }
}

// MARK: - AppDelegate Extension for Data Maintenance
extension AppDelegate {
  private func canMaintainData() -> Bool {
    guard !maintenanceInProgress, !session.running, pendingLaunch == nil,
      !storeClient.hasActiveRequests, !MainActor.assumeIsolated({ gameCloudFinishing })
    else {
      showError(
        LauncherError.unavailable(
          loc("Attendi il termine delle operazioni in corso prima di gestire i dati dei profili.")))
      return false
    }
    return true
  }

  private func maintain(_ title: String, operation: MaintenanceOperation) {
    guard canMaintainData() else { return }
    let paths = self.paths
    let progress = presentDialog(
      title: title,
      message: loc("Operazione in corso. Gli archivi e i dati esistenti non vengono sovrascritti."),
      actions: []
    ) { _ in }
    DispatchQueue.global(qos: .utility).async {
      let result = Result { try operation.execute(paths: paths) }
      DispatchQueue.main.async { [weak self] in
        MainActor.assumeIsolated {
          guard let self else { return }
          switch result {
          case .success(let (library, message)):
            if let library { self.state = library }
            self.canvas.state = self.state
            self.canvas.message = message
            self.canvas.refresh()
            if self.pages.isShowing(progress) {
              self.dismissDialog(progress)
              self.dataMaintenance()
              self.pages.showNotice(message)
            }
          case .failure(let error):
            if self.pages.isShowing(progress) {
              self.dismissDialog(progress)
              self.dataMaintenance()
            }
            self.showError(error)
          }
        }
      }
    }
  }

  @objc func dataMaintenance() {
    MainActor.assumeIsolated {
      guard (session.running ? (gameInterfaceVisible && !maintenanceInProgress && pendingLaunch == nil) : canMaintainData()) else { return }
      beginPage(.utility)
      if LegacyMigration.requiresRecovery(paths: paths) {
        let restoringRollback = LegacyMigration.recoveryKind(paths: paths) == "rollback"
        presentDialog(
          title: restoringRollback ? loc("Annullamento interrotto") : loc("Migrazione interrotta"),
          message: restoringRollback
            ? loc("Le copie migrate saranno ripristinate nei loro ambienti, così i collegamenti della libreria resteranno validi. L’originale e i dati personali rimarranno intatti; eventuali copie in conflitto saranno conservate in archivio. Potrai poi ripetere l’annullamento.")
            : loc("Il vecchio ambiente è intatto. Le copie parziali saranno archiviate insieme al registro dell’operazione; i dati personali persistenti saranno conservati. Potrai poi ripetere la migrazione."),
          actions: [.init(restoringRollback ? loc("Ripristina copie migrate") : loc("Archivia copie parziali"), role: .primary), .init(loc("Annulla"), role: .cancel)]
        ) { [weak self] choice in
          guard let self, choice == 0, self.canMaintainData() else { return }
          self.maintain(loc("Recupero dell’operazione interrotta…"), operation: .recover)
        }
        return
      }
      do {
        if let receipt = try ProfilePrefixMigration.receipt(paths: paths, profile: state.activeProfile) {
          let profile = state.activeProfile, archived = receipt.status == "archived-for-rollback"
          let view = DataMaintenanceView(
            archived: archived,
            retainedCount: receipt.retainedPrefixes.count,
            conflictsCount: receipt.conflicts.count,
            unmergedRegistries: !receipt.unmergedRegistries.isEmpty
          )

          view.onOpenProfileFolder = { [weak self] in
            guard let self else { return }
            NSWorkspace.shared.open(self.paths.profile(profile))
          }

          view.onRestoreProfile = { [weak self] in
            guard let self, self.canMaintainData() else { return }
            self.maintain(loc("Ripristino dell’ambiente Windows…"), operation: .restoreProfile(profile))
          }

          view.onArchiveProfile = { [weak self] in
            guard let self else { return }
            self.presentDialog(
              title: loc("Archiviare l’ambiente Windows?"),
              message: loc("I giochi Windows del profilo resteranno fermi finché non ripristini l’ambiente. Nessuna installazione o cartella personale sarà eliminata."),
              actions: [.init(loc("Archivia"), role: .destructive), .init(loc("Annulla"), role: .cancel)]
            ) { [weak self] selected in
              guard let self, selected == 0 else { return }
              self.maintain(loc("Archiviazione dell’ambiente Windows…"), operation: .archiveProfile(profile))
            }
          }

          presentDialog(
            title: loc("Dati e ripristino"),
            message: loc("Gestione degli ambienti Windows, AppData e persistenza dei salvataggi per il profilo attivo."),
            content: view,
            actions: [.init(loc("Chiudi"), role: .cancel)]
          ) { _ in }
          return
        }
      } catch {
        showError(error)
        return
      }

      if let plan = LegacyMigration.loadPlan(paths: paths),
        plan.status == "copied-awaiting-real-validation-original-retained"
      {
        let owner = state.profiles.first(where: { $0.id == plan.ownerProfile })?.name ?? loc("profilo precedente")
        presentDialog(
          title: loc("Migrazione da verificare"),
          message: loc("Copie isolate preparate per %1$@. Verifica ogni gioco e i suoi salvataggi prima di considerare conclusa la migrazione. L’originale resta conservato. Annullando, le copie saranno archiviate.", owner),
          actions: [.init(loc("Completa collegamenti libreria"), role: .primary), .init(loc("Annulla migrazione…"), role: .destructive), .init(loc("Chiudi"), role: .cancel)]
        ) { [weak self] choice in
          guard let self, self.canMaintainData() else { return }
          if choice == 0 { self.maintain(loc("Collegamento delle installazioni migrate…"), operation: .bind(plan, self.state)) }
          else if choice == 1 { self.confirmMigrationRollback(plan) }
        }
        return
      }

      guard FileManager.default.fileExists(atPath: paths.legacyPrefix.path) else {
        presentDialog(
          title: loc("Dati dei profili"),
          message: loc("Ready usa un ambiente Windows condiviso per ogni profilo, preparato al primo avvio. Documenti, AppData e salvataggi restano fuori dal prefix. Gli eventuali ambienti precedenti vengono conservati durante il passaggio."),
          actions: [.init(loc("Apri cartella del profilo"), role: .primary), .init(loc("Chiudi"), role: .cancel)]
        ) { [weak self] choice in
          guard let self, choice == 0, self.canMaintainData() else { return }
          let folder = self.paths.profile(self.state.activeProfile)
          try? FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true, attributes: [.posixPermissions: 0o700])
          NSWorkspace.shared.open(folder)
        }
        return
      }

      let profiles = state.profiles
      let pickerView = MetalProfilePickerView(profiles: profiles)
      let page = presentDialog(
        title: loc("Importa il vecchio ambiente"),
        message: loc("Scegli il profilo a cui appartengono i vecchi account e salvataggi. Verranno create copie isolate per i giochi Windows senza un ambiente esistente; l’originale resterà intatto."),
        content: pickerView,
        actions: [.init(loc("Annulla"), role: .cancel)]
      ) { _ in }

      pickerView.onSelectProfile = { [weak self] profile in
        guard let self, self.canMaintainData() else { return }
        self.dismissDialog(page)
        self.reviewMigration(for: profile)
      }
    }
  }

  private func confirmMigrationRollback(_ plan: LegacyMigrationPlan) {
    presentDialog(
      title: loc("Archiviare le copie migrate?"),
      message: loc("Nessun dato sarà eliminato. Gli ambienti copiati saranno archiviati; Documenti, salvataggi e l’originale rimarranno al loro posto."),
      actions: [.init(loc("Archivia e annulla migrazione"), role: .destructive), .init(loc("Mantieni migrazione"), role: .cancel)]
    ) { [weak self] choice in
      guard let self, choice == 0, self.canMaintainData() else { return }
      self.maintain(loc("Archiviazione delle copie migrate…"), operation: .rollback(plan, self.state))
    }
  }

  private func reviewMigration(for profile: Profile) {
    guard canMaintainData() else { return }
    let candidates = state.games.filter {
      ($0.profileIDs == nil || $0.profileIDs!.contains(profile.id))
        && $0.variants.contains(where: { $0.platform == .windows })
        && !FileManager.default.fileExists(atPath: paths.isolatedPrefix(profile: profile.id, gameID: $0.id).path)
    }
    guard !candidates.isEmpty else {
      showError(LauncherError.unavailable(loc("Non ci sono giochi Windows da migrare per questo profilo. Importa i giochi precedenti o sincronizza la libreria."))); return
    }
    presentDialog(
      title: loc("Migrazione per %1$@", profile.name),
      message: loc("Giochi: %1$@", "\(candidates.count)") + "\n\n" + candidates.prefix(12).map { $0.title }.joined(separator: "\n")
        + "\n\n" + loc("Gli originali saranno conservati. Spazio insufficiente o interruzioni non eliminano la sorgente."),
      actions: [.init(loc("Crea copie isolate"), role: .primary), .init(loc("Annulla"), role: .cancel)]
    ) { [weak self] choice in
      guard let self, choice == 0, self.canMaintainData() else { return }
      self.maintain(loc("Migrazione dei dati per %1$@…", profile.name), operation: .migrate(profile, candidates, self.state))
    }
  }
}

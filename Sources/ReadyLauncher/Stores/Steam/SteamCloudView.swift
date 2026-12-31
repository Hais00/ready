// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore

extension AppDelegate {
  @MainActor func showSteamCloud(game: Game, variant: GameVariant?, appID: UInt32, network: any ReadySteamSessionHandling) {
    let profile = state.activeProfile
    let store: GameCloudSyncStore?
    do {
      store = try variant.map {
        GameCloudSyncStore(root: paths.root, profile: profile, account: network.state.steamID,
          appID: appID, variantID: $0.id, linuxPrefix: try linuxCloudPrefix(game: game, variant: $0))
      }
    } catch { showError(error); return }
    beginPage(.utility)
    pageReopening = { [weak self] in
      MainActor.assumeIsolated { self?.showSteamCloud(game: game, variant: variant, appID: appID, network: network) }
    }
    pages.configureNavigation(title: loc("Steam Cloud"), tabs: [], selected: nil, onBack: { [weak self] in
      self?.showGameDetails(id: game.id)
    })
    let view = SteamCloudView(network: network, appID: appID, store: store) { [weak self, weak network] in
      guard let self, let network else { return false }
      return readySteamSessionIdentityEqual(self.steamNetwork, network) && self.state.activeProfile == profile &&
        self.pendingLaunch == nil && self.session?.running != true && !self.maintenanceInProgress && !self.gameCloudFinishing
    }
    view.onDisplayProjectionChanged = { [weak self] in self?.displayLibraryProbe?.scheduleLibraryRefresh() }
    let edition = store?.linuxEdition ?? variant.map { $0.platform == .windows ? "Windows" : "macOS" }
    let explanation = edition.map { loc("Collega i file locali della versione %1$@ per sincronizzarli all’avvio e all’uscita.", "\($0)") } ?? ""
    pages.present(title: LibraryEntryPresentation.title(game), message: explanation, content: view, actions: [],
      onCancel: { [weak view] in view?.stop() }) { _ in }
    view.load()
  }
}

@MainActor
private final class SteamCloudView: NSView, NSTableViewDataSource, NSTableViewDelegate, DisplaySelectableRows {
  private struct Save {
    let name: String
    let sha: String
    let size: Int64
    let modified: Date?

    init?(_ value: [String: Any]) {
      guard let name = value["name"] as? String, !name.isEmpty,
        let sha = value["sha"] as? String, let size = value["size"] as? Int64, size >= 0 else { return nil }
      self.name = name
      self.sha = sha
      self.size = size
      let timestamp = value["modified"] as? Double ?? 0
      modified = timestamp > 0 && timestamp <= 253_402_300_799 ? Date(timeIntervalSince1970: timestamp) : nil
    }

    var supported: Bool { SteamCloudLocal.isDigest(sha.lowercased()) && size <= 100_000_000 }

    var fileName: String? {
      guard let leaf = name.split(whereSeparator: { $0 == "/" || $0 == "\\" }).last.map(String.init),
        leaf != ".", leaf != "..", leaf.utf8.count <= 255 else { return nil }
      return leaf
    }

    var suggestedName: String {
      let leaf = fileName ?? ""
      let trimmed = leaf.trimmingCharacters(in: CharacterSet(charactersIn: ". "))
      return trimmed.isEmpty ? "salvataggio" : String(trimmed.prefix(96))
    }
  }

  private let network: any ReadySteamSessionHandling
  private let appID: UInt32
  private let generation: UUID
  private let account: String
  private let isCurrent: () -> Bool
  private let store: GameCloudSyncStore?
  private let scroll = NSScrollView()
  private let table = ReadyListTable()
  private let status = NSTextField(wrappingLabelWithString: "")
  private let download = ReadySocialButton(title: loc("Scarica…"))
  private let upload = ReadySocialButton(title: loc("Sostituisci nel cloud…"))
  private let refresh = ReadySocialButton(title: loc("Aggiorna"))
  private let previous = ReadySocialButton(title: loc("Indietro"))
  private let next = ReadySocialButton(title: loc("Avanti"))
  private let bind = ReadySocialButton(title: loc("Collega file locale…"))
  private let unbind = ReadySocialButton(title: loc("Scollega"))
  private let dateFormat: DateFormatter = {
    let formatter = DateFormatter()
    formatter.dateStyle = .medium
    formatter.timeStyle = .short
    return formatter
  }()
  private var files = [Save]() { didSet { listVersion = UUID() } }
  private var listVersion = UUID()
  var onDisplayProjectionChanged: (() -> Void)?
  private var bindings = [SteamCloudBinding]()
  private var offsets: [UInt32] = [0]
  private var nextOffset: UInt32?
  private var token: UUID?
  private var requestID: String?
  private weak var panel: NSWindow?
  private var stopped = false

  init(network: any ReadySteamSessionHandling, appID: UInt32, store: GameCloudSyncStore?, isCurrent: @escaping () -> Bool) {
    self.network = network
    self.appID = appID
    self.isCurrent = isCurrent
    self.store = store
    self.generation = network.generation
    self.account = network.state.steamID
    super.init(frame: NSRect(x: 0, y: 0, width: 820, height: 455))
    identifier = NSUserInterfaceItemIdentifier("game.steam-cloud")
    let columns = [("name", loc("File"), 260.0), ("modified", loc("Modificato"), 155.0), ("size", loc("Dimensione"), 92.0)]
    for (id, title, width) in columns {
      let column = NSTableColumn(identifier: NSUserInterfaceItemIdentifier(id))
      column.title = title
      column.minWidth = id == "name" ? 85 : width
      column.width = width
      column.resizingMask = id == "name" ? .autoresizingMask : .userResizingMask
      table.addTableColumn(column)
    }
    table.columnAutoresizingStyle = .firstColumnOnlyAutoresizingStyle
    table.autoresizingMask = .width
    table.dataSource = self
    table.delegate = self
    table.allowsMultipleSelection = false
    table.setAccessibilityLabel(loc("File di Steam Cloud"))
    scroll.documentView = table
    scroll.hasVerticalScroller = true
    scroll.hasHorizontalScroller = true
    status.font = .systemFont(ofSize: 13)
    status.textColor = ReadyControlStyle.note
    addSubview(status)
    addSubview(scroll)
    let actions: [(ReadySocialButton, Selector)] = [
      (download, #selector(chooseDownload)), (upload, #selector(chooseUpload)),
      (refresh, #selector(refreshList)), (previous, #selector(previousPage)), (next, #selector(nextPage)),
      (bind, #selector(chooseBinding)), (unbind, #selector(chooseBindingToRemove)),
    ]
    for (button, action) in actions {
      button.target = self
      button.action = action
      addSubview(button)
    }
    updateControls()
  }

  required init?(coder: NSCoder) { fatalError("init(coder:) is not supported") }
  override var isFlipped: Bool { true }

  override func layout() {
    super.layout()
    let width = bounds.width
    status.frame = NSRect(x: 0, y: 0, width: width, height: 47)
    scroll.frame = NSRect(x: 0, y: 50, width: width, height: max(75, bounds.height - 170))
    place([download, upload], at: scroll.frame.maxY + 8)
    place([refresh, previous, next], at: scroll.frame.maxY + 46)
    place([bind, unbind], at: scroll.frame.maxY + 84)
  }

  private func place(_ buttons: [NSButton], at y: CGFloat) {
    var x: CGFloat = 0
    for button in buttons {
      let width = min(max(0, bounds.width - x), max(78, button.intrinsicContentSize.width + 12))
      button.frame = NSRect(x: x, y: y, width: width, height: 32)
      x += width + 8
    }
  }

  func tableView(_ tableView: NSTableView, rowViewForRow row:Int) -> NSTableRowView? {
    MetalTableRowView()
  }
  func numberOfRows(in tableView: NSTableView) -> Int { files.count }

  var displayListContainer: NSView? { scroll }

  var displayList: (frame: CGRect, version: String, rows: [DisplayListRow], selected: Int, background: NSColor?)? {
    let rows = files.map { save in
      let linked = bindings.contains(where: { $0.name == save.name })
      let size = ByteCountFormatter.string(fromByteCount: save.size, countStyle: .file)
      let details = [save.modified.map { dateFormat.string(from: $0) }, linked ? loc("Sincronizzazione attiva") : nil]
        .compactMap { $0 }.joined(separator: " · ")
      return DisplayListRow(title: save.name, kind: .cloudSave, detail: details, badge: size)
    }
    return (convert(scroll.bounds, from: scroll), listVersion.uuidString, rows, table.selectedRow, .clear)
  }

  func selectDisplayRow(_ row: Int, version: String, activate: Bool) {
    guard version == listVersion.uuidString, files.indices.contains(row), connected else { return }
    table.selectRowIndexes(IndexSet(integer: row), byExtendingSelection: false)
    table.scrollRowToVisible(row)
    onDisplayProjectionChanged?()
  }

  func tableView(_ tableView: NSTableView, viewFor column: NSTableColumn?, row: Int) -> NSView? {
    guard let column, files.indices.contains(row) else { return nil }
    let save = files[row]
    let text: String
    switch column.identifier.rawValue {
    case "name":
      text = bindings.contains(where: { $0.name == save.name }) ? save.name + loc(" · sincronizzazione attiva") : save.name
    case "size": text = ByteCountFormatter.string(fromByteCount: save.size, countStyle: .file)
    default: text = save.modified.map { dateFormat.string(from: $0) } ?? "—"
    }
    let cell = NSTableCellView()
    let field = NSTextField(labelWithString: text)
    field.lineBreakMode = .byTruncatingMiddle
    field.toolTip = text
    field.translatesAutoresizingMaskIntoConstraints = false
    cell.addSubview(field)
    cell.textField = field
    NSLayoutConstraint.activate([
      field.leadingAnchor.constraint(equalTo: cell.leadingAnchor, constant: 5),
      field.trailingAnchor.constraint(equalTo: cell.trailingAnchor, constant: -5),
      field.centerYAnchor.constraint(equalTo: cell.centerYAnchor),
    ])
    return cell
  }

  func tableViewSelectionDidChange(_ notification: Notification) {
    updateControls()
    guard let selected, token == nil else { return }
    if selected.size > 100_000_000 {
      notice(loc("Il file supera il limite di 100 MB."))
    } else if selected.sha.isEmpty {
      notice(loc("Steam non ha fornito il checksum di questo file."))
    } else if let binding = bindings.first(where: { $0.name == selected.name }) {
      notice(loc("File associato: %1$@", "\(binding.localPath)"))
    } else {
      notice(loc("Collega un file locale per attivare la sincronizzazione automatica."))
    }
  }

  private var selected: Save? {
    let row = table.selectedRow
    return files.indices.contains(row) ? files[row] : nil
  }

  private var connected: Bool {
    !stopped && isCurrent() && network.generation == generation &&
      network.state.steamID == account && network.state.online
  }

  private func updateControls() {
    defer { onDisplayProjectionChanged?() }
    let idle = token == nil && panel == nil && connected
    download.isEnabled = idle && selected?.supported == true
    upload.isEnabled = download.isEnabled
    refresh.isEnabled = idle
    previous.isEnabled = idle && offsets.count > 1
    next.isEnabled = idle && nextOffset != nil
    bind.isEnabled = idle && store != nil && selected?.supported == true
    unbind.isEnabled = idle && !bindings.isEmpty
  }

  private func notice(_ message: String) {
    status.stringValue = message
    NSAccessibility.post(element: status, notification: .valueChanged)
    onDisplayProjectionChanged?()
  }

  func stop() {
    stopped = true
    token = nil
    if let requestID { network.cancel(requestID) }
    requestID = nil
    if let panel, let parent = panel.sheetParent { parent.endSheet(panel, returnCode: .cancel) }
    panel = nil
  }

  func load() {
    let error = reloadBindings()
    fetch(offsets: [0], resultMessage: error)
  }
  @objc private func refreshList() { load() }
  @objc private func previousPage() {
    guard offsets.count > 1 else { return }
    fetch(offsets: Array(offsets.dropLast()))
  }
  @objc private func nextPage() {
    guard let nextOffset else { return }
    fetch(offsets: offsets + [nextOffset])
  }

  private func reloadBindings() -> String? {
    do { bindings = try store?.load() ?? []; return nil }
    catch { return locError(GameCloudSyncFailure.invalidConfiguration) }
  }

  @objc private func chooseBinding() {
    guard connected, token == nil, panel == nil, let file = selected, let store, let window else { return }
    let open = NSOpenPanel()
    open.canChooseDirectories = true
    open.canChooseFiles = true
    open.allowsMultipleSelection = false
    open.title = loc("Collega il salvataggio locale")
    open.directoryURL = store.linuxDrive?.appendingPathComponent("users", isDirectory: true)
    open.message = loc("Scegli il file usato dal gioco. Se deve ancora esistere, scegli la cartella che lo conterrà.")
    open.prompt = loc("Collega")
    panel = open
    updateControls()
    open.beginSheetModal(for: window) { [weak self] result in
      guard let self else { return }
      self.panel = nil
      defer { self.updateControls() }
      guard result == .OK, let url = open.url, self.connected else { return }
      do {
        let isDirectory = try url.resourceValues(forKeys: [.isDirectoryKey]).isDirectory == true
        let target: URL
        if isDirectory {
          guard let name = file.fileName else {
            throw LauncherError.invalid(loc("Scegli un file locale per questo salvataggio."))
          }
          target = try SteamCloudLocal.target(url.appendingPathComponent(name))
        } else {
          target = try SteamCloudLocal.target(url)
        }
        try store.bind(name: file.name, to: target.path)
        self.bindingDidChange(loc("Sincronizzazione attiva per %1$@.", "\(target.path)"))
      } catch {
        self.notice(locError(error))
      }
    }
  }

  @objc private func chooseBindingToRemove() {
    guard connected, token == nil, panel == nil, !bindings.isEmpty, let window else { return }
    let names = bindings.map(\.name)
    let menu = NSPopUpButton(frame: NSRect(x: 0, y: 0, width: 440, height: 28))
    menu.addItems(withTitles: names)
    if let name = selected?.name, let index = names.firstIndex(of: name) { menu.selectItem(at: index) }
    let alert = NSAlert()
    alert.messageText = loc("Scollega un salvataggio")
    alert.informativeText = loc("Le copie locale e Steam Cloud restano disponibili.")
    alert.accessoryView = menu
    alert.addButton(withTitle: loc("Scollega"))
    alert.addButton(withTitle: loc("Annulla"))
    panel = alert.window
    updateControls()
    alert.beginSheetModal(for: window) { [weak self] result in
      guard let self else { return }
      self.panel = nil
      self.updateControls()
      guard result == .alertFirstButtonReturn, self.connected, names.indices.contains(menu.indexOfSelectedItem) else { return }
      self.removeBinding(named: names[menu.indexOfSelectedItem])
    }
  }

  private func removeBinding(named name: String) {
    guard let store else { return }
    do {
      try store.bind(name: name, to: nil)
      bindingDidChange(loc("Associazione rimossa."))
    } catch { notice(locError(error)) }
  }

  private func bindingDidChange(_ message: String) {
    let row = table.selectedRow
    let error = reloadBindings()
    table.reloadData()
    if files.indices.contains(row) { table.selectRowIndexes(IndexSet(integer: row), byExtendingSelection: false) }
    notice(error ?? message)
    updateControls()
  }

  private func fetch(offsets: [UInt32], resultMessage: String? = nil) {
    guard let offset = offsets.last else { return }
    request("cloud_list", options: ["offset": offset], pendingMessage: loc("Caricamento dei salvataggi…"),
      confirmedMessage: resultMessage) { [weak self] result in
      guard let self, let rows = result["files"] as? [[String: Any]] else { return }
      self.offsets = offsets
      self.nextOffset = result["nextOffset"] as? UInt32
      self.files = rows.compactMap(Save.init)
      self.table.deselectAll(nil)
      self.table.reloadData()
      self.scroll.contentView.scroll(to: .zero)
      self.notice(resultMessage ?? (self.files.isEmpty && self.nextOffset == nil
        ? loc("Nessun salvataggio disponibile su Steam Cloud.")
        : loc("Seleziona un file. I trasferimenti si applicano al file scelto.")))
    }
  }

  @objc private func chooseDownload() {
    guard let file = selected, file.supported else { return }
    chooseDestination(name: file.suggestedName, title: loc("Scarica da Steam Cloud"),
      message: loc("Scegli un nome di file nuovo per salvare una copia locale.")) { [weak self] destination in
      self?.transfer("cloud_download", file: file, paths: ["destination": destination.path],
        pending: loc("Download da Steam Cloud…"))
    }
  }

  @objc private func chooseUpload() {
    guard connected, token == nil, panel == nil, let file = selected, file.supported, let window else { return }
    let open = NSOpenPanel()
    open.canChooseDirectories = false
    open.allowsMultipleSelection = false
    open.resolvesAliases = true
    open.title = loc("Scegli il salvataggio locale")
    open.message = loc("Il file scelto sostituirà %1$@ su Steam Cloud.", "\(file.name)")
    open.prompt = loc("Continua")
    panel = open
    updateControls()
    open.beginSheetModal(for: window) { [weak self] response in
      guard let self else { return }
      self.panel = nil
      self.updateControls()
      guard response == .OK, let source = open.url, self.connected else { return }
      guard (try? source.resourceValues(forKeys: [.isRegularFileKey]).isRegularFile) == true else {
        self.notice(loc("Scegli un file di salvataggio regolare."))
        return
      }
      self.chooseDestination(name: "backup-" + file.suggestedName, title: loc("Backup e sostituzione"),
        message: loc("Ready salverà qui la copia del cloud prima di caricare il file locale."),
        prompt: loc("Salva backup e carica")) { [weak self] backup in
        self?.transfer("cloud_upload", file: file, paths: ["source": source.path, "backup": backup.path],
          pending: loc("Backup e caricamento su Steam Cloud…"))
      }
    }
  }

  private func chooseDestination(name: String, title: String, message: String, prompt: String = loc("Scarica"),
    completion: @escaping (URL) -> Void) {
    guard connected, token == nil, panel == nil, let window else { return }
    let save = NSSavePanel()
    save.title = title
    save.message = message
    save.prompt = prompt
    save.nameFieldStringValue = name
    save.canCreateDirectories = true
    panel = save
    updateControls()
    save.beginSheetModal(for: window) { [weak self] response in
      guard let self else { return }
      self.panel = nil
      self.updateControls()
      guard response == .OK, let url = save.url, self.connected else { return }
      completion(url)
    }
  }

  private func transfer(_ operation: String, file: Save, paths: [String: String], pending: String) {
    var options: [String: Any] = paths
    options["offset"] = offsets.last ?? 0
    options["name"] = file.name
    options["sha"] = file.sha
    request(operation, options: options, pendingMessage: pending) { [weak self] result in
      guard let self else { return }
      switch result["status"] as? String {
      case "downloaded": self.notice(loc("Copia scaricata."))
      case "uploaded": self.fetch(offsets: [0], resultMessage: loc("Salvataggio caricato. La copia precedente è stata salvata."))
      case "identical": self.notice(loc("Il salvataggio locale e quello sul cloud coincidono."))
      default: self.notice(loc("Steam Cloud ha restituito una risposta non valida."))
      }
    }
  }

  private func request(_ operation: String, options: [String: Any], pendingMessage: String, confirmedMessage: String? = nil,
    completion: @escaping ([String: Any]) -> Void) {
    guard connected, token == nil else {
      notice(loc("La sessione Steam è cambiata. Riapri Steam Cloud dalla scheda del gioco."))
      updateControls()
      return
    }
    let identifier = UUID()
    token = identifier
    var payload = options
    payload["gameID"] = String(appID)
    payload["steamID"] = account
    notice(confirmedMessage ?? pendingMessage)
    updateControls()
    let id = network.request(operation, options: ["options": payload]) { [weak self] event in
      guard let self, self.token == identifier else { return }
      self.token = nil
      self.requestID = nil
      defer { self.updateControls() }
      guard self.connected else {
        self.notice(loc("La sessione Steam è cambiata. Riapri Steam Cloud dalla scheda del gioco."))
        return
      }
      if let result = event["cloud"] as? [String: Any] {
        completion(result)
      } else {
        let error = Self.errorMessage(event["code"] as? String, uploading: operation == "cloud_upload")
        self.notice(confirmedMessage.map { $0 + " " + error } ?? error)
      }
    }
    if token == identifier { requestID = id }
  }

  private static func errorMessage(_ code: String?, uploading: Bool) -> String {
    switch code {
    case "cloud_account_changed", "cloud_session_changed": return loc("La sessione Steam è cambiata. Riapri Steam Cloud dalla scheda del gioco.")
    case "cloud_version_changed": return loc("Il salvataggio sul cloud è cambiato. Aggiorna l’elenco e controlla la nuova versione.")
    case "cloud_destination_exists": return loc("Esiste già un file con quel nome. Scegli una nuova destinazione.")
    case "cloud_local_changed": return loc("Il file locale è cambiato durante la lettura. Chiudi il gioco e riprova.")
    case "cloud_local_file": return loc("Impossibile leggere o salvare il file nella posizione scelta.")
    case "cloud_integrity": return loc("La dimensione o il checksum del file non corrisponde. Riprova dopo aver aggiornato l’elenco.")
    case "cloud_file_too_large": return loc("Il file supera il limite di 100 MB.")
    case "cloud_busy": return loc("È già in corso un caricamento su Steam Cloud.")
    case "cloud_upload_unconfirmed", "timeout", "cancelled", "network_error", "cloud_transfer_failed":
      return uploading
        ? loc("Caricamento non confermato. Aggiorna l’elenco e controlla il salvataggio prima di riprovare.")
        : loc("Trasferimento non completato. Verifica la connessione e riprova.")
    case "unsupported_operation": return loc("Aggiorna il componente Steam di Ready per usare Steam Cloud.")
    default: return loc("Steam Cloud non è disponibile per questo gioco o account.")
    }
  }
}

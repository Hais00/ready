// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore

@MainActor
final class ReadySocialListRowView: MetalTableRowView {
  override func drawBackground(in dirtyRect: NSRect) {
    NSColor.white.withAlphaComponent(0.13).setFill()
    NSRect(x: 0, y: bounds.maxY - 1, width: bounds.width, height: 1).fill()
  }
}

private final class ReadyRequestTableCell: NSTableCellView {
  let avatar = ReadySocialAvatarView()
  let nameLabel = NSTextField(labelWithString: "")
  let detailLabel = NSTextField(labelWithString: "")
  override var isFlipped: Bool { true }

  override init(frame: NSRect) {
    super.init(frame: frame)
    wantsLayer = true

    nameLabel.font = .systemFont(ofSize: 15, weight: .semibold)
    nameLabel.textColor = .white
    nameLabel.maximumNumberOfLines = 1
    nameLabel.lineBreakMode = .byTruncatingTail
    addSubview(nameLabel)

    detailLabel.font = .systemFont(ofSize: 12, weight: .regular)
    detailLabel.textColor = .white.withAlphaComponent(0.71)
    detailLabel.maximumNumberOfLines = 1
    detailLabel.lineBreakMode = .byTruncatingTail
    addSubview(detailLabel)

    addSubview(avatar)
    textField = nameLabel
  }

  required init?(coder: NSCoder) { fatalError("init(coder:) not implemented") }

  func configure(friend: SteamFriendState, isIncoming: Bool) {
    let baseName = friend.displayName.isEmpty ? friend.id : friend.displayName
    nameLabel.stringValue = baseName

    let storeTag = friend.store.title
    detailLabel.stringValue = isIncoming ? loc("[%1$@] Richiesta ricevuta", storeTag) : loc("[%1$@] Richiesta inviata", storeTag)
    toolTip = baseName

    avatar.initial = baseName.trimmingCharacters(in: .whitespacesAndNewlines).first.map { String($0).uppercased() } ?? "?"

    needsLayout = true
  }

  override func layout() {
    super.layout()
    let h = bounds.height
    let w = bounds.width
    let avatarSize: CGFloat = 38

    avatar.frame = NSRect(x: 12, y: (h - avatarSize) / 2, width: avatarSize, height: avatarSize)

    let textW = max(0, w - 70)
    nameLabel.frame = NSRect(x: 58, y: (h / 2) - 19, width: textW, height: 21)
    detailLabel.frame = NSRect(x: 58, y: (h / 2) + 2, width: textW, height: 16)
  }
}

// MARK: - Dedicated Requests View
@MainActor
final class ReadyRequestsView: NSView, ReadyDialogContentSizing, ReadyPageTransparentContent, ReadyPageViewportFillingContent, NSTableViewDataSource, NSTableViewDelegate, DisplaySelectableRows {
  nonisolated var maximumViewportHeight: CGFloat { 1600 }
  nonisolated var minimumPageHeight: CGFloat { 270 }

  let steamModel: ReadySocialCoordinator?
  let epicModel: ReadySocialCoordinator?
  var onDisplayProjectionChanged: (() -> Void)?

  private let receivedTabButton = PopupButton(title: loc("Ricevute (%1$@)", "0"), style: .primary)
  private let sentTabButton = PopupButton(title: loc("Inviate (%1$@)", "0"), style: .normal)
  private let table = ReadyListTable()
  private let scroll = NSScrollView()
  private let emptyLabel = NSTextField(wrappingLabelWithString: "")
  private let note = NSTextField(wrappingLabelWithString: "")
  private let accept = PopupButton(title: loc("Accetta"), style: .primary)
  private let decline = PopupButton(title: loc("Rifiuta"), style: .destructive)
  private let retract = PopupButton(title: loc("Annulla richiesta"), style: .destructive)
  private var listVersion = UUID()

  private var selectedSegment: Int = 0 // 0: Ricevute, 1: Inviate
  private var receivedRequests: [SteamFriendState] = []
  private var sentRequests: [SteamFriendState] = []

  init(steamModel: ReadySocialCoordinator?, epicModel: ReadySocialCoordinator? = nil) {
    self.steamModel = steamModel
    self.epicModel = epicModel
    super.init(frame: NSRect(x: 0, y: 0, width: 920, height: 530))
    wantsLayer = true

    receivedTabButton.target = self
    receivedTabButton.action = #selector(selectReceived)
    addSubview(receivedTabButton)

    sentTabButton.target = self
    sentTabButton.action = #selector(selectSent)
    addSubview(sentTabButton)

    let col = NSTableColumn(identifier: NSUserInterfaceItemIdentifier("requestRow"))
    table.addTableColumn(col)
    table.headerView = nil
    table.style = .plain
    table.rowHeight = 60
    table.backgroundColor = .clear
    table.selectionHighlightStyle = .regular
    table.columnAutoresizingStyle = .firstColumnOnlyAutoresizingStyle
    table.dataSource = self
    table.delegate = self

    scroll.documentView = table
    scroll.hasVerticalScroller = true
    scroll.hasHorizontalScroller = false
    scroll.horizontalScroller = nil
    scroll.autohidesScrollers = true
    scroll.horizontalScrollElasticity = .none
    scroll.drawsBackground = false
    addSubview(scroll)

    emptyLabel.font = .systemFont(ofSize: 18, weight: .medium)
    emptyLabel.textColor = .white
    emptyLabel.alignment = .center
    emptyLabel.isHidden = true
    addSubview(emptyLabel)
    for (button, action) in [(accept, #selector(acceptSelected)), (decline, #selector(declineSelected)), (retract, #selector(retractSelected))] {
      button.target = self
      button.action = action
      addSubview(button)
    }

    note.textColor = .white.withAlphaComponent(0.76)
    note.font = .systemFont(ofSize: 13)
    note.maximumNumberOfLines = 3
    addSubview(note)

    update()
  }

  required init?(coder: NSCoder) { fatalError("init(coder:) not implemented") }
  override var isFlipped: Bool { true }

  override func layout() {
    super.layout()
    let width = bounds.width
    let gap: CGFloat = 10
    let buttonHeight: CGFloat = 36

    let tabWidth = min(max(0, (width - gap) / 2), max(132,
      ceil(max(receivedTabButton.intrinsicContentSize.width, sentTabButton.intrinsicContentSize.width)) + 24))
    receivedTabButton.frame = NSRect(x: 0, y: 0, width: tabWidth, height: buttonHeight)
    sentTabButton.frame = NSRect(x: tabWidth + gap, y: 0, width: tabWidth, height: buttonHeight)

    let noteHeight = note.isHidden ? 0 : ceil(note.sizeThatFits(NSSize(width: width, height: 64)).height)
    let noteY = bounds.height - noteHeight
    note.frame = NSRect(x: 0, y: noteY, width: width, height: noteHeight)

    let actionsY = noteY - (note.isHidden ? 0 : 10) - buttonHeight
    let actionWidth = min(max(0, (width - gap) / 2), max(105,
      ceil(max(accept.intrinsicContentSize.width, decline.intrinsicContentSize.width)) + 24))
    accept.frame = NSRect(x: 0, y: actionsY, width: actionWidth, height: buttonHeight)
    decline.frame = NSRect(x: actionWidth + gap, y: actionsY, width: actionWidth, height: buttonHeight)
    retract.frame = NSRect(x: 0, y: actionsY, width: min(width, max(154, ceil(retract.intrinsicContentSize.width) + 24)), height: buttonHeight)

    let listY: CGFloat = 52
    scroll.frame = NSRect(x: 0, y: listY, width: width, height: max(0, actionsY - listY - 14))
    table.tableColumns.first?.width = scroll.contentSize.width
    let emptyWidth = min(520, width)
    let emptyHeight = ceil(emptyLabel.sizeThatFits(NSSize(width: emptyWidth, height: 100)).height)
    emptyLabel.frame = NSRect(x: (width - emptyWidth) / 2,
      y: scroll.frame.midY - emptyHeight / 2, width: emptyWidth, height: emptyHeight)
  }

  private var activeRows: [SteamFriendState] { selectedSegment == 0 ? receivedRequests : sentRequests }
  private var selectedRequest: SteamFriendState? {
    activeRows.indices.contains(table.selectedRow) ? activeRows[table.selectedRow] : nil
  }

  func update() {
    let previousRows = activeRows
    let selected = selectedRequest
    let steamFriends = steamModel?.network.state.friends ?? []
    let epicFriends = epicModel?.network.state.friends ?? []
    let all = steamFriends + epicFriends

    receivedRequests = all.filter { $0.relationship == "RequestRecipient" }
      .sorted { ($0.displayName.isEmpty ? $0.id : $0.displayName).localizedCaseInsensitiveCompare($1.displayName.isEmpty ? $1.id : $1.displayName) == .orderedAscending }

    sentRequests = all.filter { $0.relationship == "RequestInitiator" }
      .sorted { ($0.displayName.isEmpty ? $0.id : $0.displayName).localizedCaseInsensitiveCompare($1.displayName.isEmpty ? $1.id : $1.displayName) == .orderedAscending }

    receivedTabButton.title = loc("Ricevute (%1$@)", "\(receivedRequests.count)")
    sentTabButton.title = loc("Inviate (%1$@)", "\(sentRequests.count)")

    receivedTabButton.buttonStyle = (selectedSegment == 0) ? .primary : .normal
    sentTabButton.buttonStyle = (selectedSegment == 1) ? .primary : .normal

    let activeList = (selectedSegment == 0) ? receivedRequests : sentRequests
    emptyLabel.isHidden = !activeList.isEmpty
    emptyLabel.stringValue = (selectedSegment == 0) ? loc("Nessuna richiesta di amicizia ricevuta in attesa.") : loc("Nessuna richiesta di amicizia inviata in attesa.")
    scroll.isHidden = activeList.isEmpty

    if previousRows != activeRows { listVersion = UUID() }
    table.reloadData()
    if let selected, let index = activeRows.firstIndex(where: { $0.id == selected.id && $0.store == selected.store }) {
      table.selectRowIndexes(IndexSet(integer: index), byExtendingSelection: false)
    } else {
      table.deselectAll(nil)
    }
    updateActions()

    updateNote()

    needsLayout = true
    onDisplayProjectionChanged?()
  }

  @objc private func selectReceived() {
    switchSegment(0)
  }

  @objc private func selectSent() {
    switchSegment(1)
  }

  private func switchSegment(_ value: Int) {
    guard selectedSegment != value else { return }
    table.deselectAll(nil)
    selectedSegment = value
    listVersion = UUID()
    update()
  }

  var displayListContainer: NSView? { scroll }
  var displayList: (frame: CGRect, version: String, rows: [DisplayListRow], selected: Int, background: NSColor?)? {
    guard !activeRows.isEmpty else { return nil }
    let rows = activeRows.map { friend in
      DisplayListRow(title: friend.displayName.isEmpty ? friend.id : friend.displayName, kind: .contact,
        detail: friend.store.title, icon: PlatformLogos.icon(for: friend.store))
    }
    return (convert(scroll.bounds, from: scroll), listVersion.uuidString, rows, table.selectedRow, .clear)
  }
  func selectDisplayRow(_ row: Int, version: String, activate: Bool) {
    guard version == listVersion.uuidString, activeRows.indices.contains(row) else { return }
    table.selectRowIndexes(IndexSet(integer: row), byExtendingSelection: false)
    table.scrollRowToVisible(row)
    onDisplayProjectionChanged?()
  }
  func tableViewSelectionDidChange(_ notification: Notification) {
    updateActions()
    updateNote()
    onDisplayProjectionChanged?()
  }
  private func updateActions() {
    let model = selectedRequest.flatMap { $0.store == .epic ? epicModel : steamModel }
    let online = model?.network.state.online == true
    accept.isHidden = selectedSegment != 0
    decline.isHidden = selectedSegment != 0
    retract.isHidden = selectedSegment == 0
    accept.isEnabled = online
    decline.isEnabled = online
    retract.isEnabled = online
  }
  private func updateNote() {
    var notices: [String] = []
    if let notice = steamModel?.notice, !notice.isEmpty { notices.append("Steam: \(notice)") }
    if let notice = epicModel?.notice, !notice.isEmpty { notices.append("Epic: \(notice)") }
    if notices.isEmpty {
      if let request = selectedRequest {
        let model = request.store == .epic ? epicModel : steamModel
        if model?.network.state.online != true {
          notices.append(loc("%1$@ non è connesso. Riconnettiti per continuare.", request.store.title))
        }
      } else if steamModel?.network.state.online != true && epicModel?.network.state.online != true {
        notices.append(loc("Accedi allo store"))
      }
    }
    note.stringValue = notices.joined(separator: " · ")
    note.toolTip = note.stringValue
    note.isHidden = notices.isEmpty
    needsLayout = true
  }

  private func actOnSelected(_ operation: String) {
    guard let friend = selectedRequest else { return }
    let coordinator = friend.store == .epic ? epicModel : steamModel
    coordinator?.friendAction(operation, friend: friend.id)
  }
  @objc private func acceptSelected() { if accept.isEnabled { actOnSelected("accept_friend_request") } }
  @objc private func declineSelected() { if decline.isEnabled { actOnSelected("decline_friend_request") } }
  @objc private func retractSelected() { if retract.isEnabled { actOnSelected("remove_friend") } }

  // MARK: - NSTableView DataSource & Delegate
  func numberOfRows(in tableView: NSTableView) -> Int {
    selectedSegment == 0 ? receivedRequests.count : sentRequests.count
  }

  func tableView(_ tableView: NSTableView, rowViewForRow row: Int) -> NSTableRowView? {
    ReadySocialListRowView()
  }

  func tableView(_ tableView: NSTableView, viewFor tableColumn: NSTableColumn?, row: Int) -> NSView? {
    let list = selectedSegment == 0 ? receivedRequests : sentRequests
    guard list.indices.contains(row) else { return nil }
    let friend = list[row]
    let isIncoming = selectedSegment == 0

    let id = NSUserInterfaceItemIdentifier("requestCellRow")
    let cell = (tableView.makeView(withIdentifier: id, owner: self) as? ReadyRequestTableCell)
      ?? ReadyRequestTableCell(frame: NSRect(x: 0, y: 0, width: tableView.bounds.width, height: tableView.rowHeight))
    cell.identifier = id
    cell.configure(friend: friend, isIncoming: isIncoming)

    return cell
  }
}

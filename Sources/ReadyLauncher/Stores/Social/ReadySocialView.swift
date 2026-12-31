// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore

final class FlippedSocialPaneView: NSView {
  override var isFlipped: Bool { true }
}

@MainActor final class ReadySocialView: NSView, ReadyDialogContentSizing, @preconcurrency ReadyPageViewportFillingContent, NSTableViewDataSource, NSTableViewDelegate, NSTextFieldDelegate, DisplaySelectableRows {
  static let chatDraftIdentifier = NSUserInterfaceItemIdentifier("ready.social.chat-draft")
  nonisolated var maximumViewportHeight: CGFloat { 1600 }
  var minimumPageHeight: CGFloat { bounds.width < 630 ? 720 : 360 }
  let steamModel: ReadySocialCoordinator?
  let epicModel: ReadySocialCoordinator?
  var onRequests: (() -> Void)?
  var onAddFriend: (() -> Void)?
  var onOpenSettingsAccounts: (() -> Void)?
  var onDisplayProjectionChanged: (() -> Void)?
  var titleForApp: (UInt32) -> String = { loc("Gioco %1$@", "\($0)") }
  var avatarForFriend: (SteamFriendState) -> NSImage? = { _ in nil } {
    didSet {
      refreshAssets()
    }
  }

  private let placeholder = FlippedSocialPaneView()
  private let emptyIcon = NSImageView()
  private let emptyTitle = NSTextField(labelWithString:"")
  private let emptyDetail = NSTextField(wrappingLabelWithString:"")
  private let emptyAction = PopupButton(title:"")
  private var emptyActionHandler: (() -> Void)?
  private let refreshButton = SocialTabButton("refresh", "↻")
  private let peerMenu = MetalDropdownButton()
  private var peerActions: [String] = []
  private var menuFriend: String?
  private(set) var recipientRevision = UUID()

  // Vertical divider between friends list and details
  private let divider = NSView()

  // Left pane: Friends list & filter (no outer card box)
  private let friendsCard = FlippedSocialPaneView()
  private let filterCaption = NSTextField(labelWithString: loc("Amici"))
  private let filter = MetalDropdownButton()
  private let table = ReadyListTable()
  private let friendsScroll = NSScrollView()

  // Right pane: Chat & details (no outer card box)
  private let chatCard = FlippedSocialPaneView()
  private let headerDivider = NSView()
  private let peerAvatar = ReadySocialAvatarView()
  private let peerName = NSTextField(labelWithString:"")
  private let peerActivity = NSTextField(labelWithString: "")
  private let chatView = ReadyMetalChatView()
  private let preview = NSImageView()
  private let previewImages = ChatImageLoader()
  private var previewURL: URL?

  private func updatePreview() {
    let url = draft.isHidden ? nil : ReadyChatImage.parse(draft.stringValue)?.url
    if url != previewURL {
      previewURL = url
      previewImages.reset()
      if let url { previewImages.request(url) }
    }
    preview.image = url.flatMap { previewImages.cached($0) }
    preview.isHidden = preview.image == nil
    needsLayout = true
  }
  private let draft = SocialInputField()
  private let activityNotice = NSTextField(wrappingLabelWithString: "")

  // Reusable buttons
  private var buttons = [String: PopupButton]()
  private var rows = [SocialListRow]()
  private var displayRosterRevision = UUID()
  private var cachedFriends = [SteamFriendState]()
  private var selectedKey: String? // "store:friendID"
  private var rowUnread = [Int]()
  private var lastFilterIndex: Int = 0
  private var updatingSelection = false
  private var armed: (String, String, Date)?

  var selectedFriendID: String? {
    selectedFriend()?.id
  }

  init(steamModel: ReadySocialCoordinator?, epicModel: ReadySocialCoordinator? = nil) {
    self.steamModel = steamModel
    self.epicModel = epicModel
    super.init(frame: NSRect(x: 0, y: 0, width: 1080, height: 720))
    wantsLayer = true

    // Setup divider
    divider.wantsLayer = true
    divider.layer?.backgroundColor = NSColor(white: 1.0, alpha: 0.12).cgColor
    addSubview(divider)

    // Setup left pane
    addSubview(friendsCard)

    filterCaption.font = .systemFont(ofSize: 19, weight: .semibold)
    filterCaption.textColor = .white
    filterCaption.lineBreakMode = .byTruncatingTail
    filter.setAccessibilityLabel(loc("Filtro"))
    filter.identifier = .init("social.filter")
    refreshButton.font = .systemFont(ofSize:22, weight:.medium)
    refreshButton.setAccessibilityLabel(loc("Aggiorna"))
    refreshButton.toolTip = loc("Aggiorna")
    refreshButton.invoke = { [weak self] in self?.refresh() }
    friendsCard.addSubview(refreshButton)
    friendsCard.addSubview(filterCaption)

    filter.addItems(withTitles: [loc("Tutti"), loc("Online"), loc("In gioco"), loc("Assenti"), loc("Offline"), loc("Bloccati"), Store.epic.title])
    filter.target = self
    filter.action = #selector(changeFilter)
    friendsCard.addSubview(filter)

    let column = NSTableColumn(identifier: NSUserInterfaceItemIdentifier("friend"))
    column.title = loc("Amici")
    column.resizingMask = .autoresizingMask
    table.addTableColumn(column)
    table.headerView = nil
    table.style = .plain
    table.rowHeight = 64
    table.intercellSpacing = .zero
    table.identifier = .init("social.friends")
    table.setAccessibilityLabel(loc("Amici"))
    table.backgroundColor = .clear
    table.selectionHighlightStyle = .regular
    table.columnAutoresizingStyle = .firstColumnOnlyAutoresizingStyle
    table.autoresizingMask = [.width]
    table.dataSource = self
    table.delegate = self
    table.target = self
    table.doubleAction = #selector(openConversation(_:))

    friendsScroll.documentView = table
    friendsScroll.hasVerticalScroller = false
    friendsScroll.verticalScroller = nil
    friendsScroll.hasHorizontalScroller = false
    friendsScroll.horizontalScroller = nil
    friendsScroll.autohidesScrollers = true
    friendsScroll.horizontalScrollElasticity = .none
    friendsScroll.verticalScrollElasticity = .automatic
    friendsScroll.drawsBackground = false
    friendsScroll.contentView.postsBoundsChangedNotifications = true
    NotificationCenter.default.addObserver(
      self,
      selector: #selector(handleScrollNotification),
      name: NSView.boundsDidChangeNotification,
      object: friendsScroll.contentView
    )
    friendsCard.addSubview(friendsScroll)

    // Setup right pane
    addSubview(chatCard)

    peerAvatar.isHidden = true
    chatCard.addSubview(peerAvatar)

    peerName.font = .systemFont(ofSize:20,weight:.semibold)
    peerName.textColor = .white
    peerName.lineBreakMode = .byTruncatingTail
    peerName.identifier = .init("social.peer")
    peerAvatar.identifier = .init("social.peer.avatar")
    chatCard.addSubview(peerName)
    peerMenu.menuCaption = loc("Opzioni")
    peerMenu.setAccessibilityLabel(loc("Opzioni"))
    peerMenu.identifier = .init("social.options")
    peerMenu.onSelect = { [weak self] i in self?.performPeerAction(i) }
    chatCard.addSubview(peerMenu)
    peerActivity.font = .systemFont(ofSize:13,weight:.medium)
    peerActivity.textColor = NSColor(white:1,alpha:0.72)
    peerActivity.identifier = .init("social.activity")
    peerActivity.alignment = .left
    peerActivity.isEditable = false
    peerActivity.isSelectable = false
    peerActivity.backgroundColor = .clear
    peerActivity.maximumNumberOfLines = 1
    peerActivity.lineBreakMode = .byTruncatingTail
    peerActivity.isHidden = true
    chatCard.addSubview(peerActivity)

    headerDivider.wantsLayer = true
    headerDivider.layer?.backgroundColor = NSColor(white: 1.0, alpha: 0.08).cgColor
    chatCard.addSubview(headerDivider)

    chatCard.addSubview(chatView)
    preview.isHidden = true
    preview.identifier = .init("social.chat.preview")
    preview.imageScaling = .scaleProportionallyUpOrDown
    chatCard.addSubview(preview)
    previewImages.onChange = { [weak self] in self?.updatePreview() }
    chatView.onDisplayProjectionChanged = { [weak self] in self?.onDisplayProjectionChanged?() }
    activityNotice.font = .systemFont(ofSize: 13)
    activityNotice.textColor = ReadyControlStyle.note
    activityNotice.isSelectable = false
    chatCard.addSubview(activityNotice)

    draft.font = .systemFont(ofSize: 15)
    draft.layer?.cornerRadius = 13
    draft.setAccessibilityLabel(loc("Scrivi un messaggio…"))
    draft.identifier = Self.chatDraftIdentifier
    draft.placeholderString = loc("Scrivi un messaggio…")
    draft.delegate = self
    draft.target = self
    draft.action = #selector(send)
    chatCard.addSubview(draft)

    let commands: [(String,String,Selector)] = [
      ("send", loc("Invia"), #selector(send)),
      ("accept", loc("Accetta richiesta"), #selector(acceptFriend)),
      ("decline", loc("Rifiuta"), #selector(declineFriend)),
      ("invite", loc("Invita al gioco"), #selector(inviteToGame))
    ]
    for (key, title, action) in commands {
      let button = PopupButton(title:title, style:key == "decline" ? .normal : .primary, target:self, action:action)
      button.identifier = .init("social." + key)
      buttons[key] = button
      chatCard.addSubview(button)
    }
    emptyIcon.imageScaling = .scaleProportionallyUpOrDown
    emptyIcon.contentTintColor = .white
    emptyTitle.font = .systemFont(ofSize:23,weight:.semibold)
    emptyTitle.textColor = .white
    emptyTitle.alignment = .center
    emptyTitle.lineBreakMode = .byTruncatingTail
    emptyDetail.font = .systemFont(ofSize:15)
    emptyDetail.textColor = NSColor(white:1,alpha:0.72)
    emptyDetail.alignment = .center
    emptyAction.buttonStyle = .primary
    emptyAction.identifier = .init("social.empty.action")
    emptyAction.target = self
    emptyAction.action = #selector(activatePlaceholder)
    [emptyIcon,emptyTitle,emptyDetail,emptyAction].forEach(placeholder.addSubview)
    addSubview(placeholder)
    update()
  }

  required init?(coder: NSCoder) { fatalError("init(coder:) not supported") }
  override var isFlipped: Bool { true }

  func selectedFriend() -> SteamFriendState? {
    guard let selectedKey else { return nil }
    for row in rows {
      if case .friend(let f) = row, "\(f.store.rawValue):\(f.id)" == selectedKey {
        return f
      }
    }
    return nil
  }

  func rowIndex(forFriendKey key: String) -> Int? {
    rows.firstIndex { row in
      if case .friend(let f) = row {
        return "\(f.store.rawValue):\(f.id)" == key
      }
      return false
    }
  }

  func coordinator(for friend: SteamFriendState) -> ReadySocialCoordinator? {
    friend.store == .epic ? epicModel : steamModel
  }

  func activeCoordinator() -> ReadySocialCoordinator? {
    selectedFriend().flatMap { coordinator(for: $0) }
  }

  /// Keep navigation inside the selected pane. On entry the first
  /// directional press selects a person without activating a chat command.
  func focusFromHeader() -> NSView {
    if !placeholder.isHidden { return emptyAction }
    if table.selectedRow < 0, let index = rows.indices.first(where:{ tableView(table,shouldSelectRow:$0) }) {
      table.selectRowIndexes(IndexSet(integer:index), byExtendingSelection:false)
      table.scrollRowToVisible(index)
    }
    return table
  }

  func focusTarget(from view: NSView, action: ControllerNavigation.Action, currentTab:NSView?) -> NSView? {
    if view === table {
      switch action {
      case .activate, .move(.right):
        if table.selectedRow < 0 { return focusFromHeader() }
        if draft.isEnabled { return draft }
        return peerMenu.isEnabled ? peerMenu.focusableControl : filter.focusableControl
      case .move(.left): return filter.focusableControl
      case .move(.up):
        let before = 0..<max(0,table.selectedRow)
        return before.contains(where:{ tableView(table,shouldSelectRow:$0) }) ? nil : filter.focusableControl
      default: return nil
      }
    }
    if view === filter.focusableControl || view === refreshButton {
      switch action {
      case .move(.down): return focusFromHeader()
      case .move(.up): return currentTab
      case .move(.left): return filter.focusableControl
      case .move(.right): return refreshButton
      default: return nil
      }
    }
    if view === peerMenu.focusableControl {
      if action == .move(.left) { return table }
      if action == .move(.up) { return currentTab }
      if action == .move(.down), draft.isEnabled { return draft }
    }
    if view === draft {
      if action == .move(.left) { return table }
      if action == .move(.up) { return peerMenu.focusableControl }
    }
    if view === emptyAction, action == .move(.up) { return currentTab }
    return nil
  }

  override func layout() {
    super.layout()
    let w = bounds.width, h = bounds.height
    let stacked = w < 630
    let gutter: CGFloat = stacked ? 0 : min(42,max(23,round(w*0.032)))
    let left = stacked ? w : min(424,max(265,round(w*0.31)))
    let rosterHeight = stacked ? min(300,h*0.42) : h
    friendsCard.frame = CGRect(x:0,y:0,width:left,height:rosterHeight)
    let rightX = stacked ? 0 : left + 2*gutter
    let rightY = stacked ? rosterHeight + 20 : 0
    chatCard.frame = CGRect(x:rightX, y:rightY, width:max(0,w-rightX), height:max(0,h-rightY))
    divider.frame = stacked ? CGRect(x:0,y:rosterHeight+8,width:w,height:1)
      : CGRect(x:left+gutter, y:0, width:1, height:h)

    let menuWidth = min(158,max(110,round(left*0.46)))
    refreshButton.frame = CGRect(x:left-36,y:6,width:36,height:36)
    filter.frame = CGRect(x:max(0,left-44-menuWidth),y:7,width:menuWidth,height:34)
    filterCaption.frame = CGRect(x:0,y:11,width:max(0,filter.frame.minX-5),height:27)
    friendsScroll.frame = CGRect(x:0,y:57,width:left,height:max(0,rosterHeight-57))
    let colW = max(1,friendsScroll.contentSize.width)
    if table.frame.width != colW { table.frame.size.width = colW }
    table.tableColumns.first?.width = colW
    table.sizeLastColumnToFit()
    layoutChat()
    if !placeholder.isHidden {
      let host = friendsCard.isHidden ? bounds : chatCard.frame
      let width = min(520,host.width)
      placeholder.frame = CGRect(x:host.midX-width/2, y:host.midY-104, width:width,height:208)
      emptyIcon.frame = CGRect(x:width/2-29,y:0,width:58,height:55)
      emptyTitle.frame = CGRect(x:0,y:71,width:width,height:32)
      emptyDetail.frame = CGRect(x:0,y:111,width:width,height:44)
      let button = min(width,max(156,ceil(emptyAction.intrinsicContentSize.width)+36))
      emptyAction.frame = CGRect(x:(width-button)/2,y:166,width:button,height:40)
    }
  }

  private func layoutChat() {
    let w = chatCard.bounds.width, h = chatCard.bounds.height
    guard w > 0, h > 0 else { return }
    let hasFriend = selectedFriend() != nil
    let actions = ["accept","decline","invite"].compactMap { buttons[$0] }.filter { !$0.isHidden }
    let widths = actions.map { max(86,ceil($0.intrinsicContentSize.width) + 22) }
    let actionsWidth = widths.reduce(0,+) + CGFloat(actions.count)*8
    let row = actionsWidth + 112 + 200 > w
    let headerHeight: CGFloat = !hasFriend ? 0 : row ? 114 : 70
    peerMenu.frame = CGRect(x:max(0,w-112),y:10,width:112,height:35)
    var end = row ? w : peerMenu.frame.minX - 8
    for (button,width) in zip(actions,widths).reversed() {
      let safeWidth = min(width,max(0,(w-8)/CGFloat(actions.count)))
      end -= safeWidth
      button.frame = CGRect(x:end,y:row ? 67:10,width:safeWidth,height:35)
      end -= 8
    }
    let textEnd = row ? peerMenu.frame.minX - 12 : end - 6
    peerAvatar.frame = CGRect(x:0,y:2,width:52,height:52)
    let textWidth = max(0,textEnd-65)
    peerName.frame = CGRect(x:65,y:2,width:textWidth,height:27)
    peerActivity.frame = CGRect(x:65,y:32,width:textWidth,height:20)
    headerDivider.frame = CGRect(x:0,y:headerHeight-1,width:w,height:1)
    let composer = !draft.isHidden
    let draftY = composer ? h-44 : h
    let sendWidth: CGFloat = min(116,max(88,ceil(buttons["send"]?.intrinsicContentSize.width ?? 0)+32))
    let inset:CGFloat = !preview.isHidden && composer ? 60 : 0
    preview.frame = CGRect(x:0,y:draftY,width:52,height:44)
    draft.frame = CGRect(x:inset,y:draftY,width:max(0,w-sendWidth-12-inset),height:44)
    buttons["send"]?.frame = CGRect(x:w-sendWidth,y:draftY,width:sendWidth,height:44)
    let noteHeight: CGFloat = activityNotice.isHidden ? 0 : min(68, max(28,
      ceil(activityNotice.attributedStringValue.boundingRect(with:CGSize(width:w,height:200),
        options:[.usesLineFragmentOrigin,.usesFontLeading]).height)+10))
    let noticeY = chatView.isHidden ? max(headerHeight+12, (headerHeight+draftY-noteHeight)/2) : draftY-noteHeight-6
    activityNotice.frame = CGRect(x:0,y:noticeY,width:w,height:noteHeight)
    chatView.frame = CGRect(x:0,y:headerHeight,width:w,height:max(0,draftY-noteHeight-headerHeight-6))
  }

  @objc private func activatePlaceholder() { emptyActionHandler?() }

  private func showPlaceholder(connected: Bool, empty: Bool) {
    placeholder.isHidden = !rows.isEmpty
    friendsCard.isHidden = !placeholder.isHidden && empty
    chatCard.isHidden = !placeholder.isHidden
    divider.isHidden = friendsCard.isHidden
    guard !placeholder.isHidden else { return }
    let icon: String
    if !empty && filter.indexOfSelectedItem > 0 {
      icon = "line.3.horizontal.decrease.circle"
      emptyTitle.stringValue = loc("Nessun risultato")
      emptyDetail.stringValue = loc("Prova a cambiare il filtro degli amici.")
      emptyAction.title = loc("Tutti")
      emptyActionHandler = { [weak self] in self?.filter.selectItem(at:0); self?.update() }
    } else if connected {
      icon = "person.2"
      emptyTitle.stringValue = loc("Nessun amico")
      emptyDetail.stringValue = loc("Aggiungi un amico per iniziare una conversazione.")
      emptyAction.title = loc("Aggiungi un amico")
      emptyActionHandler = { [weak self] in self?.onAddFriend?() }
    } else {
      icon = "person.crop.circle.badge.plus"
      emptyTitle.stringValue = loc("Accedi a un account")
      emptyDetail.stringValue = loc("Collega Steam o Epic Games per vedere gli amici e gli inviti.")
      emptyAction.title = loc("Apri Account")
      emptyActionHandler = { [weak self] in self?.onOpenSettingsAccounts?() }
    }
    if emptyIcon.identifier?.rawValue != icon {
      emptyIcon.identifier = .init(icon)
      let style = NSImage.SymbolConfiguration(pointSize:40,weight:.regular).applying(.init(paletteColors:[.white]))
      emptyIcon.image = NSImage(systemSymbolName:icon,accessibilityDescription:nil)?.withSymbolConfiguration(style)
    }
  }

  private func performPeerAction(_ index:Int) {
    guard peerActions.indices.contains(index), menuFriend == selectedKey, peerMenu.isEnabled else { return }
    peerMenu.selectedIndex = -1
    let choice = peerActions[index]
    if choice.hasPrefix("eos-"), let session = activeCoordinator()?.network as? EpicClientSession {
      let parts = choice.split(separator:"-")
      guard parts.count == 3, let product = Int(parts[1]), session.inviteService.status(at:product).rawValue == parts[2] else { return }
      session.connectInvites(index:product, createUser:parts[2] == "needsUser")
      return
    }
    switch peerActions[index] {
    case "history": openConversation(nil)
    case "remove": removeFriend()
    case "block": blockFriend()
    case "unblock": unblockFriend()
    default: break
    }
  }

  func update() {
    let steamFriends = steamModel?.network.state.friends ?? []
    let epicFriends = epicModel?.network.state.friends ?? []
    var allFriends = steamFriends + epicFriends
    let anyStoreOnline = (steamModel?.network.state.online == true) || (epicModel?.network.state.online == true)
    if allFriends.isEmpty && !cachedFriends.isEmpty && anyStoreOnline {
      allFriends = cachedFriends
    } else if !allFriends.isEmpty {
      cachedFriends = allFriends
    } else if !anyStoreOnline {
      cachedFriends.removeAll()
    }

    allFriends += [steamModel?.unassignedThread, epicModel?.unassignedThread].compactMap { $0 }
    let nextRows = buildSections(from: allFriends)

    if let friend = selectedFriend(), let coord = coordinator(for: friend), coord.isConversationVisible(friend.id) {
      coord.markRead(friend: friend.id)
    }

    let nextUnread = nextRows.map { row -> Int in
      switch row {
      case .section: return 0
      case .friend(let f): return coordinator(for: f)?.badge(for:f.id) ?? 0
      }
    }

    let filterChanged = lastFilterIndex != filter.indexOfSelectedItem
    if filterChanged { lastFilterIndex = filter.indexOfSelectedItem }

    updatingSelection = true
    if rows != nextRows || rowUnread != nextUnread {
      let scrollClip = friendsScroll.contentView
      let prevOrigin = filterChanged ? .zero : scrollClip.bounds.origin

      if rows != nextRows { displayRosterRevision = UUID() }
      rows = nextRows
      rowUnread = nextUnread
      table.reloadData()

      // Immediately restore previous scroll position without jumping
      let maxScroll = max(0, table.bounds.height - scrollClip.bounds.height)
      let clampedY = min(maxScroll, max(0, prevOrigin.y))
      let targetPoint = NSPoint(x: 0, y: clampedY)
      scrollClip.scroll(to: targetPoint)
      friendsScroll.reflectScrolledClipView(scrollClip)

      // Guard against AppKit next-tick layout pass
      DispatchQueue.main.async { [weak self] in
        guard let self else { return }
        let currentClip = self.friendsScroll.contentView
        let currentMax = max(0, self.table.bounds.height - currentClip.bounds.height)
        let safeTarget = min(currentMax, max(0, prevOrigin.y))
        if abs(currentClip.bounds.origin.y - safeTarget) > 1.0 && safeTarget > 0 {
          currentClip.scroll(to: NSPoint(x: 0, y: safeTarget))
          self.friendsScroll.reflectScrolledClipView(currentClip)
        }
      }
    }

    if let currentKey = selectedKey, let i = rowIndex(forFriendKey: currentKey) {
      if table.selectedRow != i {
        table.selectRowIndexes(IndexSet(integer: i), byExtendingSelection: false)
      }
    } else if selectedKey != nil {
      selectedKey = nil
      if table.selectedRow >= 0 { table.deselectAll(nil) }
    }
    updatingSelection = false

    let currentFriend = selectedFriend()
    let currentCoord = currentFriend.flatMap { coordinator(for: $0) }
    let accepted = currentFriend?.relationship == "Friend"
    let incoming = currentFriend?.relationship == "RequestRecipient"
    let serviceThread = currentFriend?.id == ReadySocialCoordinator.serviceThread
    let showChat = !serviceThread && accepted && currentCoord?.supportsPresenceAndChatControls == true
    let isStoreOnline = currentCoord?.network.state.online == true
    let savedDraft = currentFriend.flatMap { currentCoord?.draft(friend:$0.id) } ?? ""
    if draft.stringValue != savedDraft { draft.stringValue = savedDraft }
    let hidden = currentFriend == nil
    peerAvatar.isHidden = hidden
    peerName.isHidden = hidden
    peerActivity.isHidden = hidden
    headerDivider.isHidden = hidden
    peerMenu.isHidden = hidden || serviceThread
    if let currentFriend {
      let info = friendDetails(currentFriend)
      peerName.stringValue = info.title
      peerName.toolTip = info.title
      peerActivity.stringValue = [currentFriend.store.title, info.activity].compactMap { $0 }.joined(separator:"   ·   ")
      peerActivity.toolTip = peerActivity.stringValue
      peerAvatar.image = avatarForFriend(currentFriend)
      peerAvatar.store = currentFriend.store
      peerAvatar.initial = String(info.title.first ?? "?").uppercased()
      peerAvatar.statusColor = info.tint
    }

    var commands = [(String,String)]()
    if let epic = currentCoord?.network as? EpicClientSession, epic.inviteService.available {
      for (index, product) in epic.inviteService.products.enumerated() {
        let state = epic.inviteService.status(at:index)
        if [.loginRequired,.needsUser,.wrongAccount,.unavailable].contains(state) {
          let action = state == .needsUser ? loc("Crea profilo EOS…") : loc("Collega inviti Epic…")
          commands.append(("eos-\(index)-\(state.rawValue)", action + " · " + product.title))
        }
      }
    }
    if showChat { commands.append(("history",loc("Cronologia"))) }
    if accepted { commands.append(("remove",loc("Rimuovi"))) }
    if currentFriend?.relationship == "Blocked" { commands.append(("unblock",loc("Sblocca"))) }
    else if currentFriend != nil { commands.append(("block",loc("Blocca"))) }
    if menuFriend != selectedKey || peerActions != commands.map({$0.0}) {
      menuFriend = selectedKey
      recipientRevision = UUID()
      armed = nil
      peerActions = commands.map { $0.0 }
      peerMenu.removeAllItems()
      peerMenu.addItems(withTitles:commands.map { $0.1 })
      peerMenu.selectedIndex = -1
    }
    peerMenu.isEnabled = !commands.isEmpty && isStoreOnline
    buttons["accept"]?.isHidden = !incoming
    buttons["decline"]?.isHidden = !incoming
    let playingApp = currentCoord?.network.state.otherClientPlayingAppID
    buttons["invite"]?.isHidden = !showChat || playingApp == nil
    buttons["invite"]?.isEnabled = isStoreOnline && (playingApp.map { currentCoord?.joinAvailable[$0] == true } ?? false)
    for key in ["accept","decline"] { buttons[key]?.isEnabled = isStoreOnline }
    let messages = currentFriend.flatMap { currentCoord?.conversation(friend:$0.id, titleForApp:titleForApp) } ?? []
    chatView.isHidden = currentFriend != nil && !showChat && messages.isEmpty
    draft.isHidden = !showChat
    updatePreview()
    buttons["send"]?.isHidden = !showChat
    draft.isEnabled = isStoreOnline && showChat
    updateSendButton()
    let message = currentCoord?.notice ?? ""
    let unsupported = currentCoord?.supportsPresenceAndChatControls == false
    activityNotice.stringValue = !message.isEmpty ? message : unsupported
      ? loc("Chat e modifica della presenza Epic Games non sono disponibili in Ready.") : ""
    activityNotice.isHidden = activityNotice.stringValue.isEmpty
    activityNotice.alignment = chatView.isHidden ? .center : .left
    chatView.onInvite = { [weak self,weak currentCoord] invite, accept in
      guard let self, let currentCoord, self.activeCoordinator() === currentCoord,
            self.selectedFriend()?.id == currentCoord.threadID(for:invite),
            currentCoord.invites.contains(invite), !currentCoord.processingInvites.contains(invite.id) else { return }
      if accept { currentCoord.accept(invite) } else { currentCoord.dismiss(invite) }
    }
    chatView.setMessages(messages, friend: currentFriend)
    showPlaceholder(connected:anyStoreOnline,empty:allFriends.isEmpty)
    needsLayout = true
    layoutSubtreeIfNeeded()

    DispatchQueue.main.async { [weak self] in
      self?.updateVisibleMarquees()
    }

    refreshAssets()
  }

  private func hasCurrentGame(_ friend: SteamFriendState) -> Bool {
    !["offline", "invisible"].contains(friend.presence) &&
      ((friend.gameID.flatMap(UInt32.init).map { $0 > 0 } ?? false) || !(friend.gameName?.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty ?? true))
  }

  private func gameTitle(for friend: SteamFriendState) -> String {
    let clean = friend.gameName?.trimmingCharacters(in: .whitespacesAndNewlines)
    if let clean, !clean.isEmpty { return clean }
    if let gid = friend.gameID.flatMap(UInt32.init), gid > 0 {
      let resolved = titleForApp(gid).trimmingCharacters(in: .whitespacesAndNewlines)
      if !resolved.isEmpty && resolved != loc("Gioco %1$@", "\(gid)") {
        return resolved
      }
    }
    return loc("In gioco")
  }

  private func buildSections(from allFriends: [SteamFriendState]) -> [SocialListRow] {
    let epicOnly = filter.indexOfSelectedItem == 6
    let filterIdx = epicOnly ? 0 : filter.indexOfSelectedItem

    let filtered = allFriends.filter { friend in
      if epicOnly && friend.store != .epic { return false }
      switch filterIdx {
      case 1: // Online
        return friend.relationship == "Friend" && (hasCurrentGame(friend) || ["online", "busy", "lookingtotrade", "lookingtoplay"].contains(friend.presence))
      case 2: // In gioco
        return friend.relationship == "Friend" && hasCurrentGame(friend)
      case 3: // Assenti
        return friend.relationship == "Friend" && !hasCurrentGame(friend) && ["away", "snooze"].contains(friend.presence)
      case 4: // Offline
        return friend.relationship == "Friend" && !hasCurrentGame(friend) && ["offline", "invisible"].contains(friend.presence)
      case 5: // Bloccati
        return ["Blocked", "Ignored", "IgnoredFriend"].contains(friend.relationship)
      default: // Tutti
        return friend.relationship == "Friend"
      }
    }

    var result = [SocialListRow]()

    // Keep game names on the people playing them, once each.
    let players = filtered.filter { $0.relationship == "Friend" && hasCurrentGame($0) }.sorted { lhs, rhs in
      let left = gameTitle(for:lhs), right = gameTitle(for:rhs)
      if left != right { return left.localizedStandardCompare(right) == .orderedAscending }
      return lhs.displayName.localizedStandardCompare(rhs.displayName) == .orderedAscending
    }
    if !players.isEmpty {
      result.append(.section(id:"playing",title:loc("In gioco").uppercased(),count:players.count,type:.game))
      result.append(contentsOf:players.map(SocialListRow.friend))
    }

    // B. Online (non in gioco)
    if filterIdx == 0 || filterIdx == 1 {
      let onlineFriends = filtered.filter { !hasCurrentGame($0) && ["online", "busy", "lookingtotrade", "lookingtoplay"].contains($0.presence) }
      if !onlineFriends.isEmpty {
        let sorted = onlineFriends.sorted { a, b in
          let aName = a.displayName.isEmpty ? a.id : a.displayName
          let bName = b.displayName.isEmpty ? b.id : b.displayName
          return aName.localizedCaseInsensitiveCompare(bName) == .orderedAscending
        }
        result.append(.section(id: "online", title: loc("ONLINE"), count: sorted.count, type: .online))
        for sf in sorted {
          result.append(.friend(sf))
        }
      }
    }

    // C. Assenti (non in gioco)
    if filterIdx == 0 || filterIdx == 3 {
      let awayFriends = filtered.filter { !hasCurrentGame($0) && ["away", "snooze"].contains($0.presence) }
      if !awayFriends.isEmpty {
        let sorted = awayFriends.sorted { a, b in
          let aName = a.displayName.isEmpty ? a.id : a.displayName
          let bName = b.displayName.isEmpty ? b.id : b.displayName
          return aName.localizedCaseInsensitiveCompare(bName) == .orderedAscending
        }
        result.append(.section(id: "away", title: loc("ASSENTI"), count: sorted.count, type: .away))
        for sf in sorted {
          result.append(.friend(sf))
        }
      }
    }

    // Make accepted friends visible even when the service supplies no status.
    // Keep them ahead of the potentially long list of confirmed offline users.
    if filterIdx == 0 {
      let unknown = filtered.filter { !hasCurrentGame($0) && $0.presence == "unknown" }
      for epic in [true, false] {
        let group = unknown.filter { ($0.store == .epic) == epic }.sorted {
          $0.displayName.localizedCaseInsensitiveCompare($1.displayName) == .orderedAscending
        }
        guard !group.isEmpty else { continue }
        result.append(.section(id:epic ? "epic" : "unknown",
          title:epic ? Store.epic.title.uppercased() : loc("PRESENZA NON DISPONIBILE"),
          count:group.count, type:.unknown))
        result.append(contentsOf:group.map(SocialListRow.friend))
      }
    }

    // D. Offline (non in gioco)
    if filterIdx == 0 || filterIdx == 4 {
      let offlineFriends = filtered.filter { f in
        !hasCurrentGame(f) && ["offline", "invisible"].contains(f.presence)
      }
      if !offlineFriends.isEmpty {
        let sorted = offlineFriends.sorted { a, b in
          let aName = a.displayName.isEmpty ? a.id : a.displayName
          let bName = b.displayName.isEmpty ? b.id : b.displayName
          return aName.localizedCaseInsensitiveCompare(bName) == .orderedAscending
        }
        result.append(.section(id: "offline", title: loc("OFFLINE"), count: sorted.count, type: .offline))
        for sf in sorted {
          result.append(.friend(sf))
        }
      }
    }

    // E. Bloccati
    if filterIdx == 5 {
      let blockedFriends = filtered.filter { ["Blocked", "Ignored", "IgnoredFriend"].contains($0.relationship) }
      if !blockedFriends.isEmpty {
        let sorted = blockedFriends.sorted { a, b in
          let aName = a.displayName.isEmpty ? a.id : a.displayName
          let bName = b.displayName.isEmpty ? b.id : b.displayName
          return aName.localizedCaseInsensitiveCompare(bName) == .orderedAscending
        }
        result.append(.section(id: "blocked", title: loc("BLOCCATI"), count: sorted.count, type: .blocked))
        for sf in sorted {
          result.append(.friend(sf))
        }
      }
    }

    return result
  }

  private func configure(_ cell: ReadySocialFriendCell, friend: SteamFriendState) {
    let details = friendDetails(friend)
    cell.configure(name: details.title, gameTitle: details.activity, image: avatarForFriend(friend),
      store: friend.store, presenceColor: details.tint, unreadCount: details.unread)
  }

  private func friendDetails(_ friend: SteamFriendState) -> (title: String, activity: String?, tint: NSColor, unread: Int) {
    let isGame = hasCurrentGame(friend)
    let isOnline = ["online", "busy", "lookingtotrade", "lookingtoplay"].contains(friend.presence)
    let isAway = ["away", "snooze"].contains(friend.presence)

    let presenceColor = NSColor(white:isGame ? 1 : isOnline ? 0.90 : isAway ? 0.62 : 0.34, alpha:1)

    let gameTitle: String?
    if isGame {
      gameTitle = self.gameTitle(for: friend)
    } else if friend.relationship != "Friend" {
      let relation = ["RequestRecipient": loc("Richiesta ricevuta"), "RequestInitiator": loc("Richiesta inviata"), "Blocked": loc("Bloccato"), "Ignored": loc("Ignorato"), "IgnoredFriend": loc("Ignorato")]
      gameTitle = relation[friend.relationship]
    } else {
      gameTitle = isAway ? loc("Assente") : friend.presence == "busy" ? loc("Occupato") :
        isOnline ? loc("Online") : friend.presence == "unknown" ? loc("Presenza non disponibile") : loc("Offline")
    }

    let unread = coordinator(for: friend)?.badge(for:friend.id) ?? 0
    let baseName = friend.displayName.isEmpty ? friend.id : friend.displayName
    return (baseName, gameTitle, presenceColor, unread)
  }

  var displayListContainer: NSView? { friendsScroll }

  var displayList: (frame: CGRect, version: String, rows: [DisplayListRow], selected: Int, background: NSColor?)? {
    guard !friendsCard.isHidden else { return nil }
    let visibleRows = table.rows(in: table.visibleRect)
    let items = rows.enumerated().map { index, row -> DisplayListRow in
      switch row {
      case .section(_, let title, let count, _):
        return DisplayListRow(title: title, kind: .header, badge: String(count))
      case .friend(let friend):
        let details = friendDetails(friend)
        let avatar = NSLocationInRange(index, visibleRows) ? avatarForFriend(friend) : nil
        return DisplayListRow(title: details.title, kind: .contact,
          detail: details.activity ?? "",
          badge: details.unread > 0 ? String(details.unread) : "",
          tint: details.tint, image: avatar, icon: PlatformLogos.icon(for: friend.store))
      }
    }
    return (convert(friendsScroll.bounds, from: friendsScroll), displayRosterRevision.uuidString,
      items, table.selectedRow, .clear)
  }

  func selectDisplayRow(_ row: Int, version: String, activate: Bool) {
    guard version == displayRosterRevision.uuidString, tableView(table, shouldSelectRow: row) else { return }
    table.selectRowIndexes(IndexSet(integer: row), byExtendingSelection: false)
    table.scrollRowToVisible(row)
    onDisplayProjectionChanged?()
  }

  func refreshAssets() {
    defer { onDisplayProjectionChanged?() }
    if let currentFriend = selectedFriend() {
      peerAvatar.image = avatarForFriend(currentFriend)
    }

    let visible = table.rows(in: table.visibleRect)
    if visible.location == NSNotFound || visible.length == 0 {
      table.reloadData()
      return
    }
    for row in visible.location..<min(rows.count, visible.location + visible.length) {
      if case .friend(let friend) = rows[row] {
        if let cell = table.view(atColumn: 0, row: row, makeIfNecessary: false) as? ReadySocialFriendCell {
          configure(cell, friend: friend)
        } else {
          table.reloadData(forRowIndexes: IndexSet(integer: row), columnIndexes: IndexSet(integer: 0))
        }
      }
    }
  }

  func numberOfRows(in tableView: NSTableView) -> Int { rows.count }

  func tableView(_ tableView: NSTableView, rowViewForRow row: Int) -> NSTableRowView? {
    ReadySocialListRowView()
  }

  func tableView(_ tableView: NSTableView, heightOfRow row: Int) -> CGFloat {
    guard rows.indices.contains(row) else { return 64 }
    switch rows[row] {
    case .section: return 36
    case .friend: return 64
    }
  }

  func tableView(_ tableView: NSTableView, shouldSelectRow row: Int) -> Bool {
    guard rows.indices.contains(row) else { return false }
    switch rows[row] {
    case .section: return false
    case .friend: return true
    }
  }

  func tableView(_ tableView: NSTableView, viewFor tableColumn: NSTableColumn?, row: Int) -> NSView? {
    guard rows.indices.contains(row) else { return nil }
    switch rows[row] {
    case let .section(_, title, count, _):
      let cellId = NSUserInterfaceItemIdentifier("sectionCell")
      let cell = (tableView.makeView(withIdentifier: cellId, owner: self) as? ReadySocialSectionCell)
        ?? ReadySocialSectionCell(frame: NSRect(x: 0, y: 0, width: tableView.bounds.width, height: 36))
      cell.identifier = cellId
      cell.configure(title: title, count: count)
      return cell

    case let .friend(friend):
      let cellId = NSUserInterfaceItemIdentifier("friendCell")
      let cell = (tableView.makeView(withIdentifier: cellId, owner: self) as? ReadySocialFriendCell)
        ?? ReadySocialFriendCell(frame: NSRect(x: 0, y: 0, width: tableView.bounds.width, height: 64))
      cell.identifier = cellId
      configure(cell, friend: friend)
      return cell
    }
  }

  func tableViewSelectionDidChange(_ notification: Notification) {
    guard !updatingSelection, rows.indices.contains(table.selectedRow) else { return }
    switch rows[table.selectedRow] {
    case .section:
      table.deselectRow(table.selectedRow)
    case .friend(let friend):
      let key = "\(friend.store.rawValue):\(friend.id)"
      if selectedKey != key {
        selectedKey = key
        let coord = coordinator(for: friend)
        draft.stringValue = coord?.draft(friend: friend.id) ?? ""
        if friend.relationship == "Friend" {
          coord?.history(friend: friend.id)
        }
        update()
      }
    }
  }

  func controlTextDidChange(_ notification: Notification) {
    guard notification.object as? NSTextField === draft, let friend = selectedFriend(), let coord = coordinator(for: friend) else { return }
    coord.setDraft(draft.stringValue, friend: friend.id)
    updatePreview()
    updateSendButton()
    onDisplayProjectionChanged?()
  }

  private func updateSendButton() {
    let sending = selectedFriend().map { coordinator(for:$0)?.sendingFriends.contains($0.id) == true } ?? false
    buttons["send"]?.isEnabled = draft.isEnabled && !sending && !draft.stringValue.trimmingCharacters(in:.whitespacesAndNewlines).isEmpty
  }

  @objc private func handleScrollNotification() {
    updateVisibleMarquees()
    onDisplayProjectionChanged?()
  }

  func updateVisibleMarquees() {
    let visibleRows = table.rows(in:table.visibleRect)
    table.enumerateAvailableRowViews { rowView, index in
      let cell = rowView.view(atColumn:0) as? ReadySocialFriendCell
      cell?.nameMarquee.setActive(visibleRows.contains(index))
    }
  }

  @objc private func refresh() {
    steamModel?.refresh()
    epicModel?.refresh()
    if let friend = selectedFriend(), let coord = coordinator(for: friend) {
      coord.history(friend: friend.id)
    }
  }

  @objc private func changeFilter() { update() }

  @objc private func openConversation(_ sender: Any?) {
    if sender as? NSTableView === table {
      guard rows.indices.contains(table.clickedRow), case .friend = rows[table.clickedRow] else { return }
    }
    guard let friend = selectedFriend(), friend.relationship == "Friend",
      let coord = coordinator(for: friend), coord.supportsPresenceAndChatControls else { return }
    coord.history(friend: friend.id)
    window?.makeFirstResponder(draft)
  }

  @objc private func send() {
    guard draft.isEnabled, !draft.isHidden, let friend = selectedFriend(), let coord = coordinator(for: friend) else { return }
    let text = draft.stringValue
    coord.setDraft(text, friend: friend.id)
    _ = coord.send(friend: friend.id, text: text)
    update()
  }

  @objc private func acceptFriend() {
    if let friend = selectedFriend(), let coord = coordinator(for: friend) {
      coord.friendAction("accept_friend_request", friend: friend.id)
    }
  }

  @objc private func declineFriend() {
    if let friend = selectedFriend(), let coord = coordinator(for: friend) {
      coord.friendAction("decline_friend_request", friend: friend.id)
    }
  }

  private func confirm(_ operation: String) {
    guard let friend = selectedFriend(), let coord = coordinator(for: friend) else { return }
    if let armed, armed.0 == operation, armed.1 == friend.id, Date().timeIntervalSince(armed.2) < 8 {
      self.armed = nil
      coord.friendAction(operation, friend: friend.id)
    } else {
      armed = (operation, friend.id, Date())
      coord.showNotice(operation == "remove_friend" ? loc("Premi di nuovo Rimuovi entro 8 secondi per confermare.") : loc("Premi di nuovo Blocca entro 8 secondi per confermare."))
    }
  }

  @objc private func removeFriend() { confirm("remove_friend") }
  @objc private func blockFriend() { confirm("block_friend") }

  @objc private func unblockFriend() {
    if let friend = selectedFriend(), let coord = coordinator(for: friend) {
      coord.friendAction("unblock_friend", friend: friend.id)
    }
  }

  @objc private func inviteToGame() {
    if let friend = selectedFriend(), let coord = coordinator(for: friend), let app = coord.network.state.otherClientPlayingAppID {
      coord.invite(friend: friend.id, app: app)
    }
  }
}

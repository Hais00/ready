// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import CoreImage
import LauncherCore

/// Content of the launcher's own dialog; never creates a system panel/window.
@MainActor
final class SteamAccountView: NSView, ReadyDialogContentSizing {
  nonisolated var maximumViewportHeight: CGFloat { 580 }
  private let store: Store = .steam
  var showFriendsSection: Bool = true {
    didSet { applyFriendsSectionVisibility() }
  }
  var onSyncLibrary: (() -> Void)?
  var onQRLogin: (() -> Void)?
  var onPasswordLogin: ((String, String) -> Void)?
  var onGuard: ((String) -> Void)?
  var onPresence: ((String) -> Void)?
  var onReconnect: (() -> Void)?
  var onOffline: (() -> Void)?
  var onLogout: (() -> Void)?
  var onDisplayName: ((String)->Void)?
  var onFriendAction: ((String,String)->Void)?
  private var sessionProtected=false
  func protectDuringGame(_ value:Bool){sessionProtected=value;applySessionProtection()}
  private func applySessionProtection(){
    let blocked:Set<Selector>=[#selector(qrLogin),#selector(passwordLogin),#selector(sendGuard),#selector(reconnect),#selector(offline),#selector(logout)]
    func apply(_ view:NSView){if let button=view as?NSButton,let action=button.action,blocked.contains(action){button.isEnabled = !sessionProtected};view.subviews.forEach(apply)}
    apply(self);account.isEnabled = !sessionProtected;password.isEnabled = !sessionProtected;guardCode.isEnabled = !sessionProtected
  }
  private let identity = NSTextField(labelWithString: "Steam")
  private let status = NSTextField(wrappingLabelWithString: loc("Non connesso"))
  private let account = NSTextField()
  private let password = NSSecureTextField()
  private let guardCode = NSSecureTextField()
  private let qr = NSImageView()
  private let friendText = NSTextView()
  private let presence = NSPopUpButton()
  private let publicName = NSTextField()
  private let friendID = NSTextField()
  private let friendPicker=NSPopUpButton()
  private let friendsTitle = NSTextField(labelWithString: loc("Amici e attività"))
  private var friendActionsRow: NSStackView?
  private var friendScrollHeightConstraint: NSLayoutConstraint?
  private let qrHost = NSView()
  private let friendScroll = NSScrollView()
  private let form = NSStackView()
  private let choices = ["online", "away", "busy", "invisible"]
  private var lastState = SteamClientState()
  private var armedFriendAction:(String,String,Date)?
  private var actionNotice:(String,Date)?
  private var measuringContent=false
  private var layoutScheduled=false
  private weak var layoutFocus:NSView?

  override init(frame: NSRect) {
    super.init(frame: frame)
    identity.font = .systemFont(ofSize: 20, weight: .semibold)
    identity.cell?.lineBreakMode = .byTruncatingTail
    status.font = .systemFont(ofSize: 13)
    account.placeholderString = loc("Nome account (o email)")
    password.placeholderString = loc("Password · usata solo per questo accesso")
    guardCode.placeholderString = loc("Codice di verifica 2FA / Steam Guard")
    publicName.placeholderString = loc("Nome pubblico")
    friendID.placeholderString = loc("ID account dell’amico")
    qr.imageScaling = .scaleProportionallyUpOrDown
    qrHost.addSubview(qr); qrHost.isHidden = true
    presence.addItems(withTitles: [loc("Online"), loc("Assente"), loc("Occupato"), loc("Invisibile")])
    presence.target = self; presence.action = #selector(presenceChanged)
    friendPicker.target=self;friendPicker.action = #selector(selectFriend)
    let qrBtn = button(loc("Accedi con QR"), #selector(qrLogin))
    let altBtn = button(loc("Accedi con password"), #selector(passwordLogin))
    let login = row([qrBtn, altBtn])
    let presenceRow = row([presence, button(loc("Riconnetti"), #selector(reconnect))])
    let syncBtn = button(loc("Sincronizza libreria"), #selector(syncLibraryAction))
    let sessionRow = row([syncBtn, button(loc("Modalità offline"), #selector(offline)), button(loc("Esci dall’account"), #selector(logout))])
    let connection = NSStackView(views: [presenceRow, sessionRow])
    connection.orientation = .vertical; connection.alignment = .leading; connection.spacing = 8
    let guardRow = row([guardCode, button(loc("Conferma codice"), #selector(sendGuard))])
    let nameAction = button(loc("Aggiorna nome pubblico"),#selector(rename))
    let friendActions = row([button(loc("Aggiungi"),#selector(addFriend)),button(loc("Rimuovi"),#selector(removeFriend)),button(loc("Blocca"),#selector(blockFriend)),button(loc("Sblocca"),#selector(unblockFriend))])
    friendActions.distribution = .fillEqually
    self.friendActionsRow = friendActions
    guardRow.identifier = NSUserInterfaceItemIdentifier("steam.guard"); guardRow.isHidden = true
    friendText.isEditable = false; friendText.isSelectable = true
    friendText.frame = NSRect(x:0,y:0,width:660,height:150)
    friendText.isVerticallyResizable = true
    friendText.autoresizingMask = [.width]
    friendText.textContainer?.widthTracksTextView = true
    friendText.font = .monospacedSystemFont(ofSize: 12, weight: .regular)
    friendText.backgroundColor = .clear
    friendScroll.documentView = friendText; friendScroll.hasVerticalScroller = true
    friendScroll.drawsBackground = false
    form.orientation = .vertical; form.alignment = .leading; form.spacing = 9
    for view in [identity, status, connection, publicName, nameAction, account, password, login, guardRow, qrHost, friendsTitle, friendPicker, friendID, friendActions, friendScroll] { form.addArrangedSubview(view) }
    addSubview(form)
    form.translatesAutoresizingMaskIntoConstraints = false
    NSLayoutConstraint.activate([form.leadingAnchor.constraint(equalTo: leadingAnchor), form.trailingAnchor.constraint(equalTo: trailingAnchor), form.topAnchor.constraint(equalTo: topAnchor), form.bottomAnchor.constraint(lessThanOrEqualTo: bottomAnchor)])
    for view in [identity, status, account, password, login, connection, publicName, nameAction, friendsTitle, friendPicker, friendID, friendActions, guardRow, friendScroll, qrHost] {
      view.translatesAutoresizingMaskIntoConstraints = false
      view.widthAnchor.constraint(equalTo: form.widthAnchor).isActive = true
    }
    for view in [presenceRow, sessionRow] {
      view.translatesAutoresizingMaskIntoConstraints = false
      view.widthAnchor.constraint(equalTo: connection.widthAnchor).isActive = true
    }
    let scrollerHeight = friendScroll.heightAnchor.constraint(equalToConstant: 150)
    scrollerHeight.priority = .defaultHigh
    scrollerHeight.isActive = true
    self.friendScrollHeightConstraint = scrollerHeight

    let qrHeight = qrHost.heightAnchor.constraint(equalToConstant: 260)
    qrHeight.priority = .defaultHigh
    qrHeight.isActive = true

    qr.translatesAutoresizingMaskIntoConstraints = false
    NSLayoutConstraint.activate([qr.centerXAnchor.constraint(equalTo: qrHost.centerXAnchor), qr.topAnchor.constraint(equalTo: qrHost.topAnchor), qr.widthAnchor.constraint(equalToConstant: 250), qr.heightAnchor.constraint(equalToConstant: 250)])
    applyFriendsSectionVisibility()
  }
  required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }
  override func setFrameSize(_ newSize:NSSize) {
    let changed=abs(newSize.width-frame.width)>0.5
    super.setFrameSize(newSize)
    if changed{resizeDialogContent()}
  }
  private func resizeDialogContent(focus:NSView?=nil) {
    if let focus{layoutFocus=focus}
    guard !layoutScheduled else{return};layoutScheduled=true
    DispatchQueue.main.async{[weak self] in
      guard let self else{return}
      self.layoutScheduled=false
      let focus=self.layoutFocus;self.layoutFocus=nil
      self.measureDialogContent(focus:focus)
    }
  }
  private func measureDialogContent(focus:NSView?) {
    guard !measuringContent,form.superview===self,bounds.width>0 else{return}
    measuringContent=true
    status.preferredMaxLayoutWidth=bounds.width
    layoutSubtreeIfNeeded()
    let height=ceil(form.fittingSize.height)
    if height>0,abs(height-frame.height)>0.5{super.setFrameSize(NSSize(width:frame.width,height:height))}
    layoutSubtreeIfNeeded()
    measuringContent=false
    NotificationCenter.default.post(name:.readyDialogContentLayoutChanged,object:self,userInfo:focus.map{["focus":$0]})
  }
  private func button(_ title: String, _ action: Selector) -> NSButton { NSButton(title:title,target:self,action:action) }
  private func row(_ views: [NSView]) -> NSStackView {
    let view = NSStackView(views: views); view.orientation = .horizontal; view.spacing = 8
    return view
  }
  private func applyFriendsSectionVisibility() {
    friendsTitle.isHidden = !showFriendsSection
    friendPicker.isHidden = !showFriendsSection
    friendID.isHidden = !showFriendsSection
    friendActionsRow?.isHidden = !showFriendsSection
    friendScroll.isHidden = !showFriendsSection
    friendScrollHeightConstraint?.isActive = showFriendsSection
    resizeDialogContent()
  }
  @objc private func syncLibraryAction() { onSyncLibrary?() }
  @objc private func qrLogin() { password.stringValue = ""; onQRLogin?() }
  @objc private func passwordLogin() {
    let secret = password.stringValue; password.stringValue = ""
    guard !account.stringValue.isEmpty, !secret.isEmpty else { status.stringValue = loc("Inserisci nome account e password, oppure usa il QR."); resizeDialogContent(focus:status);return }
    onPasswordLogin?(account.stringValue, secret)
  }
  @objc private func sendGuard() {
    let code = guardCode.stringValue; guardCode.stringValue = ""
    if !code.isEmpty {
      onGuard?(code)
    }
  }
  @objc private func presenceChanged() { if choices.indices.contains(presence.indexOfSelectedItem) { onPresence?(choices[presence.indexOfSelectedItem]) } }
  @objc private func reconnect() { onReconnect?() }
  @objc private func offline() { onOffline?() }
  @objc private func logout() { qr.image = nil; qrHost.isHidden = true; password.stringValue = ""; guardCode.stringValue = "";resizeDialogContent();onLogout?() }
  @objc private func rename(){let name=publicName.stringValue.trimmingCharacters(in:.whitespacesAndNewlines);if !name.isEmpty{onDisplayName?(name)}}
  @objc private func addFriend(){onFriendAction?("add_friend",friendID.stringValue)}
  @objc private func selectFriend(){let index=friendPicker.indexOfSelectedItem;if lastState.friends.indices.contains(index){friendID.stringValue=lastState.friends[index].id}}
  private func confirmFriend(_ action:String) {
    let id=friendID.stringValue
    if let armed=armedFriendAction,armed.0==action,armed.1==id,Date().timeIntervalSince(armed.2)<8 {armedFriendAction=nil;onFriendAction?(action,id)}
    else {armedFriendAction=(action,id,Date());status.stringValue=action=="block_friend" ? loc("Premi di nuovo Blocca entro 8 secondi per confermare.") : loc("Premi di nuovo Rimuovi entro 8 secondi per confermare.");resizeDialogContent(focus:status)}
  }
  @objc private func removeFriend(){confirmFriend("remove_friend")}
  @objc private func blockFriend(){confirmFriend("block_friend")}
  @objc private func unblockFriend(){onFriendAction?("unblock_friend",friendID.stringValue)}
  func update(_ state: SteamClientState) {
    let oldDisplayName=lastState.displayName
    lastState = state
    if publicName.currentEditor()==nil&&(publicName.stringValue.isEmpty||publicName.stringValue==oldDisplayName){publicName.stringValue=state.displayName}
    let selectedID=friendID.stringValue
    friendPicker.removeAllItems();friendPicker.addItems(withTitles:state.friends.map{$0.displayName.isEmpty ? $0.id:$0.displayName})
    if let index=state.friends.firstIndex(where:{$0.id==selectedID}){friendPicker.selectItem(at:index)}
    let storeTitle = store.title
    identity.stringValue = state.displayName.isEmpty ? storeTitle : "\(storeTitle) · \(state.displayName)"
    let names = ["online":loc("Connesso"), "connecting":loc("Connessione a %1$@…", storeTitle), "authenticating":loc("Attesa autorizzazione %1$@…", storeTitle), "reconnecting":loc("Riconnessione a %1$@…", storeTitle), "offline":loc("Offline"), "authorization_required":loc("Accesso %1$@ richiesto", storeTitle), "logged_out":loc("Account disconnesso")]
    var detail = names[state.connection] ?? storeTitle
    if !state.accountName.isEmpty { detail += loc(" · Account: ") + state.accountName }
    if ["logged_in_elsewhere","session_replaced","remote_logout"].contains(state.reason) { detail += "\n" + loc("La sessione è stata chiusa da %1$@ o da un altro accesso. Premi Riconnetti per riprovare.", storeTitle) }
    if ["session_expired","server_session_revoked","server_session_rejected","server_logoff"].contains(state.reason) { detail += "\n" + loc("%1$@ ha chiuso la connessione. Premi Riconnetti per provare l’accesso già salvato.", storeTitle) }
    if state.reason=="login_incomplete"{detail += "\n" + loc("Connessione iniziale non completata. Riconnetti riprova l’accesso salvato, senza richiedere subito un nuovo accesso.")}
    if state.reason=="reconnect_exhausted"{detail += "\n" + loc("Tentativi di riconnessione esauriti. Premi Riconnetti per riprovare l’accesso salvato.")}
    if ["revoked","expired","invalid_password"].contains(state.reason) { detail += "\n" + loc("%1$@ richiede una nuova autorizzazione.", storeTitle) }
    if !state.warning.isEmpty{detail += "\n"+state.warning}
    if let notice=actionNotice,Date().timeIntervalSince(notice.1)<15{detail += "\n"+notice.0}
    status.stringValue = detail
    if let index = choices.firstIndex(of: state.presence) { presence.selectItem(at:index) }
    if state.connection != "authenticating" {
      qrHost.isHidden = true; qr.image = nil
      form.arrangedSubviews.first(where: { $0.identifier?.rawValue == "steam.guard" })?.isHidden = true
    }
    friendText.string = state.friends.sorted { left, right in
      if (left.presence == "offline") != (right.presence == "offline") { return left.presence != "offline" }
      return left.displayName.localizedCaseInsensitiveCompare(right.displayName) == .orderedAscending
    }.map { friend in
      let activity = friend.gameName ?? friend.gameID.map { loc("Gioco %1$@", "\($0)") } ?? friend.presence
      let relations=["Blocked":loc("Bloccato"),"RequestRecipient":loc("Richiesta ricevuta"),"RequestInitiator":loc("Richiesta inviata"),"Ignored":loc("Ignorato"),"IgnoredFriend":loc("Ignorato")]
      return "\(friend.displayName.isEmpty ? friend.id : friend.displayName)  ·  \(relations[friend.relationship] ?? activity)"
    }.joined(separator:"\n")
    if !state.online && !state.friends.isEmpty {friendText.string=loc("Ultimo stato noto · connessione %1$@ non attiva", storeTitle)+"\n\n"+friendText.string}
    if state.friends.isEmpty { friendText.string = state.online ? loc("Nessun amico disponibile.") : loc("Gli amici saranno aggiornati quando %1$@ sarà connesso.", storeTitle) }
    applySessionProtection()
    if !showFriendsSection { applyFriendsSectionVisibility() } else { resizeDialogContent() }
  }
  func authenticationEvent(_ event: [String: Any]) {
    switch event["type"] as? String {
    case "qr":
      guard let value = event["url"] as? String, value.utf8.count <= 8192, let url = URL(string:value), url.scheme == "https",
        let filter = CIFilter(name:"CIQRCodeGenerator") else { return }
      filter.setValue(Data(value.utf8), forKey:"inputMessage")
      guard let image = filter.outputImage?.transformed(by:CGAffineTransform(scaleX:8,y:8)), let cg = CIContext(options:[.useSoftwareRenderer:true]).createCGImage(image,from:image.extent) else { return }
      qr.image = NSImage(cgImage:cg,size:NSSize(width:250,height:250)); qrHost.isHidden = false
      form.arrangedSubviews.first(where:{$0.identifier?.rawValue=="steam.guard"})?.isHidden = true
      status.stringValue = loc("Scansiona questo QR con l’app %1$@. L’accesso verrà salvato solo nel profilo selezionato.", store.title)
      resizeDialogContent(focus:qrHost)
    case "guard":
      qr.image = nil; qrHost.isHidden = true
      let method=event["method"]as?String ?? "device_code"
      status.stringValue = method=="device_confirmation" ? loc("Approva l’accesso nell’app %1$@ del telefono.", store.title) : method=="email" ? loc("Inserisci il codice di sicurezza ricevuto per email.") : loc("Inserisci il codice dell’autenticatore a due fattori.")
      let row=form.arrangedSubviews.first(where: { $0.identifier?.rawValue == "steam.guard" })
      row?.isHidden = event["challengeID"]==nil
      resizeDialogContent(focus:event["challengeID"]==nil ? status:row)
    case "error": status.stringValue = loc("Accesso non riuscito: ") + (event["code"] as? String ?? "\(store.rawValue)_error");resizeDialogContent(focus:status)
    default: break
    }
  }
  func actionEvent(_ event:[String:Any]) {
    if event["type"]as?String=="error"{actionNotice=(loc("%1$@ non ha completato l’operazione: ", store.title)+(event["code"]as?String ?? "\(store.rawValue)_error"),Date())}
    else if event["pending"]as?Bool==true{actionNotice=(loc("Richiesta inviata; conferma di %1$@ ancora in attesa.", store.title),Date())}
    else if event["serverAcknowledged"]as?Bool==true{actionNotice=(loc("Operazione confermata da %1$@. La relazione mostrata nella lista resta quella ricevuta dal server.", store.title),Date())}
    update(lastState)
  }
}

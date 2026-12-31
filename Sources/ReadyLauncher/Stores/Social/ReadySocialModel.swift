// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import LauncherCore

@MainActor protocol ReadyStoreSession: AnyObject {
  var store: Store { get }
  var profile: UUID { get }
  var generation: UUID { get }
  var state: SteamClientState { get }
  var onChange: ((SteamClientState) -> Void)? { get set }
  var onSocialEvent: (([String: Any]) -> Void)? { get set }
  @discardableResult func request(_ operation: String, options: [String: Any], event: @escaping ([String: Any]) -> Void) -> String
  func cancel(_ id: String)
}

struct ReadyChatMessage:Codable,Identifiable,Equatable {
  let id:String,friendID:String,senderID:String,text:String
  let timestamp:UInt32,ordinal:UInt32
  let outgoing:Bool
  var state:String
  // Only locally validated invitations can create action buttons.
  var invitation: ReadyGameInvite? = nil
  private enum CodingKeys:String,CodingKey {
    case id,friendID,senderID,text,timestamp,ordinal,outgoing,state
  }
}
struct ReadyGameInvite:Codable,Identifiable,Equatable {
  let id:String,friendID:String?
  let appID:UInt32?
  let lobbyID:String?,connectString:String?
  let receivedAt:Int64,kind:String
  var epicTitle: String? = nil
  var epicKind: EpicInviteKind? {
    guard kind.hasPrefix("epic.") else { return nil }
    return EpicInviteKind(rawValue:String(kind.dropFirst(5)))
  }
  var expired:Bool{Date().timeIntervalSince1970-Double(receivedAt)>600}
}
struct ReadyAchievement:Codable,Identifiable,Equatable {
  var id:UInt32{key}
  let key:UInt32,internalName:String,name:String,description:String
  let hidden:Bool,stateKnown:Bool,unlocked:Bool
  let unlockedAt:UInt32?
  let progress:Double?
  let icon:String?,lockedIcon:String?
}
struct ReadySocialPrivacy:Decodable {
  let profilePrivacy:String,gameDetailsPrivacy:String,playtimePrivacy:String
  let profilePrivacyKnown:Bool,gameDetailsPrivacyKnown:Bool,playtimePrivacyKnown:Bool
}
struct ReadyAchievementsPage:Decodable {
  let appID:UInt32?
  let gameID:String?
  let total:Int,unlocked:Int,offset:Int,hasMore:Bool
  let schemaMatchesState:Bool,personalStateComplete:Bool
  let schemaHash:UInt32,schemaVersion:Int
  let achievements:[ReadyAchievement]
}
enum ReadySocialData {
  static func isValidAccountID(_ id:String)->Bool {
    UInt64(id) != nil || (id.count>=16 && id.count<=64 && id.allSatisfy{$0.isLetter || $0.isNumber || $0=="_" || $0=="-"})
  }
  static func decode<T:Decodable>(_ value:Any?,as:T.Type)->T?{
    guard let value,JSONSerialization.isValidJSONObject(value),
      let bytes=try?JSONSerialization.data(withJSONObject:value),bytes.count<=3*1024*1024 else{return nil}
    return try?JSONDecoder().decode(T.self,from:bytes)
  }
  static func message(_ raw:Any?)->ReadyChatMessage?{
    guard let m=decode(raw,as:ReadyChatMessage.self),!m.id.isEmpty,m.id.utf8.count<=256,m.text.utf8.count<=16384,
      m.timestamp<=UInt32(clamping:Int(Date().timeIntervalSince1970)+60),
      isValidAccountID(m.friendID),isValidAccountID(m.senderID),["server_confirmed","sending","unconfirmed","failed"].contains(m.state)else{return nil}
    return m
  }
  static func invite(_ raw:Any?)->ReadyGameInvite?{
    guard let i=decode(raw,as:ReadyGameInvite.self),UUID(uuidString:i.id) != nil,!i.expired,
      i.receivedAt>0,i.receivedAt<=Int64(Date().timeIntervalSince1970)+60,(i.connectString?.utf8.count ?? 0)<=4096,
      i.appID==nil || i.appID!>0,(i.lobbyID?.utf8.count ?? 0)<=32,
      i.kind != "lobby" || (i.lobbyID != nil && i.connectString==nil),
      i.kind != "game" || (i.connectString != nil && i.lobbyID==nil),
      i.friendID==nil || isValidAccountID(i.friendID!),["game","lobby"].contains(i.kind)else{return nil}
    return i
  }
  static func achievements(_ raw:Any?,app:UInt32=0,gameID:String?=nil,offset:Int)->ReadyAchievementsPage?{
    guard let page=decode(raw,as:ReadyAchievementsPage.self),
      (app==0 || page.appID==app),
      (gameID==nil || page.gameID==gameID || (page.appID != nil && String(page.appID!)==gameID)),
      page.offset==offset,
      page.schemaMatchesState,page.schemaVersion>=0,page.total>=0,page.total<=20000,
      page.unlocked>=0,page.unlocked<=page.total,page.offset>=0,page.offset<=page.total,
      page.achievements.count<=200,page.achievements.count<=page.total-page.offset,
      page.hasMore==(page.offset+page.achievements.count<page.total),
      !page.hasMore || !page.achievements.isEmpty,
      Set(page.achievements.map(\.key)).count==page.achievements.count,
      page.achievements.allSatisfy({item in
        item.internalName.utf8.count<=1024 && item.name.utf8.count<=1024 && item.description.utf8.count<=4096 &&
        (item.icon?.utf8.count ?? 0)<=2048 && (item.lockedIcon?.utf8.count ?? 0)<=2048 &&
        (item.progress.map{$0.isFinite && (0...1).contains($0)} ?? true) &&
        (!item.unlocked || item.stateKnown) && (item.unlockedAt==nil || item.unlocked) &&
        (!item.hidden || item.unlocked || item.description.isEmpty)
      })else{return nil}
    return page
  }
  static func error(_ event:[String:Any],store:Store = .steam)->String{
    let storeName=store.title
    switch event["code"]as?String ?? ""{
    case "not_online","disconnected","service_disconnected":return loc("%1$@ non è connesso. Riconnettiti per continuare.", "\(storeName)")
    case "not_a_friend":return loc("Questa funzione richiede un’amicizia %1$@ accettata.", "\(storeName)")
    case "request_no_longer_pending":return loc("La richiesta di amicizia non è più in attesa.")
    case "chat_send_rejected":
      if sendWasRejected(event){
        if event["steamResult"]as?String=="InvalidParam"{return loc("Ready ha inviato una richiesta non valida a %1$@. Il messaggio non è stato inviato.", "\(storeName)")}
        return loc("%1$@ ha rifiutato il messaggio. Non è stato inviato.", "\(storeName)")
      }
      return loc("L’invio non è stato confermato da %1$@. Non verrà ripetuto automaticamente.", "\(storeName)")
    case "chat_send_unconfirmed":return loc("L’invio non è stato confermato da %1$@. Non verrà ripetuto automaticamente.", "\(storeName)")
    case "chat_history_unavailable":return loc("La cronologia non è disponibile.")
    case "invite_expired":return loc("Questo invito è scaduto.")
    case "invite_game_unknown":return loc("%1$@ non ha indicato il gioco associato all’invito.", "\(storeName)")
    case "game_join_not_published":return loc("Il gioco non ha pubblicato una modalità di accesso utilizzabile.")
    case "achievement_schema_changed":return loc("Gli obiettivi sono cambiati durante la lettura. Aggiorna per riprovare.")
    case "achievement_schema_unavailable","achievement_state_unavailable":return loc("%1$@ non ha reso disponibili questi obiettivi.", "\(storeName)")
    case "social_unavailable","unsupported_operation","unsupported_social_operation":return loc("Questa funzione richiede il componente social aggiornato.")
    case "privacy_settings_unavailable":return loc("%1$@ non ha reso disponibili le impostazioni di privacy.", "\(storeName)")
    case "busy":return loc("%1$@ sta elaborando altre richieste. Riprova tra poco.", "\(storeName)")
    case "cancelled":return loc("Richiesta annullata.")
    case "steam_error","epic_error":return loc("%1$@ non ha completato la richiesta. Aggiorna per riprovare.", "\(storeName)")
    case "invalid_request":return loc("Ready ha inviato una richiesta non valida al servizio %1$@.", "\(storeName)")
    case "timeout","network_error":return loc("%1$@ non ha risposto in tempo. Un invio potrebbe essere già arrivato: non verrà ripetuto automaticamente.", "\(storeName)")
    default:return (event["message"]as?String) ?? loc("Operazione non confermata da %1$@.", "\(storeName)")
    }
  }
  static func sendWasRejected(_ event:[String:Any])->Bool{
    guard event["type"]as?String=="error" && event["code"]as?String=="chat_send_rejected" else{return false}
    if let reason=event["reasonEnum"]as?String{
      return reason=="um_result" && (event["steamResult"]as?String).map{!$0.isEmpty && $0 != "OK"}==true
    }
    return event["rejected"]as?Bool==true
  }
  static func error(_ event:[String:Any],operation:String,store:Store = .steam)->String{
    let prefix:String
    switch operation{
    case "chat_history":prefix=loc("Cronologia: ")
    case "chat_send":prefix=loc("Invio: ")
    case "achievements":prefix=loc("Obiettivi: ")
    case "friends":prefix=loc("Amici: ")
    case "set_presence":prefix=loc("Visibilità: ")
    case "invite_to_game","prepare_join","dismiss_invite":prefix=loc("Invito: ")
    default:prefix=""
    }
    return prefix+error(event,store:store)
  }
}

@MainActor final class ReadySocialCoordinator {
  static let steamMessageByteLimit = 4096
  let network:ReadyStoreSession
  var onChange:(()->Void)?
  var onJoin:((ReadyGameInvite)->Void)?
  var onIdentityChanged:(()->Void)?
  var isConversationVisible:(String)->Bool={_ in false}
  private(set)var messages=[String:[ReadyChatMessage]]()
  private(set)var invites=[ReadyGameInvite]()
  private(set)var loadingFriends=Set<String>(),sendingFriends=Set<String>(),processingInvites=Set<String>()
  private(set)var notice=""
  private(set)var typing=[String:Date]()
  private(set)var unread=[String:Int](),joinAvailable=[UInt32:Bool]()
  private(set)var privacy:ReadySocialPrivacy?
  private(set)var requestedPresence:String?
  private var seenEpicInvites = [String]()
  var onEpicInvite: ((EpicInviteKind, String?) -> Void)?
  var unreadCount:Int{unread.values.reduce(0,+)+invites.filter{!$0.expired}.count}
  private var requests=Set<String>(),account="",generation:UUID,requestEpoch=UUID()
  private var drafts=[String:String]()
  private var draftRevisions=[String:UUID]()
  private var connected=false,applyingPresence=false,preferredPresence:String?
  private var presenceInFlight:String?
  var supportsPresenceAndChatControls: Bool {
    network.store != .epic
  }
  private var friendActionsInFlight = Set<String>()
  /// The user's selected visibility, not a guessed Online default. The SDK
  /// owner's cached desired state alone is not evidence of published presence.
  var sdkPersonaState:UInt32? {
    switch (requestedPresence ?? preferredPresence ?? network.state.presence).lowercased() {
    case "online":return 1
    case "busy":return 2
    case "away":return 3
    case "snooze":return 4
    case "lookingtotrade":return 5
    case "lookingtoplay":return 6
    case "invisible":return 7
    default:return nil
    }
  }
  private let preferenceURL:URL
  init(network:ReadyStoreSession,preferenceURL:URL){
    self.network=network;self.preferenceURL=preferenceURL;generation=network.generation
    if let data=try?Data(contentsOf:preferenceURL),let value=try?JSONSerialization.jsonObject(with:data)as?[String:String],
      let choice=value["presence"],["online","away","busy","invisible"].contains(choice){preferredPresence=choice}
    network.onSocialEvent={[weak self]in self?.receive($0)}
    updateConnection()
  }
  func stop(){
    invalidateRequests()
    network.onSocialEvent=nil;onChange=nil;onJoin=nil;onEpicInvite=nil;onIdentityChanged=nil;clearPrivateState()
  }
  private func invalidateRequests(){
    requestEpoch=UUID();let pending=requests;requests.removeAll()
    markSendsUnconfirmed();loadingFriends.removeAll();sendingFriends.removeAll();processingInvites.removeAll();applyingPresence=false;presenceInFlight=nil;requestedPresence=nil
    friendActionsInFlight.removeAll()
    for id in pending{network.cancel(id)}
  }
  private func clearPrivateState(){
    seenEpicInvites.removeAll()
    messages.removeAll();invites.removeAll();typing.removeAll();unread.removeAll();joinAvailable.removeAll();drafts.removeAll();draftRevisions.removeAll();notice=""
    privacy=nil
  }
  func updateConnection(){
    if generation != network.generation{generation=network.generation;invalidateRequests();connected=false}
    let identity=network.state.connection=="logged_out" ? "":network.state.steamID
    if identity != account{
      invalidateRequests();account=identity;clearPrivateState();connected=false;onIdentityChanged?()
    }
    let becameOnline=network.state.online && !connected;connected=network.state.online
    if !connected{invalidateRequests()}
    if let requestedPresence,network.state.presence==requestedPresence,(!applyingPresence || presenceInFlight==requestedPresence){self.requestedPresence=nil}
    let playing=network.state.playingBlockedByOtherClient==true ? network.state.otherClientPlayingAppID:nil
    joinAvailable=joinAvailable.filter{$0.key==playing}
    if becameOnline {
      // Steam can authenticate and return the roster before chat is online.
      // Announce presence once per connection, before reading the friends cache.
      if let preferredPresence {
        setPresence(preferredPresence,persist:false)
      } else if network.store == .steam, !account.isEmpty, network.state.presence == "offline",
                !FileManager.default.fileExists(atPath:preferenceURL.path) {
        setPresence("online",persist:false)
      }
      refresh()
    }
    invites.removeAll{$0.expired};typing=typing.filter{Date().timeIntervalSince($0.value)<5};onChange?()
  }
  func draft(friend:String)->String{drafts[friend] ?? ""}
  func setDraft(_ text:String,friend:String){
    draftRevisions[friend]=UUID()
    if text.isEmpty{drafts.removeValue(forKey:friend)}else{drafts[friend]=text}
  }
  func showNotice(_ value:String){notice=value;onChange?()}
  func markRead(friend:String){unread[friend]=0}
  func requestJoinState(app:UInt32){
    guard app>0,network.state.playingBlockedByOtherClient==true,network.state.otherClientPlayingAppID==app else{return}
    request("game_join_state",options:["gameID":String(app)],reportError:false){[weak self]event in
      guard let self,self.network.state.playingBlockedByOtherClient==true,self.network.state.otherClientPlayingAppID==app else{return}
      if let available=event["joinAvailable"]as?Bool{self.joinAvailable[app]=available}
    }
  }
  func invite(friend:String,app:UInt32){
    request("invite_to_game",options:["friendID":friend,"steamID":friend,"gameID":String(app)]){[weak self]event in
      if event["requestSent"]as?Bool==true{self?.notice=loc("Invito inviato a %1$@; accettazione del destinatario non ancora confermata.", "\(self?.network.store.title ?? "Store")")}
    }
  }
  private func markSendsUnconfirmed(){
    for friend in Array(messages.keys){
      for index in messages[friend]!.indices where messages[friend]![index].state=="sending"{messages[friend]![index].state="unconfirmed"}
    }
  }
  private func request(_ operation:String,options:[String:Any]=[:],reportError:Bool=true,complete:@escaping([String:Any])->Void){
    guard connected else{if reportError{notice=loc("%1$@ non è connesso.", "\(network.store.title)")};onChange?();return}
    let epoch=generation,identity=account,context=requestEpoch
    var completed=false,requestID:String?
    let id=network.request(operation,options:options){[weak self]event in
      guard let self,self.generation==epoch,self.account==identity,self.requestEpoch==context else{return}
      guard ["result","error"].contains(event["type"]as?String ?? "")else{return}
      completed=true;if let requestID{self.requests.remove(requestID)}
      if reportError,event["type"]as?String=="error"{self.notice=ReadySocialData.error(event,operation:operation,store:self.network.store)}
      complete(event);self.onChange?()
    }
    requestID=id;if !completed{requests.insert(id)}
  }
  func refresh(){
    if let epic = network as? EpicClientSession {
      guard connected else { return }
      epic.refreshFriends { [weak self] event in
        guard event["type"] as? String == "error" else { return }
        self?.showNotice(ReadySocialData.error(event, operation: "social_snapshot", store: .epic))
      }
      return
    }
    request("social_snapshot"){[weak self]event in
      guard let self,let social=event["social"]as?[String:Any]else{return}
      for raw in social["invites"]as?[Any] ?? []{self.addInvite(raw)}
    }
    request("friends"){_ in}
    request("social_privacy",reportError:false){[weak self]event in
      if let value=ReadySocialData.decode(event,as:ReadySocialPrivacy.self),
        [value.profilePrivacy,value.gameDetailsPrivacy,value.playtimePrivacy].allSatisfy({["public","friends","private","unknown"].contains($0)}){self?.privacy=value}
    }
  }
  func setPresence(_ value:String,persist:Bool=true){
    guard supportsPresenceAndChatControls, ["online","away","busy","invisible"].contains(value) else{return}
    if persist {
      preferredPresence=value
      do{
        try FileManager.default.createDirectory(at:preferenceURL.deletingLastPathComponent(),withIntermediateDirectories:true,attributes:[.posixPermissions:0o700])
        try AtomicFile.writePrivate(JSONSerialization.data(withJSONObject:["presence":value]),to:preferenceURL)
      }catch{notice=loc("Impossibile salvare la preferenza di visibilità.")}
    }
    guard connected else{requestedPresence=nil;onChange?();return}
    requestedPresence=applyingPresence || network.state.presence != value ? value:nil
    guard !applyingPresence else{onChange?();return};applyingPresence=true;presenceInFlight=value;onChange?()
    request("set_presence",options:["presence":value]){[weak self]event in
      guard let self else{return};self.applyingPresence=false;self.presenceInFlight=nil
      if event["type"]as?String=="error",self.requestedPresence==value{self.requestedPresence=nil}
      if let desired=self.preferredPresence,desired != value{self.setPresence(desired,persist:false)}
      else if self.network.state.presence==value{self.requestedPresence=nil}
    }
  }
  func history(friend:String){
    guard friend != Self.serviceThread,supportsPresenceAndChatControls,connected,!loadingFriends.contains(friend)else{return}
    loadingFriends.insert(friend);onChange?()
    request("chat_history",options:["friendID":friend,"steamID":friend]){[weak self]event in
      guard let self else{return};self.loadingFriends.remove(friend)
      if let rows=event["messages"]as?[Any]{for row in rows{if let m=ReadySocialData.message(row),m.friendID.caseInsensitiveCompare(friend) == .orderedSame{self.merge(m)}}}
    }
  }
  @discardableResult func send(friend:String,text:String)->Bool{
    guard supportsPresenceAndChatControls else { return false }
    let originalText=text
    let text=text.trimmingCharacters(in:.whitespacesAndNewlines)
    guard connected else{showNotice(loc("%1$@ non è connesso. La bozza è stata conservata.", "\(network.store.title)"));return false}
    guard !text.isEmpty,!sendingFriends.contains(friend)else{return false}
    let limit = Self.steamMessageByteLimit
    guard text.utf8.count<=limit else{showNotice(loc("Il messaggio supera il limite di %1$@ byte. La bozza è stata conservata.", "\(limit)"));return false}
    guard network.state.friends.contains(where:{$0.id.caseInsensitiveCompare(friend) == .orderedSame && $0.relationship=="Friend"})else{
      showNotice(loc("Questa funzione richiede un’amicizia %1$@ accettata. La bozza è stata conservata.", "\(network.store.title)"));return false
    }
    if draft(friend:friend)==originalText{setDraft("",friend:friend)}
    let submittedDraftRevision=draftRevisions[friend]
    let id=UUID().uuidString;let pending=ReadyChatMessage(id:"pending:"+id,friendID:friend,senderID:account,text:text,
      timestamp:UInt32(clamping:Int(Date().timeIntervalSince1970)),ordinal:0,outgoing:true,state:"sending")
    merge(pending);sendingFriends.insert(friend);onChange?()
    request("chat_send",options:["friendID":friend,"steamID":friend,"message":text,"messageID":id]){[weak self]event in
      guard let self else{return};self.sendingFriends.remove(friend)
      if event["serverAcknowledged"]as?Bool==true,let message=ReadySocialData.message(event["message"]),
        message.friendID.caseInsensitiveCompare(friend) == .orderedSame,message.outgoing,message.senderID.caseInsensitiveCompare(self.account) == .orderedSame,message.state=="server_confirmed"{
        self.messages[friend]?.removeAll{$0.id==pending.id};self.merge(message);self.notice=loc("Messaggio accettato da %1$@.", "\(self.network.store.title)")
      }else if let index=self.messages[friend]?.firstIndex(where:{$0.id==pending.id}){
        let rejected=ReadySocialData.sendWasRejected(event)
        self.messages[friend]?[index].state=rejected ? "failed":"unconfirmed"
        if rejected,self.draftRevisions[friend]==submittedDraftRevision,self.draft(friend:friend).isEmpty{
          self.setDraft(originalText,friend:friend)
        }
      }
    }
    return true
  }
  func friendAction(_ operation:String,friend:String,completion:(([String:Any])->Void)? = nil){
    guard ["add_friend","remove_friend","block_friend","unblock_friend","accept_friend_request","decline_friend_request"].contains(operation)else{return}
    let target = friend.lowercased()
    guard connected, friendActionsInFlight.insert(target).inserted else {
      let event = ["type": "error", "code": connected ? "busy" : "not_online"]
      showNotice(ReadySocialData.error(event, operation: operation, store: network.store))
      completion?(event)
      return
    }
    request(operation,options:["friendID":friend,"steamID":friend]){[weak self]event in
      self?.friendActionsInFlight.remove(target)
      defer { completion?(event) }
      guard let self,event["type"]as?String=="result"else{return}
      if event["serverAcknowledged"] as? Bool == true {
        self.notice = loc("%1$@ ha confermato l’operazione.", "\(self.network.store.title)")
      } else if event["status"] as? String == "unchanged" {
        self.notice = loc("Nessuna modifica necessaria.")
      } else if event["requestSent"] as? Bool == true {
        self.notice = loc("Richiesta trasmessa. La conferma di %1$@ è ancora in attesa.", "\(self.network.store.title)")
      } else {
        self.notice = loc("Operazione non confermata da %1$@.", "\(self.network.store.title)")
      }
    }
  }
  func accept(_ invite:ReadyGameInvite){
    guard network.store == .steam, invite.epicKind == nil, connected,!invite.expired,invites.contains(invite),!processingInvites.contains(invite.id)else{return}
    processingInvites.insert(invite.id);onChange?()
    request("prepare_join",options:["inviteID":invite.id]){[weak self]event in
      guard let self else{return};self.processingInvites.remove(invite.id)
      guard event["type"]as?String=="result",let i=ReadySocialData.invite(event["invite"]),i.id==invite.id else{return};self.onJoin?(i)
    }
  }
  func dismiss(_ invite:ReadyGameInvite){
    guard invites.contains(invite) else { return }
    if network.store == .epic, invite.epicKind != nil {
      invites.removeAll { $0.id == invite.id }
      onChange?()
      return
    }
    guard connected,!processingInvites.contains(invite.id)else{return}
    processingInvites.insert(invite.id);onChange?()
    request("dismiss_invite",options:["inviteID":invite.id]){[weak self]event in
      guard let self else{return};self.processingInvites.remove(invite.id)
      if event["dismissed"]as?Bool==true{self.invites.removeAll{$0.id==invite.id}}
    }
  }
  private func addInvite(_ raw:Any?) {
    guard network.store == .steam, let invite = ReadySocialData.invite(raw),
          !invites.contains(where:{$0.id == invite.id}) else { return }
    appendInvite(invite)
  }

  private func appendInvite(_ invite:ReadyGameInvite) {
    invites = Array((invites + [invite]).suffix(50))
    let delay = max(0, Double(invite.receivedAt) + 600 - Date().timeIntervalSince1970)
    DispatchQueue.main.asyncAfter(deadline:.now()+delay) { [weak self] in
      guard let self, let index = self.invites.firstIndex(of:invite) else { return }
      self.invites.remove(at:index)
      self.onChange?()
    }
  }

  static let serviceThread = "ready:store-invites"

  func threadID(for invite:ReadyGameInvite) -> String {
    if let id = invite.friendID, network.state.friends.contains(where: { $0.id == id && $0.relationship == "Friend" }) { return id }
    return Self.serviceThread
  }

  var unassignedThread: SteamFriendState? {
    guard invites.contains(where: { !$0.expired && threadID(for:$0) == Self.serviceThread }) else { return nil }
    return SteamFriendState(id:Self.serviceThread, displayName:network.store.title, presence:"unknown", store:network.store)
  }

  func badge(for friend:String) -> Int {
    (unread[friend] ?? 0) + invites.filter { !$0.expired && threadID(for:$0) == friend }.count
  }

  func conversation(friend:String, titleForApp:(UInt32)->String) -> [ReadyChatMessage] {
    var rows = messages[friend] ?? []
    for invite in invites where !invite.expired && threadID(for:invite) == friend {
      let title = invite.epicTitle ?? invite.appID.map(titleForApp) ?? ""
      let action = invite.epicKind?.title ?? (invite.kind == "lobby" ? loc("Lobby") : loc("Inviti ai giochi"))
      rows.append(ReadyChatMessage(id:"invite-" + invite.id, friendID:friend, senderID:friend,
        text:title.isEmpty ? action : action + " · " + title, timestamp:UInt32(clamping:invite.receivedAt),
        ordinal:.max, outgoing:false, state:"invite", invitation:invite))
    }
    return rows.sorted { ($0.timestamp,$0.ordinal,$0.id) < ($1.timestamp,$1.ordinal,$1.id) }
  }
  private func merge(_ message:ReadyChatMessage,incoming:Bool=false){
    guard message.friendID.caseInsensitiveCompare(account) != .orderedSame,
      (message.outgoing ? message.senderID.caseInsensitiveCompare(account) == .orderedSame : message.senderID.caseInsensitiveCompare(message.friendID) == .orderedSame) else{return}
    if messages[message.friendID]?.contains(where:{$0.id==message.id}) != true {
      if messages.count>=32,messages[message.friendID]==nil,let old=messages.keys.sorted().first{messages.removeValue(forKey:old)}
      messages[message.friendID,default:[]].append(message)
      messages[message.friendID]=Array((messages[message.friendID] ?? []).sorted{($0.timestamp,$0.ordinal,$0.id)<($1.timestamp,$1.ordinal,$1.id)}.suffix(200))
      if incoming && !message.outgoing {
        ReadyInterfaceSounds.play(.message)
        if !isConversationVisible(message.friendID) { unread[message.friendID, default: 0] += 1 }
      }
    }
  }
  private func receiveEpicInvite(_ raw: Any?) {
    guard network.store == .epic, !account.isEmpty, network.state.online, network.state.steamID == account,
          network.generation == generation, let item = raw as? [String:Any],
          let key = item["key"] as? String, EpicInviteEvent.isHex(key,length:64),
          let label = item["kind"] as? String, let kind = EpicInviteKind(rawValue:label) else { return }
    let source = item["deployment"] as? String ?? ""
    let fingerprint = source + ":" + key
    guard !seenEpicInvites.contains(fingerprint) else { return }
    let sender = (item["sender"] as? String).flatMap { id in
      network.state.friends.first { $0.store == .epic && $0.id == id }
    }
    if let sender, sender.relationship != "Friend" { return }
    seenEpicInvites.append(fingerprint)
    if seenEpicInvites.count > 256 { seenEpicInvites.removeFirst() }
    var invite = ReadyGameInvite(id:UUID().uuidString, friendID:sender?.id, appID:nil, lobbyID:nil,
                                 connectString:nil, receivedAt:Int64(Date().timeIntervalSince1970), kind:"epic." + label)
    invite.epicTitle = item["title"] as? String
    appendInvite(invite)
    onEpicInvite?(kind, invite.epicTitle)
  }

  private func receive(_ event:[String:Any]){
    guard connected else{return};let raw=event["social"]
    switch event["type"]as?String{
    case "chat_message":if let m=ReadySocialData.message(raw){merge(m,incoming:true)}
    case "game_invite":if network.store == .steam { addInvite(raw) }
    case "epic_invite":receiveEpicInvite(raw)
    case "chat_typing":
      if let value=raw as?[String:Any],let id=value["friendID"]as?String{
        let now=Date();typing[id]=now
        DispatchQueue.main.asyncAfter(deadline:.now()+5){[weak self]in
          guard let self,self.typing[id]==now else{return};self.typing.removeValue(forKey:id);self.onChange?()
        }
      }
    case "rich_presence":
      if let value=raw as?[String:Any],value["friendID"]as?String==account,let app=value["appID"]as?NSNumber,
        let values=value["values"]as?[String:String]{joinAvailable[app.uint32Value]=values["connect"]?.isEmpty==false}
    default:break
    }
    onChange?()
  }
}

// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore
import XCTest

@testable import ReadyLauncher

/// No store service is started. Record actions so a mere focus change or
/// a stale projection can never send or modify an account unnoticed.
@MainActor private final class SocialFixture: ReadyStoreSession {
  let profile = UUID(), generation = UUID()
  let store: Store
  var state: SteamClientState
  var onChange: ((SteamClientState) -> Void)?
  var onSocialEvent: (([String:Any]) -> Void)?
  var mutations: [String] = []
  var presenceRequests: [String] = []

  init(_ store: Store = .steam) {
    self.store = store
    state = SteamClientState(connection:"online", displayName:"Demo",steamID:"1000",presence:"online",
        friends:[SteamFriendState(id:"1001",displayName:"Orbite",presence:"online",
                        gameID:"123",gameName:String(repeating:"Orbit ", count:28), store:store),
                 SteamFriendState(id:"1002",displayName:String(repeating:"Nova ",count:26),
                        presence:"online",store:store)])
  }

  func request(_ operation:String, options:[String:Any], event:@escaping ([String:Any])->Void) -> String {
    if operation == "set_presence", let value = options["presence"] as? String {
      presenceRequests.append(value)
    }
    if operation == "chat_history" {
      let friend = options["friendID"] as? String ?? ""
      let messages: [[String:Any]] = [false,true].enumerated().map { index,sent in
        ["id":"fixture-\(friend)-\(index)", "friendID":friend, "senderID":sent ? "1000" : friend,
         "text":sent ? "Risposta di prova" : "Messaggio di prova", "timestamp":1_790_000_000 + index,
         "ordinal":index, "outgoing":sent, "state":"server_confirmed"]
      }
      event(["type":"result","messages":messages])
    } else {
      if !["friends","social_snapshot","social_privacy"].contains(operation) { mutations.append(operation) }
      event(["type":"result"])
    }
    return UUID().uuidString
  }
  func cancel(_ id:String) {}
}

final class SocialPresentationTests: XCTestCase {
  @MainActor private func model(_ service: SocialFixture) -> ReadySocialCoordinator {
    ReadySocialCoordinator(network:service,
      preferenceURL: FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString))
  }
  @MainActor func testSteamInitializesOfflineChatOncePerConnectionWithoutSavingADefault() {
    let service = SocialFixture()
    service.state.presence = "offline"
    service.state.steamID = ""
    let url = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
    let social = ReadySocialCoordinator(network:service, preferenceURL:url)
    XCTAssertTrue(service.presenceRequests.isEmpty)
    service.state.steamID = "1000"
    social.updateConnection()
    social.updateConnection()
    social.refresh()
    XCTAssertEqual(service.presenceRequests, ["online"])
    service.state.connection = "reconnecting"
    social.updateConnection()
    service.state.connection = "online"
    social.updateConnection()
    XCTAssertEqual(service.presenceRequests, ["online", "online"])
    XCTAssertFalse(FileManager.default.fileExists(atPath:url.path))
  }

  @MainActor func testSteamRespectsExistingPresenceAndNeverPublishesOverUnreadablePreferences() throws {
    let service = SocialFixture()
    service.state.presence = "away"
    let url = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
    defer { try? FileManager.default.removeItem(at:url) }
    ReadySocialCoordinator(network:service, preferenceURL:url).stop()
    XCTAssertTrue(service.presenceRequests.isEmpty)
    service.state.presence = "offline"
    try Data("invalid".utf8).write(to:url)
    ReadySocialCoordinator(network:service, preferenceURL:url).stop()
    XCTAssertTrue(service.presenceRequests.isEmpty)
    try Data(#"{"presence":"invisible"}"#.utf8).write(to:url)
    ReadySocialCoordinator(network:service, preferenceURL:url).stop()
    XCTAssertEqual(service.presenceRequests, ["invisible"])
    let epic = SocialFixture(.epic)
    epic.state.presence = "offline"
    model(epic).stop()
    XCTAssertTrue(epic.presenceRequests.isEmpty)
  }

  @MainActor func testPresenceAccessoryDoesNotKeepOnlineWhenChatIsOffline() throws {
    _ = NSApplication.shared
    let service = SocialFixture()
    let social = model(service)
    let accessory = ReadySocialOnlineAccessory(steamModel:social)
    let menu = try XCTUnwrap(accessory.subviews.first as? MetalDropdownButton)
    XCTAssertEqual(menu.selectedIndex, 0)
    service.state.presence = "offline"
    accessory.update()
    XCTAssertEqual(menu.selectedIndex, -1)
    XCTAssertEqual(menu.titleOfSelectedItem, loc("Offline"))
    XCTAssertTrue(menu.isEnabled)
  }

  @MainActor private func exercise(width:CGFloat = 900, height:CGFloat = 620, _ test:(ReadyPagePresenter, ReadyWindow)throws->Void) rethrows {
    _ = NSApplication.shared
    let frame = CGRect(x:0,y:0,width:width,height:height)
    let window = ReadyWindow(contentRect:frame,styleMask:.borderless,backing:.buffered,defer:true)
    window.isReleasedWhenClosed = false
    let host = FlippedSocialPaneView(frame:frame)
    window.contentView = host
    let presenter = ReadyPagePresenter(window:{window},host:{host})
    defer {
      _ = presenter.detachForSession()
      window.contentView = nil
      window.close()
    }
    try test(presenter,window)
  }

  @MainActor private func mount(_ body:NSView, in presenter:ReadyPagePresenter, selected:String = "friends",
                                onTab:@escaping(String)->Void = { _ in }) {
    let sections = [("friends","Amici e chat"), ("requests","Richieste (13)"), ("add","Aggiungi")]
    presenter.configureNavigation(title:"",tabs:sections.map { entry in
      ReadyPageTab(id:entry.0,title:entry.1,action:{onTab(entry.0)})
    },selected:selected,onBack:{ onTab("home") }, trailingAccessory:ReadySocialOnlineAccessory(),social:true)
    presenter.present(title:"",message:"",content:body,actions:[]){ _ in }
    presenter.layoutCurrentNow()
  }

  @MainActor func testSocialHeaderAndConversationNeverOverlap() throws {
    try exercise { presenter,window in
      let network = SocialFixture()
      let coordinator = model(network)
      let body = ReadySocialView(steamModel:coordinator)
      mount(body,in:presenter)
      let list = try XCTUnwrap(body.displayList)
      let index = try XCTUnwrap(body.rowIndex(forFriendKey:"steam:1002"))
      body.selectDisplayRow(index,version:list.version,activate:false)
      let projection = DisplayPageControls()
      projection.select(presenter.displayDocument,title:"",message:"")
      let header = try XCTUnwrap(presenter.displaySocialNavigation as? ReadySocialNavigation)
      for size in [CGSize(width:900,height:620), .init(width:1440,height:810), .init(width:1920,height:1080),
                   .init(width:720,height:540), .init(width:560,height:620)] {
        presenter.projectionViewport = size
        presenter.layoutCurrentNow()
        let geometry = SocialPageGeometry(.init(origin:.zero,size:size))
        let viewport = try XCTUnwrap(body.enclosingScrollView)
        XCTAssertEqual(viewport.frame,geometry.body)
        XCTAssertEqual(header.frame,geometry.header)
        XCTAssertFalse(header.frame.intersects(viewport.frame))
        // Nothing of the page reaches the header of Home and Browse.
        XCTAssertTrue(header.subviews.allSatisfy { $0.frame.minY >= 84 && header.bounds.contains($0.frame) })
        let controls = try XCTUnwrap(projection.capture())
        let peer = try XCTUnwrap(controls.elements.first { $0.role == "label" && $0.title.hasPrefix("Nova ") })
        let options = try XCTUnwrap(controls.elements.first { $0.context == "social.options" })
        let input = try XCTUnwrap(controls.elements.first { $0.maxUTF8Bytes != nil })
        let send = try XCTUnwrap(controls.elements.first { $0.context == "social.send" })
        let history = try XCTUnwrap(controls.elements.first { $0.rows.first?.kind == .message })
        XCTAssertLessThan(peer.x + peer.width,options.x)
        XCTAssertLessThan(input.x + input.width,send.x)
        XCTAssertLessThanOrEqual(history.y+history.height,input.y)
        XCTAssertEqual(history.rows.compactMap(\.outgoing),[false,true])
        XCTAssertGreaterThanOrEqual(input.width,100)
        XCTAssertLessThanOrEqual(send.x + send.width,controls.width+1)
        XCTAssertLessThanOrEqual(send.y + send.height,controls.height+1)
        if size.width >= 900 { XCTAssertLessThanOrEqual(controls.height,viewport.bounds.height+1) }
        viewport.contentView.scroll(to:.init(x:0,y:200))
        XCTAssertEqual(header.frame,geometry.header)
      }
      presenter.projectionViewport = nil
      XCTAssertEqual(window.contentView?.bounds.width,900)
      XCTAssertTrue(network.mutations.isEmpty)
    }
  }

  @MainActor func testSocialLineTracksTheLastInputWithoutChangingPagesOrDrawingOnBothGPUs() throws {
    try exercise { presenter,window in
      let network = SocialFixture()
      let body = ReadySocialView(steamModel:model(network))
      var routed: [String] = []
      mount(body,in:presenter,onTab:{routed.append($0)})
      let header = try XCTUnwrap(presenter.displaySocialNavigation as? ReadySocialNavigation)
      @MainActor func check(_ index:Int) throws {
        let marker = try XCTUnwrap(header.indicatorFrame)
        let tab = header.buttons[index]
        XCTAssertEqual(marker.midX,tab.frame.midX,accuracy:0.1)
        XCTAssertEqual(marker.width,tab.frame.width - 24,accuracy:0.1)
        XCTAssertGreaterThan(marker.minY,tab.frame.maxY)
        XCTAssertTrue(header.current === header.buttons[0])
        XCTAssertTrue(routed.isEmpty)
      }
      window.makeFirstResponder(header)
      try check(0)
      @MainActor func move(_ tab:SocialTabButton?) throws {
        let frame = tab?.frame ?? CGRect(x:200,y:300,width:10,height:10)
        let location = header.convert(CGPoint(x:frame.midX,y:frame.midY),to:nil)
        let event = try XCTUnwrap(NSEvent.mouseEvent(with:.mouseMoved,location:location,modifierFlags:[],timestamp:0,
          windowNumber:window.windowNumber,context:nil,eventNumber:1,clickCount:0,pressure:0))
        window.sendEvent(event)
      }
      try move(header.buttons[2])
      try check(2)
      XCTAssertTrue(presenter.handleController(.move(.right)))
      try check(1)
      try move(nil)
      try check(0)
      try move(header.buttons[2])
      try check(2)
      try move(nil)
      try check(0)
      presenter.projectionViewport = CGSize(width:1280,height:720)
      XCTAssertNil(header.indicatorFrame)
      try move(header.buttons[2])
      XCTAssertNil(header.indicatorFrame)
      presenter.projectionViewport = nil
      try check(0)
      XCTAssertTrue(network.mutations.isEmpty)
    }
  }

  @MainActor func testNavigationAndVersionedHeaderActions() throws {
    try exercise { presenter,window in
      let network = SocialFixture()
      let body = ReadySocialView(steamModel:model(network))
      var routed: [String] = []
      mount(body,in:presenter,onTab:{routed.append($0)})
      let header = try XCTUnwrap(presenter.displaySocialNavigation as? ReadySocialNavigation)
      window.makeFirstResponder(header)
      XCTAssertTrue(presenter.handleController(.move(.down)))
      XCTAssertTrue(window.firstResponder is NSTableView)
      XCTAssertEqual(body.selectedFriendID,"1001")
      XCTAssertTrue(presenter.handleController(.move(.right)))
      XCTAssertTrue(window.firstResponder is NSTextView)
      window.makeFirstResponder(header)
      XCTAssertTrue(presenter.handleController(.move(.right)))
      XCTAssertTrue(window.firstResponder === header.buttons[1])
      let actions = DisplayPageControls()
      actions.select(header,title:"",message:"")
      let first = try XCTUnwrap(actions.capture())
      let tab = try XCTUnwrap(first.elements.first(where: { $0.context == "social.nav.requests" }))
      let choose = DisplayPageInput(version:first.version,id:tab.id,value:0,text:nil,activate:true,context:nil,scroll:nil)
      actions.invoke(choose)
      XCTAssertEqual(routed,["requests"])
      actions.invoke(choose)
      XCTAssertEqual(routed,["requests"])
      mount(ReadyRequestsView(steamModel:body.steamModel,epicModel:nil),in:presenter,selected:"requests",
            onTab:{routed.append($0)})
      XCTAssertTrue(presenter.moveSocialTab(1))
      XCTAssertEqual(routed,["requests","add"])
      mount(ReadyRequestsView(steamModel:body.steamModel,epicModel:nil),in:presenter,selected:"add",
            onTab:{routed.append($0)})
      XCTAssertFalse(presenter.moveSocialTab(1))
      XCTAssertEqual(routed,["requests","add"])
      XCTAssertTrue(network.mutations.isEmpty)
    }
  }

  @MainActor func testNewRecipientRejectsDelayedActionsAndKeepsLocalDrafts() throws {
    try exercise { presenter,_ in
      let network = SocialFixture()
      let coordinator = model(network)
      let body = ReadySocialView(steamModel:coordinator)
      mount(body,in:presenter)
      let controls = DisplayPageControls()
      controls.select(presenter.displayDocument,title:"",message:"")
      @MainActor func show(_ id:String) throws {
        let version = try XCTUnwrap(body.displayList?.version)
        body.selectDisplayRow(try XCTUnwrap(body.rowIndex(forFriendKey:"steam:"+id)),version:version,activate:false)
        presenter.layoutCurrentNow()
      }
      try show("1001")
      let page = try XCTUnwrap(controls.capture())
      let draft = try XCTUnwrap(page.elements.first { $0.maxUTF8Bytes != nil })
      let field = DisplayPageInput(version:page.version,id:draft.id,value:0,text:"Prova",activate:false,context:nil,scroll:nil)
      controls.invoke(field)
      XCTAssertEqual(coordinator.draft(friend:"1001"),"Prova")
      let options = try XCTUnwrap(page.elements.first { $0.context == "social.options" })
      let removeIndex = try XCTUnwrap(options.options.firstIndex { $0.title == loc("Rimuovi") })
      let arm = DisplayPageInput(version:page.version,id:options.id,value:Double(removeIndex),text:nil,activate:true,context:nil,scroll:nil)
      controls.invoke(arm)
      XCTAssertTrue(network.mutations.isEmpty)
      XCTAssertFalse(coordinator.notice.isEmpty)
      try show("1002")
      controls.invoke(field)
      controls.invoke(arm)
      let second = try XCTUnwrap(controls.capture())
      XCTAssertNotEqual(page.version,second.version)
      controls.invoke(field)
      XCTAssertTrue(coordinator.draft(friend:"1002").isEmpty)
      XCTAssertTrue(network.mutations.isEmpty)
      try show("1001")
      XCTAssertEqual(controls.capture()?.elements.first { $0.maxUTF8Bytes != nil }?.text,"Prova")
    }
  }

  @MainActor func testNoAccountAndReadOnlyContactHaveNoComposer() throws {
    try exercise { presenter,_ in
      let controls = DisplayPageControls()
      let offline = ReadySocialView(steamModel:nil)
      var opened = 0
      offline.onOpenSettingsAccounts = { opened += 1 }
      mount(offline,in:presenter)
      controls.select(presenter.displayDocument,title:"",message:"")
      let unavailable = try XCTUnwrap(controls.capture())
      XCTAssertFalse(unavailable.elements.contains { $0.maxUTF8Bytes != nil })
      let signIn = try XCTUnwrap(unavailable.elements.first { $0.context == "social.empty.action" })
      controls.invoke(.init(version:unavailable.version,id:signIn.id,value:0,text:nil,activate:true,context:nil,scroll:nil))
      XCTAssertEqual(opened,1)
      _ = presenter.detachForSession()
      let network = SocialFixture(.epic)
      let social = ReadySocialView(steamModel:nil,epicModel:model(network))
      mount(social,in:presenter)
      let roster = try XCTUnwrap(social.displayList)
      social.selectDisplayRow(try XCTUnwrap(social.rowIndex(forFriendKey:"epic:1001")),version:roster.version,activate:false)
      controls.select(presenter.displayDocument,title:"",message:"")
      let view = try XCTUnwrap(controls.capture())
      XCTAssertFalse(view.elements.contains { $0.maxUTF8Bytes != nil })
      XCTAssertTrue(view.elements.contains { $0.role == "socialAvatar" })
      XCTAssertTrue(network.mutations.isEmpty)
    }
  }
}

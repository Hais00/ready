// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore
import XCTest
@testable import ReadyLauncher

@MainActor private final class InviteFixture: ReadyStoreSession {
  let profile = UUID()
  var generation = UUID()
  let store: Store
  var state = SteamClientState(connection:"online",steamID:"self")
  var onChange: ((SteamClientState) -> Void)?
  var onSocialEvent: (([String:Any]) -> Void)?
  var requests = [String]()

  init(_ store: Store) { self.store = store }

  func request(_ operation:String, options:[String:Any], event:@escaping ([String:Any])->Void) -> String {
    requests.append(operation)
    event(["type":"result"])
    return UUID().uuidString
  }
  func cancel(_ id: String) {}

  func model() -> ReadySocialCoordinator {
    ReadySocialCoordinator(network:self, preferenceURL:FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString))
  }
}

final class EpicInviteTests: XCTestCase {
  @MainActor func testUnknownEpicFriendsRemainVisibleBeforeLongOfflineList() throws {
    _ = NSApplication.shared
    let steam = InviteFixture(.steam), epic = InviteFixture(.epic)
    steam.state.friends = (0..<120).map {
      SteamFriendState(id:String($0),displayName:"Steam \($0)",presence:"offline",store:.steam)
    }
    epic.state.friends = (0..<8).map {
      SteamFriendState(id:String($0),displayName:"Epic \($0)",presence:"unknown",store:.epic)
    }
    epic.state.friends.append(.init(id:"blocked",displayName:"Hidden",presence:"unknown",relationship:"Blocked",store:.epic))
    let body = ReadySocialView(steamModel:steam.model(),epicModel:epic.model())
    body.update()
    let list = try XCTUnwrap(body.displayList)
    XCTAssertEqual(list.rows.filter { $0.kind == .contact }.count,128)
    XCTAssertEqual(list.rows.first?.badge,"8")
    XCTAssertEqual(list.rows[1].detail,loc("Presenza non disponibile"))
    XCTAssertEqual(body.rowIndex(forFriendKey:"epic:7"),8)
    XCTAssertNil(body.rowIndex(forFriendKey:"epic:blocked"))
    let filter = try XCTUnwrap(descendants(body).compactMap { $0 as? MetalDropdownButton }
      .first(where:{ $0.identifier?.rawValue == "social.filter" }))
    filter.selectItem(at:6)
    body.update()
    XCTAssertEqual(body.displayList?.rows.filter { $0.kind == .contact }.count,8)
    filter.selectItem(at:4)
    body.update()
    XCTAssertEqual(body.displayList?.rows.filter { $0.kind == .contact }.count,120)
  }

  @MainActor private func descendants(_ view:NSView) -> [NSView] {
    view.subviews + view.subviews.flatMap { descendants($0) }
  }

  @MainActor func testThreeInviteKindsDeduplicationLocalDismissalAndAccountChange() throws {
    _ = NSApplication.shared
    let epic = InviteFixture(.epic), user = String(repeating:"c",count:32)
    epic.state.friends = [.init(id:user,displayName:"Demo",presence:"unknown",store:.epic)]
    let model = epic.model()
    var notifications = [EpicInviteKind]()
    model.onEpicInvite = { kind, _ in notifications.append(kind) }
    for (n, kind) in ["lobby","session","custom"].enumerated() {
      let value:[String:Any] = ["kind":kind,"key":String(repeating:String(n),count:64),"sender":user,"payload":"discard"]
      for _ in 0..<2 { epic.onSocialEvent?(["type":"epic_invite","social":value]) }
    }
    XCTAssertEqual(notifications,[.lobby,.session,.custom])
    XCTAssertEqual(model.unreadCount,3)
    XCTAssertTrue(model.invites.allSatisfy { $0.friendID == user && $0.appID == nil && $0.connectString == nil })
    let view = ReadySocialView(steamModel:nil, epicModel:model)
    view.update()
    let list = try XCTUnwrap(view.displayList)
    view.selectDisplayRow(try XCTUnwrap(view.rowIndex(forFriendKey:"epic:"+user)), version:list.version, activate:false)
    let chat = try XCTUnwrap(descendants(view).compactMap { $0 as? ReadyMetalChatView }.first)
    XCTAssertFalse(chat.isHidden)
    XCTAssertEqual(Set(try XCTUnwrap(chat.displayList).rows.map(\.detail)),Set(notifications.map(\.title)))
    XCTAssertTrue(model.conversation(friend:"other",titleForApp:{String($0)}).isEmpty)
    let first = try XCTUnwrap(model.invites.first)
    model.accept(first)
    model.dismiss(first)
    XCTAssertEqual(model.unreadCount,2)
    XCTAssertFalse(epic.requests.contains("prepare_join") || epic.requests.contains("dismiss_invite"))
    epic.state.steamID = "changed"
    model.updateConnection()
    XCTAssertTrue(model.invites.isEmpty)
  }

  @MainActor func testInvalidBlockedAndStaleEventsAreIgnored() {
    let epic = InviteFixture(.epic), blocked = String(repeating:"a",count:32)
    epic.state.friends = [.init(id:blocked,displayName:"Hidden",presence:"unknown",relationship:"Blocked",store:.epic)]
    let model = epic.model()
    let key = String(repeating:"f",count:64)
    for value in [["kind":"custom","key":key,"sender":blocked],["kind":"join","key":key],["kind":"lobby","key":""]] {
      epic.onSocialEvent?(["type":"epic_invite","social":value])
    }
    epic.generation = UUID()
    epic.onSocialEvent?(["type":"epic_invite","social":["kind":"session","key":key]])
    XCTAssertTrue(model.invites.isEmpty)
  }

  @MainActor func testWorkerPipeDropsOldAccountAndOnlyRelaysValidatedEvents() async throws {
    let dir = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
    try FileManager.default.createDirectory(at:dir,withIntermediateDirectories:false)
    defer { try? FileManager.default.removeItem(at:dir) }
    let file = dir.appendingPathComponent("fixture")
    let script = #"""
    #!/bin/sh
    read request
    case "$request" in
      *aaaaaaaa*) sleep 0.1; kind=lobby ;;
      *) kind=session ;;
    esac
    echo '{"state":"live"}'
    printf '{"state":"invite","kind":"%s","key":"%064d","payload":"ignored"}\n' "$kind" 1
    read done
    """#
    try Data(script.utf8).write(to:file)
    try FileManager.default.setAttributes([.posixPermissions:0o700],ofItemAtPath:file.path)
    let service = EpicInviteService(executable:file)
    var events = [[String:Any]]()
    service.onInvite = { events.append($0) }
    defer { service.stop() }
    service.connect(account:"invalid",interactive:false)
    XCTAssertEqual(service.state,.idle)
    service.connect(account:String(repeating:"a",count:32),interactive:false)
    service.connect(account:String(repeating:"b",count:32),interactive:true)
    for _ in 0..<100 where events.isEmpty { try await Task.sleep(nanoseconds:20_000_000) }
    try await Task.sleep(nanoseconds:200_000_000)
    XCTAssertEqual(service.state,.live)
    XCTAssertEqual(events.compactMap{$0["kind"] as? String},["session"])
    XCTAssertNil(events.first?["payload"])
    service.stop()
    XCTAssertEqual(service.state,.idle)
  }
}

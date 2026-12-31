// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import XCTest
@testable import ReadyLauncher

final class ChatMediaTests: XCTestCase {
  func testSteamImageEmbedsAndCaptions() throws {
    let source = "https://images.steamusercontent.com/ugc/123/ABC/"
    for text in [source, "[img]" + source + "[/img]", "[img src=\"" + source + "\" height=\"400\"]"] {
      let image = try XCTUnwrap(ReadyChatImage.parse("ciao " + text))
      XCTAssertEqual(image.url.absoluteString,source)
      XCTAssertEqual(image.caption,"ciao")
    }
    let nested = "[img src=\"\(source)\"][url=\(source)]\(source)[/url][/img]"
    let media = try XCTUnwrap(ReadyChatImage.parse(nested))
    XCTAssertEqual(media.caption, "")
    XCTAssertEqual(media.url.absoluteString,source)
    let gif = #"[img src="https://giphy.com/gifs/example" thumbnail_src="https://media0.giphy.com/media/example/giphy.gif"]"#
    XCTAssertEqual(ReadyChatImage.parse(gif)?.url.host, "media0.giphy.com")
  }

  func testRejectsUntrustedSourcesAndUnusableAttachments() {
    for text in ["http://images.steamusercontent.com/ugc/x/", "https://steamusercontent.com.example.org/p.png",
                 "https://localhost/a.png", "file:///tmp/test", "https://example.com@images.steamusercontent.com/ugc/test/",
                 "https://images.steamusercontent.com:9999/x.png", "https://media.giphy.com/test.txt"] {
      XCTAssertNil(ReadyChatImage.parse(text))
    }
    XCTAssertNil(ReadyChatImage.thumbnail(Data("not an image".utf8)))
  }

  @MainActor func testBubbleResizesAndClearsMediaWhenReused() throws {
    _ = NSApplication.shared
    let png = try XCTUnwrap(Data(base64Encoded:"iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mNk+A8AAQUBAScY42YAAAAASUVORK5CYII="))
    let thumb = try XCTUnwrap(ReadyChatImage.thumbnail(png))
    let view = ReadyChatBubbleView()
    var message = ReadyChatMessage(id:"1",friendID:"1",senderID:"1",text:"https://images.steamusercontent.com/ugc/123/abc/",
                                   timestamp:42,ordinal:0,outgoing:false,state:"server_confirmed")
    let size = view.configure(with:message,maxWidth:260,image:NSImage(cgImage:thumb,size:NSSize(width:100,height:75)))
    let image = try XCTUnwrap(view.subviews.compactMap{$0 as? NSImageView}.first)
    XCTAssertFalse(image.isHidden)
    XCTAssertTrue(view.bounds.contains(image.frame))
    message = ReadyChatMessage(id:"2",friendID:"1",senderID:"1",text:"plain",timestamp:43,ordinal:1,outgoing:false,state:"server_confirmed")
    let plain = view.configure(with:message,maxWidth:260)
    XCTAssertLessThan(plain.height,size.height)
    XCTAssertTrue(image.isHidden)
    XCTAssertNil(image.image)
  }

  @MainActor func testOnlyTrustedLocalInviteRowsGetActions() throws {
    _ = NSApplication.shared
    let now = Int64(Date().timeIntervalSince1970)
    let invite = ReadyGameInvite(id:UUID().uuidString,friendID:"42",appID:1,lobbyID:"50",connectString:nil,receivedAt:now,kind:"lobby")
    let view = ReadyChatBubbleView()
    let message = ReadyChatMessage(id:"test",friendID:"42",senderID:"42",text:"Game",timestamp:UInt32(now),ordinal:1,
                                   outgoing:false,state:"invite",invitation:invite)
    _ = view.configure(with:message,maxWidth:300)
    let buttons = view.subviews.compactMap{$0 as? PopupButton}.filter{!$0.isHidden}
    XCTAssertEqual(buttons.count,2)
    var events = [Bool]()
    view.onInvite = { selected, join in XCTAssertEqual(invite,selected); events.append(join) }
    for button in buttons { button.performClick(nil) }
    XCTAssertEqual(events,[true,false])
    let decoded = try JSONDecoder().decode(ReadyChatMessage.self,from:JSONEncoder().encode(message))
    XCTAssertNil(decoded.invitation)
    _ = view.configure(with:decoded,maxWidth:300)
    XCTAssertTrue(buttons.allSatisfy(\.isHidden))
  }
}

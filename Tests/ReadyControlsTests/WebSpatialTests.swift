// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore
import WebKit
import XCTest
@testable import ReadyLauncher

/// WebKit only draws the focus in a key window.
private final class KeyWindow: NSWindow {
  override var isKeyWindow: Bool { true }
  override var isMainWindow: Bool { true }
}

/// Directional focus in WebKit on both display routes.
final class WebSpatialTests: XCTestCase {
  /// Removes every outline, uses the arrows in one element and hides a
  /// control behind a cover. The title names the focused element.
  static let page = """
    <!doctype html><meta charset=utf-8><title>Spatial</title>
    <style>*{outline:none!important}body{margin:0;height:2400px;background:#fff}
    .a{position:absolute;box-sizing:border-box;width:140px;height:40px}</style>
    <a class=a id=one href="#one" style="left:40px;top:40px">One</a>
    <button class=a id=two style="left:240px;top:40px">Two</button>
    <input class=a id=text value=ab style="left:40px;top:120px">
    <input type=checkbox class=a id=check style="left:240px;top:120px;width:40px">
    <div class=a id=own tabindex=0 style="left:40px;top:200px">Own keys</div>
    <button class=a id=covered style="left:240px;top:200px">Covered</button>
    <div class=a style="left:230px;top:190px;width:160px;height:60px;background:#eee;z-index:1"></div>
    <select class=a id=list style="left:40px;top:280px"><option>A<option>B</select>
    <button class=a id=far style="left:40px;top:1400px">Far</button>
    <script>
    const own=document.getElementById('own');let used=0;
    own.addEventListener('keydown',e=>{if(e.key==='ArrowDown'&&!used++)e.preventDefault()});
    document.getElementById('two').onclick=e=>{document.body.dataset.pressed=String(e.isTrusted)};
    const name=()=>{document.title=(document.activeElement.id||'none')+(document.getElementById('check').checked?' checked':'')};
    addEventListener('focusin',name);addEventListener('change',name);
    </script>
    """

  @MainActor private func waitUntil(_ seconds: TimeInterval = 6, file: StaticString = #filePath, line: UInt = #line,
                                    _ predicate: () throws -> Bool) throws {
    let until = Date().addingTimeInterval(seconds)
    while try !predicate() && Date() < until { RunLoop.main.run(until: Date().addingTimeInterval(0.02)) }
    _ = try XCTUnwrap(try predicate() ? true : nil, "Timed out", file: file, line: line)
  }

  @MainActor private func evaluate(_ tab: WebAppTab, _ script: String) throws -> String {
    var result: String?
    tab.view.evaluateJavaScript(script) { value, error in result = error.map { "error: \($0)" } ?? "\(value ?? "nil")" }
    try waitUntil { result != nil }
    return result ?? ""
  }

  @MainActor private func open(_ html: String, base: URL? = nil, zoom: CGFloat = 1) throws -> (WebAppTab, NSWindow) {
    _ = NSApplication.shared
    let tab = WebAppTab(.browser, store: .nonPersistent())
    let window = KeyWindow(contentRect: CGRect(x: 0, y: 0, width: 800 * zoom, height: 500 * zoom), styleMask: .borderless,
                          backing: .buffered, defer: false)
    window.isReleasedWhenClosed = false
    window.contentView = tab.view
    tab.interfaceZoom = zoom
    window.makeFirstResponder(tab.view)
    tab.view.loadHTMLString(html, baseURL: base)
    try waitUntil { !tab.view.isLoading && tab.view.title?.isEmpty == false }
    return (tab, window)
  }

  @MainActor private func focused(_ tab: WebAppTab) throws -> String {
    try evaluate(tab, "document.activeElement.id || 'none'")
  }

  @MainActor private func press(_ tab: WebAppTab, _ direction: ControllerNavigation.Direction, expect: String,
                                file: StaticString = #filePath, line: UInt = #line) throws {
    tab.arrow(direction)
    try waitUntil(file: file, line: line) { try self.focused(tab) == expect }
  }

  @MainActor func testArrowsMoveTheFocus() throws { try checkArrows() }

  /// The interface's size enlarges the page itself (WebAppTab.interfaceZoom).
  @MainActor func testArrowsMoveTheFocusInAnEnlargedPage() throws { try checkArrows(zoom: 1.5) }

  @MainActor private func checkArrows(zoom: CGFloat = 1) throws {
    let (tab, window) = try open(Self.page, zoom: zoom)
    defer { tab.close(); window.contentView = nil }
    var edges = [ControllerNavigation.Direction]()
    tab.edge = { edges.append($0) }
    try press(tab, .right, expect: "one")
    try press(tab, .right, expect: "two")
    // The press is a trusted gesture of the user.
    tab.activate()
    try waitUntil { try self.evaluate(tab, "document.body.dataset.pressed || ''") == "true" }
    try press(tab, .down, expect: "check")
    tab.activate()
    try waitUntil { try self.evaluate(tab, "document.getElementById('check').checked") == "1" }
    // The caret moves to the start of the field before the focus leaves it.
    try press(tab, .left, expect: "text")
    XCTAssertEqual(try evaluate(tab, "document.getElementById('text').selectionStart = document.getElementById('text').selectionEnd = 1"), "1")
    tab.arrow(.left)
    try waitUntil { try self.evaluate(tab, "document.getElementById('text').selectionStart") == "0" }
    XCTAssertEqual(try focused(tab), "text")
    tab.arrow(.down)
    try waitUntil { try self.evaluate(tab, "document.getElementById('text').selectionStart") == "2" }
    XCTAssertEqual(try focused(tab), "text")
    try press(tab, .down, expect: "own")
    // The page prevents the first arrow and leaves the second.
    tab.arrow(.down)
    try waitUntil { try self.evaluate(tab, "used") == "1" }
    XCTAssertEqual(try focused(tab), "own")
    // A list moves on instead of changing its value. A covered control is skipped.
    try press(tab, .down, expect: "list")
    try press(tab, .up, expect: "own")
    try press(tab, .right, expect: "check")
    try press(tab, .left, expect: "text")
    try press(tab, .down, expect: "own")
    tab.arrow(.left)
    try waitUntil { edges == [.left] }
    XCTAssertEqual(try focused(tab), "own")
    try press(tab, .down, expect: "list")
    XCTAssertEqual(try evaluate(tab, "document.getElementById('list').value"), "A")
    // Nothing visible below: the page scrolls until the control appears.
    for _ in 0..<60 where try focused(tab) != "far" {
      tab.arrow(.down)
      RunLoop.main.run(until: Date().addingTimeInterval(0.08))
    }
    XCTAssertEqual(try focused(tab), "far")
    XCTAssertGreaterThan(Double(try evaluate(tab, "scrollY")) ?? 0, 600)
    XCTAssertEqual(edges, [.left])
  }

  /// The top of the page belongs to Ready's toolbar.
  @MainActor func testTheTopOfThePageIsReported() throws {
    let (tab, window) = try open(Self.page)
    defer { tab.close(); window.contentView = nil }
    var edges = [ControllerNavigation.Direction]()
    tab.edge = { edges.append($0) }
    try press(tab, .right, expect: "one")
    tab.arrow(.up)
    try waitUntil { edges == [.up] }
  }

  @MainActor func testFocusCrossesAFrameOfAnotherOrigin() throws {
    let (tab, window) = try open("""
      <!doctype html><title>Frames</title><body style="margin:0"><button id=top style="position:absolute;left:40px;top:10px">Top</button>
      <iframe id=frame sandbox="allow-scripts" style="position:absolute;left:20px;top:60px;width:300px;height:120px"
        srcdoc="<button id=in onfocus=&quot;parent.postMessage('in','*')&quot;>Inside</button>"></iframe>
      <button id=bottom style="position:absolute;left:40px;top:260px">Bottom</button>
      <script>addEventListener('message',e=>{document.title=e.data})</script>
      """)
    defer { tab.close(); window.contentView = nil }
    try press(tab, .down, expect: "top")
    try press(tab, .down, expect: "frame")
    tab.arrow(.down)
    try waitUntil { tab.view.title == "in" }
    try press(tab, .down, expect: "bottom")
    try press(tab, .up, expect: "frame")
  }

  /// A ring without the page's help, only while the arrows are in use.
  @MainActor func testRingSurvivesPagesWithoutOutlines() throws {
    let (tab, window) = try open(Self.page)
    defer { tab.close(); window.contentView = nil }
    func outline() throws -> String { try evaluate(tab, "getComputedStyle(document.activeElement).outlineStyle") }
    try press(tab, .right, expect: "one")
    try waitUntil { try outline() == "solid" }
    XCTAssertEqual(try evaluate(tab, "typeof \(WebSpatialScript.move) + typeof window.webkit?.messageHandlers?.\(WebSpatialScript.handler)"),
                   "undefinedundefined", "the page cannot reach the navigation or its handler")
    XCTAssertEqual(try evaluate(tab, "document.querySelectorAll('style').length + document.activeElement.getAttribute('style')"),
                   "1left:40px;top:40px", "the page's elements stay as they are")
    XCTAssertEqual(try evaluate(tab, "dispatchEvent(new MouseEvent('mousedown')); getComputedStyle(document.activeElement).outlineStyle"), "none")
  }

  /// Ready's keyboard: which field has the focus, and text as from a keyboard.
  @MainActor func testTextFieldsAreReportedAndTyped() throws {
    let (tab, window) = try open("""
      <!doctype html><meta charset=utf-8><title>Fields</title><style>body{margin:0;height:3000px}input,textarea,div{position:absolute;left:20px;width:200px;height:20px}</style>
      <form onsubmit="document.body.dataset.sent=text.value;return false"><input id=text style="top:100px"></form>
      <input id=mail type=email style="top:140px"><input id=secret type=password style="top:180px">
      <input id=site type=url style="top:220px"><input id=count type=number style="top:260px">
      <input id=code inputmode=numeric style="top:300px"><textarea id=lines style="top:340px"></textarea>
      <div id=rich contenteditable style="top:380px"></div><input id=fixed readonly style="top:420px">
      <input id=box type=checkbox style="top:440px"><input id=none inputmode=none style="top:460px">
      <iframe id=frame sandbox="allow-scripts" style="position:absolute;left:300px;top:100px;width:200px;height:80px"
        srcdoc="<input id=in onfocus=&quot;parent.postMessage('in','*')&quot;>"></iframe>
      <script>const keys=[];addEventListener('keydown',e=>keys.push(e.key+(e.isTrusted?'':'!')));
      addEventListener('message',e=>{document.title=e.data})</script>
      """)
    defer { tab.close(); window.contentView = nil }
    var changes = 0
    tab.fieldChanged = { changes += 1 }
    XCTAssertNil(tab.field)
    let kinds: [(String, OnScreenKeyboard.Field?)] = [("text", .text), ("mail", .email), ("secret", .password), ("site", .url), ("count", .number),
      ("code", .number), ("lines", .text), ("rich", .text), ("fixed", nil), ("secret", .password), ("box", nil), ("text", .text), ("none", nil)]
    for (id, kind) in kinds {
      _ = try evaluate(tab, "document.getElementById('\(id)').focus()")
      try waitUntil { tab.field?.kind == kind }
    }
    XCTAssertEqual(changes, kinds.count)
    _ = try evaluate(tab, "document.getElementById('text').focus()")
    try waitUntil { tab.field != nil }
    XCTAssertEqual(try XCTUnwrap(tab.field?.top), 0.2, accuracy: 0.02)
    XCTAssertGreaterThan(try XCTUnwrap(tab.field?.bottom), 0.23)
    for text in ["a", "B", "è", "€", " ", "@", "ß", "."] { tab.keyboard(.insert(text)) }
    func value() throws -> String { try evaluate(tab, "document.getElementById('text').value") }
    try waitUntil { try value().count == 8 }
    XCTAssertEqual(try value(), "aBè€ @ß.")
    XCTAssertEqual(try evaluate(tab, "keys.join('')"), "aBè€ @ß.", "the page sees trusted keys")
    tab.keyboard(.deleteBackward)
    tab.keyboard(.left)
    tab.keyboard(.insert("x"))
    try waitUntil { try value() == "aBè€ @xß" }
    tab.keyboard(.right)
    tab.keyboard(.enter)
    try waitUntil { try self.evaluate(tab, "document.body.dataset.sent || ''") == "aBè€ @xß" }
    // The page scrolls under the field.
    _ = try evaluate(tab, "scrollTo(0, 60)")
    try waitUntil { (tab.field?.top ?? 1) < 0.1 }
    // In a frame of another origin: no place, and the page's own report ends without it.
    _ = try evaluate(tab, "document.getElementById('frame').focus()")
    tab.arrow(.down)
    try waitUntil { tab.view.title == "in" && tab.field?.kind == .text && tab.field?.top == nil }
    tab.keyboard(.insert("i"))
    _ = try evaluate(tab, "document.getElementById('frame').remove()")
    _ = try evaluate(tab, "document.getElementById('mail').focus()")
    try waitUntil { tab.field?.kind == .email }
    tab.view.loadHTMLString("<!doctype html><title>Next</title><p>Text</p>", baseURL: nil)
    try waitUntil { tab.view.title == "Next" && tab.field == nil }
  }

  func testRingHasNoNativeAccess() {
    XCTAssertFalse(WebSpatialScript.ring.contains("native"), "the ring needs nothing from Ready")
  }
}

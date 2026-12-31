// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import WebKit
import LauncherCore
import XCTest
@testable import ReadyLauncher

final class EpicBrowserLoginTests: XCTestCase {
  private let endpoint = "https://www.epicgames.com/id/api/redirect?clientId=ready-test&responseType=code"

  private func login(_ target: String) -> String {
    var url = URLComponents(string: "https://www.epicgames.com/id/login")!
    url.queryItems = [URLQueryItem(name: "redirectUrl", value: target)]
    return url.string!
  }

  func testChallengeBindsTheExpectedMainFrameAndClient() throws {
    let request = try XCTUnwrap(EpicBrowserRequest(login(endpoint)))
    let target = try XCTUnwrap(URL(string: endpoint))
    XCTAssertTrue(request.matches(target))
    XCTAssertTrue(request.matches(URL(string: "https://www.epicgames.com/id/api/redirect?responseType=code&clientId=ready-test")))
    for invalid in [
      endpoint.replacingOccurrences(of: "https:", with: "http:"),
      endpoint.replacingOccurrences(of: "www.epicgames.com", with: "www.epicgames.com.invalid"),
      endpoint.replacingOccurrences(of: "www.epicgames.com", with: "other@www.epicgames.com"),
      endpoint.replacingOccurrences(of: "www.epicgames.com", with: "www.epicgames.com:8443"),
      endpoint.replacingOccurrences(of: "/id/", with: "/account/"),
      endpoint + "#fragment", endpoint + "&clientId=other", endpoint + "&code=unexpected",
      endpoint.replacingOccurrences(of: "responseType=code", with: "responseType=token"),
    ] {
      XCTAssertFalse(request.matches(URL(string: invalid)))
      XCTAssertNil(EpicBrowserRequest(login(invalid)))
    }
    XCTAssertFalse(request.matches(URL(string: endpoint.replacingOccurrences(of: "ready-test", with: "other"))))
    XCTAssertNil(EpicBrowserRequest(login(endpoint) + "&redirectUrl=other"))
    XCTAssertNil(EpicBrowserRequest(login(endpoint).replacingOccurrences(of: "/id/login?", with: "/id/signup?")))
    func response(_ status: Int = 200, _ type: String = "application/json; charset=utf-8") -> HTTPURLResponse {
      HTTPURLResponse(url: target, statusCode: status, httpVersion: nil, headerFields: ["Content-Type": type])!
    }
    XCTAssertTrue(request.accepts(response(), mainFrame: true))
    XCTAssertFalse(request.accepts(response(), mainFrame: false))
    XCTAssertFalse(request.accepts(response(403), mainFrame: true))
    XCTAssertFalse(request.accepts(response(200, "text/html"), mainFrame: true))
  }

  func testOnlyBoundedJSONAuthorizationCodesAreConsumed() {
    XCTAssertEqual(EpicBrowserRequest.code(in: #"{"authorizationCode":"local_test-1"}"#), "local_test-1")
    XCTAssertEqual(EpicBrowserRequest.code(in: #"{"code":"local_test-2"}"#), "local_test-2")
    for value in ["", "not-json", "{}", "[]", #"{"authorizationCode":12}"#,
                  #"{"authorizationCode":"bad value"}"#, #"{"code":"<html>"}"#,
                  #"{"errorCode":"expired","code":"unused"}"#, #"{"token":"not-a-code"}"#,
                  #"{"code":"valid"}"# + String(repeating: " ", count: 8192),
                  "{\"authorizationCode\":\"" + String(repeating: "x", count: 513) + "\"}"] {
      XCTAssertNil(EpicBrowserRequest.code(in: value))
    }
  }

  @MainActor func testPrivateEmbeddedBrowserReadsSyntheticJSONOnceWithoutNetwork() throws {
    _ = NSApplication.shared
    let request = try XCTUnwrap(EpicBrowserRequest(login(endpoint)))
    let browser = EpicBrowserLogin(request: request) { _ in XCTFail("Unexpected network navigation") }
    defer { browser.stop() }
    XCTAssertFalse(browser.view.configuration.websiteDataStore.isPersistent)
    let view = browser.view
    view.navigationDelegate = nil
    view.frame = NSRect(x: 0, y: 0, width: 640, height: 480)
    let local = try XCTUnwrap(URL(string: "https://fixture.invalid/reply"))
    view.load(Data(#"{"authorizationCode":"test-123"}"#.utf8), mimeType: "application/json",
              characterEncodingName: "utf-8", baseURL: local)
    let deadline = Date().addingTimeInterval(10)
    while (view.isLoading || view.url == nil) && Date() < deadline {
      RunLoop.current.run(until: Date().addingTimeInterval(0.01))
    }
    XCTAssertEqual(view.url, local)
    let done = expectation(description: "Read a local JSON document in the isolated world")
    EpicBrowserLogin.readResponse(view, endpoint: local) { result in
      XCTAssertEqual(result, "test-123")
      done.fulfill()
    }
    let wrong = expectation(description: "Unrelated navigation is ignored")
    EpicBrowserLogin.readResponse(view, endpoint: request.login) { result in
      XCTAssertNil(result)
      wrong.fulfill()
    }
    wait(for: [done, wrong], timeout: 5)
  }

  @MainActor func testProjectedLoginReusesPrivatePageAndRejectsRetiredSurfaceInput() throws {
    _ = NSApplication.shared
    let browser = EpicBrowserLogin(request: try XCTUnwrap(EpicBrowserRequest(login(endpoint)))) { _ in
      XCTFail("Unexpected network navigation")
    }
    let view = browser.view
    view.navigationDelegate = nil
    let mirror = StoreLoginMirror()
    let bounds = NSRect(x: 0, y: 0, width: 640, height: 480)
    let window = NSWindow(contentRect: bounds, styleMask: .borderless, backing: .buffered, defer: false)
    window.contentView = view
    defer { mirror.stop(); browser.stop(); window.contentView = nil }
    func waitFor(_ test: () -> Bool) {
      let deadline = Date().addingTimeInterval(5)
      while !test() && Date() < deadline {
        RunLoop.current.run(until: Date().addingTimeInterval(0.01))
      }
      XCTAssertTrue(test())
    }
    view.loadHTMLString("""
      <title>Ready</title>
      <button style="position:fixed;inset:0" onclick="document.title += event.clientX < 100 ? 'x' : '!'">Local fixture</button>
      """, baseURL: nil)
    waitFor { view.title == "Ready" && !view.isLoading }
    func connect() throws -> String {
      mirror.show(view)
      waitFor { mirror.display(in: bounds, interactive: true) != nil }
      return try XCTUnwrap(mirror.display(in: bounds, interactive: true)?.surface)
    }
    func click(_ surface: String, x: String = "0.5") {
      mirror.pointer(surface + ",down,\(x),0.5,0,0", view: view)
      mirror.pointer(surface + ",up,\(x),0.5,0,0", view: view)
    }
    let first = try connect()
    click(first)
    waitFor { view.title == "Ready!" }
    mirror.stop()
    XCTAssertNil(mirror.display(in: bounds, interactive: true))
    let second = try connect()
    XCTAssertNotEqual(first, second)
    click(first, x: "0.1")
    click(second)
    waitFor { view.title == "Ready!!" }
  }

  @MainActor func testAccountProjectionNeverStagesLoginImages() throws {
    _ = NSApplication.shared
    let root = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
    defer { try? FileManager.default.removeItem(at: root) }
    let app = AppDelegate(project: root, paths: LauncherPaths(root: root))
    let popup = StoreAccountPopup(store: .steam, appDelegate: app)
    popup.frame = NSRect(x: 0, y: 0, width: 1000, height: 680)
    popup.update(state: SteamClientState())
    let projection = DisplayPageControls()
    var images = 0
    projection.imageSource = { _ in images += 1; return "icon" }
    projection.select(popup, title: "", message: "")
    XCTAssertNotNil(projection.capture())
    let baseline = images
    images = 0
    popup.handleAuthEvent(["type": "qr", "url": "https://fixture.invalid/local"])
    XCTAssertNotNil(projection.capture())
    XCTAssertEqual(images, baseline)
  }
}

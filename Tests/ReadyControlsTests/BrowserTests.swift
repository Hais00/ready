// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore
import Metal
import Network
import ReadyHostedView
import WebKit
import XCTest
@testable import ReadyLauncher

/// A self-contained site. No real accounts, internet requests or UI automation.
private final class BrowserSite: @unchecked Sendable {
  private let listener: NWListener
  private let queue = DispatchQueue(label: "ready.tests.browser")

  init() throws {
    let parameters = NWParameters.tcp
    parameters.requiredLocalEndpoint = .hostPort(host: .ipv4(.loopback), port: .any)
    listener = try NWListener(using: parameters)
  }

  /// Folder of the clips that /video plays.
  var clips: URL?

  static let player = """
    <!doctype html><style>*{margin:0}video{position:fixed;width:100vw;height:100vh;object-fit:fill}</style>
    <video muted autoplay></video><script>
    const v=document.querySelector('video'), name=location.search.slice(1);
    v.ontimeupdate=()=>document.title=`${name} at ${v.currentTime} of ${v.duration} state=${v.readyState}`;
    v.onended=()=>requestAnimationFrame(()=>requestAnimationFrame(()=>{
      const q=v.getVideoPlaybackQuality();
      document.title=`${name} ended ${v.videoWidth}x${v.videoHeight} frames=${q.totalVideoFrames} dropped=${q.droppedVideoFrames}`;
    }));
    v.onerror=()=>document.title=`${name} error ${v.error.code} ${v.error.message}`;
    v.src='/clip/'+name;
    </script>
    """

  /// A click on a field focuses it. The title is what it contains.
  static let fields = """
    <!doctype html><meta charset=utf-8><title>Fields</title>
    <style>*{margin:0}body{background:#eee}input,div,iframe{position:absolute;left:100px;width:300px;height:30px;border:0;padding:0;background:#fff}</style>
    <input style="top:40px"><input type=url style="top:90px"><input type=email style="top:140px"><input type=password style="top:190px">
    <input inputmode=decimal style="top:240px"><input readonly style="top:290px"><div contenteditable style="top:340px"></div>
    <iframe style="top:390px" srcdoc="<style>*{margin:0}input{width:300px;height:30px;border:0;padding:0}</style><input>"></iframe>
    <script>
    let enters=0;
    onkeydown=e=>{ if(e.key==='Enter') document.title=`Enter ${++enters}`; };
    oninput=e=>document.title='Text '+(e.target.value??e.target.textContent);
    </script>
    """

  func start() throws -> URL {
    let cg = try XCTUnwrap(CGContext(data: nil, width: 32, height: 32, bitsPerComponent: 8, bytesPerRow: 0,
                                     space: CGColorSpaceCreateDeviceRGB(), bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue))
    cg.setFillColor(red: 0.1, green: 0.5, blue: 1, alpha: 1)
    cg.fill(CGRect(x: 0, y: 0, width: 32, height: 32))
    let icon = try XCTUnwrap(NSBitmapImageRep(cgImage: try XCTUnwrap(cg.makeImage())).representation(using: .png, properties: [:]))
    let ready = DispatchSemaphore(value: 0)
    listener.stateUpdateHandler = { state in
      switch state {
      case .ready, .failed: ready.signal()
      default: break
      }
    }
    let queue = self.queue
    listener.newConnectionHandler = { connection in
      connection.start(queue: queue)
      queue.asyncAfter(deadline: .now()+5) { connection.cancel() }
      connection.receive(minimumIncompleteLength: 1, maximumLength: 8192) { data, _, _, _ in
        let request = String(decoding: data ?? Data(), as: UTF8.self)
        let page = """
          <!doctype html><meta charset=utf-8><title>Test site</title>
          <style>body{background:#185dcf;color:white;font:36px sans-serif}</style>
          <div>Ready</div><script>
          function play(sampleRate) {
            const audio=new AudioContext({sampleRate}), oscillator=audio.createOscillator(), gain=audio.createGain();
            gain.gain.value=0.1;oscillator.connect(gain);gain.connect(audio.destination);
            oscillator.start();oscillator.stop(audio.currentTime+0.6)
          }
          function wav(seconds) {
            const rate=8000,n=rate*seconds,b=new ArrayBuffer(44+n*2),v=new DataView(b);
            const w=(o,s)=>{for(let i=0;i<s.length;i++)v.setUint8(o+i,s.charCodeAt(i))};
            w(0,'RIFF');v.setUint32(4,36+n*2,true);w(8,'WAVE');w(12,'fmt ');v.setUint32(16,16,true);
            v.setUint16(20,1,true);v.setUint16(22,1,true);v.setUint32(24,rate,true);v.setUint32(28,rate*2,true);
            v.setUint16(32,2,true);v.setUint16(34,16,true);w(36,'data');v.setUint32(40,n*2,true);
            return URL.createObjectURL(new Blob([b],{type:'audio/wav'}));
          }
          const track=new Audio();track.loop=true;
          navigator.mediaSession.metadata=new MediaMetadata({title:'Fixture',artist:'Ready'});
          navigator.mediaSession.setActionHandler('nexttrack',()=>{
            navigator.mediaSession.metadata=new MediaMetadata({title:'Next track',artist:'Ready'});
          });
          document.onclick=()=>{
            document.title='Pressed';document.body.style.background='#cf5d18';play(48000);
          };
          document.onkeydown=e=>{
            document.title='Key '+e.key;
            if(e.key==='a'&&!e.repeat) play(44100);
            if(e.key==='m'&&!track.src){track.src=wav(30);track.play();}
          };
          if(location.pathname==='/next')document.title='Next';
          if(location.pathname==='/density'){
            let click='';document.onclick=e=>click=' '+e.clientX+','+e.clientY;
            setInterval(()=>document.title=devicePixelRatio.toFixed(2)+' '+innerWidth+'x'+innerHeight+click,30);
          }
          if(location.pathname==='/list'){
            const list=document.createElement('select');
            list.style='position:fixed;left:0;top:0;width:300px;height:40px;background:#803090';
            for(let i=0;i<8;i++){const o=new Option('Option '+i);o.style='color:#30a060;background:#30a060';list.append(o);}
            document.body.append(list);document.title='List';
          }
          if(location.pathname==='/resume')document.title=localStorage.getItem('saved')||'Empty';
          else localStorage.setItem('saved','Restored');
          </script>
          """
        if request.hasPrefix("GET /agent ") {
          let header = request.components(separatedBy: "\r\n").first { $0.lowercased().hasPrefix("user-agent:") }
          let agent = header.map { String($0.dropFirst(11)).trimmingCharacters(in: .whitespaces) } ?? ""
          let response = "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: \(agent.utf8.count)\r\nConnection: close\r\n\r\n"
          connection.send(content: Data((response + agent).utf8), completion: .contentProcessed { _ in connection.cancel() })
          return
        }
        let isIcon = request.hasPrefix("GET /favicon.ico")
        let clip = self.clips.flatMap { folder in
          request.hasPrefix("GET /clip/")
            ? try? Data(contentsOf: folder.appendingPathComponent(request.split(separator: " ")[1].dropFirst(6) + ".webm")) : nil
        }
        let mime = clip != nil ? "video/webm" : isIcon ? "image/png" : "text/html; charset=utf-8"
        let html = request.hasPrefix("GET /spatial") ? WebSpatialTests.page : request.hasPrefix("GET /video") ? Self.player
          : request.hasPrefix("GET /fields") ? Self.fields : page
        let body = clip ?? (isIcon ? icon : Data(html.utf8))
        let response = "HTTP/1.1 200 OK\r\nContent-Type: \(mime)\r\nContent-Length: \(body.count)\r\nConnection: close\r\n\r\n"
        connection.send(content: Data(response.utf8) + body, completion: .contentProcessed { _ in connection.cancel() })
      }
    }
    listener.start(queue: queue)
    guard ready.wait(timeout: .now()+5) == .success, let port = listener.port else { throw URLError(.cannotConnectToHost) }
    return URL(string: "http://127.0.0.1:\(port.rawValue)/private/path")!
  }

  func stop() { listener.cancel() }
}

final class BrowserTests: XCTestCase {
  private func makeRoot() throws -> URL {
    let folder = FileManager.default.temporaryDirectory.appendingPathComponent("web-" + UUID().uuidString.prefix(8))
    try FileManager.default.createDirectory(at: folder, withIntermediateDirectories: false)
    return folder
  }

  @MainActor private func until(_ timeout: TimeInterval = 10, file: StaticString = #filePath, line: UInt = #line,
                                _ condition: () -> Bool) throws {
    let limit = Date().addingTimeInterval(timeout)
    while !condition() && Date() < limit { RunLoop.main.run(until: Date().addingTimeInterval(0.03)) }
    _ = try XCTUnwrap(condition() ? true : nil, "Browser condition timed out", file: file, line: line)
  }

  @MainActor func testDesktopAgentInBrowserAndSavedSite() throws {
    _ = NSApplication.shared
    XCTAssertEqual(WebDesktopAgent.majorMinor("27.2.1"), "27.2")
    XCTAssertEqual(WebDesktopAgent.majorMinor(nil), "27.0")
    XCTAssertEqual(WebDesktopAgent.majorMinor("bad version"), "27.0")
    let site = try BrowserSite()
    let url = try site.start().deletingLastPathComponent().deletingLastPathComponent().appendingPathComponent("agent")
    defer { site.stop() }
    let store = WKWebsiteDataStore.nonPersistent()
    let saved = ReadyWebApp.installed(.init(id: UUID(), name: "Site", url: url))
    for service in [ReadyWebApp.browser, saved] {
      let tab = WebAppTab(service, store: store)
      defer { tab.close() }
      if service == .browser { tab.navigate(url) } else { tab.load() }
      try until { tab.view.url == url && !tab.loading }
      var agents: [String]?
      tab.view.evaluateJavaScript("[document.body.innerText.trim(), navigator.userAgent]") { result, error in
        XCTAssertNil(error)
        agents = result as? [String] ?? []
      }
      try until { agents != nil }
      XCTAssertEqual(agents, [WebDesktopAgent.httpHeader, WebDesktopAgent.httpHeader])
    }
    let session = WebAppIconSearch.session()
    defer { session.invalidateAndCancel() }
    XCTAssertEqual(session.configuration.httpAdditionalHeaders?["User-Agent"] as? String, WebDesktopAgent.httpHeader)
  }

  func testAddressAndWebsitePermissions() throws {
    let url = try XCTUnwrap(BrowserAddress.destination("  example.org/app#docs  "))
    XCTAssertEqual(url.absoluteString, "https://example.org/app#docs")
    XCTAssertEqual(BrowserAddress.destination("localhost:9000")?.port, 9000)
    let query = try XCTUnwrap(BrowserAddress.destination("foo & bar"))
    XCTAssertEqual(URLComponents(url: query, resolvingAgainstBaseURL: false)?.queryItems?.first?.value, "foo & bar")
    for address in ["", "file:///test", "javascript:void(0)", "data:text/html,test", "https://a@host",
                    "https://a:b@host/", "https://example.org:65536", "127.0.0.1:0", "ready://open"] {
      XCTAssertNil(BrowserAddress.destination(address), address)
    }
    let saved = ReadyWebApp.installed(.init(id: UUID(), name: "Example", url: url))
    for app in [ReadyWebApp.browser, saved] {
      XCTAssertFalse(app.allowsNavigation(URL(string: "file:///")!))
      XCTAssertTrue(app.allowsNavigation(url))
      let value = try JSONEncoder().encode(app)
      XCTAssertEqual(try JSONDecoder().decode(String.self, from: value), app.rawValue)
    }
  }

  func testLibraryIsPrivatePerProfileAndRejectsCredentialURLs() throws {
    let root = try makeRoot()
    defer { try? FileManager.default.removeItem(at: root) }
    let paths = LauncherPaths(root: root), first = UUID()
    var store = try WebAppLibrary(paths: paths, profile: first)
    let url = URL(string: "https://Example.org:443")!
    let entry = try store.install(url, name: "   Example  \n app  ")
    XCTAssertEqual(entry.url.absoluteString, "https://example.org/")
    XCTAssertEqual(entry.name, "Example app")
    XCTAssertEqual(try store.install(URL(string: "https://example.org/")!, name: "duplicate"), entry)
    XCTAssertThrowsError(try store.install(URL(string: "https://user@example.org/")!, name: "invalid"))
    XCTAssertEqual(try store.install(URL(string: "https://example.org/cb?code=private#s")!, name: "login"), entry)
    let second = try store.install(URL(string: "https://example.org/music#access_token=private")!, name: "")
    XCTAssertEqual(second.url.absoluteString, "https://example.org/music")
    XCTAssertEqual(second.name, "example.org")
    XCTAssertEqual(try WebAppLibrary(paths: paths, profile: first).entries, [second, entry])
    XCTAssertTrue(try WebAppLibrary(paths: paths, profile: UUID()).entries.isEmpty)
    let file = paths.profile(first).appendingPathComponent("WebApps/library.json")
    let info = try FileManager.default.attributesOfItem(atPath: file.path)
    XCTAssertEqual(info[.posixPermissions] as? Int, 0o600)
    XCTAssertFalse(try String(contentsOf: file, encoding: .utf8).contains("private"))
    try store.remove(id: entry.id)
    XCTAssertEqual(try WebAppLibrary(paths: paths, profile: first).entries, [second])
    let installedAgain = try store.install(entry.url, name: "Reinstalled")
    XCTAssertNotEqual(installedAgain.id, entry.id)
    XCTAssertEqual(installedAgain.storageKey, entry.storageKey)
    XCTAssertNotEqual(installedAgain.storageKey, second.storageKey)
    XCTAssertFalse(entry.storageKey.contains("example"))
  }

  @MainActor private func descendants(_ view: NSView) -> [NSView] {
    [view] + view.subviews.flatMap { descendants($0) }
  }

  private func pixel(_ model: WebAppBarModel?) -> UInt32? { model.flatMap { color($0, $0.width - 1, $0.height - 1, mask: .max) } }

  private func color(_ model: WebAppBarModel?, _ x: Int, _ y: Int, mask: UInt32 = 0xffffff) -> UInt32? {
    guard let model, x < model.width, y < model.height else { return nil }
    let count = ReadyWebFrameBytes(UInt32(model.width), UInt32(model.height))
    guard let ptr = ReadyWebFrameMap(model.surface, UInt32(model.width), UInt32(model.height)) else { return nil }
    defer { munmap(UnsafeMutableRawPointer(mutating: ptr), count) }
    let pixels = count - model.width * model.height * 4
    return UnsafeRawPointer(ptr).load(fromByteOffset: pixels + (y * model.width + x) * 4, as: UInt32.self) & mask
  }

  @MainActor func testDisplayRoundTripPreservesLiveDocument() throws {
    _ = NSApplication.shared
    let tab = WebAppTab(.browser, store: .nonPersistent())
    let pane = WebAppPage(tab: tab)
    var external = false
    pane.isExternal = { external }
    pane.isPresented = { true }
    let window = NSWindow(contentRect: NSRect(x: 0, y: 0, width: 800, height: 600),
                          styleMask: .borderless, backing: .buffered, defer: false)
    window.contentView = pane
    defer { pane.stop(); tab.close(); window.contentView = nil }
    let site = try BrowserSite()
    let url = try site.start()
    defer { site.stop() }
    pane.navigate(url)
    try until { tab.location == url && !tab.loading }
    let original = tab.view
    func evaluate(_ expression: String) throws -> String {
      var result: String?
      original.evaluateJavaScript(expression) { value, error in
        XCTAssertNil(error)
        result = value as? String ?? ""
      }
      try until { result != nil }
      return try XCTUnwrap(result)
    }
    let state = try evaluate("""
      document.body.innerHTML = '<textarea id="draft"></textarea>';
      document.getElementById('draft').value = 'unsent';
      history.pushState({ step: 7 }, '', '#step');
      window.readyTest = Math.random().toString()
      """)
    XCTAssertFalse(state.isEmpty)
    let historyCount = original.backForwardList.backList.count
    var previous: String?
    for target in [true, false, true, false] {
      external = target
      pane.updateRoute()
      if external {
        pane.setExternalSize(width: 720, height: 400)
        try until { pane.capture.hasFrame }
        let name = try XCTUnwrap(pane.model.surface)
        XCTAssertNotEqual(previous, name)
        previous = name
      } else {
        XCTAssertNil(pane.capture.surface)
        XCTAssertNil(pane.model.bar)
      }
      XCTAssertTrue(pane.tab.view === original)
      XCTAssertEqual(try evaluate("[window.readyTest, document.getElementById('draft').value, history.state.step].join('/')"),
                     state + "/unsent/7")
      XCTAssertEqual(original.backForwardList.backList.count, historyCount)
      XCTAssertEqual(original.url?.fragment, "step")
    }
  }

  /// Run via Engine/WebKit/tests/simulate.py. The installed framework must
  /// send real display lists to the production helper. Snapshot fallback is
  /// a test failure even when it would produce visually identical pixels.
  @MainActor func testWebKitVulkanRoundTrip() throws {
    let env = ProcessInfo.processInfo.environment
    guard let peer = env["READY_TEST_RASTER_PEER"], let out = env["READY_TEST_RASTER_OUTPUT"] else {
      throw XCTSkip("Requires patched WebKit and the SwiftShader fixture")
    }
    _ = NSApplication.shared
    guard ReadyWebKit.available else { return XCTFail("The test runner loaded system WebKit") }
    let capture = WebAppCapture(compositor: nil, makeRaster: { _ in
      ReadyWebRaster(launch: .init(executable: URL(fileURLWithPath: peer), arguments: []))
    })
    let tab = WebAppTab(.browser, store: .nonPersistent())
    let pane = WebAppPage(tab: tab, capture: capture)
    var external = false
    pane.isExternal = { external }
    pane.isPresented = { true }
    let window = NSWindow(contentRect: NSRect(x: 0, y: 0, width: 800, height: 600),
                          styleMask: .borderless, backing: .buffered, defer: false)
    window.contentView = pane
    defer { pane.stop(); tab.close(); window.contentView = nil }
    let site = try BrowserSite()
    let url = try site.start()
    defer { site.stop() }
    pane.navigate(url)
    try until { tab.location == url && !tab.loading }
    let original = tab.view
    func evaluate(_ expression: String) throws -> String {
      var result: String?
      original.evaluateJavaScript(expression) { value, error in
        XCTAssertNil(error)
        result = value as? String ?? ""
      }
      try until { result != nil }
      return try XCTUnwrap(result)
    }
    let state = try evaluate("""
      document.head.innerHTML = '<meta charset="utf-8">';
      document.body.removeAttribute('class');
      document.body.style.cssText = 'background:blue;margin:0';
      document.body.innerHTML = '<div id="box" style="background:red;width:160px;height:80px"></div><div style="font-size:28px;color:white">Ready</div><textarea hidden id="draft"></textarea>';
      document.getElementById('draft').value = 'unsent';
      history.pushState({ step: 7 }, '', '#step');
      window.readyTest = Math.random().toString()
      """)
    XCTAssertFalse(state.isEmpty)
    let historyCount = original.backForwardList.backList.count
    let output = URL(fileURLWithPath: out)
    var previous: String?
    for (index, color) in ["red", "lime"].enumerated() {
      _ = try evaluate("document.getElementById('box').style.background = '\(color)'")
      external = true
      capture.select(socket: "test-\(index)")
      pane.updateRoute()
      pane.setExternalSize(width: 640, height: 360)
      try until { capture.hasFrame }
      let name = try XCTUnwrap(pane.model.surface)
      XCTAssertNotEqual(previous, name)
      previous = name
      let ptr = try XCTUnwrap(ReadyWebFrameMap(name, 640, 360))
      defer { munmap(UnsafeMutableRawPointer(mutating: ptr), ReadyWebFrameBytes(640, 360)) }
      var stream: UInt64 = 0, serial: UInt64 = 0
      XCTAssertEqual(ReadyWebFrameImage(ptr, &stream, &serial), 1, "Unexpected fallback")
      XCTAssertNotEqual(stream, 0)
      XCTAssertNotEqual(serial, 0)
      let image = try Data(contentsOf: output)
      let frameBytes = 640 * 360 * 4
      guard image.count >= frameBytes else { return XCTFail("Missing Vulkan frame") }
      func pixel(_ x: Int, _ y: Int) -> UInt32 {
        image.withUnsafeBytes { $0.loadUnaligned(fromByteOffset: image.count - frameBytes + 4*(640*y+x), as: UInt32.self) }
      }
      XCTAssertEqual(pixel(25, 30), index == 0 ? 0xffff0000 : 0xff00ff00)
      XCTAssertEqual(pixel(400, 200), 0xff0000ff)
      XCTAssertTrue((80..<132).contains { y in (0..<128).contains { x in pixel(x, y) == 0xffffffff } })
      capture.useMemory(for: name)
      try until { ReadyWebFrameImage(ptr, &stream, &serial) == 0 }
      external = false
      capture.select(socket: nil)
      pane.updateRoute()
      XCTAssertNil(capture.surface)
      XCTAssertTrue(pane.tab.view === original)
      XCTAssertEqual(try evaluate("[window.readyTest, document.getElementById('draft').value, history.state.step].join('/')"),
                     state + "/unsent/7")
      XCTAssertEqual(original.backForwardList.backList.count, historyCount)
      XCTAssertEqual(original.url?.fragment, "step")
    }
  }

  @MainActor func testDisplayShareRejectsWrongOriginAndCancelsExactlyOnce() throws {
    XCTAssertNil(ReadyDisplaySharing.origin(URL(string: "file:///tmp/site")))
    XCTAssertNil(ReadyDisplaySharing.origin(URL(string: "http://example.org")))
    XCTAssertNil(ReadyDisplaySharing.origin(URL(string: "https://user@example.org/")))
    XCTAssertEqual(ReadyDisplaySharing.origin(URL(string: "https://example.org:443/page?q=private")), "https://example.org")
    try withBrowser { app, url in
      app.action(.webApp(.browser))
      let pane = try XCTUnwrap(app.pages.displayContent.view as? WebAppPage)
      pane.navigate(url)
      try until { pane.currentTitle == "Test site" && !pane.tab.loading }
      let request = try XCTUnwrap(pane.tab.displayRequest)
      let origin = try XCTUnwrap(ReadyDisplaySharing.origin(url))
      var denials = 0
      let denied: ReadyShareReply = { view, window in
        XCTAssertNil(view)
        XCTAssertNil(window)
        denials += 1
      }
      request("https://different.invalid", origin, denied)
      XCTAssertEqual(denials, 1)
      XCTAssertFalse(app.dialogs.isPresenting)
      request(origin, "https://embedded.invalid", denied)
      try until { app.dialogs.isPresenting }
      request(origin, origin, denied)
      XCTAssertEqual(denials, 2)
      app.dialogs.cancelCurrent()
      XCTAssertEqual(denials, 3)
      XCTAssertFalse(app.webApps.displaySharing.sharing)
      request(origin, origin, denied)
      try until { app.dialogs.isPresenting }
      app.webApps.reset()
      XCTAssertEqual(denials, 4)
      XCTAssertFalse(app.dialogs.isPresenting)
      XCTAssertFalse(app.webApps.displaySharing.sharing)
    }
  }

  @MainActor func testDisplayShareConfirmsOnlySelectedTabAndStopsOnNavigation() throws {
    try withBrowser { app, url in
      app.action(.webApp(.browser))
      let pane = try XCTUnwrap(app.pages.displayContent.view as? WebAppPage)
      pane.navigate(url)
      try until { pane.currentTitle == "Test site" && !pane.tab.loading }
      let request = try XCTUnwrap(pane.tab.displayRequest)
      let origin = try XCTUnwrap(ReadyDisplaySharing.origin(url))
      var answers = 0
      request(origin, origin) { view, window in
        answers += 1
        XCTAssertNil(window)
        XCTAssertTrue(view === pane.tab.view)
      }
      try until { app.dialogs.isPresenting }
      @MainActor func buttons() throws -> [NSButton] {
        let overlay = try XCTUnwrap(app.dialogs.displayOverlay)
        return descendants(overlay).compactMap { $0 as? NSButton }
      }
      let options = try buttons()
      XCTAssertTrue(options.contains { $0.title == loc("Schermo Ready") })
      XCTAssertEqual(options.filter { $0.title.contains(origin) }.count, 1)
      try XCTUnwrap(options.first { $0.title.contains(origin) }).performClick(nil)
      XCTAssertEqual(answers, 0)
      try XCTUnwrap(buttons().first { $0.title == loc("Condividi") }).performClick(nil)
      try until { answers == 1 }
      XCTAssertTrue(app.webApps.displaySharing.sharing)
      pane.navigate(try XCTUnwrap(URL(string: "/next", relativeTo: url)?.absoluteURL))
      try until { !app.webApps.displaySharing.sharing }
      XCTAssertEqual(answers, 1)
    }
  }

  @MainActor private func withBrowser(_ test: (AppDelegate, URL) throws -> Void) throws {
    _ = NSApplication.shared
    guard let device = MTLCreateSystemDefaultDevice() else { throw XCTSkip("No Metal device") }
    let root = try makeRoot(), site = try BrowserSite()
    let url = try site.start()
    let app = AppDelegate(project: root, paths: LauncherPaths(root: root))
    let rect = CGRect(x: 0, y: 0, width: 1240, height: 760)
    app.window = ReadyWindow(contentRect: rect, styleMask: .borderless, backing: .buffered, defer: false)
    app.canvas = MetalCanvas(frame: rect, device: device, artworkCache: ArtworkCache(directory: nil, networkEnabled: false))
    app.window.contentView = app.canvas
    app.webApps = WebApps(app: app, dataStore: { _ in .nonPersistent() })
    app.connectLibraryNavigation()
    defer {
      app.dialogs.cancelCurrent()
      app.webApps.reset()
      app.window.contentView = nil
      app.canvas.releaseGraphics()
      site.stop()
      try? FileManager.default.removeItem(at: root)
    }
    try test(app, url)
  }

  @MainActor private func checkModal(_ app: AppDelegate, _ overlay: NSView) throws {
    let canvas = try XCTUnwrap(app.canvas)
    canvas.layoutSubtreeIfNeeded()
    canvas.renderDisplayTick()
    // Compositing a second screenshot on top of the page in writePreview
    // masks a real z-order bug. Check the actual layer and AppKit hit order.
    let shade = try XCTUnwrap(overlay.layer)
    // An unordered test window need not have mounted AppKit's backing
    // layers yet, so also include the sibling views directly.
    let siblings = (canvas.layer?.sublayers ?? []) + canvas.subviews.compactMap(\.layer)
    XCTAssertTrue(overlay.superview === canvas)
    XCTAssertTrue(canvas.subviews.last === overlay)
    for sibling in siblings where sibling !== shade && !sibling.isHidden && sibling.opacity > 0 {
      XCTAssertGreaterThan(shade.zPosition, sibling.zPosition, "Modal covered by \(sibling.name ?? "page")")
    }
    let buttons = descendants(overlay).compactMap { $0 as? NSButton }
    XCTAssertFalse(buttons.isEmpty)
    for button in buttons where button.isEnabled {
      let point = button.convert(CGPoint(x: button.bounds.midX, y: button.bounds.midY), to: canvas.superview)
      XCTAssertTrue(canvas.hitTest(point) === button, button.title)
    }
  }

  @MainActor func testOverlayShortcutReturnsToTheSameBrowserTab() throws {
    try withBrowser { app, url in
      let window = try XCTUnwrap(app.window)
      @MainActor func space(_ type: NSEvent.EventType = .keyDown, repeating: Bool = false) throws -> NSEvent {
        try XCTUnwrap(NSEvent.keyEvent(with: type, location: .zero, modifierFlags: [.control, .shift],
          timestamp: 0, windowNumber: window.windowNumber, context: nil, characters: " ",
          charactersIgnoringModifiers: " ", isARepeat: repeating, keyCode: 49))
      }
      app.action(.webApp(.browser))
      let pane = try XCTUnwrap(app.pages.displayContent.view as? WebAppPage)
      pane.navigate(url)
      try until { pane.currentTitle == "Test site" && !pane.tab.loading }
      window.sendEvent(try space())
      XCTAssertEqual(app.canvas.section, .library)
      XCTAssertEqual(app.canvas.selectedLibraryItem?.web, .browser)
      window.sendEvent(try space(repeating: true))
      XCTAssertEqual(app.canvas.section, .library)
      window.sendEvent(try space(.keyUp))
      window.sendEvent(try space())
      window.sendEvent(try space(.keyUp))
      let resumed = try XCTUnwrap(app.pages.displayContent.view as? WebAppPage)
      XCTAssertTrue(resumed.tab === pane.tab)
      XCTAssertEqual(resumed.currentURL, url)
      XCTAssertEqual(resumed.currentTitle, "Test site")
      app.webApps.share()
      XCTAssertTrue(app.dialogs.isPresenting)
      window.sendEvent(try space())
      window.sendEvent(try space(.keyUp))
      XCTAssertFalse(app.dialogs.isPresenting)
      XCTAssertEqual(app.canvas.section, .library)
      XCTAssertTrue(app.canvas.webApps.installed.isEmpty)
      // The display client's key monitor runs before ReadyWindow. It must
      // intercept the second press on Home and never leak a release to the page.
      XCTAssertTrue(app.webApps.consumeKey(try space()))
      XCTAssertTrue(app.webApps.consumeKey(try space(.keyUp)))
      XCTAssertEqual(app.canvas.section, .webApp(.browser))
      XCTAssertTrue((app.pages.displayContent.view as? WebAppPage)?.tab === pane.tab)
      XCTAssertTrue(app.webApps.consumeKey(try space()))
      XCTAssertTrue(app.webApps.consumeKey(try space(repeating: true)))
      XCTAssertTrue(app.webApps.consumeKey(try space(.keyUp)))
      XCTAssertEqual(app.canvas.section, .library)
      app.webApps.close(.browser)
      window.sendEvent(try space())
      XCTAssertEqual(app.canvas.section, .library)
    }
  }

  /// The controller on the Mac's own screen: content first, then the bar,
  /// then history and Home.
  @MainActor func testControllerMovesBetweenPageToolbarAndHome() throws {
    try withBrowser { app, url in
      app.action(.webApp(.browser))
      let pane = try XCTUnwrap(app.pages.displayContent.view as? WebAppPage)
      XCTAssertTrue(pane.toolbarFocused, "the start page only has the address")
      pane.navigate(URL(string: "/spatial", relativeTo: url)!.absoluteURL)
      try until { pane.currentTitle == "Spatial" && !pane.tab.loading }
      XCTAssertTrue(app.webApps.controllerInContent)
      XCTAssertTrue(app.webApps.controller(.move(.right)))
      try until { pane.currentTitle == "one" }
      // A keyboard at the top of the page stays in the page.
      pane.leaveController()
      pane.tab.arrow(.up)
      RunLoop.main.run(until: Date().addingTimeInterval(0.3))
      XCTAssertFalse(pane.toolbarFocused)
      XCTAssertTrue(app.webApps.controller(.move(.up)))
      try until { pane.toolbarFocused }
      XCTAssertFalse(app.webApps.controllerInContent)
      app.webApps.controllerBack()
      XCTAssertFalse(pane.toolbarFocused)
      XCTAssertEqual(app.canvas.section, .webApp(.browser))
      app.webApps.controllerToolbar(true)
      XCTAssertTrue(pane.toolbarFocused)
      XCTAssertTrue(app.webApps.controller(.move(.down)))
      XCTAssertFalse(pane.toolbarFocused)
      pane.navigate(url)
      try until { pane.currentTitle == "Test site" && pane.tab.canGoBack }
      app.webApps.controllerBack()
      try until { pane.currentURL?.path == "/spatial" }
      XCTAssertEqual(app.canvas.section, .webApp(.browser))
      try until { !pane.tab.canGoBack }
      app.webApps.controllerBack()
      try until { app.canvas.section == .library }
    }
  }

  /// A saved site has no bar: its toolbar appears for the controller.
  @MainActor func testControllerReachesTheToolbarOfASavedSite() throws {
    let tab = WebAppTab(.installed(.init(id: UUID(), name: "Site", url: URL(string: "https://example.org/")!)),
                        store: .nonPersistent())
    let pane = WebAppPage(tab: tab)
    let window = NSWindow(contentRect: pane.bounds, styleMask: .borderless, backing: .buffered, defer: true)
    window.contentView = pane
    defer { tab.close(); window.contentView = nil }
    var actions = [WebAppAction]()
    pane.onAction = { actions.append($0) }
    XCTAssertFalse(pane.toolbarFocused)
    XCTAssertNil(pane.model.tray)
    pane.focusToolbar()
    XCTAssertEqual(pane.model.tray, .home)
    let toolbar = try XCTUnwrap(pane.subviews.compactMap { $0 as? WebAppToolbar }.first)
    XCTAssertTrue(toolbar.exposed)
    XCTAssertEqual(toolbar.focused, .home)
    XCTAssertTrue(pane.controller(.move(.right)))
    XCTAssertEqual(pane.model.tray, .reload, "unavailable commands are skipped")
    XCTAssertTrue(pane.controller(.activate))
    XCTAssertEqual(actions, [.reload])
    let encoded = try XCTUnwrap(JSONSerialization.jsonObject(with: JSONEncoder().encode(pane.model)) as? [String: Any])
    XCTAssertEqual(encoded["tray"] as? String, "reload", "the external display draws the same focus")
    XCTAssertTrue(pane.controllerBack(), "back leaves the toolbar first")
    XCTAssertNil(pane.model.tray)
    XCTAssertFalse(toolbar.exposed)
    XCTAssertFalse(pane.controllerBack(), "then Home")
  }

  @MainActor func testBrowserOverlayKeepsOtherDialogsAndGameResumePriority() throws {
    try withBrowser { app, _ in
      app.action(.webApp(.browser))
      let request = app.dialogs.present(title: "Test", message: "", content: nil,
        actions: [.init("Cancel", role: .cancel)]) { _ in }
      XCTAssertTrue(app.webApps.toggleOverlay())
      XCTAssertTrue(app.dialogs.isShowing(request))
      XCTAssertEqual(app.canvas.section, .webApp(.browser))
      app.dialogs.cancelCurrent()
      app.canvas.gameInterfaceMode = true
      XCTAssertTrue(app.webApps.toggleOverlay())
      XCTAssertEqual(app.canvas.section, .library)
      XCTAssertFalse(app.webApps.toggleOverlay())
      app.canvas.gameInterfaceMode = false
      XCTAssertFalse(app.webApps.toggleOverlay())
      app.action(.webApp(.browser))
      XCTAssertTrue(app.webApps.toggleOverlay())
      app.state.activeProfile = UUID()
      app.webApps.activateProfile()
      XCTAssertFalse(app.webApps.toggleOverlay())
      XCTAssertTrue(app.canvas.webApps.running.isEmpty)
    }
  }

  @MainActor func testBrowserShareOpenSwitchProfileAndRemove() throws {
    try withBrowser(checkBrowserShare)
  }

  @MainActor private func checkBrowserShare(_ app: AppDelegate, url: URL) throws {
    func preview(_ name: String) throws {
      guard let folder = ProcessInfo.processInfo.environment["READY_BROWSER_PREVIEW"] else { return }
      app.pages.layoutCurrentNow()
      app.canvas.renderDisplayTick()
      let output = URL(fileURLWithPath: folder).appendingPathComponent(name + ".png")
      try app.canvas.writePreview(output, presentedView: app.pages.displaySurface, popup: app.dialogs.displayOverlay)
    }
    let profile = app.state.activeProfile
    let display = try DisplayLibraryState(canvas: app.canvas)
    defer { display.close() }
    app.action(.webApp(.browser))
    let pane = try XCTUnwrap(app.pages.displayContent.view as? WebAppPage)
    let bar = try XCTUnwrap(pane.subviews.compactMap { $0 as? BrowserBar }.first)
    let share = try XCTUnwrap(bar.subviews.compactMap { $0 as? NSButton }.first { $0.tag == 4 })
    XCTAssertTrue(pane.isStart)
    XCTAssertFalse(share.isEnabled)
    // Generic pages get only the media shim, its isolated observer and the
    // isolated navigation: no service bridge, and no native handler in the
    // page's world.
    let scripts = pane.tab.view.configuration.userContentController.userScripts.map(\.source)
    XCTAssertEqual(scripts.count, 3)
    XCTAssertFalse(scripts.contains { $0.contains("readyWebApp") })
    XCTAssertEqual(scripts.filter { $0.contains("messageHandlers") }.count, 2)
    XCTAssertTrue(scripts.contains { $0.contains("messageHandlers.\(WebSpatialScript.handler)") })
    XCTAssertTrue(scripts.contains { $0.contains("messageHandlers.\(WebMediaScript.handler)") })
    try preview("browser")
    bar.submit?(url.absoluteString)
    try until { pane.currentTitle == "Test site" && share.isEnabled }
    XCTAssertEqual(pane.currentURL, url)
    XCTAssertFalse(String(decoding: try JSONEncoder().encode(pane.model), as: UTF8.self).contains("/private"))
    share.performClick(nil)
    let overlay = try XCTUnwrap(app.dialogs.displayOverlay)
    try checkModal(app, overlay)
    display.overlayView = { (overlay, 0, nil) }
    app.window.contentView?.layoutSubtreeIfNeeded()
    try display.write(page: "web", activeGame: "")
    let dialog = try XCTUnwrap(JSONSerialization.jsonObject(with: Data(contentsOf: display.model)) as? [String: Any])
    XCTAssertNotNil(dialog["modalPage"])
    display.overlayView = nil
    let field = try XCTUnwrap(descendants(overlay).compactMap { $0 as? NSTextField }.first { $0.identifier?.rawValue == "web.install.name" })
    XCTAssertEqual(field.stringValue, "Test site")
    field.stringValue = "My web app"
    try preview("share")
    let confirm = try XCTUnwrap(descendants(overlay).compactMap { $0 as? NSButton }.first { $0.keyEquivalent == "\r" })
    confirm.performClick(nil)
    try until { app.canvas.webApps.installed.count == 1 }
    let item = try XCTUnwrap(app.canvas.webApps.installed.first)
    XCTAssertEqual(item.name, "My web app")
    XCTAssertEqual(item.url, url)
    try until { app.canvas.webAppIcons[item.id]?.image.width == 32 }
    app.webApps.controllerToolbar(true)
    XCTAssertTrue(app.webApps.controller(.move(.right)))
    XCTAssertTrue(app.webApps.controller(.activate))
    let duplicate = try XCTUnwrap(app.dialogs.displayOverlay)
    try checkModal(app, duplicate)
    XCTAssertFalse(descendants(duplicate).contains { $0.identifier?.rawValue == "web.install.name" })
    app.dialogs.cancelCurrent()
    try until { !app.dialogs.isPresenting }
    app.webApps.returnToHome()
    let saved = ReadyWebApp.installed(item)
    XCTAssertEqual(app.canvas.selectedLibraryItem?.web, saved)
    try display.write(page: "library", activeGame: "")
    let libraryData = try Data(contentsOf: display.model)
    let model = try XCTUnwrap(JSONSerialization.jsonObject(with: libraryData) as? [String: Any])
    let icons = try XCTUnwrap(model["libraryCovers"] as? [String: Any])
    XCTAssertNotNil(icons[saved.dockID])
    XCTAssertFalse(String(decoding: libraryData, as: UTF8.self).contains("/private/path"))
    try preview("library")
    XCTAssertEqual(app.webApps.resolve(saved.rawValue), saved)
    app.action(.webApp(saved))
    let launched = try XCTUnwrap(app.pages.displayContent.view as? WebAppPage)
    try until { launched.currentTitle == "Test site" }
    XCTAssertEqual(launched.currentURL, url)
    XCTAssertFalse(launched.subviews.contains { $0 is BrowserBar })
    app.webApps.close(saved)
    app.webApps.close(.browser)
    app.state.activeProfile = UUID()
    app.webApps.activateProfile()
    XCTAssertTrue(app.canvas.webApps.installed.isEmpty)
    XCTAssertTrue(app.canvas.webAppIcons.isEmpty)
    XCTAssertNil(app.webApps.resolve(saved.rawValue))
    app.action(.webApp(saved))
    XCTAssertEqual(app.canvas.section, .library)
    app.state.activeProfile = profile
    app.webApps.activateProfile()
    XCTAssertEqual(app.canvas.webApps.installed, [item])
    try until { app.canvas.webAppIcons[item.id]?.image.width == 32 }
    app.action(.removeWebApp(item))
    let removal = try XCTUnwrap(app.dialogs.displayOverlay)
    try checkModal(app, removal)
    let remove = try XCTUnwrap(descendants(removal).compactMap { $0 as? NSButton }.first { $0.title == loc("Rimuovi") })
    remove.performClick(nil)
    try until { app.canvas.webApps.installed.isEmpty }
    XCTAssertTrue(app.canvas.webAppIcons.isEmpty)
    XCTAssertTrue(try WebAppLibrary(paths: app.paths, profile: profile).entries.isEmpty)
  }
}

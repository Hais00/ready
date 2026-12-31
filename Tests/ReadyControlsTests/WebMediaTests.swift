// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore
import os
import WebKit
import XCTest
@testable import ReadyLauncher

final class WebMediaTests: XCTestCase {
  /// A silent PCM file, generated in the page: no network, no fixture file.
  static let wav = """
    function wav(seconds) {
      const rate = 8000, n = rate * seconds, b = new ArrayBuffer(44 + n * 2), v = new DataView(b);
      const w = (o, s) => { for (let i = 0; i < s.length; i++) v.setUint8(o + i, s.charCodeAt(i)); };
      w(0, 'RIFF'); v.setUint32(4, 36 + n * 2, true); w(8, 'WAVE'); w(12, 'fmt ');
      v.setUint32(16, 16, true); v.setUint16(20, 1, true); v.setUint16(22, 1, true);
      v.setUint32(24, rate, true); v.setUint32(28, rate * 2, true); v.setUint16(32, 2, true);
      v.setUint16(34, 16, true); w(36, 'data'); v.setUint32(40, n * 2, true);
      return URL.createObjectURL(new Blob([b], {type: 'audio/wav'}));
    }
    """

  @MainActor private func waitUntil(_ seconds: TimeInterval = 10, file: StaticString = #filePath, line: UInt = #line,
                                    _ predicate: () -> Bool) throws {
    let until = Date().addingTimeInterval(seconds)
    while !predicate() && Date() < until { RunLoop.main.run(until: Date().addingTimeInterval(0.02)) }
    _ = try XCTUnwrap(predicate() ? true : nil, "Timed out waiting for the media fixture", file: file, line: line)
  }

  @MainActor private func evaluate(_ tab: WebAppTab, _ script: String) throws -> String {
    var result: String?
    tab.view.evaluateJavaScript(script) { value, error in result = error.map { "error: \($0)" } ?? "\(value ?? "nil")" }
    try waitUntil { result != nil }
    return result ?? ""
  }

  @MainActor private func host(_ tab: WebAppTab) -> NSWindow {
    let window = NSWindow(contentRect: CGRect(x: 0, y: 0, width: 800, height: 500), styleMask: .borderless,
                          backing: .buffered, defer: false)
    window.isReleasedWhenClosed = false
    window.contentView = tab.view
    return window
  }

  // MARK: Model

  func testReportsAreParsedStrictly() throws {
    let now = Date()
    let report = try XCTUnwrap(WebMediaReport.parse([
      "kind": "media", "frame": "f1", "top": true, "active": true, "playing": true,
      "title": "  Song\nTitle ", "artist": String(repeating: "a", count: 400), "album": 7,
      "position": 500, "duration": 120, "rate": 99,
      "previous": "yes", "next": true, "seekable": true, "video": false], received: now))
    XCTAssertEqual(report.title, "Song Title")
    XCTAssertEqual(report.artist.count, 200)
    XCTAssertEqual(report.album, "")
    XCTAssertEqual(report.position, 120, "position never passes the end")
    XCTAssertEqual(report.rate, 16)
    XCTAssertFalse(report.previous, "only real booleans count")
    XCTAssertTrue(report.next && report.seekable)
    XCTAssertNil(WebMediaReport.parse(["kind": "media", "frame": String(repeating: "x", count: 65), "active": true]))
    XCTAssertNil(WebMediaReport.parse(["kind": "notify", "frame": "f"]))
    let idle = try XCTUnwrap(WebMediaReport.parse(["kind": "media", "frame": "f", "active": false, "playing": true]))
    XCTAssertFalse(idle.playing, "an inactive frame never plays")
    XCTAssertFalse(try XCTUnwrap(WebMediaReport.parse(["kind": "media", "frame": "f", "active": true, "seekable": true])).seekable,
                   "nothing to seek without a duration")
  }

  func testFramesPreferPlayingThenTopDocument() throws {
    func report(_ frame: String, top: Bool, playing: Bool, active: Bool = true) -> WebMediaReport {
      WebMediaReport.parse(["kind": "media", "frame": frame, "top": top, "active": active, "playing": playing, "title": frame])!
    }
    var frames = WebMediaFrames()
    frames.update(report("top", top: true, playing: false))
    frames.update(report("ad", top: false, playing: false))
    XCTAssertEqual(frames.current?.frame, "top")
    frames.update(report("embed", top: false, playing: true))
    XCTAssertEqual(frames.current?.frame, "embed")
    frames.update(report("embed", top: false, playing: false, active: false))
    XCTAssertEqual(frames.current?.frame, "top")
    frames.remove("top")
    XCTAssertEqual(frames.current?.frame, "ad")
    for index in 0..<40 { frames.update(report("f\(index)", top: false, playing: false)) }
    XCTAssertEqual(frames.reports.count, 16, "a page cannot grow the table")
    frames.removeAll()
    XCTAssertNil(frames.current)
  }

  func testSelectionFollowsTheNewestStartAndThePick() {
    let t0 = Date(timeIntervalSince1970: 1000)
    typealias C = WebMediaSelection.Candidate
    let saved = ReadyWebApp.installed(.init(id: UUID(), name: "Music", url: URL(string: "https://music.example/")!))
    let other = ReadyWebApp.installed(.init(id: UUID(), name: "Talk", url: URL(string: "https://talk.example/")!))
    let music = C(id: saved, playing: true, activity: t0)
    let browser = C(id: .browser, playing: true, activity: t0 + 5)
    XCTAssertEqual(WebMediaSelection.choose([music, browser], current: saved, picked: nil), .browser)
    // A pick holds a paused source over one that started earlier...
    let pickedPaused = C(id: saved, playing: false, activity: t0 + 10)
    XCTAssertEqual(WebMediaSelection.choose([pickedPaused, browser], current: saved, picked: saved), saved)
    // ...until another source starts after it.
    let restarted = C(id: .browser, playing: true, activity: t0 + 20)
    XCTAssertEqual(WebMediaSelection.choose([pickedPaused, restarted], current: saved, picked: saved), .browser)
    // Nothing playing: keep the current one, then the latest active.
    let idle = [C(id: saved, playing: false, activity: t0), C(id: other, playing: false, activity: t0 + 1)]
    XCTAssertEqual(WebMediaSelection.choose(idle, current: saved, picked: nil), saved)
    XCTAssertEqual(WebMediaSelection.choose(idle, current: .browser, picked: nil), other)
    XCTAssertNil(WebMediaSelection.choose([], current: saved, picked: saved))
  }

  func testPlaybackExtrapolatesWithoutUpdates() {
    var playback = WebPlayback(service: .browser, title: "T", artist: "", playing: true, previous: false, next: false)
    playback.duration = 200
    playback.position = 50
    playback.rate = 2
    playback.stamp = 1000
    XCTAssertEqual(playback.elapsed(at: Date(timeIntervalSince1970: 1010)), 70)
    XCTAssertEqual(playback.elapsed(at: Date(timeIntervalSince1970: 2000)), 200)
    XCTAssertEqual(playback.tick(width: 200), 0.5)
    XCTAssertEqual(playback.tick(width: 10_000), 0.25)
    playback = WebPlayback(service: .browser, title: "T", artist: "", playing: false, previous: false, next: false)
    playback.duration = 200
    playback.position = 50
    XCTAssertEqual(playback.elapsed(at: Date(timeIntervalSince1970: 5000)), 50)
    XCTAssertNil(playback.tick(width: 200), "a paused session never redraws")
  }

  func testWidgetLayoutMatchesTheHeader() throws {
    let full = try XCTUnwrap(MediaWidgetLayout(right: 1000, available: 500, title: 900, picker: false))
    XCTAssertEqual(full.frame.width, MediaWidgetLayout.maximumWidth)
    XCTAssertEqual(full.frame.maxX, 1000)
    XCTAssertEqual(full.icon.size, CGSize(width: 22, height: 22))
    XCTAssertEqual(full.text.minX, full.icon.maxX + 10)
    XCTAssertEqual(full.controls[.next]?.maxX, 1000)
    // One center line and one height, shared with the toolbar's tools.
    XCTAssertEqual(full.frame, CGRect(x: 580, y: 21, width: 420, height: 38))
    for item in [full.icon] + full.controls.values { XCTAssertEqual(item.midY, 40) }
    for tool in full.controls.values { XCTAssertEqual(tool.height, 38) }
    // Title and time form one block between the edges of the icon: capitals
    // start where the icon starts, the line ends where the icon ends.
    let font = NSFont.systemFont(ofSize: 14, weight: .semibold)
    let capitals = full.text.minY + font.ascender - font.capHeight
    XCTAssertEqual(capitals, full.icon.minY, accuracy: 0.75)
    XCTAssertEqual(full.progress.maxY, full.icon.maxY)
    XCTAssertGreaterThan(full.progress.minY, full.text.minY + font.ascender - font.descender)
    // Without a duration the title alone is centered.
    let untimed = try XCTUnwrap(MediaWidgetLayout(right: 1000, available: 500, title: 900, picker: false, progress: false))
    XCTAssertEqual(untimed.text.midY, 40)
    XCTAssertEqual(untimed.open.height, 38)
    XCTAssertEqual(full.progress.width, full.text.width)
    XCTAssertEqual(full.fraction(at: full.progress.midX), 0.5, accuracy: 0.001)
    XCTAssertEqual(full.fraction(at: -50), 0)
    XCTAssertFalse(full.open.intersects(CGRect(x: 0, y: full.progress.minY, width: 2000, height: 2)))
    let picker = try XCTUnwrap(MediaWidgetLayout(right: 1000, available: 500, title: 900, picker: true))
    XCTAssertEqual(picker.picker?.maxX, 1000)
    XCTAssertEqual(picker.text.width, full.text.width - MediaWidgetLayout.pickerWidth)
    XCTAssertNotNil(MediaWidgetLayout(right: 500, available: 201, title: 10, picker: false))
    XCTAssertNil(MediaWidgetLayout(right: 500, available: 190, title: 10, picker: false))
  }

  /// The widget is as wide as its title. The right edge never moves.
  func testWidgetFollowsItsTitle() throws {
    func layout(_ title: String, available: CGFloat = 900, progress: Bool = true) throws -> MediaWidgetLayout {
      try XCTUnwrap(MediaWidgetLayout(right: 1000, available: available, title: MediaWidgetLayout.width(of: title),
                                      picker: false, progress: progress))
    }
    let short = try layout("Nonstop"), middle = try layout("Don't Stop the Party (Radio)")
    let long = try layout(String(repeating: "A very long title ", count: 12))
    XCTAssertEqual(short.text.width, MediaWidgetLayout.minimumLine, "a short title keeps a time line that can be aimed at")
    XCTAssertEqual(middle.text.width, MediaWidgetLayout.width(of: "Don't Stop the Party (Radio)"))
    XCTAssertEqual(long.frame.width, MediaWidgetLayout.maximumWidth)
    XCTAssertLessThan(short.frame.width, middle.frame.width)
    XCTAssertLessThan(middle.frame.width, long.frame.width)
    for item in [short, middle, long] {
      XCTAssertEqual(item.frame.maxX, 1000)
      XCTAssertEqual(item.controls, short.controls, "the controls stay in place from one title to the next")
      XCTAssertEqual(item.text.midX, item.progress.midX, "the title is centered above the line")
      XCTAssertEqual(item.icon.minX, item.frame.minX)
      XCTAssertEqual(item.text.maxX + 8, item.controls[.previous]?.minX)
    }
    XCTAssertEqual(try layout("A", progress: false).text.width, MediaWidgetLayout.minimumText)
    XCTAssertEqual(try layout("Don't Stop the Party (Radio)", available: 230).frame.width, 230)
  }

  func testPageWorldHasNoNativeMediaAccess() {
    XCTAssertNotEqual(WebMediaScript.channel(), WebMediaScript.channel())
    XCTAssertFalse(WebMediaScript.shim(channel: "x").contains("messageHandlers"), "the page-world shim has no native access")
  }

  // MARK: WebKit

  /// A site without Media Session: an <audio> element, controlled from
  /// Ready and from the page, with the native handler out of the page's reach.
  @MainActor func testPlainMediaElementIsDetectedAndControlled() throws {
    _ = NSApplication.shared
    let tab = WebAppTab(.browser, store: .nonPersistent())
    let window = host(tab)
    defer { tab.close(); window.contentView = nil }
    var changes = 0
    tab.mediaChanged = { changes += 1 }
    let html = """
      <!doctype html><title>Synthetic tone</title>
      <audio id="muted" muted loop></audio><audio id="a" loop></audio>
      <script>\(Self.wav)
      muted.src = wav(8); muted.play();
      const ding = new Audio(); ding.src = wav(1); ding.play();
      setTimeout(() => { a.src = wav(6); a.play(); }, 400);
      </script>
      """
    tab.view.loadHTMLString(html, baseURL: URL(string: "https://media.example/player")!)
    RunLoop.main.run(until: Date().addingTimeInterval(0.3))
    XCTAssertNil(tab.playback, "a muted preview or a short sound is not a session")
    try waitUntil { tab.playback?.playing == true }
    let playback = try XCTUnwrap(tab.playback)
    XCTAssertEqual(playback.title, "Synthetic tone")
    XCTAssertEqual(playback.source, "media.example")
    XCTAssertEqual(playback.duration, 6, accuracy: 0.01)
    XCTAssertTrue(playback.seekable)
    XCTAssertFalse(playback.previous || playback.next)
    XCTAssertEqual(try evaluate(tab, "typeof window.webkit?.messageHandlers?.readyMedia + ',' + typeof globalThis.__readyMediaCommand"),
                   "undefined,undefined")
    tab.media(.toggle)
    try waitUntil { tab.playback?.playing == false }
    XCTAssertEqual(try evaluate(tab, "a.paused"), "1")
    // The page's own controls stay in sync.
    _ = try evaluate(tab, "a.play(); true")
    try waitUntil { tab.playback?.playing == true }
    tab.seek(to: 2.5)
    try waitUntil { abs((tab.playback?.position ?? 0) - 2.5) < 0.5 }
    // Let the seek's own events land, then watch a quiet stretch.
    RunLoop.main.run(until: Date().addingTimeInterval(0.8))
    let settled = changes
    RunLoop.main.run(until: Date().addingTimeInterval(2))
    XCTAssertEqual(changes, settled, "no periodic reports while playing")
    // A new document ends the session.
    tab.view.loadHTMLString("<p>Next</p>", baseURL: URL(string: "https://media.example/next")!)
    try waitUntil { tab.playback == nil }
  }

  /// `new Audio()` never joins the document. The page-world shim follows it.
  @MainActor func testDetachedAudioIsFollowed() throws {
    _ = NSApplication.shared
    let tab = WebAppTab(.browser, store: .nonPersistent())
    let window = host(tab)
    defer { tab.close(); window.contentView = nil }
    let html = """
      <!doctype html><title>Radio</title>
      <script>\(Self.wav) const radio = new Audio(); radio.loop = true; radio.src = wav(12); radio.play();</script>
      """
    tab.view.loadHTMLString(html, baseURL: URL(string: "https://radio.example/")!)
    try waitUntil { tab.playback?.playing == true }
    XCTAssertEqual(tab.playback?.title, "Radio")
    XCTAssertEqual(tab.playback?.duration ?? 0, 12, accuracy: 0.01)
    tab.media(.toggle)
    try waitUntil { tab.playback?.playing == false }
    XCTAssertEqual(try evaluate(tab, "radio.paused"), "1")
    tab.media(.toggle)
    try waitUntil { tab.playback?.playing == true }
    tab.seek(to: 9)
    try waitUntil { (tab.playback?.position ?? 0) >= 8.5 }
  }

  /// Media Session metadata and actions.
  @MainActor func testMediaSessionMetadataAndActions() throws {
    _ = NSApplication.shared
    let tab = WebAppTab(.browser, store: .nonPersistent())
    let window = host(tab)
    defer { tab.close(); window.contentView = nil }
    let html = """
      <!doctype html><title>Document</title><audio id="a" loop></audio>
      <script>\(Self.wav)
      navigator.mediaSession.metadata = new MediaMetadata({title: 'First', artist: 'Band', album: 'LP'});
      navigator.mediaSession.setActionHandler('nexttrack', () => {
        navigator.mediaSession.metadata = new MediaMetadata({title: 'Second', artist: 'Band'});
      });
      navigator.mediaSession.setActionHandler('seekto', details => {
        a.currentTime = details.seekTime; document.title = 'seek ' + Math.round(details.seekTime);
      });
      a.src = wav(30); a.play();
      </script>
      """
    tab.view.loadHTMLString(html, baseURL: URL(string: "https://media.example/")!)
    try waitUntil { tab.playback?.title == "First" && tab.playback?.playing == true }
    let playback = try XCTUnwrap(tab.playback)
    XCTAssertEqual(playback.artist, "Band")
    XCTAssertEqual(playback.album, "LP")
    XCTAssertTrue(playback.next)
    XCTAssertFalse(playback.previous)
    tab.media(.previous)
    tab.media(.next)
    try waitUntil { tab.playback?.title == "Second" }
    tab.seek(to: 7)
    try waitUntil { tab.view.title == "seek 7" }
  }

  /// Several web apps play at once. The header follows the newest start or
  /// the user's pick, and closing an app removes its session.
  @MainActor func testSessionsAcrossWebAppsAndPicker() throws {
    _ = NSApplication.shared
    guard let device = MTLCreateSystemDefaultDevice() else { throw XCTSkip("No Metal device") }
    let (app, saved) = try launcherWithSavedSite()
    let rect = CGRect(x: 0, y: 0, width: 1240, height: 760)
    app.window = ReadyWindow(contentRect: rect, styleMask: .borderless, backing: .buffered, defer: false)
    app.canvas = MetalCanvas(frame: rect, device: device, artworkCache: ArtworkCache(directory: nil, networkEnabled: false))
    app.window.contentView = app.canvas
    let music = """
      <script>
      navigator.mediaSession.metadata = new MediaMetadata({title:'Nocturne',artist:'Test'});
      navigator.mediaSession.playbackState = 'playing';
      navigator.mediaSession.setActionHandler('pause', () => { navigator.mediaSession.playbackState = 'paused'; });
      </script>
      """
    let site = """
      <title>Clip</title><audio id="a" loop></audio><script>\(Self.wav) a.src = wav(20); a.play();</script>
      """
    // The header shows the playing site's icon, never the track's cover.
    let raster = try XCTUnwrap(CanvasRaster(width: 64, height: 64))
    raster.context.setFillColor(CGColor(srgbRed: 1, green: 0, blue: 0, alpha: 1))
    raster.context.fill(CGRect(x: 16, y: 24, width: 32, height: 16))
    let logo = try XCTUnwrap(raster.context.makeImage().flatMap(WebAppIcon.make))
    let asked = OSAllocatedUnfairLock(initialState: [String]())
    app.webApps = WebApps(app: app, dataStore: { _ in .nonPersistent() }, searchIcon: { url in
      asked.withLock { $0.append(url.absoluteString) }
      return logo
    }) { tab in
      tab.view.loadHTMLString(tab.service == saved ? music : site,
                              baseURL: tab.service == saved ? tab.service.home : URL(string: "https://clips.example/")!)
    }
    defer {
      app.webApps.reset()
      app.window.contentView = nil
      app.canvas.releaseGraphics()
    }
    app.action(.webApp(saved))
    try waitUntil { app.canvas.webApps.playback?.title == "Nocturne" }
    XCTAssertTrue(app.canvas.webApps.sources.isEmpty, "one session needs no picker")
    app.webApps.returnToHome()
    app.action(.webApp(.browser))
    try waitUntil { app.canvas.webApps.sources.count == 2 && app.canvas.webApps.playback?.service == .browser }
    XCTAssertEqual(app.canvas.webApps.playback?.title, "Clip")
    try waitUntil { app.canvas.webApps.playback?.icon != nil && app.canvas.webApps.sources.allSatisfy { $0.icon != nil } }
    XCTAssertEqual(asked.withLock { $0.sorted() }, ["https://clips.example/", "https://music.example/"], "one search per site")
    let shown = try XCTUnwrap(app.canvas.webApps.playback?.icon.flatMap { app.canvas.siteIcons[$0] })
    XCTAssertEqual(Double(shown.width) / Double(shown.height), 2, accuracy: 0.1, "transparent margins are trimmed")
    app.webApps.returnToHome()
    XCTAssertEqual(app.canvas.webApps.playback?.playing, true, "playback continues at Home")
    app.action(.mediaSource(saved.rawValue))
    XCTAssertEqual(app.canvas.webApps.playback?.service, saved)
    XCTAssertFalse(app.canvas.mediaPickerOpen)
    app.action(.media(.toggle))
    try waitUntil { app.canvas.webApps.playback?.playing == false }
    XCTAssertEqual(app.canvas.webApps.playback?.service, saved, "the pick holds while paused")
    app.action(.mediaSources)
    XCTAssertTrue(app.canvas.mediaPickerOpen)
    app.action(.mediaSources)
    XCTAssertFalse(app.canvas.mediaPickerOpen)
    app.webApps.close(.browser)
    try waitUntil { app.canvas.webApps.sources.isEmpty }
    XCTAssertEqual(app.canvas.webApps.playback?.service, saved)
    app.webApps.close(saved)
    XCTAssertNil(app.canvas.webApps.playback)
  }
}

// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore
import Metal
import ReadyInput
import XCTest
@testable import ReadyLauncher

@MainActor final class RecordingSettingsTests: XCTestCase {
  private final class Permissions: ReadyPermissionBackend {
    var changed: (() -> Void)?
    var audio = ReadyPermissionState.unknown
    func state(_ permission: ReadyPermission) -> ReadyPermissionState { permission == .systemAudio ? audio : .authorized }
    func request(_ permission: ReadyPermission, completion: @escaping (ReadyPermissionState) -> Void) { XCTFail("asked") }
    func openSettings(_ permission: ReadyPermission) { XCTFail("opened") }
  }

  private func withApp(_ check: @MainActor (AppDelegate, ReadyWindow) throws -> Void) throws {
    _ = NSApplication.shared
    guard let device = MTLCreateSystemDefaultDevice() else { throw XCTSkip("No Metal device") }
    let root = try RecordingTest.folder(self)
    let app = AppDelegate(project: root, paths: LauncherPaths(root: root))
    let frame = CGRect(x: 0, y: 0, width: 900, height: 620)
    let window = ReadyWindow(contentRect: frame, styleMask: .borderless, backing: .buffered, defer: false)
    window.isReleasedWhenClosed = false
    app.window = window
    app.canvas = MetalCanvas(frame: frame, device: device, artworkCache: ArtworkCache(directory: nil, networkEnabled: false))
    window.contentView = app.canvas
    defer {
      _ = app.pages.detachForSession()
      app.canvas.releaseGraphics()
      window.contentView = nil
      window.close()
    }
    try check(app, window)
  }

  func testThePageIsProjectedToTheMonitorAndItsControlsWork() throws {
    let suite = "ready-recording-page-" + UUID().uuidString
    let defaults = try XCTUnwrap(UserDefaults(suiteName: suite))
    defer { defaults.removePersistentDomain(forName: suite) }
    let permissions = Permissions()
    let view = RecordingSettingsView(permissions: permissions, defaults: defaults)
    let window = NSWindow(contentRect: view.frame, styleMask: .borderless, backing: .buffered, defer: true)
    window.isReleasedWhenClosed = false
    window.contentView = NSView(frame: view.frame)
    window.contentView?.addSubview(view)
    defer { window.close() }
    var chosen = 0, asked = 0
    view.onChooseFolder = { chosen += 1 }
    view.onPermissions = { asked += 1 }
    for width: CGFloat in [360, 620, 900] {
      view.setFrameSize(NSSize(width: width, height: view.frame.height))
      view.layoutSubtreeIfNeeded()
      for card in view.subviews {
        XCTAssertLessThanOrEqual(card.frame.maxX, width)
        for item in card.subviews where !item.isHidden {
          XCTAssertTrue(card.bounds.insetBy(dx: -1, dy: -1).contains(item.frame), "\(width) \(item)")
        }
      }
    }
    let controls = DisplayPageControls()
    controls.select(view, title: "", message: "")
    var page = try XCTUnwrap(controls.capture())
    XCTAssertEqual(page.elements.filter { $0.role == "menu" }.count, 3)
    XCTAssertEqual(page.elements.filter { $0.role == "toggle" }.count, 1)
    @MainActor func press(_ title: String) throws {
      let page = try XCTUnwrap(controls.capture())
      let button = try XCTUnwrap(page.elements.first { $0.role == "button" && $0.title == title }, title)
      controls.invoke(.init(version: page.version, id: button.id, value: 1, text: nil, activate: true, context: nil, scroll: nil))
    }
    try press("Cambia cartella…")
    try press("Privacy e permessi")
    XCTAssertEqual([chosen, asked], [1, 1])

    let codec = try XCTUnwrap(page.elements.first { $0.role == "menu" && $0.options.contains { $0.title.hasPrefix("H.264") } })
    controls.invoke(.init(version: page.version, id: codec.id, value: 1, text: nil, activate: nil, context: nil, scroll: nil))
    XCTAssertEqual(RecordingSettings.load(from: defaults).codec, .h264)
    let toggle = try XCTUnwrap(page.elements.first { $0.role == "toggle" })
    controls.invoke(.init(version: page.version, id: toggle.id, value: 0, text: nil, activate: nil, context: nil, scroll: nil))
    XCTAssertFalse(RecordingSettings.load(from: defaults).sound)
    // Without sound there is nothing to authorize.
    page = try XCTUnwrap(controls.capture())
    XCTAssertFalse(page.elements.contains { $0.role == "button" && $0.title == "Privacy e permessi" })
  }

  func testTheStateForQtCarriesTheIndicator() throws {
    try withApp { app, _ in
      let state = try DisplayLibraryState(canvas: app.canvas)
      defer { state.close() }
      @MainActor func read() throws -> [String: Any] {
        try state.write(page: "library", activeGame: "")
        let model = try JSONSerialization.jsonObject(with: Data(contentsOf: state.model)) as? [String: Any]
        return try XCTUnwrap(model?["recording"] as? [String: Any])
      }
      var fields = try read()
      XCTAssertEqual(fields["recording"] as? Bool, false)
      XCTAssertEqual(fields["enabled"] as? Bool, true)
      state.recording = { .init(recording: true, since: 1_766_000_000.5) }
      fields = try read()
      XCTAssertEqual(fields["recording"] as? Bool, true)
      XCTAssertEqual(fields["busy"] as? Bool, false)
      XCTAssertEqual(fields["since"] as? Double, 1_766_000_000.5)
    }
  }

  func testTheMenuFollowsTheRecording() throws {
    try withApp { app, window in
      let previous = NSApp.mainMenu
      defer { NSApp.mainMenu = previous }
      app.setupMenu()
      let items = try XCTUnwrap(NSApp.mainMenu?.items.flatMap { $0.submenu?.items ?? [] })
      let item = try XCTUnwrap(items.first { $0.action == #selector(AppDelegate.toggleRecording) })
      XCTAssertEqual(item.keyEquivalent, "r")
      XCTAssertEqual(item.keyEquivalentModifierMask, [.command, .control])
      let same = items.filter { $0.keyEquivalent == "r" && $0.keyEquivalentModifierMask == item.keyEquivalentModifierMask }
      XCTAssertEqual(same.count, 1)
      XCTAssertTrue(app.validateMenuItem(item))
      XCTAssertEqual(item.title, "Avvia registrazione")

      // A recorder that finds no room: the reason is shown and nothing is recorded.
      app.recorder.fileOptions = { .init(folder: $0.directory, available: { _ in 0 }) }
      let folder = try RecordingTest.folder(self)
      app.recorder.settings = { var settings = RecordingSettings(); settings.folder = folder.path; return settings }
      app.toggleRecording()
      guard case .failed(let message) = app.recorder.state else { return XCTFail("\(app.recorder.state)") }
      XCTAssertEqual(app.canvas.message, message)
      XCTAssertTrue(app.canvas.messageIsError)
      XCTAssertEqual(try FileManager.default.contentsOfDirectory(atPath: folder.path), [])
    }
  }

  func testTheShareButtonWorksAlsoDuringAGame() {
    var shares = 0, events = [ControllerNavigator.Event]()
    let router = ControllerInputRouter(hop: { $0() }, deliver: { events.append($0) })
    defer { router.stop() }
    router.onShare = { shares += 1 }
    var state = ready_input_state()
    state.buttons = READY_BUTTON_SHARE.rawValue
    router.receive(1, state)
    router.receive(1, state)
    XCTAssertEqual(shares, 1, "held, not pressed again")
    state.buttons = 0
    router.receive(1, state)
    router.guideOnly = true
    state.buttons = READY_BUTTON_SHARE.rawValue
    router.receive(1, state)
    XCTAssertEqual(shares, 2)
    XCTAssertEqual(events, [])
  }

  func testTheFamilyHoldsChildrenAndNothingElse() throws {
    XCTAssertTrue(ReadyProcessFamily.contains(getpid()))
    XCTAssertFalse(ReadyProcessFamily.contains(1))
    XCTAssertFalse(ReadyProcessFamily.contains(0))
    let child = Process()
    child.executableURL = URL(fileURLWithPath: "/bin/sleep")
    child.arguments = ["20"]
    try child.run()
    defer { child.terminate() }
    XCTAssertTrue(ReadyProcessFamily.contains(child.processIdentifier))
    XCTAssertFalse(ReadyProcessFamily.contains(getppid()))
    XCTAssertFalse(ReadyProcessFamily.contains(getpid(), of: child.processIdentifier))
  }
}

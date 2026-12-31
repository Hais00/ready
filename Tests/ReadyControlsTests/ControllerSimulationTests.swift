// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore
import ReadyInput
import XCTest

@testable import ReadyLauncher

/// The real service with a controller that only exists in software: the same
/// path as a pad after IOKit. No window opens; READY_CONTROLLER_PREVIEW names a
/// folder for pictures of the pages.
@MainActor final class ControllerSimulationTests: XCTestCase {
  private var service: ControllerService!
  private var window: NSWindow?

  override func tearDown() async throws {
    await MainActor.run {
      window?.contentView = nil
      window = nil
      service?.stop()
      service = nil
    }
  }

  private func simulatedService(_ store: ControllerStore? = nil) -> ControllerService {
    ControllerService(store: store ?? ControllerStore(file: nil)) {
      ReadyInputBackend(events: $0, discoverHardware: false)
    }
  }

  private func start(_ specification: String, store: ControllerStore? = nil) throws {
    service = simulatedService(store)
    service.start(fallback: false, environment: [READY_INPUT_SIMULATE_ENV: specification])
    XCTAssertNil(service.failure)
    try until("controller appears") { self.service.controllers.count == 1 }
  }
  private func until(_ what: String, seconds: TimeInterval = 8, _ condition: () -> Bool) throws {
    let deadline = Date().addingTimeInterval(seconds)
    while !condition() {
      guard Date() < deadline else { throw Timeout(what) }
      RunLoop.main.run(until: Date().addingTimeInterval(0.01))
    }
  }
  private struct Timeout: Error, CustomStringConvertible { let description: String; init(_ text: String) { description = "timeout: " + text } }
  private func script(_ name: String) {
    let backend = service.backend as! ReadyInputBackend
    XCTAssertTrue(ready_input_simulator_script(backend.simulator, 0, name))
  }

  func testLiveStateAndGameProfileReachTheBus() throws {
    try start("dualsense-usb,script=circle")
    let device = service.controllers[0]
    XCTAssertEqual(device.family, .dualSense)
    XCTAssertTrue(service.isSimulated(device))
    XCTAssertEqual(device.pad, 0)
    var reach: Int16 = 0
    try until("stick goes round") {
      reach = max(reach, abs(self.service.backend?.latest(device.id)?.processed.lx ?? 0))
      return reach > 25000
    }
    var slow = ControllerProfile(name: "Lento", family: .dualSense)
    slow.identity = .dualSense
    slow.left.deadzone = 0.42
    slow.remap = [12: 13]
    service.store.update { $0.add(slow); $0.assign(GameControllerAssignment(profiles: ["dualSense": slow.id]), game: "game") }
    service.beginGame(.init(key: "game", usesBus: true))
    service.setGameFocus(true)
    try until("profile in the service") { self.service.backend?.configuration(device.id)?.left.deadzone == 0.42 }
    let config = try XCTUnwrap(service.backend?.configuration(device.id))
    XCTAssertEqual(config.identity, READY_IDENTITY_DUALSENSE.rawValue)
    XCTAssertEqual(config.remap.12, 13)
    service.endGame()
    try until("default profile again") { abs((self.service.backend?.configuration(device.id)?.left.deadzone ?? 0) - 0.1) < 0.0001 }
    XCTAssertTrue(service.backend!.bus.hasPrefix("shm:/"))
  }

  func testLinuxWineGetsTheVirtualPadOverItsSocket() throws {
    try start("dualsense-usb,script=circle")
    let folder = FileManager.default.temporaryDirectory.appendingPathComponent("rs-" + UUID().uuidString.prefix(8))
    try FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true, attributes: [.posixPermissions: 0o700])
    defer { try? FileManager.default.removeItem(at: folder) }
    XCTAssertNil(ControllerSocket(directory: folder, bus: ""), "no service, no socket")
    let server = try XCTUnwrap(ControllerSocket(directory: folder))
    let path = folder.appendingPathComponent(READY_INPUT_SOCKET_NAME).path
    service.beginGame(.init(key: "game", usesBus: true))
    service.setGameFocus(true)

    var address = sockaddr_un()
    address.sun_family = sa_family_t(AF_UNIX)
    _ = withUnsafeMutableBytes(of: &address.sun_path) { path.utf8CString.withUnsafeBytes($0.copyMemory) }
    let wine = socket(AF_UNIX, SOCK_STREAM, 0)
    defer { close(wine) }
    XCTAssertEqual(withUnsafePointer(to: &address) {
      $0.withMemoryRebound(to: sockaddr.self, capacity: 1) { connect(wine, $0, socklen_t(MemoryLayout<sockaddr_un>.size)) }
    }, 0)
    let hello: [UInt32] = [1, 8, 1, 1]
    XCTAssertEqual(send(wine, hello, 16, 0), 16)
    // hello (16 bytes), the pad (216), then states of 28
    var words = [UInt32](repeating: 0, count: (16 + 216 + 28 * 20) / 4)
    let size = words.count * 4
    var limit = timeval(tv_sec: 3, tv_usec: 0)
    setsockopt(wine, SOL_SOCKET, SO_RCVTIMEO, &limit, socklen_t(MemoryLayout<timeval>.size))
    XCTAssertEqual(recv(wine, &words, size, MSG_WAITALL), size)
    XCTAssertEqual([words[0], words[4], words[7]], [101, 102, 0x028e_045e], "an Xbox pad, whatever is connected")
    XCTAssertEqual(words[58], 104)
    XCTAssertEqual(server.clients, 1)
    service.endGame()
    server.stop()
    XCTAssertFalse(FileManager.default.fileExists(atPath: path))
  }

  func testNavigationReachesTheMainThreadOnce() throws {
    var events = [ControllerNavigator.Event]()
    service = simulatedService()
    service.onEvent = { events.append($0) }
    service.start(fallback: false, environment: [READY_INPUT_SIMULATE_ENV: "xbox-bt,script=navigation"])
    let path: [ControllerNavigator.Event] = [.move(.right), .move(.right), .move(.down), .move(.left), .activate, .move(.down)]
    try until("navigation", seconds: 12) { events.count >= path.count }
    XCTAssertEqual(Array(events.prefix(path.count)), path, "every press once, in order")
    // With the game in charge the same buttons stay in the game.
    service.beginGame(.init(key: "game", usesBus: true))
    service.setGameFocus(true)
    RunLoop.main.run(until: Date().addingTimeInterval(0.2))
    events = []
    RunLoop.main.run(until: Date().addingTimeInterval(2.5))
    XCTAssertEqual(events, [])
  }

  func testWizardMeasuresAWornControllerToTheEnd() throws {
    try start("dualsense-usb,script=idle,wear=1,center=0.03:-0.02")
    let device = service.controllers[0]
    var before = ready_controller_config()
    before = try XCTUnwrap(service.backend?.configuration(device.id))
    XCTAssertFalse(before.left.circularity_calibrated)
    let wizard = ControllerCalibrationWizard(service: service, device: device, center: true, flick: true)
    wizard.start()
    for session in 1...6 {
      try until("stick at rest \(session)") { wizard.update(); return (0...1).allSatisfy { wizard.snapshots[$0]?.center_stable == true } }
      wizard.next()
      XCTAssertEqual(wizard.recordedSessions, session, wizard.notice)
    }
    wizard.next()
    XCTAssertEqual(wizard.step, .circle)
    wizard.next()
    XCTAssertEqual(wizard.step, .circle, "still sticks do not cover the edge")
    XCTAssertFalse(wizard.notice.isEmpty)
    script("circle")
    try until("edge covered", seconds: 40) { wizard.update(); return wizard.coverage(0) > 0.99 && wizard.coverage(1) > 0.99 }
    wizard.next()
    XCTAssertEqual(wizard.step, .flick, wizard.notice)
    script("flick")
    let flickStart = Date()
    defer {
      let s = wizard.snapshots[0] ?? ready_capture_snapshot()
      print("wizard flick \(String(format: "%.1f", Date().timeIntervalSince(flickStart))) s, samples \(s.outbound_samples)/\(s.inbound_samples), "
        + "distance \(s.magnitude_coverage), direction \(s.angular_coverage), peak \(s.peak_magnitude)")
    }
    try until("flick samples", seconds: 60) {
      wizard.update()
      return (0...1).allSatisfy { stick in
        wizard.snapshots[stick].map { $0.outbound_samples >= 90 && $0.inbound_samples >= 90 } ?? false
      } && wizard.snapshots[0]!.angular_coverage == 1
    }
    wizard.next()
    XCTAssertEqual(wizard.step, .finished, wizard.notice)

    let saved = try XCTUnwrap(service.calibration(device))
    XCTAssertTrue(saved.left.hasMap && saved.right.hasMap)
    XCTAssertTrue(saved.left.centerCalibrated)
    XCTAssertTrue(saved.left.flickCalibrated && saved.right.flickCalibrated)
    XCTAssertGreaterThan(saved.left.map.max()! - saved.left.map.min()!, 2, "a worn stick is not round")
    XCTAssertTrue(service.profile(device).left.bidirectional, "the new tables are in use")
    print("wizard centre \(saved.left.centerX),\(saved.left.centerY) radius \(saved.left.map.min()!)...\(saved.left.map.max()!) quality \(saved.left.flickQuality)")
    // Another profile on the same pad: other tuning, same measurements.
    let other = ControllerProfile(name: "Altro", family: .dualSense)
    service.store.update { $0.add(other); $0.defaults["dualSense"] = other.id }
    let config = try XCTUnwrap(service.backend?.configuration(device.id))
    XCTAssertTrue(config.left.circularity_calibrated)
    XCTAssertFalse(config.left.bidirectional)
    XCTAssertEqual(config.left.center_x, saved.left.centerX)
  }

  func testReconnectedControllerGetsItsProfileBack() throws {
    let store = ControllerStore(file: nil)
    try start("dualsense-bt,script=reconnect", store: store)
    let first = service.controllers[0]
    var own = ControllerProfile(name: "Mio", family: .dualSense)
    own.left.deadzone = 0.21
    store.update { library in
      library.add(own)
      library.defaults["dualSense"] = own.id
      library.calibrations[first.key] = ControllerTests.measured()
    }
    try until("disconnected", seconds: 10) { self.service.controllers.isEmpty }
    try until("connected again", seconds: 10) { self.service.controllers.count == 1 }
    let again = service.controllers[0]
    XCTAssertNotEqual(again.id, first.id)
    XCTAssertEqual(again.key, first.key)
    let config = try XCTUnwrap(service.backend?.configuration(again.id))
    XCTAssertEqual(config.left.deadzone, 0.21)
    XCTAssertEqual(config.left.center_x, 126)
    XCTAssertTrue(config.left.circularity_calibrated)
  }

  // MARK: Page

  private func page(_ state: ControllerSettingsState, width: CGFloat = 1040) -> ControllerSettingsView {
    let view = ControllerSettingsView(service: service, state: state)
    let window = NSWindow(contentRect: NSRect(x: 0, y: 0, width: width, height: 800), styleMask: .borderless, backing: .buffered, defer: true)
    window.isReleasedWhenClosed = false
    view.frame = NSRect(x: 0, y: 0, width: width, height: 800)
    let host = NSView(frame: NSRect(x: 0, y: 0, width: width, height: 800))
    window.contentView = host
    host.addSubview(view)
    view.reload()
    self.window = window
    return view
  }
  private func picture(_ view: NSView, _ name: String) throws {
    guard let folder = ProcessInfo.processInfo.environment["READY_CONTROLLER_PREVIEW"] else { return }
    let directory = URL(fileURLWithPath: folder, isDirectory: true)
    try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
    // Ready's page background behind the transparent view.
    let host = try XCTUnwrap(view.superview)
    host.wantsLayer = true
    host.layer?.backgroundColor = NSColor(white: 0.095, alpha: 1).cgColor
    host.setFrameSize(view.frame.size)
    view.setFrameOrigin(.zero)
    host.layoutSubtreeIfNeeded()
    let bitmap = try XCTUnwrap(host.bitmapImageRepForCachingDisplay(in: host.bounds))
    host.cacheDisplay(in: host.bounds, to: bitmap)
    try XCTUnwrap(bitmap.representation(using: .png, properties: [:])).write(to: directory.appendingPathComponent(name + ".png"))
  }

  func testPagesWithASimulatedController() throws {
    try start("dualsense-usb,script=circle,wear=1")
    let state = ControllerSettingsState()
    let view = page(state)
    XCTAssertTrue(view.statusText.contains("Simulato"))
    XCTAssertFalse(view.statusText.contains("esclusiva"), "nothing is claimed about a pad that does not exist")
    for tab in ControllerSettingsState.Tab.allCases {
      if tab == .sticks { state.open = ["range", "filters", "flick"] }
      view.select(tab: tab)
      RunLoop.main.run(until: Date().addingTimeInterval(0.4))
      view.refreshLive()
      XCTAssertGreaterThan(view.frame.height, 150, tab.title)
      try picture(view, "controller-\(tab.rawValue)-\(tab)")
      // The external display shows this page through its real controls.
      let projection = DisplayPageControls()
      projection.imageSource = { _ in "file:///picture.png" }
      projection.select(view, title: "", message: "")
      let elements = try XCTUnwrap(projection.capture()).elements
      XCTAssertLessThan(elements.count, 768, "\(tab.title) fits the external display")
      XCTAssertFalse(elements.filter { $0.role == "button" }.isEmpty)
    }
    state.includesFlick = true
    view.select(tab: .calibration)
    view.startWizard()
    XCTAssertTrue(view.capturesController)
    try until("part of the edge", seconds: 20) { view.refreshLive(); return (view.wizard?.coverage(0) ?? 0) > 0.6 }
    view.reload()
    try picture(view, "controller-wizard-circle")
    try until("whole edge", seconds: 40) { view.refreshLive(); return (0...1).allSatisfy { (view.wizard?.coverage($0) ?? 0) > 0.95 } }
    XCTAssertTrue(view.handleController(.activate))
    XCTAssertEqual(view.wizard?.step, .flick)
    script("flick")
    try until("some flicks", seconds: 30) { view.refreshLive(); return (view.wizard?.snapshots[0]?.inbound_samples ?? 0) > 200 }
    view.reload()
    try picture(view, "controller-wizard-flick")
    XCTAssertTrue(view.handleController(.cancel))
    XCTAssertFalse(view.capturesController)
    XCTAssertNil(service.calibration(service.controllers[0]), "a cancelled wizard leaves nothing")
  }

  /// The game's page as the overlay shows it, with and without the external display.
  private func gamePage(_ widget: ControllerWidgetView) -> GameSessionPageView {
    let page = GameSessionPageView(gameID: "game", title: "Gioco", controller: widget)
    let window = NSWindow(contentRect: NSRect(x: 0, y: 0, width: 1280, height: 800), styleMask: .borderless, backing: .buffered, defer: true)
    window.isReleasedWhenClosed = false
    let host = NSView(frame: NSRect(x: 0, y: 0, width: 1280, height: 800))
    window.contentView = host
    page.frame = host.bounds
    host.addSubview(page)
    self.window = window
    page.focusInitial()
    return page
  }
  private func settle(_ page: GameSessionPageView) {
    page.setFrameSize(NSSize(width: 1280, height: page.minimumPageHeight))
    page.layoutSubtreeIfNeeded()
    RunLoop.main.run(until: Date().addingTimeInterval(0.05))
  }

  func testOverlaySelectsTheActiveProfileAndKeepsItAtRestart() throws {
    let dir = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
    let file = dir.appendingPathComponent("controllers.json")
    defer { try? FileManager.default.removeItem(at: dir) }
    let store = ControllerStore(file: file)
    try start("dualsense-usb,script=idle", store: store)
    let device = try XCTUnwrap(service.controllers.first)
    let old = ControllerProfile(name: "Arcade", family: .dualSense)
    var wanted = ControllerProfile(name: "Competitivo", family: .dualSense)
    wanted.left.deadzone = 0.34
    let other = ControllerProfile(name: "Xbox", family: .xbox)
    store.update { library in
      [old, wanted, other].forEach { library.add($0) }
      library.assign(.init(profiles: ["dualSense": old.id, "xbox": other.id]), game: "game")
      library.assign(.init(profiles: ["dualSense": old.id]), game: "other")
    }
    service.beginGame(.init(key: "game", usesBus: true))
    let state = ControllerSettingsState()
    let widget = ControllerWidgetView(service: service, state: state)
    let page = gamePage(widget)
    settle(page)
    XCTAssertEqual(widget.selector.selectedValue as? UUID, old.id)
    XCTAssertEqual(widget.selector.items.count, 3)
    XCTAssertFalse(widget.selector.items.contains(other.name))
    XCTAssertEqual(widget.focusableControls.count, 2)
    XCTAssertTrue(page.handleController(.move(.right)))
    XCTAssertTrue(page.handleController(.activate))
    let popup = try XCTUnwrap(window?.contentView?.subviews.compactMap { $0 as? MetalDropdownOverlay }.first)
    XCTAssertTrue(popup.handleController(.move(.down)))
    XCTAssertTrue(popup.handleController(.activate))
    XCTAssertEqual(service.profile(device).id, wanted.id)
    XCTAssertEqual(store.library.defaultProfile(.dualSense).id, wanted.id)
    XCTAssertEqual(store.library.games["game"]?.profiles, ["xbox": other.id])
    XCTAssertEqual(store.library.profile(.dualSense, game: "other").id, old.id)
    XCTAssertEqual(service.backend?.configuration(device.id)?.left.deadzone ?? 0, 0.34, accuracy: 0.001)
    store.flush()
    let reopened = ControllerStore(file: file)
    XCTAssertEqual(reopened.library.profile(.dualSense, game: "game").id, wanted.id)
    XCTAssertEqual(reopened.library.defaultProfile(.dualSense).id, wanted.id)

    let projection = DisplayPageControls()
    projection.select(page, title: "", message: "")
    let model = try XCTUnwrap(projection.capture())
    let menu = try XCTUnwrap(model.elements.first { $0.role == "menu" })
    XCTAssertEqual(menu.title, wanted.name)
    XCTAssertEqual(menu.options.count, 3)
    XCTAssertFalse(model.elements.contains { $0.role == "controller" || $0.role == "controllerMaps" })
    projection.invoke(.init(version: model.version, id: menu.id, value: 1, text: nil, activate: true, context: nil, scroll: nil))
    XCTAssertEqual(service.profile(device).id, old.id)
    XCTAssertEqual(store.library.defaultProfile(.dualSense).id, old.id)
    var edited: UUID?
    widget.onEdit = { edited = state.profile }
    widget.action.activate()
    XCTAssertEqual(edited, old.id)
    XCTAssertEqual(state.device, device.key)
    XCTAssertEqual(state.family, device.family)
    page.finish()
  }

  func testOverlayEditorRetainsCalibrationAndCancelsUnfinishedMeasurements() throws {
    try start("dualsense-usb,script=circle,wear=1")
    service.beginGame(.init(key: "game", usesBus: true))
    let state = ControllerSettingsState()
    let widget = ControllerWidgetView(service: service, state: state)
    let overview = gamePage(widget)
    settle(overview)
    var editor: ControllerSettingsView?
    widget.onEdit = {
      state.tab = .sticks
      editor = self.page(state)
    }
    widget.action.activate()
    let view = try XCTUnwrap(editor)
    widget.onEdit = nil
    overview.finish()
    XCTAssertEqual(view.profile.id, service.profile(service.controllers[0]).id)
    view.select(tab: .calibration)
    view.startWizard()
    XCTAssertTrue(view.capturesController)
    XCTAssertTrue(view.handleController(.move(.down)))
    try until("whole edge", seconds: 40) {
      view.refreshLive()
      return (0...1).allSatisfy { (view.wizard?.coverage($0) ?? 0) > 0.95 }
    }
    XCTAssertTrue(view.handleController(.activate))
    XCTAssertEqual(view.wizard?.step, .finished)
    XCTAssertTrue(view.handleController(.activate))
    let saved = try XCTUnwrap(service.calibration(service.controllers[0]))
    state.includesFlick = true
    view.startWizard()
    try until("edge again", seconds: 40) {
      view.refreshLive()
      return (0...1).allSatisfy { (view.wizard?.coverage($0) ?? 0) > 0.95 }
    }
    XCTAssertTrue(view.handleController(.activate))
    XCTAssertEqual(view.wizard?.step, .flick)
    script("flick")
    try until("some flicks", seconds: 30) {
      view.refreshLive()
      return (view.wizard?.snapshots[0]?.inbound_samples ?? 0) > 200
    }
    view.close()
    XCTAssertNil(view.wizard)
    XCTAssertEqual(service.calibration(service.controllers[0]), saved)
  }

  func testOverlayWidgetWithoutAController() throws {
    service = simulatedService()
    service.start(fallback: false, environment: [:])
    let widget = ControllerWidgetView(service: service, state: ControllerSettingsState())
    let page = gamePage(widget)
    settle(page)
    XCTAssertTrue(widget.focusableControls.isEmpty)
    XCTAssertTrue(widget.selector.isHidden)
    XCTAssertTrue(widget.action.isHidden)
    try picture(page, "overlay-controller-none")
    page.finish()
  }

  func testPageWithoutControllerAndNarrow() throws {
    service = simulatedService()
    service.start(fallback: false, environment: [:])
    let state = ControllerSettingsState()
    let view = page(state, width: 620)
    XCTAssertEqual(view.statusText, "")
    try picture(view, "controller-none-narrow")
    state.tab = .sticks
    view.reload()
    try picture(view, "controller-sticks-narrow")
  }

  func testEverySettingIsReachableWithTheController() throws {
    try start("ds4-usb,script=idle")
    let state = ControllerSettingsState()
    let view = page(state)
    XCTAssertFalse(view.handleController(.move(.up)), "above the first row the page around decides")
    for tab in ControllerSettingsState.Tab.allCases {
      state.open = ["range", "filters", "flick", "color"]
      view.select(tab: tab)
      XCTAssertEqual(state.tab, tab)
      var seen = [ObjectIdentifier](), steps = 0
      while view.handleController(.move(.down)), steps < 120 {
        steps += 1
        guard let row = view.focusedRow, seen.last != ObjectIdentifier(row) else { break }
        seen.append(ObjectIdentifier(row))
      }
      XCTAssertGreaterThan(seen.count, 1, tab.title)
      XCTAssertEqual(Set(seen).count, seen.count)
      while view.focusedRow != nil, view.handleController(.move(.up)) {}
    }
    // Change a value from the pad: second stick setting of the list.
    state.open = []
    view.select(tab: .sticks)
    let before = view.profile.left.deadzone
    var found = false
    for _ in 0..<30 where !found {
      _ = view.handleController(.move(.down))
      if let row = view.focusedRow as? ControllerSettingRow, row.title.stringValue == "Dimensione della zona morta" {
        found = true
        _ = view.handleController(.move(.right))
      }
    }
    XCTAssertTrue(found)
    XCTAssertEqual(view.profile.left.deadzone, before + 0.01, accuracy: 0.0001)
    XCTAssertEqual(service.backend?.configuration(service.controllers[0].id)?.left.deadzone ?? 0, before + 0.01, accuracy: 0.0001)
    // Back once returns to the tabs, the second time the page closes.
    XCTAssertTrue(view.handleController(.cancel))
    XCTAssertFalse(view.handleController(.cancel))
    XCTAssertTrue(view.handleController(.nextStore))
    XCTAssertEqual(state.tab, .triggers)
  }

  func testImportKeepsTheMeasurementsOfTheController() throws {
    try start("dualsense-usb,script=idle")
    let device = service.controllers[0], state = ControllerSettingsState()
    var profile = ControllerTests.tuned()
    profile.importedCalibration = ControllerTests.measured()
    XCTAssertTrue(service.adopt(profile, device: device, state: state).contains("di questo controller"))
    XCTAssertEqual(service.calibration(device)?.left, ControllerTests.measured().left)
    var second = profile
    second.id = UUID()
    second.importedCalibration?.left.centerX = 90
    _ = service.adopt(second, device: device, state: state)
    XCTAssertEqual(service.calibration(device)?.left.centerX, 126)
    XCTAssertEqual(service.store.library.profile(second.id)?.name, "Prova 2")
    XCTAssertEqual(state.profile, second.id)
  }

  func testGameOptionsOfferControllersOnlyToWindowsVersions() throws {
    var library = ControllerLibrary()
    library.ensureProfile(.dualSense)
    let race = ControllerProfile(name: "Corse", family: .dualSense)
    library.add(race)
    let windows = GameVariant(id: "w", platform: .windows, executable: "/g/a.exe", installed: true)
    let mac = GameVariant(id: "m", platform: .macOS, executable: "/g/a.app", installed: true)
    let game = Game(id: "local:1", store: .local, storeID: "", title: "Gioco di prova", variants: [windows, mac])
    let person = UUID()
    library.assign(GameControllerAssignment(profiles: ["dualSense": race.id], title: "Gioco"),
      game: ControllerLibrary.gameKey(profile: person, gameID: game.id))
    func popup(_ variant: String, bus: Bool = true) -> GameOptionsPopup {
      GameOptionsPopup(game: game, selectedVariantID: variant, profileID: person,
        engineGPUOptions: EngineGPUOption.available(devices: []), controllerLibrary: library, engineHasControllers: bus)
    }
    for (bus, name) in [(false, "game-options-older-engine"), (true, "game-options-controller")] {
    let options = popup("w", bus: bus)
    XCTAssertEqual(options.selection?.controllers?.profiles["dualSense"], bus ? race.id : nil)
    XCTAssertNil(popup("m").selection?.controllers)
    XCTAssertNil(popup("w", bus: false).selection?.controllers, "saving with an older engine keeps the choice made before")
    let window = NSWindow(contentRect: NSRect(x: 0, y: 0, width: 1000, height: 700), styleMask: .borderless, backing: .buffered, defer: true)
    window.isReleasedWhenClosed = false
    options.frame = NSRect(x: 0, y: 0, width: 1000, height: 700)
    window.contentView?.addSubview(options)
    options.focusInitial()
    _ = options.handleController(.move(.down)); _ = options.handleController(.move(.down))
    XCTAssertEqual(options.draftSnapshot.section, "controller")
    try picture(options, name)
    options.finish()
    }
  }
}

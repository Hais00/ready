// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore
import Metal
import ReadyInput
import ReadyTelemetry
import XCTest
@testable import ReadyLauncher

/// A store fixture for the actual achievements sidebar. No account or network.
@MainActor private final class OverlayAchievements: ReadyStoreSession {
  let profile = UUID(), generation = UUID()
  let store = Store.epic
  var state = SteamClientState(connection: "online")
  var onChange: ((SteamClientState) -> Void)?
  var onSocialEvent: (([String: Any]) -> Void)?

  func request(_ operation: String, options: [String: Any], event: @escaping ([String: Any]) -> Void) -> String {
    let names = ["Primo traguardo", "Giro perfetto", "Una marcia in più", "Alla conquista del podio",
                 "Fotofinish", "Nuovo record", "Campione della stagione"]
    let rows = names.enumerated().map { index, name -> [String: Any] in
      ["key": index, "internalName": "goal-\(index)", "name": name, "description": "",
       "hidden": false, "stateKnown": true, "unlocked": index < 3]
    }
    event(["type": "result", "gameID": "game", "total": rows.count, "unlocked": 3,
           "offset": 0, "hasMore": false, "schemaMatchesState": true, "personalStateComplete": true,
           "schemaHash": 1, "schemaVersion": 1, "achievements": rows])
    return "offline"
  }
  func cancel(_ id: String) {}
}

final class GameSessionOverlayTests: XCTestCase {
  @MainActor func testPreparingLinuxTitleKeepsShellUsableUntilFirstFrame() throws {
    _ = NSApplication.shared
    guard let device = MTLCreateSystemDefaultDevice() else { throw XCTSkip("No Metal device") }
    let bounds = NSRect(x: 0, y: 0, width: 900, height: 640)
    let window = ReadyWindow(contentRect: bounds, styleMask: .borderless, backing: .buffered, defer: true)
    window.isReleasedWhenClosed = false
    let canvas = MetalCanvas(frame: bounds, device: device,
                             artworkCache: ArtworkCache(directory: nil, networkEnabled: false))
    window.contentView = canvas
    let temporary = FileManager.default.temporaryDirectory.resolvingSymlinksInPath()
    let scratch = temporary.appendingPathComponent(String(UUID().uuidString.prefix(8)), isDirectory: true)
    try FileManager.default.createDirectory(at: scratch, withIntermediateDirectories: false,
                                            attributes: [.posixPermissions: 0o700])
    // The WSD endpoint requires the exact realpath spelling.
    defer { try? FileManager.default.removeItem(at: scratch) }
    let resolved = try XCTUnwrap(realpath(scratch.path, nil))
    defer { free(resolved) }
    let directory = URL(fileURLWithPath: String(cString: resolved), isDirectory: true)
    let placement = HostedWindowPlacement(window: window)
    var started = 0, retired = 0
    let controller = HostedGamePresentationController(window: window, canvas: canvas, placement: placement,
      onFirstFrame: {
        started += 1
        XCTAssertTrue(canvas.window === window)
      })
    controller.displaysLocalShell = { false }
    controller.awaitsLinuxAdmission = true
    controller.onLaunchCoverRetired = { retired += 1 }
    defer {
      controller.stop()
      window.contentView = nil
      window.close()
      canvas.releaseGraphics()
    }
    let fixture = URL(fileURLWithPath: "/usr/bin/true")
    try controller.prepareLinuxGuest(socketDirectory: directory, guestHost: fixture,
                                    mode: ReadyLinuxDisplayMode(width: 1280, height: 720, refreshHz: 60),
                                    onMonitor: true)
    XCTAssertTrue(canvas.window === window)
    XCTAssertTrue(canvas.interactionEnabled)
    XCTAssertTrue(controller.monitorOwnsHUD)
    let app = AppDelegate(project:directory)
    app.window = window
    app.canvas = canvas
    app.hostedPresentation = controller
    XCTAssertFalse(app.gameLibraryIsOnMonitor, "A game's own HUD cannot replace a missing library renderer")
    app.hostedPresentation = nil
    XCTAssertEqual(started, 0)
    controller.linuxResidentDidPresent()
    controller.linuxResidentDidPresent()
    XCTAssertEqual(started, 1)
    XCTAssertTrue(canvas.window === window)
    XCTAssertEqual(retired, 0)
    controller.admitForeground()
    controller.admitForeground()
    XCTAssertEqual(retired, 1)
    XCTAssertNil(canvas.window)
    XCTAssertTrue(window.firstResponder === controller.linuxGuestView)
  }

  @MainActor func testToggleReturnsFromWebAppBeforeResumingGame() {
    _ = NSApplication.shared
    let window = NSWindow(contentRect: NSRect(x: 0, y: 0, width: 900, height: 640),
                          styleMask: .borderless, backing: .buffered, defer: true)
    window.isReleasedWhenClosed = false
    defer { window.close() }
    var opened = 0, resumed = 0, returns = 0
    var webAppIsInFront = false
    let menu = HostedGameOverlay(window: window, show: { opened += 1; return true }, hide: { resumed += 1 },
                                 returnFromWebApp: {
      guard webAppIsInFront else { return false }
      webAppIsInFront = false
      returns += 1
      return true
    })
    defer { menu.stop() }
    menu.toggle()
    XCTAssertTrue(menu.visible)
    XCTAssertEqual(opened, 1)
    webAppIsInFront = true
    menu.toggle()
    XCTAssertTrue(menu.visible)
    XCTAssertEqual(returns, 1)
    XCTAssertEqual(resumed, 0)
    menu.toggle()
    XCTAssertFalse(menu.visible)
    XCTAssertEqual(resumed, 1)
  }

  @MainActor func testHomeSessionLeavesTheGameRowClear() throws {
    _ = NSApplication.shared
    let bounds = NSRect(x: 0, y: 0, width: 1160, height: 900)
    let window = NSWindow(contentRect: bounds, styleMask: .borderless, backing: .buffered, defer: true)
    window.isReleasedWhenClosed = false
    let page = GameSessionPageView(gameID: "game", title: "Gioco", embeddedOnHome: true)
    page.frame = bounds
    window.contentView = page
    defer { page.finish(); window.contentView = nil; window.close() }
    page.layoutSubtreeIfNeeded()
    XCTAssertEqual(page.homeControlsTop, LibraryGeometry(size:bounds.size).sessionTop)
    let close = try XCTUnwrap(page.subviews.first { $0.identifier?.rawValue == "game.session.close" })
    XCTAssertEqual(close.frame.minY, page.homeControlsTop)
    let sensor = try XCTUnwrap(page.subviews.compactMap { $0 as? SessionSensorCard }.first)
    XCTAssertGreaterThan(sensor.frame.minY, close.frame.maxY)
    var returned = false
    page.onReturnToHomeRow = { returned = true }
    XCTAssertTrue(page.handleController(.cancel))
    XCTAssertTrue(returned)
  }

  @MainActor func testMountedHomeKeepsRailInteractiveAndReflowsForTheDisplayClient() throws {
    _ = NSApplication.shared
    guard let device = MTLCreateSystemDefaultDevice() else { throw XCTSkip("No Metal device") }
    let frame = CGRect(x:0, y:0, width:1440, height:810)
    let window = ReadyWindow(contentRect:frame, styleMask:.borderless, backing:.buffered, defer:true)
    window.isReleasedWhenClosed = false
    let canvas = MetalCanvas(frame:frame, device:device, artworkCache:ArtworkCache(directory:nil, networkEnabled:false))
    window.contentView = canvas
    let presenter = ReadyPagePresenter(window:{window}, host:{canvas})
    let page = GameSessionPageView(gameID:"game", title:"Test", embeddedOnHome:true)
    defer {
      _ = presenter.detachForSession()
      page.finish()
      canvas.releaseGraphics()
      window.contentView = nil
      window.close()
    }
    let goals = NSView()
    page.setAchievements(goals)
    presenter.present(title:"", message:"", content:page, actions:[]){ _ in }
    presenter.layoutCurrentNow()
    window.makeFirstResponder(canvas)
    RunLoop.main.run(until: Date(timeIntervalSinceNow:0.03))
    XCTAssertTrue(window.firstResponder === canvas, "Deferred presentation must not focus Quit")
    let surface = try XCTUnwrap(presenter.displaySurface)
    let document = try XCTUnwrap(presenter.displayDocument)
    let scrolling = try XCTUnwrap(document.enclosingScrollView)
    let button = try XCTUnwrap(page.subviews.first { $0.identifier?.rawValue == "game.session.close" })
    let card = try XCTUnwrap(page.subviews.compactMap { $0 as? SessionSensorCard }.first)
    let item = LibraryGeometry(size:frame.size).tile(0,selected:0,square:false)
    XCTAssertNil(surface.hitTest(.init(x:item.midX,y:item.midY)))
    let point = canvas.convert(CGPoint(x:button.bounds.midX,y:button.bounds.midY),from:button)
    XCTAssertTrue(surface.hitTest(point) === button)
    for (width, height) in [(900,620), (1280,720), (1920,1080), (2560,1080), (680,540), (1440,810)] {
      let size = CGSize(width:width,height:height)
      presenter.projectionViewport = size
      presenter.layoutCurrentNow()
      scrolling.contentView.scroll(to:.zero)
      let layout = LibraryGeometry(size:size)
      XCTAssertEqual(surface.frame.size, size)
      XCTAssertEqual(document.bounds.width, size.width, accuracy:1)
      let close = surface.convert(button.bounds,from:button)
      let sensor = surface.convert(card.bounds,from:card)
      let achievements = surface.convert(goals.bounds,from:goals)
      XCTAssertEqual(close.minX,layout.margin,accuracy:1)
      XCTAssertEqual(close.minY,layout.sessionTop,accuracy:1)
      XCTAssertEqual(close.size, CGSize(width:190,height:46))
      XCTAssertGreaterThan(close.minY,layout.rowY + layout.rowHeight + 16)
      XCTAssertEqual(achievements.minX, close.minX, accuracy:1)
      XCTAssertGreaterThan(achievements.minY, close.maxY)
      XCTAssertFalse(sensor.intersects(achievements))
      if width >= 900 {
        XCTAssertGreaterThan(sensor.minX, achievements.maxX)
        XCTAssertLessThanOrEqual(sensor.maxX,size.width-layout.margin + 1)
      }
      scrolling.contentView.scroll(to:NSPoint(x:0,y:500))
      let header = surface.convert(scrolling.bounds, from:scrolling)
      XCTAssertGreaterThan(header.minY, layout.rowY + layout.rowHeight + 10)
      XCTAssertNil(surface.hitTest(.init(x:layout.margin + 4, y:layout.rowY + 9)))
    }
    presenter.projectionViewport = nil
    XCTAssertEqual(surface.frame.size,frame.size)
    XCTAssertEqual(DisplayLibraryProbe.logicalViewport("1024,576"), CGSize(width:1024,height:576))
    for value in ["100,,600","800,0","-1,300","16385,1000","900,600,1","nan,720"] {
      XCTAssertNil(DisplayLibraryProbe.logicalViewport(value))
    }
  }


  func testCompactMetricsUseTheGameClockAndCorrectGPU() {
    var snapshot = PerformanceSnapshot()
    snapshot.sessionSeconds = 3723
    snapshot.values = ["fps": 119.6, "stream.fps": 60, "system.cpu": 33.2, "system.gpu": 48,
                       "gpu.load": 82, "system.memory_percent": 65, "gpu.temperature": 61]
    snapshot.streamInfo.transport = .pyrowave
    var prefs = PerformanceOverlaySettings()
    prefs.sensors = ["fps", "gpu.temperature"]
    prefs.showOnGame = true
    let metrics = SessionMetrics(snapshot, width: 300)
    XCTAssertEqual(metrics.labels.enumerated().compactMap { $0.offset % 2 == 1 ? $0.element.title : nil },
                   ["120", "1:02:03", "33%", "82%", "65%"])
    XCTAssertEqual(SessionMetrics.duration(7), "00:07")
    XCTAssertEqual(SessionMetrics.duration(3599), "59:59")
    XCTAssertEqual(SessionMetrics.duration(3600), "1:00:00")
    let content = DisplayPerformanceContent(snapshot, settings: prefs, widgetWidth: 300, compact: true)
    XCTAssertEqual(content.widget?.headings.map(\.title), Array(metrics.labels.dropFirst(2)).map(\.title))
    XCTAssertEqual(content.widget?.rules.count, 6)
    XCTAssertNil(content.widget?.graph)
    XCTAssertTrue(content.widget?.tiles.isEmpty == true)
    XCTAssertNotNil(content.osd)
    snapshot.streamInfo.transport = .apple
    XCTAssertEqual(SessionMetrics(snapshot, width: 300).labels[7].title, "48%")
    snapshot.streamInfo.transport = .display
    snapshot.values["gpu.load"] = nil
    XCTAssertEqual(SessionMetrics(snapshot, width: 300).labels[7].title, "—")
    snapshot.values["gpu.load"] = 0
    XCTAssertEqual(SessionMetrics(snapshot, width: 300).labels[7].title, "0%")
  }

  func testSummaryRequestsLoadOnlyUntilDismissalAndLeavesHUDAlone() throws {
    var settings = PerformanceOverlaySettings()
    settings.sensors = ["fps", "gpu.temperature"]
    let monitor = PerformanceMonitor(overlaySettings: { settings })
    let game = try XCTUnwrap(GameTelemetrySession(sessionID: UUID()))
    let writer = try XCTUnwrap(ready_telemetry_writer_open(game.path))
    defer { ready_telemetry_writer_close(writer); monitor.end(game) }
    monitor.begin(game)
    let mirror = monitor.observe(.mirror) { _ in }
    let onlySummary = monitor.observe(.summary) { _ in }
    _ = monitor.latest
    XCTAssertEqual(writer.pointee.gpu_block.request, READY_GPU_REQUEST_V1 | GPUCounters.bit(READY_GPU_LOAD_PERCENT))
    onlySummary.invalidate()
    _ = monitor.latest
    XCTAssertEqual(writer.pointee.gpu_block.request, READY_GPU_REQUEST_V1)
    mirror.invalidate()
    let hud = monitor.observe { _ in }
    let base = READY_GPU_REQUEST_V1 | GPUCounters.bit(READY_GPU_TEMPERATURE_C)
    _ = monitor.latest
    XCTAssertEqual(writer.pointee.gpu_block.request, base)
    let summary = monitor.observe(.summary) { _ in }
    _ = monitor.latest
    XCTAssertEqual(writer.pointee.gpu_block.request, base | GPUCounters.bit(READY_GPU_LOAD_PERCENT))
    summary.invalidate()
    _ = monitor.latest
    XCTAssertEqual(writer.pointee.gpu_block.request, base)
    XCTAssertEqual(settings.sensors, ["fps", "gpu.temperature"])
    hud.invalidate()
    _ = monitor.latest
    XCTAssertEqual(writer.pointee.gpu_block.request, READY_GPU_REQUEST_V1)
  }

  @MainActor func testBackdropOnlyFiltersALiveGame() throws {
    let rect = CGRect(x: 0, y: 0, width: 960, height: 540)
    let live = GameOverlayBackdrop(frame: rect, image: nil, producerBlur: false, live: true)
    XCTAssertEqual((live.layer?.backgroundFilters?.first as? CIFilter)?.name, "CIGaussianBlur")
    let producer = GameOverlayBackdrop(frame: rect, image: nil, producerBlur: true, live: true)
    XCTAssertNil(producer.layer?.backgroundFilters)
    producer.showGame(blur: true)
    XCTAssertNotNil(producer.layer?.backgroundFilters?.first)
    producer.showGame(blur: false)
    XCTAssertNil(producer.layer?.backgroundFilters)
    let picture = try XCTUnwrap(CGContext(data: nil, width: 2, height: 2, bitsPerComponent: 8, bytesPerRow: 8,
      space: CGColorSpaceCreateDeviceRGB(), bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue)?.makeImage())
    let still = GameOverlayBackdrop(frame: rect, image: picture, producerBlur: false, live: true)
    XCTAssertNotNil(still.layer?.contents)
    XCTAssertNil(still.layer?.backgroundFilters)
  }

  @MainActor func testSessionColumnsAndDetails() throws {
    _ = NSApplication.shared
    let service = ControllerService(store: ControllerStore(file: nil)) {
      ReadyInputBackend(events: $0, discoverHardware: false)
    }
    service.start(fallback: false, environment: [READY_INPUT_SIMULATE_ENV: "dualsense-usb,script=idle"])
    defer { service.stop() }
    let until = Date().addingTimeInterval(5)
    while service.controllers.isEmpty && Date() < until { RunLoop.main.run(until: Date().addingTimeInterval(0.02)) }
    let pad = try XCTUnwrap(service.controllers.first)
    let profile = ControllerProfile(name: "Competitivo", family: pad.family)
    service.store.update { library in
      library.add(profile)
      library.selectDefault(profile.id, for: pad.family, game: nil)
    }
    let rect = NSRect(x: 0, y: 0, width: 1160, height: 720)
    let window = NSWindow(contentRect: rect, styleMask: .borderless, backing: .buffered, defer: true)
    window.isReleasedWhenClosed = false
    window.appearance = NSAppearance(named: .darkAqua)
    defer { window.contentView = nil }
    let host = NSView(frame: rect)
    host.wantsLayer = true
    host.layer?.backgroundColor = NSColor(white: 0.095, alpha: 1).cgColor
    window.contentView = host
    let controller = ControllerWidgetView(service: service, state: ControllerSettingsState())
    let page = GameSessionPageView(gameID: "game", title: "Gioco", controller: controller)
    page.frame = rect
    host.addSubview(page)
    let achievements = ReadyAchievementsView(network: OverlayAchievements(), gameID: "game", presentation: .sidebar)
    page.setAchievements(achievements) { achievements.stop() }
    achievements.start()
    page.focusInitial()
    let card = try XCTUnwrap(page.subviews.compactMap { $0 as? SessionSensorCard }.first)
    let projection = DisplayPageControls()
    projection.select(page, title: "", message: "")
    let model = try XCTUnwrap(projection.capture())
    let close = try XCTUnwrap(model.elements.first { $0.role == "button" && $0.x == 40 })
    XCTAssertEqual(achievements.frame.minX, close.x)
    XCTAssertGreaterThan(achievements.frame.minY, close.y + close.height)
    XCTAssertEqual(achievements.frame.minY, controller.frame.minY)
    XCTAssertLessThan(achievements.frame.maxX, controller.frame.minX)
    XCTAssertEqual(controller.frame.minX, card.frame.minX)
    XCTAssertLessThan(controller.frame.maxY, card.frame.minY)
    let rows = try XCTUnwrap(model.elements.first { $0.role == "list" }?.rows)
    XCTAssertEqual(rows.count, 7)
    XCTAssertTrue(rows.allSatisfy { $0.kind == .achievement })
    XCTAssertNotEqual(rows.first?.tint, rows.last?.tint)
    XCTAssertTrue(projection.compactPerformance)
    XCTAssertEqual(projection.performanceWidth, card.metrics.frame.width)
    var sample = PerformanceSnapshot()
    sample.streamInfo.transport = .display
    sample.sessionSeconds = 1902
    sample.values = ["fps": 144, "system.cpu": 28, "gpu.load": 87, "system.memory_percent": 54]
    card.metrics.observe(false)
    card.metrics.show(sample)
    if let folder = ProcessInfo.processInfo.environment["READY_CONTROLLER_PREVIEW"] {
      let directory = URL(fileURLWithPath: folder, isDirectory: true)
      try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
      try JSONEncoder().encode(model).write(to: directory.appendingPathComponent("session.page.json"))
      let content = DisplayPerformanceContent(sample, settings: PerformanceOverlaySettings(),
                                              widgetWidth: projection.performanceWidth, compact: true)
      try JSONEncoder().encode(content).write(to: directory.appendingPathComponent("session.metrics.json"))
      host.layoutSubtreeIfNeeded()
      let bitmap = try XCTUnwrap(host.bitmapImageRepForCachingDisplay(in: host.bounds))
      host.cacheDisplay(in: host.bounds, to: bitmap)
      try XCTUnwrap(bitmap.representation(using: .png, properties: [:])).write(to: directory.appendingPathComponent("session.png"))
    }
    XCTAssertTrue(page.handleController(.move(.down)))
    XCTAssertTrue(window.firstResponder is NSTableView)
    XCTAssertTrue(page.handleController(.move(.right)))
    XCTAssertTrue(window.firstResponder === controller.selector.focusableControl)
    card.action.activate()
    XCTAssertFalse(try XCTUnwrap(projection.capture()).elements.contains { $0.role == "list" })
    XCTAssertFalse(projection.compactPerformance)
    XCTAssertTrue(page.handleController(.cancel))
    XCTAssertFalse(achievements.isHidden)
    for width: CGFloat in [760, 676, 620, 480, 900] {
      page.setFrameSize(CGSize(width: width, height: 720))
      page.setFrameSize(CGSize(width: width, height: page.minimumPageHeight))
      page.layoutSubtreeIfNeeded()
      XCTAssertFalse(achievements.frame.intersects(controller.frame))
      XCTAssertFalse(achievements.frame.intersects(card.frame))
      XCTAssertTrue(page.bounds.contains(card.frame))
      XCTAssertTrue(page.bounds.contains(achievements.frame))
    }
    page.beginClosing()
    page.layoutSubtreeIfNeeded()
    XCTAssertTrue(achievements.isHidden && controller.isHidden && card.isHidden)
    page.finish()
  }
}

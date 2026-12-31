// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import CoreWLAN
import LauncherCore
import Metal
import ReadySystemSensors
import XCTest

@testable import ReadyLauncher

@MainActor private final class PermissionStub: ReadyPermissionBackend {
  var changed: (() -> Void)?
  var status: ReadyPermissionState = .authorized
  var requests: [ReadyPermission] = []
  func state(_ permission: ReadyPermission) -> ReadyPermissionState {
    permission == .wifiLocation ? status : .authorized
  }
  func request(_ permission: ReadyPermission, completion: @escaping (ReadyPermissionState) -> Void)
  {
    requests.append(permission)
    completion(.waiting)
  }
  func openSettings(_ permission: ReadyPermission) { XCTFail("Unexpected settings window") }
}

@MainActor private final class WiFiReaderStub: WiFiReading {
  var status: WiFiStatus? = WiFiStatus(
    powered: true, ssid: Data("Studio".utf8), name: "Studio", signal: -50)
  var scanned = 0
  var reads = 0
  var nameRequests: [Bool] = []
  var onChange: (() -> Void)?
  var pending: (([CWNetwork]?) -> Void)?
  func observe(_ change: @escaping () -> Void) { onChange = change }
  func read(includeNames: Bool, _ completion: @escaping (WiFiStatus?) -> Void) {
    nameRequests.append(includeNames)
    reads += 1
    completion(status)
  }
  func scan(_ completion: @escaping ([CWNetwork]?) -> Void) {
    scanned += 1
    pending = completion
  }
}

final class ControlsTests: XCTestCase {
  func testRejectInvalidWritesBeforeTouchingDevices() {
    for level: Float in [-1, 1.1, .nan, .infinity] {
      XCTAssertThrowsError(
        try ReadySystemControls.perform(.volume(uid: "", input: false, level: level))
      ) {
        XCTAssertEqual($0 as? ReadyControlError, .invalid)
      }
    }
    XCTAssertThrowsError(try ReadySystemControls.perform(.select(uid: "", input: true)))
    XCTAssertThrowsError(try JSONDecoder().decode(ReadySystemCommand.self, from: Data("{}".utf8)))
  }

  func testCredentialPolicy() {
    XCTAssertTrue(ReadyWiFiSecurity.open.accepts(nil))
    XCTAssertFalse(ReadyWiFiSecurity.open.accepts("sample"))
    XCTAssertFalse(ReadyWiFiSecurity.unsupported.accepts("sample"))
    XCTAssertTrue(ReadyWiFiSecurity.personal.accepts("test-network"))
    XCTAssertFalse(ReadyWiFiSecurity.personal.accepts(""))
    XCTAssertFalse(ReadyWiFiSecurity.personal.accepts("a\0b"))
    XCTAssertFalse(ReadyWiFiSecurity.personal.accepts(String(repeating: "x", count: 64)))
    XCTAssertTrue(ReadyWiFiSecurity.personal.accepts(String(repeating: "f", count: 64)))
  }

  func testConsentIsNotRequestedTwice() async {
    await MainActor.run {
      let stub = PermissionStub()
      let coordinator = ReadyPermissionCoordinator(backend: stub)
      coordinator.requestOne(.screenCapture)
      coordinator.requestOne(.wifiLocation)
      XCTAssertTrue(stub.requests.isEmpty)
      stub.status = .unknown
      coordinator.startSequence()
      XCTAssertTrue(stub.requests.isEmpty)
      coordinator.includeOptional = true
      coordinator.requestOne(.wifiLocation)
      coordinator.requestOne(.wifiLocation)
      XCTAssertEqual(stub.requests, [.wifiLocation])
      stub.status = .denied
      stub.changed?()
      XCTAssertFalse(coordinator.sequenceActive)
      XCTAssertNil(coordinator.awaiting)
    }
  }

  func testWiFiPopoverIsPassiveUntilExplicitDiscovery() async throws {
    try await MainActor.run {
      let stub = PermissionStub()
      let reader = WiFiReaderStub()
      var time: TimeInterval = 10
      let wifi = ReadyWiFiControls(permissions: stub, reader: reader, now: { time })
      wifi.prepare()
      XCTAssertNil(wifi.status?.name)
      XCTAssertTrue(wifi.status?.connected == true)
      XCTAssertEqual(reader.nameRequests,[false])
      for _ in 0..<3 {
        let popup = ControlPopover(.wifi, permissions: stub, wifiControls: wifi)
        popup.start()
        XCTAssertEqual(popup.frame?.hit(CGPoint(x: 80, y: 187)), .otherNetworks)
        XCTAssertTrue(wifi.status?.connected == true)
        XCTAssertFalse(wifi.scanning)
        popup.stop()
      }
      XCTAssertEqual(reader.scanned, 0)
      let popup = ControlPopover(.wifi, permissions: stub, wifiControls: wifi)
      popup.start()
      defer { popup.stop() }
      if let dir = ProcessInfo.processInfo.environment["READY_CONTROL_PREVIEW"] {
        let frame = try XCTUnwrap(popup.frame)
        let png = try XCTUnwrap(
          NSBitmapImageRep(cgImage: frame.image).representation(using: .png, properties: [:]))
        try png.write(to: URL(fileURLWithPath: dir).appendingPathComponent("connected.png"))
      }
      popup.pointer(.down, at: CGPoint(x: 120, y: 187))
      popup.pointer(.up, at: CGPoint(x: 120, y: 187))
      XCTAssertTrue(wifi.scanning)
      XCTAssertEqual(popup.frame?.hits.map(\.item), [.back, .power])
      XCTAssertEqual(reader.scanned, 1)
      popup.navigate(.cancel)
      XCTAssertFalse(wifi.showingOthers)
      wifi.showOtherNetworks()
      XCTAssertEqual(reader.scanned, 1)
      reader.pending?([])
      XCTAssertEqual(wifi.status?.name, "Studio")
      wifi.stop()
      wifi.start()
      wifi.showOtherNetworks()
      XCTAssertEqual(reader.scanned, 1)
      time += 61
      wifi.showOtherNetworks()
      XCTAssertEqual(reader.scanned, 2)
      reader.pending?(nil)
      XCTAssertEqual(wifi.status?.name, "Studio")
    }
  }

  func testWiFiSwitchUsesReportedPowerAndIgnoresRepeatedClicks() async throws {
    try await MainActor.run {
      let stub = PermissionStub()
      let reader = WiFiReaderStub()
      var commands = [Bool]()
      var complete: ((ReadyControlClient.Response) -> Void)?
      let wifi = ReadyWiFiControls(
        permissions: stub, reader: reader,
        send: { request, reply in
          guard case .command(.wifiPower(let on)) = request else {
            XCTFail("Unexpected request")
            return
          }
          commands.append(on)
          complete = reply
        })
      let popup = ControlPopover(.wifi, permissions: stub, wifiControls: wifi)
      popup.start()
      defer { popup.stop() }
      let rect = try XCTUnwrap(popup.frame?.hits.first { $0.item == .power }?.rect), point = CGPoint(x: rect.midX, y: rect.midY)
      XCTAssertEqual(popup.frame?.hit(point), .power)
      popup.pointer(.down, at: point)
      popup.pointer(.up, at: point)
      XCTAssertTrue(wifi.busy)
      XCTAssertNil(popup.frame?.hit(point))
      popup.pointer(.down, at: point)
      popup.pointer(.up, at: point)
      XCTAssertEqual(commands, [false])
      reader.status = WiFiStatus(powered: false, ssid: nil, name: nil, signal: 0)
      complete?(.success(nil))
      let off = try XCTUnwrap(popup.frame)
      XCTAssertEqual(off.hits.map(\.item), [.power])
      XCTAssertEqual(off.hit(point), .power)
      if let dir = ProcessInfo.processInfo.environment["READY_CONTROL_PREVIEW"] {
        let png = try XCTUnwrap(
          NSBitmapImageRep(cgImage: off.image).representation(using: .png, properties: [:]))
        try png.write(to: URL(fileURLWithPath: dir).appendingPathComponent("off.png"))
      }
      popup.navigate(.move(.down))
      popup.navigate(.activate)
      XCTAssertEqual(commands, [false, true])
      complete?(.failure(.restricted))
      XCTAssertEqual(wifi.status?.powered, false)
      XCTAssertEqual(popup.frame?.hit(point), .power)
      XCTAssertEqual(reader.scanned, 0)
    }
  }

  @MainActor func testWiFiPowerAndSignalWithoutLocation() throws {
    for state: ReadyPermissionState in [.unknown,.denied,.restricted,.waiting,.unavailable] {
      let stub = PermissionStub()
      stub.status = state
      let reader = WiFiReaderStub()
      var switches = [Bool]()
      let wifi = ReadyWiFiControls(permissions:stub,reader:reader) { request,done in
        if case .command(.wifiPower(let on)) = request { switches.append(on) }
        done(.success(nil))
      }
      let popup = ControlPopover(.wifi,permissions:stub,wifiControls:wifi)
      popup.start()
      defer { popup.stop() }
      XCTAssertEqual(wifi.status?.signal,-50)
      XCTAssertEqual(wifi.status?.connected,true)
      XCTAssertNil(wifi.status?.ssid)
      XCTAssertNil(wifi.status?.name)
      XCTAssertEqual(popup.frame?.hits.map(\.item),[.power,.authorize])
      popup.guide()
      XCTAssertEqual(popup.highlight,.authorize)
      wifi.showOtherNetworks()
      wifi.togglePower()
      reader.status = WiFiStatus(powered:false,ssid:nil,name:nil,signal:0)
      reader.onChange?()
      wifi.togglePower()
      XCTAssertEqual(switches,[false,true])
      XCTAssertFalse(reader.nameRequests.contains(true))
      XCTAssertEqual(reader.scanned,0)
      XCTAssertTrue(stub.requests.isEmpty)
    }
  }

  @MainActor func testRevokingLocationDropsNamesAndStaleResults() {
    let stub = PermissionStub(), reader = WiFiReaderStub()
    let wifi = ReadyWiFiControls(permissions:stub,reader:reader)
    wifi.start()
    XCTAssertEqual(wifi.status?.name,"Studio")
    wifi.showOtherNetworks()
    stub.status = .denied
    reader.pending?([])
    XCTAssertFalse(wifi.showingOthers)
    XCTAssertFalse(wifi.scanning)
    XCTAssertNil(wifi.status?.name)
    XCTAssertNil(wifi.status?.ssid)
    XCTAssertTrue(wifi.status?.connected == true)
    XCTAssertEqual(wifi.status?.signal,-50)
    XCTAssertTrue(stub.requests.isEmpty)
    wifi.stop()
  }

  func testWiFiEventsInvalidateDiscoveryAndRespectPrivacy() async {
    await MainActor.run {
      let stub = PermissionStub()
      let reader = WiFiReaderStub()
      let wifi = ReadyWiFiControls(permissions: stub, reader: reader)
      stub.status = .denied
      wifi.prepare()
      XCTAssertEqual(reader.nameRequests,[false])
      XCTAssertTrue(wifi.status?.powered == true)
      XCTAssertNil(wifi.status?.ssid)
      XCTAssertNil(wifi.status?.name)
      stub.status = .authorized
      wifi.start()
      wifi.showOtherNetworks()
      let stale = reader.pending
      reader.status = WiFiStatus(
        powered: true, ssid: Data("Nuova".utf8), name: "Nuova", signal: -68)
      reader.onChange?()
      stale?([])
      XCTAssertFalse(wifi.scanning)
      XCTAssertFalse(wifi.showingOthers)
      XCTAssertEqual(wifi.status?.name, "Nuova")
      wifi.showOtherNetworks()
      XCTAssertEqual(reader.scanned, 2)
      reader.status = WiFiStatus(powered: false, ssid: nil, name: nil, signal: 0)
      reader.onChange?()
      XCTAssertFalse(wifi.scanning)
      XCTAssertEqual(wifi.status?.powered, false)
      stub.status = .denied
      wifi.start()
      XCTAssertEqual(wifi.status?.powered,false)
      XCTAssertNil(wifi.status?.name)
      XCTAssertTrue(wifi.networks.isEmpty)
      XCTAssertTrue(stub.requests.isEmpty)
    }
  }

  func testHeaderToolsAreRecordSettingsAudioBluetoothAndWiFi() async throws {
    try await MainActor.run {
      _ = NSApplication.shared
      guard let device = MTLCreateSystemDefaultDevice() else { throw XCTSkip("No Metal device") }
      let canvas = MetalCanvas(frame: CGRect(x: 0, y: 0, width: 900, height: 620), device: device)
      defer { canvas.releaseGraphics() }
      for width: CGFloat in [900, 1240] {
        canvas.setFrameSize(CGSize(width: width, height: 620))
        let raster = try XCTUnwrap(canvas.makeReferenceRaster(scale: 2))
        let hits = canvas.interactionSnapshot.hits
        let header = hits.filter { $0.rect.minY < 70 && $0.rect.minX > width / 2 }
        XCTAssertEqual(header.map(\.id), ["toolbar.record", "nav.settings", "toolbar.audio", "toolbar.bluetooth", "toolbar.wifi"])
        let pitch: CGFloat = width < 946 ? 36 : 46
        XCTAssertEqual(header.map(\.rect.midX), (0..<5).reversed().map { width - 129 - pitch * CGFloat($0) })
        XCTAssertEqual(header.map(\.rect.midY), [40, 40, 40, 40, 40])
        let social = hits.filter {
          if case .steamAccount = $0.action { return true }
          return false
        }
        XCTAssertEqual(social.map(\.id), ["nav.friends"])
        if let dir = ProcessInfo.processInfo.environment["READY_CONTROL_PREVIEW"] {
          let crop = CGRect(x: 2 * (width - 340), y: 0, width: 680, height: 168)
          let image = try XCTUnwrap(raster.context.makeImage()?.cropping(to: crop))
          let png = try XCTUnwrap(
            NSBitmapImageRep(cgImage: image).representation(using: .png, properties: [:]))
          try png.write(
            to: URL(fileURLWithPath: dir).appendingPathComponent("header-\(Int(width)).png"))
        }
      }
    }
  }

  /// A wide symbol must not shrink to the width of a square one.
  func testHeaderGlyphsShareOneOpticalSize() {
    let inks = HeaderTools.Tool.allCases.map { HeaderGlyph.ink($0.symbol()) }
    for ink in inks {
      XCTAssertGreaterThan(ink.height, 13)
      XCTAssertLessThan(ink.height, 20)
    }
    XCTAssertGreaterThan(HeaderGlyph.ink("speaker.wave.2.fill").width, HeaderGlyph.ink("record.circle").width * 1.1)
    XCTAssertGreaterThan(HeaderGlyph.ink("speaker.wave.2.fill").height, HeaderGlyph.ink("record.circle").height * 0.7)
    for width: CGFloat in [400, 640, 760, 900, 1440, 2560] {
      for playback in [false, true] {
        let row = HeaderTools(width: width, playback: playback)
        XCTAssertEqual(row.tools.map(\.rawValue), Array(0..<row.tools.count), "no gap in the row")
        XCTAssertEqual(Set(row.tools.map { row.frame($0).midY }).count, 1)
        XCTAssertTrue(row.tools.contains(.record))
        // Two targets never cover each other, and none leaves the window.
        for (tool, next) in zip(row.tools.dropFirst(), row.tools) {
          XCTAssertLessThanOrEqual(row.target(tool).maxX, row.target(next).minX)
          XCTAssertTrue(row.target(tool).contains(row.frame(tool)))
        }
        XCTAssertGreaterThanOrEqual(row.target(.record).minX, 0)
      }
    }
  }

  func testHeaderShowsTabsWithSocialCountAndNoDownloads() async throws {
    try await MainActor.run {
      _ = NSApplication.shared
      guard let device = MTLCreateSystemDefaultDevice() else { throw XCTSkip("No Metal device") }
      let canvas = MetalCanvas(frame: CGRect(x: 0, y: 0, width: 900, height: 620), device: device,
                               artworkCache: ArtworkCache(directory:nil, networkEnabled:false))
      defer { canvas.releaseGraphics() }
      for count in [0, 1, 42, 100] {
        canvas.socialUnreadCount = count
        let raster = try XCTUnwrap(canvas.makeReferenceRaster(scale: 2))
        let hits = canvas.interactionSnapshot.hits
        let tools = hits.filter { $0.id.hasPrefix("nav.") && $0.rect.minY < 70 }
        XCTAssertEqual(tools.map(\.id), ["nav.library", "nav.browse", "nav.friends", "nav.settings"])
        XCTAssertNil(hits.first { $0.id == "nav.downloads" })
        XCTAssertLessThan(try XCTUnwrap(tools.first).rect.minX, 50)
        let social = try XCTUnwrap(tools.first(where: { $0.id == "nav.friends" }))
        let word = try XCTUnwrap(canvas.headerTabs.tabs.first { $0.section == .social })
        XCTAssertEqual(social.rect, word.target)
        // The badge is at the upper right of the word, in the same place
        // whether the tab is open or not.
        let badge = canvas.headerTabs.badge(count: count)
        for active in [false, true] {
          XCTAssertGreaterThan(badge.minX, word.origin(active: active).x + word.label(active: active).size().width - 0.5)
        }
        let x0 = Int(badge.midX) * 2
        let y0 = Int(badge.midY) * 2
        var ink = [CGPoint]()
        var bright = 0
        for y in (y0 - 8)..<(y0 + 8) {
          for x in Int(badge.minX * 2)..<Int(badge.maxX * 2) {
            let at = y * raster.bytesPerRow + x * 4
            let value = Int(raster.data.load(fromByteOffset: at, as: UInt8.self))
            if value < 20 { ink.append(CGPoint(x: x, y: y)) }
            if value > 195 { bright += 1 }
          }
        }
        if count == 0 { XCTAssertLessThan(bright, 10) }
        else {
          // The widest label (99+) occupies most of the badge.
          XCTAssertEqual(badge.height, 14)
          XCTAssertLessThan(badge.midY, word.target.midY)
          XCTAssertLessThan(badge.maxX, try XCTUnwrap(tools.last).rect.minX)
          XCTAssertGreaterThan(bright, (count > 99 ? 160 : 190))
          let xs = ink.map(\.x), ys = ink.map(\.y)
          XCTAssertEqual(try XCTUnwrap(xs.min()) + XCTUnwrap(xs.max()), CGFloat(x0 * 2 - 1), accuracy: 3)
          XCTAssertEqual(try XCTUnwrap(ys.min()) + XCTUnwrap(ys.max()), CGFloat(y0 * 2 - 1), accuracy: 3)
        }
      }
    }
  }

  func testCardHoverIsIndependentOfTheNavigationRing() async throws {
    try await MainActor.run {
      _ = NSApplication.shared
      guard let device = MTLCreateSystemDefaultDevice() else { throw XCTSkip("No Metal device") }
      let rect = CGRect(x: 0, y: 0, width: 900, height: 620)
      let window = ReadyWindow(contentRect: rect, styleMask: [.borderless], backing: .buffered, defer: false)
      let canvas = MetalCanvas(frame: rect, device: device,
                               artworkCache: ArtworkCache(directory: nil, networkEnabled: false))
      window.contentView = canvas
      defer { canvas.releaseGraphics() }
      let names = ["Alpha", "Beta"]
      canvas.state.games = names.map { Game(id: $0, store: .local, storeID: $0, title: $0,
        variants: [GameVariant(id: $0, platform: .windows, installed: true)]) }
      _ = canvas.makeReferenceRaster()
      XCTAssertEqual(canvas.activeDockID, "nav.library")
      XCTAssertNil(canvas.highlightedGameID)
      let right = try XCTUnwrap(NSEvent.keyEvent(with: .keyDown, location: .zero, modifierFlags: [],
        timestamp: 0, windowNumber: window.windowNumber, context: nil,
        characters: "", charactersIgnoringModifiers: "", isARepeat: false, keyCode: 124))
      canvas.keyDown(with: right)
      XCTAssertEqual(canvas.highlightedGameID, "Beta")
      _ = canvas.makeReferenceRaster()
      @MainActor func mouse(over id: String) throws -> NSEvent {
        let hit = try XCTUnwrap(canvas.interactionSnapshot.hits.first { $0.id == id })
        let location = canvas.convert(CGPoint(x: hit.rect.midX, y: hit.rect.midY), to: nil)
        return try XCTUnwrap(NSEvent.mouseEvent(with: .mouseMoved, location: location,
          modifierFlags: [], timestamp: 0, windowNumber: window.windowNumber, context: nil,
          eventNumber: 1, clickCount: 0, pressure: 0))
      }
      let motion = try mouse(over:"game.Alpha")
      canvas.mouseMoved(with: motion)
      XCTAssertEqual(canvas.hoveredGameID, "Alpha")
      XCTAssertEqual(canvas.selectedLibraryItem?.id, "game.Beta")
      XCTAssertNil(canvas.highlightedGameID)
      XCTAssertEqual(canvas.selected, 1)
      canvas.mouseMoved(with: try mouse(over:"game.Beta"))
      XCTAssertEqual(canvas.hoveredGameID, "Beta")
      XCTAssertNil(canvas.highlightedGameID)
      canvas.mouseExited(with: motion)
      XCTAssertNil(canvas.hoveredGameID)
      canvas.mouseMoved(with: motion)
      canvas.moveLibrarySelection(.left)
      XCTAssertEqual(canvas.highlightedGameID, "Alpha")
      XCTAssertNil(canvas.hoveredGameID)
      canvas.scrollLibrary(by: 1)
      XCTAssertNil(canvas.highlightedGameID)
      XCTAssertEqual(canvas.selectedLibraryItem?.id, "game.Beta")
      XCTAssertTrue(canvas.handleLibraryHeader(.move(.up)))
      XCTAssertNil(canvas.highlightedGameID)
      XCTAssertEqual(canvas.interactionSnapshot.focus, "nav.library")
      XCTAssertTrue(canvas.handleHomeNavigation(.move(.right)))
      XCTAssertEqual(canvas.interactionSnapshot.focus, "nav.browse")
      canvas.mouseMoved(with: motion)
      XCTAssertNil(canvas.interactionSnapshot.focus)
      for (section, id) in [(CanvasSection.downloads, "nav.downloads"), (.steamAccount, "nav.friends"),
                            (.settings, "nav.settings"), (.importing, "nav.import"), (.utility, "nav.library")] {
        canvas.section = section
        canvas.mouseMoved(with: motion)
        XCTAssertEqual(canvas.activeDockID, id)
      }
    }
  }

  func testSharedRasterAndDismissal() async throws {
    try await MainActor.run {
      _ = NSApplication.shared
      guard let device = MTLCreateSystemDefaultDevice() else { throw XCTSkip("No Metal device") }
      let app = AppDelegate(project: FileManager.default.temporaryDirectory)
      let rect = CGRect(x: 0, y: 0, width: 900, height: 620)
      let window = ReadyWindow(
        contentRect: rect, styleMask: [.borderless], backing: .buffered, defer: false)
      let canvas = MetalCanvas(frame: rect, device: device)
      app.window = window
      app.canvas = canvas
      window.contentView = canvas
      let stub = PermissionStub()
      stub.status = .denied
      app.permissionCoordinator = ReadyPermissionCoordinator(backend: stub)
      let host = app.controlPopover
      host.toggle(.wifi)
      let display = try DisplayLibraryState(canvas: canvas)
      defer {
        host.close()
        display.close()
        canvas.releaseGraphics()
      }
      display.controlPopover = { host.current }
      try display.write(page: "library", activeGame: "")
      let model = try XCTUnwrap(
        try JSONSerialization.jsonObject(with: Data(contentsOf: display.model)) as? [String: Any])
      let controls = try XCTUnwrap(model["controls"] as? [String: Any])
      XCTAssertNil(model["modalPage"])
      XCTAssertNil(model["profile"])
      XCTAssertEqual(model["activeDockID"] as? String, "nav.library")
      let token = try XCTUnwrap(controls["token"] as? String)
      let url = try XCTUnwrap((controls["source"] as? String).flatMap(URL.init(string:)))
      let layer = try XCTUnwrap(
        canvas.layer?.sublayers?.first { $0.name == "Ready.systemControls" })
      let frame = try XCTUnwrap(host.current?.frame), local = frame.image
      let strips = (layer.sublayers ?? []).flatMap { $0.sublayers ?? [] }.filter { ($0.contents as AnyObject?) === local }
      XCTAssertEqual(strips.count, frame.elements.count, "every element arrives on its own")
      let place = strips.map { canvas.convertFromLayer($0.convert($0.bounds, to: canvas.layer)) }.reduce(CGRect.null) { $0.union($1) }
      XCTAssertEqual(place, frame.elements.map(\.rect).reduce(CGRect.null) { $0.union($1) }.offsetBy(dx: 900 - frame.right, dy: ControlFrame.top))
      XCTAssertEqual(frame.size.width - 2 * ControlFrame.margin, HeaderTools.span(width: 900))
      let veils = host.stage.veils, veil = veils[0], tools = HeaderTools(width: 900, playback: true)
      XCTAssertEqual(canvas.subviews.filter { $0 is ControlStage.Veil }, veils, "over the page, in the canvas itself")
      // Out of focus behind all of the elements alike, up to the edges of the
      // page. Only outside of them it is sharp again little by little.
      let zone = veil.zone, origin = frame.origin(width: 900)
      XCTAssertEqual(zone, CGRect(x: 617 - 104, y: 0, width: 900 - 513, height: origin.y + frame.body.maxY + 104))
      XCTAssertLessThan(zone.minX, tools.playerRight, "it reaches the media widget")
      XCTAssertTrue(veils.allSatisfy { $0.zone == zone })
      if !NSWorkspace.shared.accessibilityDisplayShouldReduceTransparency {
        XCTAssertTrue(veils.allSatisfy { !$0.isHidden && $0.layer?.backgroundFilters?.count == 2 })
        XCTAssertEqual(veils.map { $0.layer?.value(forKeyPath: ControlStage.Veil.path) as? CGFloat }, [1, 2, 4])
      }
      XCTAssertEqual(veil.frame.minX, (zone.minX - 64).rounded(.down))
      XCTAssertEqual(veil.frame.maxX, 900)
      XCTAssertEqual(veil.frame.height, 620)
      XCTAssertEqual(canvas.headerIcons.taken, .wifi)
      XCTAssertTrue(canvas.headerIcons.away)
      let shade = try XCTUnwrap(layer.sublayers?.first { $0.name == "Ready.systemControls.shade" })
      XCTAssertTrue([ControlStage.dim, ControlStage.solid].contains(shade.opacity))
      XCTAssertEqual(controls["bottom"] as? Double, Double(frame.body.maxY))
      XCTAssertEqual(controls["right"] as? Double, Double(frame.right))
      for panel in ControlPanel.allCases {
        XCTAssertEqual(ControlFrame.row + ControlFrame.top, panel.headerRect(width: 900).midY, "the icon only goes sideways")
      }
      let elements = try XCTUnwrap(controls["elements"] as? [[String: Any]])
      XCTAssertEqual(elements.compactMap { $0["id"] as? String }, frame.elements.map(\.id))
      XCTAssertEqual(controls["symbol"] as? String, "wifi")
      let png = try XCTUnwrap(
        NSBitmapImageRep(cgImage: local).representation(using: .png, properties: [:]))
      XCTAssertEqual(try Data(contentsOf: url), png)
      host.externalPointer("stale,down,0,0")
      XCTAssertNotNil(host.current)
      host.externalPointer(token + ",down,0,0")
      XCTAssertNil(host.current)
      XCTAssertNil(layer.superlayer)
      XCTAssertTrue(host.stage.veils.allSatisfy { $0.superview == nil })
      XCTAssertNil(canvas.headerIcons.taken)
      XCTAssertFalse(canvas.headerIcons.away)
      try display.write(page: "library", activeGame: "")
      XCTAssertFalse(FileManager.default.fileExists(atPath: url.path))
    }
  }

  func testPopoverGeometryAndKeyboardNavigation() async throws {
    try await MainActor.run {
      let stub = PermissionStub()
      stub.status = .denied
      let wifi = ControlPopover(.wifi, permissions: stub)
      wifi.start()
      XCTAssertTrue(stub.requests.isEmpty)
      let frame = try XCTUnwrap(wifi.frame)
      XCTAssertTrue(frame.hits.isEmpty)
      XCTAssertNil(frame.hit(CGPoint(x: 5, y: 3)))
      var dismissed = false
      wifi.dismiss = { dismissed = true }
      wifi.navigate(.cancel)
      XCTAssertTrue(dismissed)
      wifi.stop()
      for panel in ControlPanel.allCases {
        let d = try XCTUnwrap(ControlPopoverDrawing(height: 340, highlight: nil))
        d.bar(panel == .audio ? "Audio" : "Wi-Fi", back: panel == .bluetooth, power: panel == .audio ? nil : true)
        if panel == .audio {
          d.channel(
            input: false, name: "Altoparlanti MacBook Pro", level: 0.72, silenced: false,
            available: true, y: 91)
          d.channel(
            input: true, name: "Microfono MacBook Pro", level: 0.4, silenced: true, available: true,
            y: 224)
        } else {
          for (i, name) in ["Casa", "Studio", "Ospiti", "Hotspot", "Soggiorno"].enumerated() {
            d.option(
              name, index: i, y: 81 + CGFloat(i) * ControlPopoverDrawing.rowPitch, checked: i == 0,
              network: WiFiEntry(name: name, security: i == 2 ? .open : .personal, signal: -50))
          }
        }
        let result = try XCTUnwrap(d.finish())
        XCTAssertEqual(result.size.width, 266 + 72)
        XCTAssertEqual(result.image.height, 768)
        if panel == .audio {
          XCTAssertEqual(result.hit(CGPoint(x: 160, y: 178)), .volume(false))
          XCTAssertEqual(result.hit(CGPoint(x: 53, y: 311)), .mute(true))
        }
        // No card: between two elements there is only the page. The icon of
        // the header comes between the name and the switch.
        let bytes = try XCTUnwrap(result.image.dataProvider?.data)
        let pixels = try XCTUnwrap(CFDataGetBytePtr(bytes))
        let below = result.elements.filter { $0.side == .below }, beside = result.elements.filter { $0.side != .below }
        XCTAssertEqual(beside.map(\.side), panel == .audio ? [.left] : panel == .wifi ? [.left, .right] : [.left, .left, .right])
        XCTAssertEqual(below.map(\.height).reduce(0, +) + (below.first?.top ?? 0), result.size.height, accuracy: 0.01)
        for element in beside {
          XCTAssertEqual(element.rect.midY, ControlFrame.row)
          XCTAssertEqual(element.side == .left, element.rect.maxX < result.icon)
          XCTAssertLessThanOrEqual(element.rect.maxY, below[0].top + 1)
          XCTAssertGreaterThan(ControlFrame.top + element.rect.minY, 0)
        }
        // Close together, and in the middle of the panel.
        let name = try XCTUnwrap(beside.first), last = try XCTUnwrap(beside.last)
        XCTAssertLessThan(result.icon - name.rect.maxX, 14)
        XCTAssertEqual((name.rect.minX + 5 + (panel == .audio ? result.icon + 11 : last.rect.maxX - 7)) / 2, 169, accuracy: 1)
        let icon = CGRect(x: result.icon - 11, y: ControlFrame.row - 11, width: 22, height: 22)
        for y in Int(icon.minY * 2)..<Int(icon.maxY * 2) {
          XCTAssertTrue((Int(icon.minX * 2)..<Int(icon.maxX * 2)).allSatisfy { pixels[y * result.image.bytesPerRow + $0 * 4 + 3] == 0 })
        }
        XCTAssertEqual(result.hits.contains { $0.item == .back }, panel == .bluetooth, "the name leads back")
        for element in below {
          let row = Int(element.top * 2) * result.image.bytesPerRow
          XCTAssertTrue((0..<result.image.width).allSatisfy { pixels[row + $0 * 4 + 3] == 0 }, "\(panel) \(element.id) is cut")
        }
        if let dir = ProcessInfo.processInfo.environment["READY_CONTROL_PREVIEW"] {
          let png = try XCTUnwrap(
            NSBitmapImageRep(cgImage: result.image).representation(using: .png, properties: [:]))
          try png.write(
            to: URL(fileURLWithPath: dir).appendingPathComponent(panel.rawValue + ".png"))
        }
      }
    }
  }

  /// The controller opens a panel and is in it: something has the focus from
  /// the start, and no direction or bumper leads out of it.
  func testTheControllerStaysInThePanelUntilBack() async throws {
    try await MainActor.run {
      let stub = PermissionStub(), reader = WiFiReaderStub()
      let wifi = ReadyWiFiControls(permissions: stub, reader: reader)
      let popup = ControlPopover(.wifi, permissions: stub, wifiControls: wifi)
      var dismissed = 0
      popup.dismiss = { dismissed += 1 }
      popup.start()
      defer { popup.stop() }
      XCTAssertNil(popup.highlight, "the pointer opened it")
      popup.guide()
      XCTAssertEqual(popup.highlight, .otherNetworks, "not the switch, which a second press would turn off")
      popup.navigate(.move(.up))
      XCTAssertEqual(popup.highlight, .power)
      for action in [ControllerNavigation.Action.move(.left), .move(.right), .previousStore, .nextStore, .profiles] {
        popup.navigate(action)
        XCTAssertEqual(popup.highlight, .power)
      }
      popup.navigate(.move(.down))
      XCTAssertEqual(popup.highlight, .otherNetworks)
      let first = popup.place
      popup.navigate(.activate)
      XCTAssertNotEqual(popup.place, first, "other elements take their place")
      XCTAssertEqual(popup.highlight, .power, "until the networks are there")
      let waiting = popup.place
      reader.pending?([])
      XCTAssertEqual(popup.place, waiting, "the same page, with more on it")
      popup.pointer(.move, at: CGPoint(x: 2, y: 2))
      XCTAssertNil(popup.highlight)
      popup.navigate(.activate)
      XCTAssertEqual(popup.highlight, .power, "after the pointer the first press only shows the focus")
      XCTAssertEqual(wifi.status?.powered, true)
      popup.navigate(.cancel)
      XCTAssertEqual(dismissed, 0)
      XCTAssertEqual(popup.highlight, .otherNetworks)
      popup.navigate(.cancel)
      XCTAssertEqual(dismissed, 1)
    }
  }
}

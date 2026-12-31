// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore
import Metal
import WebKit
import XCTest
@testable import ReadyLauncher

/// Docs/INTERFACE_SCALE.md
final class InterfaceScaleTests: XCTestCase {
  private let suite = "ready-interface-scale-tests"
  private var defaults: UserDefaults { UserDefaults(suiteName: suite)! }

  override func setUp() {
    super.setUp()
    defaults.removePersistentDomain(forName: suite)
    setenv("READY_DISPLAY_LIBRARY_TEST_PREFERENCES", suite, 1)
  }
  override func tearDown() {
    unsetenv("READY_DISPLAY_LIBRARY_TEST_PREFERENCES")
    defaults.removePersistentDomain(forName: suite)
    super.tearDown()
  }

  private func size(_ width: Double, _ height: Double) -> CGSize { CGSize(width: width, height: height) }

  func testDensityFollowsTheMonitorsEDIDSize() {
    // Name, pixels, EDID millimetres, pixels per Ready point.
    let screens: [(String, CGSize, CGSize?, Double)] = [
      ("27 inch 4K", size(3840, 2160), size(597, 336), 1.5),
      ("27 inch 1440p", size(2560, 1440), size(597, 336), 1),
      ("32 inch 4K", size(3840, 2160), size(708, 399), 1.25),
      ("24 inch 1080p", size(1920, 1080), size(531, 299), 1),
      ("34 inch ultrawide", size(3440, 1440), size(797, 334), 1),
      ("49 inch super ultrawide", size(5120, 1440), size(1193, 336), 1),
      ("27 inch 5K", size(5120, 2880), size(597, 336), 2),
      ("15.6 inch 1080p laptop panel", size(1920, 1080), size(344, 193), 1.25),
      ("15.6 inch 4K laptop panel", size(3840, 2160), size(344, 193), 2.5),
      ("55 inch 4K television", size(3840, 2160), size(1210, 680), 2),
      ("65 inch 4K television", size(3840, 2160), size(1428, 804), 2),
      ("65 inch 8K television", size(7680, 4320), size(1428, 804), 4),
      ("43 inch 1080p television", size(1920, 1080), size(941, 529), 1),
      ("27 inch 4K in portrait", size(2160, 3840), size(336, 597), 1.5),
      ("4K without a size", size(3840, 2160), nil, 2),
      ("1440p without a size", size(2560, 1440), nil, 1.25),
      ("1080p without a size", size(1920, 1080), nil, 1),
      ("4K with zeros", size(3840, 2160), .zero, 2),
      ("4K with its aspect ratio", size(3840, 2160), size(160, 90), 2),
      ("8K without a size", size(7680, 4320), nil, 2),
      ("a strip", size(1920, 1080), size(1000, 100), 1),
      ("no picture", .zero, size(597, 336), 1),
    ]
    for (name, pixels, millimeters, density) in screens {
      XCTAssertEqual(InterfaceScale.density(pixels: pixels, millimeters: millimeters), density, name)
    }
    XCTAssertNil(InterfaceMonitor(connector: "HDMI-A-1", pixels: size(3840, 2160), millimeters: size(160, 90)).millimeters)
  }

  func testTheChosenSizeAlwaysLeavesRoomForAPage() {
    for window in [size(900, 620), size(1180, 700), size(1440, 810), size(1512, 982), size(3440, 1440)] {
      for step in InterfaceScale.steps {
        let factor = InterfaceScale.fitting(step, in: window)
        XCTAssertLessThanOrEqual(factor, step)
        XCTAssertEqual(factor, step <= 1 ? step : factor)
        XCTAssertGreaterThanOrEqual(window.width / factor, InterfaceScale.minimumPage.width - 0.001)
        XCTAssertGreaterThanOrEqual(window.height / factor, InterfaceScale.minimumPage.height - 0.001)
      }
    }
    XCTAssertEqual(InterfaceScale.fitting(2, in: size(900, 620)), 1.15)
    XCTAssertEqual(InterfaceScale.fitting(2, in: size(1512, 982)), 1.95)
    XCTAssertEqual(InterfaceScale.fitting(1.5, in: size(1440, 810)), 1.5)
    // A screen too small even for the automatic size is never made smaller.
    XCTAssertEqual(InterfaceScale.fitting(1.5, in: size(600, 300)), 1)
    XCTAssertEqual(InterfaceScale.fitting(2, density: 2, in: size(3840, 2160)), 2)
    XCTAssertEqual(InterfaceScale.fitting(2, density: 1, in: size(1280, 720)), 1.5)
    XCTAssertEqual(InterfaceScale.fitting(.nan, in: size(1440, 810)), 1)
    XCTAssertEqual(InterfaceScale.fitting(99, in: size(9000, 9000)), 2)
  }

  func testOneChoiceMultipliesTheDensityOfEveryScreen() {
    let desk = InterfaceMonitor(connector: "DP-1", pixels: size(3840, 2160), millimeters: size(597, 336))
    let sofa = InterfaceMonitor(connector: "HDMI-A-1", pixels: size(3840, 2160), millimeters: size(1428, 804))
    var settings = InterfaceScaleSettings.load(defaults)
    XCTAssertNil(settings.factor)
    XCTAssertEqual(settings.scale(on: nil).effective, 1)
    XCTAssertEqual(settings.scale(on: desk).effective, 1.5)
    XCTAssertEqual(settings.scale(on: sofa).effective, 2)
    settings.choose(1.25)
    settings.see(desk)
    settings.save(defaults)
    let saved = InterfaceScaleSettings.load(defaults)
    XCTAssertEqual(saved, settings)
    XCTAssertEqual(saved.scale(on: nil).factor, 1.25)
    XCTAssertEqual(saved.scale(on: desk).effective, 1.875)
    XCTAssertEqual(saved.scale(on: sofa).effective, 2.5)
    // The same monitor with a game in Full HD.
    XCTAssertEqual(saved.scale(width: 1920, height: 1080).effective, 1.25)
    settings.choose(nil)
    XCTAssertEqual(settings.scale(on: desk).effective, 1.5)
    settings.factor = 40
    settings.save(defaults)
    XCTAssertNil(InterfaceScaleSettings.load(defaults).factor)
    defaults.set(Data("nonsense".utf8), forKey: InterfaceScaleSettings.key)
    XCTAssertEqual(InterfaceScaleSettings.load(defaults), InterfaceScaleSettings())
  }

  func testAMonitorsFormerSizeStaysUntilTheUserChooses() throws {
    let old = #"{"connector":"DP-2","mode":"3840x2160@120","scale":2}"#
    defaults.set(Data(old.utf8), forKey: "ready.external-display.selection")
    var settings = InterfaceScaleSettings.load(defaults)
    // At startup the engine has said nothing: the first picture must be the last one seen.
    XCTAssertEqual(settings.scale(on: settings.monitor).effective, 2)
    var environment = [String: String]()
    DisplayOutputConfiguration.load().apply(to: &environment, devices: [])
    XCTAssertEqual(environment["READY_DISPLAY_LIBRARY_SCALE"], "2.0")
    let desk = InterfaceMonitor(connector: "DP-2", pixels: size(3840, 2160), millimeters: size(597, 336))
    settings.see(desk)
    settings.save(defaults)
    XCTAssertEqual(InterfaceScaleSettings.load(defaults).scale(on: desk).effective, 2)
    XCTAssertEqual(settings.keptFactor(on: desk) ?? 0, 2 / 1.5, accuracy: 0.001)
    // It belongs to that monitor: neither the Mac nor another one changes.
    XCTAssertNil(settings.factor)
    let other = InterfaceMonitor(connector: "HDMI-A-1", pixels: size(1920, 1080), millimeters: size(531, 299))
    XCTAssertEqual(settings.scale(on: other).effective, 1)
    XCTAssertNil(settings.keptFactor(on: other))
    // A new output saved later is no size to import again.
    var output = DisplayOutputConfiguration.load()
    output.scale = 0.75
    output.save()
    XCTAssertEqual(InterfaceScaleSettings.load(defaults).kept?.density, 2)
    settings.choose(1)
    settings.save(defaults)
    XCTAssertEqual(InterfaceScaleSettings.load(defaults).scale(on: desk).effective, 1.5)
    XCTAssertNil(settings.keptFactor(on: desk))

    // On a television the automatic size is the former one: nothing to keep.
    var same = InterfaceScaleSettings(kept: .init(density: 2))
    same.see(InterfaceMonitor(connector: "HDMI-A-1", pixels: size(3840, 2160), millimeters: size(1428, 804)))
    XCTAssertNil(same.kept)
  }

  func testTheInventoryCarriesTheMonitorsSize() throws {
    func inventory(_ size: String) throws -> DisplayOutputInventory {
      try JSONDecoder().decode(DisplayOutputInventory.self, from: Data(
        #"{"connector":"DP-1","mode":"3840x2160@120","modes":["3840x2160@120"]\#(size)}"#.utf8))
    }
    XCTAssertEqual(try inventory(#","millimeters":[597,336]"#).monitor?.density, 1.5)
    XCTAssertEqual(try inventory(#","millimeters":[0,0]"#).monitor?.density, 2)
    // An engine from before the field existed.
    XCTAssertEqual(try inventory("").monitor?.density, 2)
    XCTAssertEqual(try inventory(#","millimeters":[597,336]"#).monitor(mode: "1920x1080@60")?.density, 1)
    XCTAssertNil(try inventory("").monitor(mode: "auto"))
  }

  @MainActor private func withLibrary(_ size: CGSize, _ check: (AppDelegate, ReadyWindow) throws -> Void) throws {
    _ = NSApplication.shared
    guard let device = MTLCreateSystemDefaultDevice() else { throw XCTSkip("No Metal device") }
    let root = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
    let app = AppDelegate(project: root, paths: LauncherPaths(root: root))
    let frame = CGRect(origin: .zero, size: size)
    let window = ReadyWindow(contentRect: frame, styleMask: .borderless, backing: .buffered, defer: false)
    window.isReleasedWhenClosed = false
    app.window = window
    app.pages.systemInfoReader = {
      SettingsSystemInfo(model: "MacBook Air", system: "macOS 27.0", chip: "Apple M4", cpuCores: 10, memory: 16 << 30,
        integratedGPU: "Apple M4", gpuCores: 10, externalGPUs: ["NVIDIA GeForce RTX 2080 Ti"], volumes: [])
    }
    app.canvas = MetalCanvas(frame: frame, device: device, artworkCache: ArtworkCache(directory: nil, networkEnabled: false))
    window.contentView = app.canvas
    app.canvas.state.games = ["Cyberpunk 2077", "The Witcher 3: Wild Hunt - Complete Edition", "Dota 2"].enumerated().map {
      Game(id: "steam:\($0.offset)", store: .steam, storeID: "\($0.offset)", title: $0.element,
           variants: [GameVariant(id: "w", platform: .windows, installed: true)])
    }
    defer {
      _ = app.pages.detachForSession()
      app.canvas.releaseGraphics()
      window.contentView = nil
      window.close()
    }
    try check(app, window)
  }

  @MainActor func testInterfacePresetsAndThemeUseOneChoiceOnBothDisplays() throws {
    try withLibrary(size(1240,760)) { app, _ in
      defer { try? FileManager.default.removeItem(at:app.paths.root) }
      let canvas = try XCTUnwrap(app.canvas)
      try ReadySetupRecord.complete(in:app.paths.root,color:.blue)
      _ = ReadyOnboarding(app)
      XCTAssertEqual(canvas.theme,.blue)
      app.showSettingsList()
      app.openSettingsSection(.interface)
      for _ in 0..<3 { canvas.layoutSubtreeIfNeeded(); app.pages.layoutCurrentNow() }
      let doc = try XCTUnwrap(app.pages.displayDocument)
      let view = try XCTUnwrap(doc.subviews.compactMap { $0 as? InterfaceSettingsView }.first)
      XCTAssertEqual(view.theme,.blue)
      let buttons = view.subviews.compactMap { $0 as? ReadyActionView }
      XCTAssertEqual(buttons.count,3+ReadyTheme.allCases.count)
      XCTAssertEqual(buttons.filter { $0.swatch != nil }.count,ReadyTheme.allCases.count)
      let scale = try XCTUnwrap(buttons.first { $0.title.hasSuffix("125%") })
      XCTAssertEqual(buttons.filter { $0.role == .primary }.count,2)
      if let path = ProcessInfo.processInfo.environment["READY_SETUP_PREVIEWS"] {
        try canvas.writePreview(URL(fileURLWithPath:path).appendingPathComponent("interface.png"),presentedView:app.pages.displaySurface)
      }
      scale.activate()
      XCTAssertEqual(InterfaceScaleSettings.load().factor,1.25)
      XCTAssertEqual(canvas.interfaceFactor,1.25)
      XCTAssertTrue(scale.role == .primary)
      let monitor = InterfaceMonitor(connector:"DP-1",pixels:size(3840,2160),millimeters:size(597,336))
      XCTAssertEqual(InterfaceScaleSettings.load().scale(on:monitor).effective,1.875)
      let display = DisplayPageControls()
      display.select(doc,title:"",message:"")
      let panel = try XCTUnwrap(display.capture())
      let mint = try XCTUnwrap(panel.elements.first { $0.role == "button" && $0.title == ReadyTheme.mint.title })
      display.invoke(.init(version:panel.version,id:mint.id,value:0,text:nil,activate:true,context:nil,scroll:nil))
      XCTAssertEqual(view.theme,.mint)
      XCTAssertEqual(canvas.theme,.mint)
      app.themeWriter.flush()
      XCTAssertEqual(ReadySetupRecord.read(in:app.paths.root)?.color,.mint)
      for preset in ReadySizePreset.allCases {
        XCTAssertTrue(InterfaceScale.steps.contains(preset.factor))
        let button = try XCTUnwrap(buttons.first { $0.title.hasPrefix(preset.title+" · ") })
        button.activate()
        XCTAssertTrue(button.role == .primary)
        XCTAssertEqual(canvas.interfaceFactor,preset.factor)
        XCTAssertEqual(InterfaceScaleSettings.load().factor ?? 1,preset.factor)
      }
      app.chooseInterfaceScale(1.1)
      XCTAssertEqual(buttons.filter { $0.role == .primary }.count,1)
      XCTAssertEqual(InterfaceScaleSettings.load().factor,1.1)
      app.automaticInterfaceScale()
      XCTAssertTrue(buttons.first(where: { $0.title.hasSuffix("100%") })?.role == .primary)
      canvas.theme = .violet
      _ = ReadyOnboarding(app)
      XCTAssertEqual(canvas.theme,.mint)
    }
  }

  @MainActor func testRapidThemeChangesPersistTheLastPreset() throws {
    let folder = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
    defer { try? FileManager.default.removeItem(at:folder) }
    let writer = ReadyThemeWriter(root:folder)
    for color in ReadyTheme.allCases + [.orange,.mint,.sky] {
      writer.save(color) { _,error in XCTFail(error.localizedDescription) }
    }
    writer.flush()
    XCTAssertEqual(ReadySetupRecord.read(in:folder)?.color,.sky)
  }

  func testThemeMotionUsesTheShortestArcAndRetargetsFromTheVisibleColor() {
    var motion = ThemeTransition()
    for a in ReadyTheme.allCases {
      for b in ReadyTheme.allCases {
        motion.move(to:a,at:0,animated:false)
        motion.move(to:b,at:1,animated:true)
        let start = motion.value(at:1)
        let end = motion.value(at:1+ThemeTransition.duration+0.001)
        XCTAssertLessThanOrEqual(abs(end.x-start.x)*0.75,Float.pi+0.0001)
        XCTAssertEqual(end.x,b.shaderMood.x,accuracy:0.0001)
        let t = 1+ThemeTransition.duration*0.42
        let shown = motion.value(at:t)
        motion.move(to:.rose,at:t,animated:true)
        let resumed = motion.value(at:t)
        XCTAssertEqual(sin(shown.x*0.75),sin(resumed.x*0.75),accuracy:0.0001)
        XCTAssertEqual(cos(shown.x*0.75),cos(resumed.x*0.75),accuracy:0.0001)
        XCTAssertEqual(shown.y,resumed.y,accuracy:0.0001)
        XCTAssertEqual(shown.z,resumed.z,accuracy:0.0001)
        XCTAssertEqual(shown.w,resumed.w,accuracy:0.0001)
        motion.move(to:a,at:t,animated:false)
        XCTAssertFalse(motion.moving(at:t))
        XCTAssertEqual(motion.value(at:t).x,a.shaderMood.x)
      }
    }
  }

  @MainActor func testItemColorCannotCancelSelectedTheme() throws {
    guard let device = MTLCreateSystemDefaultDevice() else { throw XCTSkip("No Metal") }
    let backdrop = CanvasColorBackdrop(device:device)
    for theme in ReadyTheme.allCases {
      backdrop.theme = theme
      for key in ["game.demo","nav.browser","nav.downloads"] {
        backdrop.mood = BackdropMood(key).values
        XCTAssertEqual(backdrop.shaderMood(at:CACurrentMediaTime()),SIMD4(Float(theme.hueShift),0,0,0))
      }
    }
  }

  @MainActor func testTheWindowsClicksReachTheScaledDrawings() throws {
    for window in [size(900, 620), size(1440, 810), size(1512, 982)] {
      try withLibrary(window) { app, _ in
        let canvas = try XCTUnwrap(app.canvas)
        canvas.redraw()
        canvas.renderDisplayTick()
        XCTAssertEqual(canvas.bounds, canvas.frame)
        let plain = canvas.interactionSnapshot.hits
        var width = canvas.bounds.width
        for step in InterfaceScale.steps {
          app.chooseInterfaceScale(step == 1 ? nil : step)
          canvas.layoutSubtreeIfNeeded()
          let drawn = canvas.chromeRasters
          canvas.redraw()
          canvas.renderDisplayTick()
          // A busy GPU puts the new picture, and its places, off to a later tick.
          let limit = Date(timeIntervalSinceNow: 5)
          while canvas.bounds.width != width, canvas.chromeRasters == drawn, Date() < limit {
            RunLoop.main.run(until: Date(timeIntervalSinceNow: 0.005))
            canvas.renderDisplayTick()
          }
          width = canvas.bounds.width
          let factor = InterfaceScale.fitting(step, in: window)
          XCTAssertEqual(canvas.interfaceScale, factor)
          XCTAssertEqual(canvas.interfaceMagnification, factor)
          XCTAssertEqual(canvas.frame.size, window)
          XCTAssertEqual(canvas.bounds.width, window.width / factor, accuracy: 0.001)
          XCTAssertEqual(canvas.bounds.height, window.height / factor, accuracy: 0.001)
          let hits = canvas.interactionSnapshot.hits
          XCTAssertEqual(Set(hits.map(\.id)).intersection(["nav.library", "nav.browse", "nav.settings", "toolbar.audio"]).count, 4)
          for hit in hits where canvas.bounds.contains(hit.rect) {
            // Through the window, as the mouse does.
            let middle = canvas.convert(CGPoint(x: hit.rect.midX, y: hit.rect.midY), to: nil)
            XCTAssertTrue(CGRect(origin: .zero, size: window).contains(middle), hit.id)
            XCTAssertEqual(middle.x, hit.rect.midX * factor, accuracy: 0.01)
            XCTAssertEqual(window.height - middle.y, hit.rect.midY * factor, accuracy: 0.01)
          }
          // Everything keeps its place in Ready points, and grows in the window's.
          // Only the tools stand closer where little room is left.
          let settings = try XCTUnwrap(hits.first { $0.id == "nav.settings" }?.rect)
          let before = try XCTUnwrap(plain.first { $0.id == "nav.settings" }?.rect)
          XCTAssertEqual(settings.height, before.height)
          XCTAssertEqual(settings.width, min(44, HeaderTools.pitch(width: canvas.bounds.width)))
          // The tabs, the tools and the title have room, and never meet.
          for id in ["nav.browse", "nav.settings", "toolbar.wifi"] {
            let rect = try XCTUnwrap(hits.first { $0.id == id }?.rect)
            XCTAssertTrue(canvas.bounds.contains(rect), "\(id) at \(step) in \(window)")
          }
          let tabs = hits.filter { ["nav.library", "nav.browse", "nav.friends"].contains($0.id) }.map(\.rect.maxX).max() ?? 0
          let tools = hits.filter { $0.id.hasPrefix("toolbar.") || $0.id == "nav.settings" }.map(\.rect.minX).min() ?? 0
          XCTAssertLessThan(tabs, tools, "\(step) in \(window)")
        }
        app.chooseInterfaceScale(nil)
        XCTAssertEqual(canvas.bounds, canvas.frame)
      }
    }
  }

  /// The same rows are in Engine/Host/DisplayLibrary/tests/tst_home.qml.
  func testTheRowGrowsWithTheInterfaceSize() {
    for (width, height, factor, top, big, small, tall) in [
      (1440, 810, 1, 94, 168, 108, 252), (1800, 1012, 0.8, 117, 168, 108, 252),
      (960, 540, 1.5, 77, 135, 87, 203), (1920, 1080, 1, 125, 224, 144, 336),
      (1280, 720, 1.5, 84, 188, 121, 282), (960, 540, 2, 77, 135, 87, 203),
      (783, 539, 1.15, 77, 109, 70, 164), (2560, 1440, 1, 167, 277, 178, 416),
    ] as [(Double, Double, Double, Double, Double, Double, Double)] {
      let page = LibraryGeometry(size: size(width, height), factor: factor)
      XCTAssertEqual([page.rowY, page.big, page.small, page.rowHeight], [top, big, small, tall], "\(width)x\(height) at \(factor)")
    }
  }

  @MainActor func testTheHomePageHasRoomAtEverySize() {
    for window in [size(900, 620), size(1180, 700), size(1440, 810), size(1512, 982), size(2560, 1440), size(3440, 1440), size(1920, 1200)] {
      for step in InterfaceScale.steps {
        let factor = InterfaceScale.fitting(step, in: window)
        let page = LibraryGeometry(size: size(window.width / factor, window.height / factor), factor: factor)
        XCTAssertGreaterThan(page.titleY, page.rowY + page.rowHeight, "\(step) in \(window)")
        XCTAssertGreaterThanOrEqual(page.labelY, page.titleY + page.titleHeight)
        XCTAssertLessThan(page.primary.maxY, page.height)
        XCTAssertLessThanOrEqual(page.margin + page.heroTextWidth, page.width)
        if factor == 1 { XCTAssertEqual(page, LibraryGeometry(size: window)) }
        // A larger interface never draws a smaller cover in the window.
        let automatic = LibraryGeometry(size: window)
        if factor > 1 { XCTAssertGreaterThanOrEqual(page.big * factor + factor, automatic.big, "\(step) in \(window)") }
      }
    }
  }

  @MainActor private func labels(_ view: NSView) -> [NSTextField] {
    view.isHidden || view.alphaValue == 0 ? [] : [view as? NSTextField].compactMap { $0 } + view.subviews.flatMap { labels($0) }
  }

  @MainActor func testSettingsPagesHoldTheirTextAtEverySize() throws {
    for window in [size(900, 620), size(1512, 982)] {
      try withLibrary(window) { app, _ in
        let canvas = try XCTUnwrap(app.canvas)
        app.settings()
        for section in SettingsPageSection.allCases where ![.privacy, .accounts, .storage, .network].contains(section) {
          app.openSettingsSection(section)
          for step in [0.8, 1, 1.25, 2] {
            app.chooseInterfaceScale(step == 1 ? nil : step)
            for _ in 0..<3 { canvas.needsLayout = true; canvas.layoutSubtreeIfNeeded(); app.pages.layoutCurrentNow() }
            let shown = labels(canvas).filter { !$0.stringValue.isEmpty && $0.maximumNumberOfLines == 0 && $0.cell?.wraps == true }
            for label in shown {
              XCTAssertGreaterThanOrEqual(label.frame.height + 1, min(label.wrappedHeight(label.frame.width), 400),
                "\(section) at \(step) in \(window): \(label.stringValue)")
            }
            for label in labels(canvas) where !label.stringValue.isEmpty {
              guard let parent = label.superview, label.frame.width > 0 else { continue }
              // Only the empty border of a label may pass the edge.
              XCTAssertLessThanOrEqual(label.frame.maxX, parent.bounds.width + NSTextField.sideInsets, "\(section) at \(step): \(label.stringValue)")
            }
          }
          app.chooseInterfaceScale(nil)
        }
      }
    }
  }

  @MainActor func testTheCardAppliesAChoiceAndExplainsWhatFits() throws {
    try withLibrary(size(900, 620)) { app, _ in
      let card = InterfaceScaleCard()
      card.frame = CGRect(x: 0, y: 0, width: 700, height: 90)
      card.onChoose = { app.chooseInterfaceScale($0) }
      card.screen = { (nil, CGSize(width: 900, height: 620)) }
      card.layoutSubtreeIfNeeded()
      let menu = try XCTUnwrap(card.subviews.compactMap { $0 as? SettingsDropdown }.first)
      XCTAssertEqual(menu.selectedValue as? String, "")
      menu.selectValue("2.0")
      _ = menu.target?.perform(menu.action, with: menu)
      XCTAssertEqual(InterfaceScaleSettings.load().factor, 2)
      XCTAssertEqual(app.canvas.interfaceScale, 1.15)
      // The choice stays whole: a larger window gets more of it.
      app.canvas.setFrameSize(size(1900, 1200))
      XCTAssertEqual(app.canvas.interfaceScale, 2)
      app.canvas.setFrameSize(size(900, 620))
      XCTAssertEqual(app.canvas.interfaceScale, 1.15)
      let note = try XCTUnwrap(card.subviews.compactMap { $0 as? NSTextField }.last)
      card.layoutSubtreeIfNeeded()
      XCTAssertTrue(note.stringValue.contains("115%"), note.stringValue)
      // The menu bar has macOS's own size, so this always works.
      app.automaticInterfaceScale()
      XCTAssertNil(InterfaceScaleSettings.load().factor)
      XCTAssertEqual(app.canvas.bounds, app.canvas.frame)
      XCTAssertEqual(menu.selectedValue as? String, "")

      let desk = InterfaceMonitor(connector: "DP-2", pixels: size(3840, 2160), millimeters: size(597, 336))
      let kept = InterfaceScaleSettings(kept: .init(density: 2, monitor: desk), monitor: desk)
      XCTAssertTrue(InterfaceScaleCard.explanation(kept, monitor: desk, window: nil).contains(loc("Il monitor esterno conserva la dimensione scelta in passato. Una nuova scelta vale per ogni schermo.")))
      let chosen = InterfaceScaleSettings(factor: 1.25, monitor: desk)
      XCTAssertTrue(InterfaceScaleCard.explanation(chosen, monitor: desk, window: nil).contains("150%"))
    }
  }

  @MainActor func testMenusAndPopoversOpenInTheScaledPage() throws {
    try withLibrary(size(1440, 810)) { app, window in
      for step in [0.8, 1, 1.5, 2] {
        app.chooseInterfaceScale(step == 1 ? nil : step)
        let canvas = try XCTUnwrap(app.canvas)
        let menu = SettingsDropdown()
        for index in 0..<20 { menu.addOption("Option \(index)", value: index) }
        // At the lower right corner, where a menu in the window's points would leave the page.
        menu.frame = CGRect(x: canvas.bounds.width - 220, y: canvas.bounds.height - 60, width: 200, height: 27)
        canvas.addSubview(menu)
        let before = canvas.subviews
        try XCTUnwrap(menu.focusableControl as? ReadyActionView).onActivate?()
        let overlay = try XCTUnwrap(canvas.subviews.first { view in !before.contains { $0 === view } }, "\(step)")
        XCTAssertEqual(overlay.frame, canvas.bounds)
        overlay.layoutSubtreeIfNeeded()
        for card in overlay.subviews { XCTAssertTrue(canvas.bounds.insetBy(dx: -0.01, dy: -0.01).contains(card.frame), "\(step)") }
        menu.removeFromSuperview()

        app.controlPopover.toggle(.audio)
        let layer = try XCTUnwrap(canvas.layer?.sublayers?.first { $0.name == "Ready.systemControls" })
        let frame = try XCTUnwrap(app.controlPopover.current?.frame), image = frame.image
        XCTAssertEqual(canvas.convertFromLayer(layer.frame), canvas.bounds)
        let shown = (layer.sublayers ?? []).flatMap { $0.sublayers ?? [] }.filter { ($0.contents as AnyObject?) === image }
          .map { canvas.convertFromLayer($0.convert($0.bounds, to: canvas.layer)) }.reduce(CGRect.null) { $0.union($1) }
        XCTAssertTrue(canvas.bounds.contains(shown), "\(step)")
        XCTAssertEqual(shown.maxX, canvas.bounds.width - frame.right + frame.size.width, accuracy: 0.01)
        // One pixel of the drawing for each of the screen's.
        let pixels = max(2, window.backingScaleFactor * canvas.interfaceScale)
        XCTAssertEqual(CGFloat(image.width) / shown.width, pixels, accuracy: 0.01)
        app.controlPopover.close()
      }
    }
  }

  @MainActor func testDialogsScaleAboveAGameWhoseViewDoesNot() throws {
    let game = NSView(frame: CGRect(x: 0, y: 0, width: 1440, height: 810))
    XCTAssertTrue(game.interfaceStage() === game)
    var settings = InterfaceScaleSettings.load()
    settings.choose(1.5)
    settings.save()
    let stage = game.interfaceStage()
    XCTAssertFalse(stage === game)
    XCTAssertEqual(stage.frame, game.bounds)
    XCTAssertEqual(stage.bounds.size, size(960, 540))
    XCTAssertEqual(game.bounds, game.frame)
    XCTAssertEqual(game.interfaceMagnification, 1)
    let cover = NSView(frame: CGRect(x: 900, y: 480, width: 60, height: 60))
    stage.addSubview(cover)
    XCTAssertEqual(cover.interfaceMagnification, 1.5)
    XCTAssertEqual(cover.convert(cover.bounds, to: game).size, size(90, 90))
    // The game keeps every click outside of what Ready draws.
    XCTAssertTrue(game.hitTest(CGPoint(x: 300, y: 300)) === game)
    XCTAssertTrue(game.hitTest(CGPoint(x: 1400, y: 45)) === cover)
    game.setFrameSize(size(900, 620))
    XCTAssertEqual((stage as? InterfaceStage)?.interfaceScale, 1.15)
    cover.removeFromSuperview()
    let end = Date().addingTimeInterval(2)
    while stage.superview != nil && Date() < end { RunLoop.main.run(until: Date().addingTimeInterval(0.01)) }
    XCTAssertNil(stage.superview)
  }

  @MainActor func testPerformanceCountersScaleAboveAGame() throws {
    let snapshot = PerformanceSnapshot()
    var settings = PerformanceOverlaySettings()
    settings.showOnGame = true
    let panel = PerformanceOSDLayout(snapshot, settings: settings)
    var widths = [Int]()
    for scale in [1.0, 1.5, 2.25, 4] {
      let layer = try XCTUnwrap(panel.presentLayer(snapshot, outputWidth: 3840, outputHeight: 2160, scale: scale), "\(scale)")
      widths.append(Int(layer.width))
    }
    XCTAssertEqual(widths, widths.sorted())
    XCTAssertGreaterThan(widths[3], widths[0] * 3)
    XCTAssertNil(panel.presentLayer(snapshot, outputWidth: 3840, outputHeight: 2160, scale: 9))
  }

  @MainActor func testAWebPagesOwnZoomMultipliesTheInterfaces() throws {
    try withLibrary(size(1440, 810)) { app, window in
      let tab = WebAppTab(.installed(.init(id: UUID(), name: "Site", url: URL(string: "https://site.example/")!)),
                          store: .nonPersistent())
      let page = WebAppPage(tab: tab)
      app.canvas.addSubview(page)
      defer { page.removeFromSuperview(); tab.close() }
      tab.view.loadHTMLString("<body style='margin:0'>Ready</body>", baseURL: tab.service.home)
      @MainActor func layout() -> String {
        page.frame = app.canvas.bounds
        page.needsLayout = true
        page.layoutSubtreeIfNeeded()
        var result: String?
        let end = Date().addingTimeInterval(8)
        while Date() < end {
          var answer: String??
          tab.view.evaluateJavaScript("innerWidth + ' ' + devicePixelRatio.toFixed(2)") { value, _ in answer = value as? String }
          while answer == nil && Date() < end { RunLoop.main.run(until: Date().addingTimeInterval(0.01)) }
          if let value = answer ?? nil, value == result { return value }
          result = answer ?? nil
          RunLoop.main.run(until: Date().addingTimeInterval(0.1))
        }
        return result ?? ""
      }
      let backing = window.backingScaleFactor
      XCTAssertEqual(layout(), "1440 " + String(format: "%.2f", backing))
      XCTAssertEqual(tab.view.pageZoom, 1)
      app.chooseInterfaceScale(1.5)
      XCTAssertEqual(layout(), "960 " + String(format: "%.2f", backing * 1.5))
      // WebKit gets the window's points: AppKit has no picture to stretch.
      XCTAssertEqual(tab.view.convert(CGRect(x: 0, y: 0, width: 100, height: 100), to: nil).width, 100, accuracy: 0.001)
      XCTAssertEqual(tab.view.frame.width, 1440, accuracy: 0.001)
      tab.view.pageZoom *= 1.25
      XCTAssertEqual(tab.view.pageZoom, 1.875, accuracy: 0.001)
      app.chooseInterfaceScale(0.8)
      _ = layout()
      XCTAssertEqual(tab.view.pageZoom, 1, accuracy: 0.001)
      app.chooseInterfaceScale(nil)
      _ = layout()
      XCTAssertEqual(tab.view.pageZoom, 1.25, accuracy: 0.001)
    }
  }

  @MainActor func testTheMonitorsWebPictureHasItsPixels() throws {
    try withLibrary(size(1440, 810)) { app, _ in
      let tab = WebAppTab(.browser, store: .nonPersistent())
      let page = WebAppPage(tab: tab)
      app.canvas.addSubview(page)
      defer { page.removeFromSuperview(); tab.close() }
      page.isExternal = { true }
      page.isPresented = { true }
      // The monitor has its own scale: the hidden window's does not count.
      app.chooseInterfaceScale(1.5)
      page.updateRoute()
      page.setExternalSize(width: 1920, height: 1000, pixels: size(3840, 2000))
      page.layoutSubtreeIfNeeded()
      XCTAssertEqual(page.model.bar?.width, 3840)
      XCTAssertEqual(tab.view.frame.size, size(1920, 1000))
      XCTAssertEqual(tab.view.pageZoom, 1)
      // More than the shared surface can hold keeps its shape.
      page.setExternalSize(width: 1920, height: 1080, pixels: size(7680, 4320))
      page.layoutSubtreeIfNeeded()
      XCTAssertEqual(page.model.bar?.width, 4096)
      XCTAssertEqual(tab.view.frame.size, size(1920, 1080))
      page.setExternalSize(width: 2560, height: 1400)
      XCTAssertEqual(page.model.bar?.width, 2560)
    }
  }

  /// The recorder asks for the window's frame, which the interface never changes.
  @MainActor func testARecordingKeepsItsSize() throws {
    try withLibrary(size(1440, 810)) { app, window in
      let before = window.frame
      for step in InterfaceScale.steps {
        app.chooseInterfaceScale(step)
        XCTAssertEqual(window.frame, before)
        XCTAssertEqual(app.canvas.frame.size, before.size)
        XCTAssertEqual(app.canvas.convert(app.canvas.bounds, to: nil).width, before.width, accuracy: 0.001)
      }
    }
  }
}

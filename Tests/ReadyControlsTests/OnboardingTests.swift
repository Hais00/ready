// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore
import Metal
import XCTest
@testable import ReadyLauncher

@MainActor final class OnboardingTests: XCTestCase {
  func testCompletionRecordIsVersionedAndScopedToTheDataRoot() throws {
    let dir = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
    defer { try? FileManager.default.removeItem(at:dir) }
    XCTAssertFalse(ReadySetupRecord.finished(in:dir))
    try ReadySetupRecord.complete(in:dir)
    XCTAssertTrue(ReadySetupRecord.finished(in:dir))
    XCTAssertFalse(ReadySetupRecord.finished(in:dir.appendingPathComponent("another")))
    let file = dir.appendingPathComponent("Preferences/onboarding.json")
    try Data(#"{"version":0}"#.utf8).write(to:file)
    XCTAssertFalse(ReadySetupRecord.finished(in:dir))
    try Data("invalid".utf8).write(to:file)
    XCTAssertFalse(ReadySetupRecord.finished(in:dir))
  }

  func testThemeSelectionIsScopedAndMigratesOnlyTheMissingStep() throws {
    let dir = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
    defer { try? FileManager.default.removeItem(at:dir) }
    try ReadySetupRecord.complete(in:dir)
    XCTAssertEqual(ReadySetupRecord.read(in:dir)?.color?.rawValue,"#6535ff")
    try Data(#"{"version":1}"#.utf8).write(to:dir.appendingPathComponent("Preferences/onboarding.json"))
    XCTAssertTrue(ReadySetupRecord.finished(in:dir))
    XCTAssertNil(ReadySetupRecord.read(in:dir)?.color)
    for color in ReadyTheme.allCases {
      try ReadySetupRecord.complete(in:dir,color:color)
      XCTAssertEqual(ReadySetupRecord.read(in:dir)?.color,color)
    }
  }

  func testGoldAndBackdropChangeAtTheSamePhase() throws {
    guard let device = MTLCreateSystemDefaultDevice(),
          let path = ProcessInfo.processInfo.environment["READY_SETUP_ASSETS"] else {
      throw XCTSkip("Needs the packaged setup shaders")
    }
    let paint = try XCTUnwrap(ReadyMetallicType(device:device))
    var marks = Set<Data>(), backgrounds = Set<Data>()
    for color in ReadyTheme.allCases {
      let image = try XCTUnwrap(paint.image(width:600,density:2,time:1,reveal:1,tilt:.zero,color:color))
      XCTAssertEqual(image.width,840)
      marks.insert(try XCTUnwrap(image.dataProvider?.data) as Data)
      let backdrop = try XCTUnwrap(CanvasColorBackdrop.previewImage(device:device,size:.init(width:320,height:180),
          phase:0,mood:[color.hueShift,0,0,0],resourceDirectory:URL(fileURLWithPath:path)))
      backgrounds.insert(try XCTUnwrap(backdrop.dataProvider?.data) as Data)
    }
    XCTAssertEqual(marks.count,ReadyTheme.allCases.count)
    XCTAssertEqual(backgrounds.count,ReadyTheme.allCases.count)
  }

  // Optional display-link measurement, using a local fixture without a store session.
  func testSetupTransitionCadence() throws {
    guard ProcessInfo.processInfo.environment["READY_MEASURE_SETUP"] == "1" else {
      throw XCTSkip("Requires a running display")
    }
    _ = NSApplication.shared
    let screen = try XCTUnwrap(NSScreen.main)
    let device = try XCTUnwrap(MTLCreateSystemDefaultDevice())
    let frame = CGRect(x:0,y:0,width:1240,height:760)
    let canvas = MetalCanvas(frame:frame,device:device,artworkCache:ArtworkCache(directory:nil,networkEnabled:false))
    canvas.setupActive = true
    let window = NSWindow(contentRect:frame,styleMask:.borderless,backing:.buffered,defer:false)
    window.isReleasedWhenClosed = false
    window.ignoresMouseEvents = true
    window.contentView = canvas
    window.center()
    let welcome = ReadySetupScreen(step:.welcome,exit:true)
    let accounts = ReadySetupScreen(step:.accounts,title:"Ready",rows:[
      .account(.steam),
      .account(.epic)])
    let view = ReadySetupView(canvas:canvas,initial:welcome)
    canvas.addSubview(view)
    window.orderBack(nil)
    view.begin()
    let foreground = try XCTUnwrap(view.layer?.sublayers?.first { $0.zPosition == 3 })
    let probe = SetupFrameProbe()
    probe.layer = foreground
    let link = screen.displayLink(target:probe,selector:#selector(SetupFrameProbe.tick(_:)))
    link.add(to:.main,forMode:.common)
    defer {
      link.invalidate()
      view.stop()
      canvas.releaseGraphics()
      window.contentView = nil
      window.close()
    }
    RunLoop.main.run(until:Date().addingTimeInterval(0.85))
    for _ in 0..<4 {
      for next in [accounts,welcome] {
        let start = CACurrentMediaTime()
        view.show(next,backwards:next.step == .welcome)
        probe.drawing = true
        RunLoop.main.run(until:Date().addingTimeInterval(max(0,0.30-(CACurrentMediaTime()-start))))
        probe.drawing = false
        RunLoop.main.run(until:Date().addingTimeInterval(0.15))
      }
    }
    print("SETUP_CADENCE panel=\(screen.maximumFramesPerSecond)Hz ticks=\(probe.ticks) changed=\(probe.changed) bitmaps=\(probe.replacements) seconds=2.4")
    XCTAssertGreaterThan(probe.ticks,0)
    XCTAssertLessThanOrEqual(probe.replacements,10,"Static pages should not be rasterized at the display rate")
    if !NSWorkspace.shared.accessibilityDisplayShouldReduceMotion {
      XCTAssertGreaterThan(probe.changed,probe.ticks*4/5,"Most refreshes should advance the compositor")
    }
  }

  func testCompactSetupKeepsActionsSeparateAndReleasesOldSurfaces() throws {
    _ = NSApplication.shared
    guard let device = MTLCreateSystemDefaultDevice() else { throw XCTSkip("No Metal") }
    let frame = CGRect(origin:.zero,size:InterfaceScale.minimumPage)
    let canvas = MetalCanvas(frame:frame,device:device,artworkCache:ArtworkCache(directory:nil,networkEnabled:false))
    canvas.setupActive = true
    let view = ReadySetupView(canvas:canvas,initial:.init(step:.welcome,exit:true))
    canvas.addSubview(view)
    view.begin()
    defer { view.stop(); canvas.releaseGraphics() }
    view.route(scale:2,viewport:frame.size)
    let stores: [ReadySetupScreen.Row] = [.account(.steam),
      .account(.epic)]
    let grants = ReadyPermission.startup.map { ReadySetupScreen.Row(title:$0.title,symbol:$0.setupSymbol,
      value:"Apri Impostazioni",action:.permission($0)) }
    let toolkit: [ReadySetupScreen.Row] = [.init(title:"D3DMetal",symbol:"gamecontroller",value:"Download · 45 %",action:.toolkit,enabled:false),
      .init(title:"Licenza di Apple",symbol:"doc.text",value:"Apri",action:.license)]
    let helper = ReadySetupScreen(step:.helper,title:"Servizio di sistema",note:ReadyHelperCheck.approval.message,
      rows:[.init(title:"Helper di Ready",symbol:"gearshape.2",value:"Apri Impostazioni",action:.approve)],next:false)
    let driver = ReadySetupScreen(step:.driver,title:"GPU esterna",
      note:"Per usare una GPU esterna puoi installare l’estensione OpenPCI. Puoi gestirla anche dalle impostazioni. OpenPCI non installato",
      rows:[.init(title:"OpenPCI",symbol:"display.2",value:"Installa",action:.install)])
    let pages: [ReadySetupScreen] = [helper,driver,.init(step:.accounts,rows:stores),.init(step:.toolkit,rows:toolkit),.init(step:.permissions,rows:grants),
                                    .init(step:.colors,title:"Scegli il colore")]
    for page in pages {
      let before = try XCTUnwrap(view.projection)
      view.show(page)
      if !NSWorkspace.shared.accessibilityDisplayShouldReduceMotion {
        XCTAssertEqual(view.projection?.prior?.surface,before.surface)
        XCTAssertNotEqual(view.projection?.surface,before.surface)
      }
      for (i,target) in view.targets.enumerated() {
        XCTAssertTrue(frame.contains(target.rect))
        for peer in view.targets.dropFirst(i+1) {
          let overlap = target.rect.intersection(peer.rect)
          XCTAssertTrue(overlap.isNull || overlap.isEmpty)
        }
      }
      let actions = view.targets.suffix(2)
      XCTAssertGreaterThan(actions.last!.rect.minX-actions.first!.rect.maxX,40)
      if page.step == .permissions || page.step == .helper || page.step == .driver {
        for row in view.targets.dropLast(2) {
          XCTAssertTrue(row.rect.contains(row.indicator))
          XCTAssertLessThan(row.indicator.minY-row.rect.midY,32)
        }
      }
      if page.step == .accounts {
        let stores = view.targets.prefix(2)
        XCTAssertGreaterThan(stores.last!.rect.midX-stores.first!.rect.midX,320)
        XCTAssertGreaterThan(actions.first!.rect.minY-stores.first!.rect.maxY,24)
      }
      RunLoop.main.run(until:Date().addingTimeInterval(ReadySetupView.slideDuration+0.08))
      XCTAssertNil(view.projection?.prior)
    }
  }

  func testWindowUsesBackingScaleTimesInterfaceFactor() throws {
    _ = NSApplication.shared
    guard let device = MTLCreateSystemDefaultDevice() else { throw XCTSkip("Metal unavailable") }
    let frame = CGRect(x:0,y:0,width:1500,height:900)
    let window = ReadyWindow(contentRect:frame,styleMask:.borderless,backing:.buffered,defer:false)
    window.isReleasedWhenClosed = false
    let canvas = MetalCanvas(frame:frame,device:device,artworkCache:ArtworkCache(directory:nil,networkEnabled:false))
    canvas.setupActive = true
    window.contentView = canvas
    let view = ReadySetupView(canvas:canvas,initial:.init(step:.helper,title:"Ready"))
    canvas.addSubview(view)
    view.begin()
    defer { view.stop(); canvas.releaseGraphics(); window.contentView = nil; window.close() }
    for factor in [1.0,1.25,1.5,1.0] {
      canvas.interfaceFactor = factor
      canvas.layoutSubtreeIfNeeded()
      view.layoutSubtreeIfNeeded()
      let physical = window.backingScaleFactor*factor
      let surface = try XCTUnwrap(view.projection)
      XCTAssertEqual(surface.width,Int(1000*physical))
      XCTAssertEqual(surface.height,Int(600*physical))
      let foreground = try XCTUnwrap(view.layer?.sublayers?.first { $0.zPosition == 3 })
      XCTAssertEqual(foreground.contentsScale,physical)
      XCTAssertEqual(foreground.bounds.size,ReadySetupView.extent)
    }
  }

  func testInlineSteamUsesNativeEditorsAndClearsOnBack() throws {
    _ = NSApplication.shared
    guard let device = MTLCreateSystemDefaultDevice() else { throw XCTSkip("No Metal") }
    let root = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
    let app = AppDelegate(project:root,paths:LauncherPaths(root:root))
    let frame = CGRect(x:0,y:0,width:1240,height:760)
    let window = ReadyWindow(contentRect:frame,styleMask:.borderless,backing:.buffered,defer:false)
    window.isReleasedWhenClosed = false
    app.window = window
    let canvas = MetalCanvas(frame:frame,device:device,artworkCache:ArtworkCache(directory:nil,networkEnabled:false))
    canvas.setupActive = true
    app.canvas = canvas
    window.contentView = canvas
    let view = ReadySetupView(canvas:canvas,initial:.init(step:.signIn))
    canvas.addSubview(view)
    view.begin()
    defer { view.stop(); canvas.releaseGraphics(); window.contentView = nil; window.close() }
    let account = StoreAccountPopup(store:.steam,appDelegate:app)
    app.activeAccountPopup = account
    account.presentInline(in:view,ownsHost:false)
    RunLoop.main.run(until:Date().addingTimeInterval(ReadySetupView.slideDuration+0.08))
    XCTAssertEqual(account.fields.password.window,window)
    XCTAssertTrue(view.hitTest(CGPoint(x:account.fields.password.frame.midX,y:account.fields.password.frame.midY)) === account.fields.password)
    account.fields.focus(.username)
    XCTAssertEqual(account.fields.active,.username)
    account.fields.focus(.password)
    XCTAssertEqual(account.fields.active,.password)
    XCTAssertTrue(account.fields.password.cell is NSSecureTextFieldCell)
    account.fields.password.stringValue = "synthetic-only"
    let data = try JSONEncoder().encode(view.projection)
    XCTAssertFalse(String(decoding:data,as:UTF8.self).contains("synthetic-only"))
    // A windowless layer drops animations on commit. Observe the actual
    // presentation layers on a window before testing the password path.
    window.orderBack(nil)
    account.handleAuthEvent(["type":"qr","url":"https://fixture.invalid/progress"])
    account.handleAuthEvent(["type":"qr_scanned"])
    RunLoop.main.run(until:Date().addingTimeInterval(0.13))
    let sheet = try XCTUnwrap(view.layer?.sublayers?.first { $0.zPosition == 3 })
    let arc = try XCTUnwrap(sheet.sublayers?.compactMap { $0 as? CAShapeLayer }.first)
    if !NSWorkspace.shared.accessibilityDisplayShouldReduceMotion {
      XCTAssertNotNil(arc.animation(forKey:"progress"))
      let first = try XCTUnwrap(arc.presentation()?.strokeEnd)
      RunLoop.main.run(until:Date().addingTimeInterval(0.12))
      XCTAssertNotEqual(first,arc.presentation()?.strokeEnd)
    }
    account.handleAuthEvent(["type":"error","code":"auth_expired"])
    RunLoop.main.run(until:Date().addingTimeInterval(0.08))
    XCTAssertNil(arc.superlayer)
    account.fields.password.stringValue = "synthetic-only"
    let session = GuardTestSession(app.state.activeProfile)
    app.steamNetwork = session
    account.fields.username.stringValue = "fixture"
    account.inlineAction(.next)
    XCTAssertEqual(session.attempts,["password"])
    XCTAssertTrue(account.fields.password.stringValue.isEmpty)
    account.handleAuthEvent(["type":"guard","method":"device_confirmation","methods":["device_confirmation","device_code"],
                             "challengeID":"push-test"])
    account.inlineAction(.guardOptions)
    account.inlineAction(.guardMethod(.email))
    XCTAssertTrue(session.selected.isEmpty)
    account.inlineAction(.guardMethod(.authenticator))
    XCTAssertEqual(session.selected,["device_code"])
    account.handleAuthEvent(["type":"guard","method":"device_code","methods":["device_confirmation","device_code"],
                             "challengeID":"code-test"])
    XCTAssertFalse(account.choosingGuard)
    account.fields.code.stringValue = "ab"
    account.inlineAction(.next)
    XCTAssertTrue(session.submitted.isEmpty)
    account.fields.code.stringValue = "ABCDE"
    account.inlineAction(.next)
    XCTAssertEqual(session.submitted,["code-test"])
    XCTAssertTrue(account.fields.code.stringValue.isEmpty)
    XCTAssertEqual(session.attempts,["password"])
    account.inlineAction(.back)
    XCTAssertNil(view.account)
    XCTAssertNil(account.fields.password.superview)
    XCTAssertTrue(account.fields.password.stringValue.isEmpty)
  }

  func testSharedLayoutAndDisabledContinue() throws {
    _ = NSApplication.shared
    guard let device = MTLCreateSystemDefaultDevice() else { throw XCTSkip("Metal unavailable") }
    let frame = CGRect(x:0,y:0,width:1240,height:760)
    let canvas = MetalCanvas(frame:frame,device:device,artworkCache:ArtworkCache(directory:nil,networkEnabled:false))
    let screen = ReadySetupScreen(step:.welcome,exit:true)
    let view = ReadySetupView(canvas:canvas,initial:screen)
    canvas.addSubview(view)
    view.begin()
    defer { view.stop();canvas.releaseGraphics() }
    var actions = [ReadySetupScreen.Action]()
    var cues = [ReadyInterfaceSounds.Cue]()
    view.playCue = { cues.append($0) }
    view.accept = { actions.append($0) }
    func settle() { RunLoop.main.run(until: Date().addingTimeInterval(0.65)) }
    func snapshot(_ name: String) throws {
      guard let output = ProcessInfo.processInfo.environment["READY_SETUP_PREVIEWS"],
            let assets = ProcessInfo.processInfo.environment["READY_SETUP_ASSETS"] else { return }
      let background = try XCTUnwrap(CanvasColorBackdrop.previewImage(device:device,size:frame.size,phase:0,mood:[view.preview.hueShift,0,0,0],
          resourceDirectory:URL(fileURLWithPath:assets)))
      let sheet = try XCTUnwrap(view.layer?.sublayers?.first { $0.zPosition == 3 })
      let image = try XCTUnwrap(sheet.contents)
      let fg = image as! CGImage
      let buffer = try XCTUnwrap(CanvasRaster(width:1240,height:760))
      buffer.draw(logicalSize:frame.size,scale:1) { context in
        CanvasGeometry.drawUpright(background,in:frame,context:context)
        context.setFillColor(NSColor(white:0,alpha:MetalCanvas.backdropOpacity).cgColor)
        context.fill(frame)
        CanvasGeometry.drawUpright(fg,in:sheet.frame,context:context)
        if let arc = sheet.sublayers?.compactMap({ $0 as? CAShapeLayer }).first {
          context.saveGState()
          context.translateBy(x:sheet.frame.minX+arc.frame.minX,y:sheet.frame.minY+arc.frame.minY)
          arc.render(in:context)
          context.restoreGState()
        }
        if let line = sheet.sublayers?.first(where: { $0.name == "Ready.activeTab" }), line.opacity > 0 {
          context.translateBy(x:sheet.frame.minX+line.frame.minX,y:sheet.frame.minY+line.frame.minY)
          line.render(in:context)
        }
      }
      let cg = try XCTUnwrap(buffer.context.makeImage())
      let png = try XCTUnwrap(NSBitmapImageRep(cgImage:cg).representation(using:.png,properties:[:]))
      try png.write(to:URL(fileURLWithPath:output).appendingPathComponent(name+".png"))
    }
    settle()
    XCTAssertEqual(view.preview,.violet)
    XCTAssertEqual(view.projection?.width,1000)
    XCTAssertEqual(view.projection?.height,600)
    XCTAssertEqual(view.targets.map(\.action),[.back,.next])
    try snapshot("welcome")
    XCTAssertNil(view.indicator)
    let proceed = try XCTUnwrap(view.targets.last)
    let coords = "\(proceed.rect.midX/1000),\(proceed.rect.midY/600)"
    view.input("move,"+coords)
    view.input("move,"+coords)
    XCTAssertEqual(cues,[.movement])
    settle()
    try snapshot("hover")
    let selected = try XCTUnwrap(view.indicator)
    XCTAssertEqual(selected.height,2.5)
    XCTAssertEqual(selected.midX,view.targets[1].rect.midX,accuracy:0.01)
    XCTAssertLessThan(selected.width,view.targets[1].rect.width)
    view.move(-1)
    settle()
    XCTAssertEqual(view.indicator,view.targets[0].indicator)
    view.input("next")
    settle()
    XCTAssertEqual(view.indicator,selected)
    view.input("click,"+coords)
    XCTAssertEqual(actions,[.next])
    XCTAssertEqual(cues,[.movement,.movement,.movement,.movement])
    view.show(.init(step:.helper,title:"Servizio di sistema",note:ReadyHelperCheck.ready.message,rows:[
      .init(title:"Helper di Ready",symbol:"gearshape.2",value:"Attivo",action:.retry,done:true,enabled:false)]))
    settle()
    try snapshot("helper")
    let helper = try XCTUnwrap(view.targets.first)
    XCTAssertLessThan(helper.indicator.minY-helper.rect.midY,30)
    view.show(.init(step:.driver,title:"GPU esterna",
      note:"Per usare una GPU esterna puoi installare l’estensione OpenPCI. Puoi gestirla anche dalle impostazioni.",
      rows:[.init(title:"OpenPCI",symbol:"display.2",value:"OpenPCI attivo",action:.install,done:true,enabled:false)]))
    settle()
    try snapshot("openpci")
    let driver = try XCTUnwrap(view.targets.first)
    XCTAssertEqual(driver.indicator.minY,helper.indicator.minY,accuracy:0.5)
    let rows = ReadyPermission.startup.enumerated().map { index,item in
      ReadySetupScreen.Row(title:item.title,symbol:item.setupSymbol,value:index<4 ? "Autorizzato" : "Consenti",
                           action:.permission(item),done:index<4,enabled:index>=4)
    }
    view.show(.init(step:.permissions,title:"Permessi di macOS",note:"Autorizza tutti i permessi",rows:rows,next:false))
    settle()
    try snapshot("permissions")
    let grid = Dictionary(grouping:view.targets.dropLast(2),by: { $0.rect.minX })
    XCTAssertTrue(grid.values.allSatisfy { $0.count <= 3 })
    XCTAssertEqual(grid.count,3)
    let bluetooth = try XCTUnwrap(view.targets.first { $0.action == .permission(.bluetooth) })
    XCTAssertLessThan(bluetooth.indicator.minY-bluetooth.rect.midY,24)
    XCTAssertFalse(view.targets.contains { $0.action == .permission(.wifiLocation) })
    view.performAction(.next)
    let disabled = try XCTUnwrap(view.targets.last)
    XCTAssertEqual(disabled.action,.next)
    XCTAssertFalse(disabled.enabled)
    view.input("click,\(disabled.rect.midX/1000),\(disabled.rect.midY/600)")
    XCTAssertEqual(actions,[.next])
    view.performAction(.permission(.documents))
    XCTAssertEqual(actions.last,.permission(.documents))
    view.route(scale:1.5,viewport:CGSize(width:2560,height:1440))
    let external = try XCTUnwrap(view.projection)
    XCTAssertEqual(external.width,1500)
    XCTAssertEqual(external.height,900)
    XCTAssertEqual(external.pointWidth,1000)
    view.route(scale:2,viewport:CGSize(width:1920,height:1080))
    let retina = try XCTUnwrap(view.projection)
    XCTAssertNotEqual(retina.surface,external.surface)
    XCTAssertEqual(retina.width,2000)
    XCTAssertEqual(retina.height,1200)
    view.route(scale:1.25,viewport:InterfaceScale.minimumPage)
    let compact = try XCTUnwrap(view.projection)
    XCTAssertEqual(compact.width,950)
    XCTAssertEqual(compact.height,600)
    XCTAssertTrue(view.targets.allSatisfy { CGRect(origin:.zero,size:InterfaceScale.minimumPage).contains($0.rect) })
    let compactNext = try XCTUnwrap(view.targets.last)
    view.input("move,\(compactNext.rect.midX/compact.pointWidth),\(compactNext.rect.midY/compact.pointHeight)")
    settle()
    XCTAssertNil(view.indicator, "A disabled Continue must not acquire focus")
    view.route(scale:nil,viewport:nil)
    view.show(.init(step:.accounts,title:"I tuoi account",note:"Collega i negozi per caricare i tuoi giochi. Puoi farlo anche più tardi dalle impostazioni.",rows:[
      .account(.steam),
      .account(.epic)]))
    settle()
    try snapshot("accounts")
    XCTAssertNotNil(PlatformLogos.steamIcon)
    XCTAssertNotNil(PlatformLogos.epicIcon)
    XCTAssertEqual(view.targets.prefix(2).map(\.action),[.account(.steam),.account(.epic)])
    XCTAssertEqual(view.targets.prefix(2).map(\.title),["Steam","Epic Games"])
    XCTAssertGreaterThan(view.targets[1].rect.midX-view.targets[0].rect.midX,400)
    XCTAssertEqual(view.targets.last?.rect.midY,disabled.rect.midY)
    // Only the separate underline should change when selecting a store.
    let layer = try XCTUnwrap(view.layer?.sublayers?.first { $0.zPosition == 3 })
    func storePixels() throws -> Data {
      let image = try XCTUnwrap(layer.contents) as! CGImage
      return try XCTUnwrap(image.dataProvider?.data) as Data
    }
    let resting = try storePixels()
    cues.removeAll()
    view.move(1)
    settle()
    XCTAssertEqual(view.indicator,view.targets.first?.indicator)
    XCTAssertEqual(try storePixels(),resting)
    try snapshot("accounts-selected")
    let storeRect = view.targets[0].rect
    view.input("move,\(storeRect.midX/1000),\(storeRect.midY/600)")
    XCTAssertEqual(cues,[.movement])
    let stores = view.screen
    view.show(.init(step:.toolkit,title:"GPU Apple",note:"Ready installa D3DMetal di Apple per i giochi Direct3D 11 e 12. Usandolo ne accetti la licenza.",rows:[
      .init(title:"D3DMetal",symbol:"gamecontroller",value:"Download · 45 %",action:.toolkit,enabled:false),
      .init(title:"Licenza di Apple",symbol:"doc.text",value:"Apri",action:.license)]))
    settle()
    try snapshot("toolkit")
    view.show(stores)
    settle()
    let root = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
    let app = AppDelegate(project:root,paths:LauncherPaths(root:root))
    app.canvas = canvas
    let login = StoreAccountPopup(store:.steam,appDelegate:app)
    app.activeAccountPopup = login
    let publicName = "Luna Blu"
    var linked = stores
    linked.rows[0] = .account(.steam,displayName:publicName)
    login.onDismiss = { [weak app,weak view,linked] in
      app?.activeAccountPopup = nil
      view?.show(linked,backwards:true)
    }
    login.presentInline(in:view,ownsHost:false)
    login.handleAuthEvent(["type":"qr","url":"https://fixture.invalid/first"])
    let first = try XCTUnwrap(login.loginQR)
    login.handleAuthEvent(["type":"qr","url":"https://fixture.invalid/replacement"])
    XCTAssertFalse(first === login.loginQR)
    settle()
    XCTAssertNil(login.superview)
    XCTAssertTrue(login.fields.password.superview === view)
    XCTAssertEqual(view.targets.prefix(2).map(\.action),[.field(.username),.field(.password)])
    try snapshot("steam")
    login.fields.username.stringValue = "synthetic-only"
    login.fields.password.stringValue = "not-a-real-password"
    view.route(scale:2,viewport:CGSize(width:1024,height:600))
    let projected = String(decoding:try JSONEncoder().encode(view.projection),as:UTF8.self)
    for forbidden in ["synthetic-only","not-a-real-password","fixture.invalid"] {
      XCTAssertFalse(projected.contains(forbidden))
    }
    view.route(scale:nil,viewport:nil)
    login.handleAuthEvent(["type":"qr_scanned"])
    settle()
    XCTAssertTrue(login.qrScanned)
    XCTAssertFalse(login.fields.username.isEnabled)
    XCTAssertFalse(login.fields.password.isEnabled)
    XCTAssertTrue(login.fields.password.stringValue.isEmpty)
    XCTAssertFalse(view.targets.contains { $0.enabled && $0.action != .back })
    XCTAssertNotNil(view.projection?.qrProgress)
    let arc = try XCTUnwrap(layer.sublayers?.compactMap { $0 as? CAShapeLayer }.first)
    XCTAssertEqual(arc.strokeColor,CGColor(gray:1,alpha:1))
    try snapshot("qr-scanned")
    let obscured = login.loginQR
    login.handleAuthEvent(["type":"qr","url":"https://fixture.invalid/stale"])
    XCTAssertTrue(obscured === login.loginQR)
    view.route(scale:2,viewport:CGSize(width:1024,height:600))
    XCTAssertEqual(view.projection?.qrProgress?.count,4)
    view.route(scale:nil,viewport:nil)
    login.handleAuthEvent(["type":"error","code":"auth_expired"])
    settle()
    XCTAssertFalse(login.qrScanned)
    XCTAssertTrue(login.fields.username.isEnabled)
    XCTAssertTrue(login.fields.password.isEnabled)
    XCTAssertNil(view.projection?.qrProgress)
    XCTAssertNil(arc.superlayer)
    login.handleAuthEvent(["type":"guard","method":"device_confirmation","challengeID":"push",
                           "methods":["device_confirmation","device_code","email","unsupported","email"]])
    settle()
    XCTAssertTrue(login.fields.username.isHidden && login.fields.password.isHidden && login.fields.code.isHidden)
    XCTAssertEqual(view.targets.map(\.action),[.guardOptions,.back])
    try snapshot("guard-approve")
    view.performAction(.guardOptions)
    settle()
    XCTAssertEqual(view.targets.map(\.action),[.guardMethod(.authenticator),.guardMethod(.email),.newQR,.back])
    try snapshot("guard-alternatives")
    view.performAction(.back)
    settle()
    XCTAssertFalse(login.choosingGuard)
    XCTAssertTrue(view.account === login)
    login.handleAuthEvent(["type":"guard","method":"email","challengeID":"synthetic-email","methods":["email"]])
    settle()
    XCTAssertEqual(view.targets.map(\.action),[.field(.guardCode),.newQR,.back,.next])
    XCTAssertTrue(login.fields.username.isHidden && login.fields.password.isHidden)
    XCTAssertFalse(login.fields.code.isHidden)
    XCTAssertEqual(login.fields.code.frame.midX,frame.midX,accuracy:0.5)
    try snapshot("guard-email")
    login.fields.code.stringValue = "ABCDE"
    login.handleAuthEvent(["type":"guard","method":"device_code","challengeID":"synthetic","methods":["device_confirmation","device_code"]])
    settle()
    XCTAssertEqual(view.targets.first?.action,.field(.guardCode))
    XCTAssertTrue(login.fields.code.stringValue.isEmpty)
    try snapshot("guard-code")
    login.fields.code.stringValue = "ABCDE"
    view.route(scale:2,viewport:InterfaceScale.minimumPage)
    let guardModel = String(decoding:try JSONEncoder().encode(view.projection),as:UTF8.self)
    XCTAssertFalse(guardModel.contains("ABCDE"))
    XCTAssertFalse(guardModel.contains("synthetic"))
    XCTAssertTrue(view.targets.allSatisfy { CGRect(origin:.zero,size:InterfaceScale.minimumPage).contains($0.rect) })
    view.route(scale:nil,viewport:nil)
    login.handleAuthEvent(["type":"guard","method":"device_code","challengeID":"retry","previousIncorrect":true])
    settle()
    XCTAssertTrue(login.fields.code.stringValue.isEmpty)
    XCTAssertFalse(login.loginMessage.isEmpty)
    login.update(state:SteamClientState(connection:"online",accountName:"synthetic-only",displayName:publicName,steamID:"1"))
    XCTAssertEqual(login.fields.password.stringValue,"")
    XCTAssertNil(login.loginQR)
    XCTAssertNil(view.account)
    XCTAssertEqual(view.screen.step,.accounts)
    settle()
    try snapshot("steam-connected")
    let steam = try XCTUnwrap(view.targets.first)
    XCTAssertEqual(steam.title,"Steam (Luna Blu)")
    XCTAssertFalse(steam.enabled)
    let before = actions
    cues.removeAll()
    let point = "\(steam.rect.midX/1000),\(steam.rect.midY/600)"
    view.input("move,"+point)
    view.input("click,"+point)
    view.performAction(.account(.steam))
    XCTAssertEqual(actions,before)
    XCTAssertTrue(cues.isEmpty)
    view.input("next")
    view.input("activate")
    XCTAssertEqual(actions,before + [.account(.epic)])
    XCTAssertEqual(cues,[.movement,.movement])
    let pending = ReadySetupScreen.Row.account(.steam,displayName:"")
    XCTAssertFalse(pending.enabled)
    XCTAssertEqual(pending.title,"Steam")
    let epic = StoreAccountPopup(store:.epic,appDelegate:app)
    app.activeAccountPopup = epic
    epic.onDismiss = login.onDismiss
    epic.presentInline(in:view,ownsHost:false)
    epic.handleAuthEvent(["type":"error","code":"oauth_configuration_required"])
    settle()
    XCTAssertNil(epic.superview)
    XCTAssertEqual(view.targets.map(\.action),[.back,.next])
    try snapshot("epic")
    cues.removeAll()
    view.input("back")
    XCTAssertEqual(cues,[.back])
    XCTAssertEqual(view.screen.step,.accounts)
    XCTAssertNil(app.activeAccountPopup)
    settle()
    view.show(.init(step:.colors,title:"Scegli il colore"))
    settle()
    XCTAssertEqual(view.targets.count,ReadyTheme.allCases.count+2)
    try snapshot("colors")
    let target = try XCTUnwrap(view.targets.first { $0.action == .color(.mint) })
    view.input("move,\(target.rect.midX/1000),\(target.rect.midY/600)")
    XCTAssertEqual(view.preview,.mint)
    XCTAssertEqual(view.selection,.violet)
    XCTAssertEqual(view.projection?.hueShift,ReadyTheme.mint.hueShift)
    settle()
    try snapshot("mint")
    view.choose(.mint)
    view.move(1)
    XCTAssertEqual(view.preview,.gold)
    view.route(scale:1.5,viewport:CGSize(width:1920,height:1080))
    XCTAssertEqual(view.projection?.hueShift,ReadyTheme.gold.hueShift)
    view.route(scale:nil,viewport:nil)
    view.show(.loading("Preparazione delle copertine…",0.76,covers:true))
    settle()
    XCTAssertEqual(view.preview,.mint)
    try snapshot("loading")
    XCTAssertTrue(view.targets.isEmpty)
    let beforeLoadingAction = actions
    view.performAction(.next)
    XCTAssertEqual(actions,beforeLoadingAction)
  }
}

@MainActor private final class SetupFrameProbe: NSObject {
  weak var layer: CALayer?
  var drawing = false
  var ticks = 0, changed = 0, replacements = 0
  private var last: AnyObject?
  private var lastX: CGFloat = 0
  @objc func tick(_ link: CADisplayLink) {
    guard drawing, let layer else { return }
    ticks += 1
    let picture = layer.contents as AnyObject?
    let x = (layer.presentation() ?? layer).position.x
    if picture !== last { replacements += 1 }
    if picture !== last || abs(x-lastX) > 0.001 { changed += 1 }
    last = picture
    lastX = x
  }
}

@MainActor private final class GuardTestSession: ReadySteamSessionHandling {
  let profile: UUID
  let generation = UUID()
  let store = Store.steam
  var state = SteamClientState()
  let serviceRunning = true
  var onChange: ((SteamClientState) -> Void)?
  var onSocialEvent: (([String:Any]) -> Void)?
  var onSocialDiagnostic: (([String:Any]) -> Void)?
  var onAuthentication: (([String:Any]) -> Void)?
  var selected = [String]()
  var submitted = [String]()
  var attempts = [String]()
  init(_ profile: UUID) { self.profile = profile }
  func accountReadyForGame() -> Bool { false }
  func start() {}
  func stop() {}
  func reconnect() {}
  func goOffline() {}
  func logout() {}
  func cancelAuthentication() {}
  func setPresence(_ presence:String) {}
  func cancel(_ id:String) {}
  func refreshCredentialSnapshot(completion:((Data?) -> Void)?) { completion?(nil) }
  func authenticate(method:String,username:String,password:String) -> String {
    attempts.append(method)
    return "test"
  }
  func submitGuard(challengeID:String,code:String) { submitted.append(challengeID) }
  func request(_ operation:String,options:[String:Any],event:@escaping ([String:Any]) -> Void) -> String {
    XCTAssertEqual(operation,"select_guard_method")
    XCTAssertEqual(options["challengeID"] as? String,"push-test")
    XCTAssertEqual(Set(options.keys),["challengeID","method"])
    selected.append(options["method"] as? String ?? "")
    event(["type":"result"])
    return "test"
  }
}

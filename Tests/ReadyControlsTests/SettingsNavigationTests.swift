// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import CoreImage
import LauncherCore
import Metal
import XCTest

@testable import ReadyLauncher

final class SettingsNavigationTests: XCTestCase {
  func testWineNetworkPolicyUsesPhysicalPathForSteamSandbox() throws {
    let policy = WineNetworkPolicyFile.shared
    let path = try XCTUnwrap(policy.url?.path)
    let physical = try XCTUnwrap(realpath(path, nil))
    defer { free(physical) }
    XCTAssertEqual(path, String(cString: physical))
    var environment: [String: String] = [:]
    policy.apply(to: &environment)
    XCTAssertEqual(environment[WineNetworkPolicyFile.environmentKey], path)
  }

  private static func computer(model:String = "Test Mac", drives:Int = 12) -> SettingsSystemInfo {
    let volumes = (0..<drives).compactMap { index in
      SettingsSystemInfo.Volume(name:"Drive \(index)",capacity:100_000_000_000,
                                available:Int64(index)*1_000_000_000,startup:index == 0)
    }
    return SettingsSystemInfo(model:model,system:"macOS 15.0",chip:"Apple Silicon",cpuCores:8,
      memory:16*1024*1024*1024,integratedGPU:"Apple",gpuCores:10,
      externalGPUs:["AMD Radeon","NVIDIA GeForce"],volumes:volumes)
  }

  @MainActor private func withSettingsWindow(_ check:(AppDelegate, ReadyWindow)throws -> Void) throws {
    _ = NSApplication.shared
    guard let device = MTLCreateSystemDefaultDevice() else { throw XCTSkip("No Metal device") }
    let root = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
    let app = AppDelegate(project:root,paths:LauncherPaths(root:root))
    let frame = CGRect(x:0,y:0,width:900,height:620)
    let window = ReadyWindow(contentRect:frame,styleMask:.borderless,backing:.buffered,defer:false)
    window.isReleasedWhenClosed = false
    app.window = window
    app.pages.systemInfoReader = { Self.computer() }
    app.canvas = MetalCanvas(frame:frame,device:device,artworkCache:ArtworkCache(directory:nil,networkEnabled:false))
    window.contentView = app.canvas
    defer {
      _ = app.pages.detachForSession()
      app.canvas.releaseGraphics()
      window.contentView = nil
      window.close()
    }
    try check(app,window)
  }

  @MainActor func testSettingsKeepsTheActualToolbarAndItsClickTargets() throws {
    try withSettingsWindow { app, window in
      let canvas = try XCTUnwrap(app.canvas)
      canvas.redraw()
      canvas.renderDisplayTick()
      let home = canvas.interactionSnapshot.hits
      let tools = ["toolbar.record","nav.settings","toolbar.audio","toolbar.bluetooth","toolbar.wifi"]
      let rasters = canvas.chromeRasters
      app.settings()
      canvas.renderDisplayTick()
      XCTAssertEqual(canvas.pageToolIDs,tools)
      XCTAssertEqual(canvas.chromeRasters,rasters)
      XCTAssertFalse(canvas.interactionSnapshot.hits.contains { ["nav.library","nav.browse","nav.friends"].contains($0.id) })
      var sent = [String]()
      canvas.onAction = { action in
        switch action {
        case .audioControls: sent.append("toolbar.audio")
        case .bluetoothControls: sent.append("toolbar.bluetooth")
        case .wifiControls: sent.append("toolbar.wifi")
        case .record: sent.append("toolbar.record")
        case .settings: sent.append("nav.settings")
        default: XCTFail("Hidden destination received a click")
        }
      }
      for id in tools {
        let target = try XCTUnwrap(canvas.interactionSnapshot.hits.first { $0.id == id })
        XCTAssertEqual(target.rect,home.first { $0.id == id }?.rect)
        let point = CGPoint(x:target.rect.midX,y:target.rect.midY)
        let position = canvas.convert(point,to:nil)
        let recipient = try XCTUnwrap(canvas.hitTest(canvas.superview?.convert(position,from:nil) ?? position))
        XCTAssertTrue(recipient === canvas, id)
        for type in [NSEvent.EventType.leftMouseDown,.leftMouseUp] {
          let event = try XCTUnwrap(NSEvent.mouseEvent(with:type,location:position,modifierFlags:[],timestamp:0,
            windowNumber:window.windowNumber,context:nil,eventNumber:1,clickCount:1,pressure:0))
          if type == .leftMouseDown { recipient.mouseDown(with:event) } else { recipient.mouseUp(with:event) }
        }
        XCTAssertEqual(sent.last,id)
      }
      XCTAssertEqual(sent,tools)
      let layout = SectionHeaderLayout(width:canvas.bounds.width,playback:false)
      let point = canvas.convert(CGPoint(x:layout.back.midX,y:layout.back.midY),to:canvas.superview)
      let back = try XCTUnwrap(canvas.hitTest(point) as? ReadySettingsTabButton)
      XCTAssertEqual(back.frame.size,CGSize(width:44,height:44))
      back.activate()
      canvas.renderDisplayTick()
      XCTAssertEqual(canvas.section,.library)
      XCTAssertTrue(canvas.interactionSnapshot.hits.contains { $0.id == "nav.browse" })
    }
  }

  @MainActor func testSettingsControlsAreReachableFromKeyboardAndPad() throws {
    try withSettingsWindow { app,window in
      let canvas = try XCTUnwrap(app.canvas)
      app.settings()
      canvas.renderDisplayTick()
      let first = window.firstResponder
      XCTAssertTrue(app.pages.handleController(.move(.up)))
      let back = try XCTUnwrap(window.firstResponder as? ReadySettingsTabButton)
      var actions = [String]()
      canvas.onAction = { value in
        switch value {
        case .wifiControls: actions.append("wifi")
        case .bluetoothControls: actions.append("bluetooth")
        case .audioControls: actions.append("audio")
        default: XCTFail("Wrong toolbar command")
        }
      }
      for id in canvas.pageToolIDs {
        XCTAssertTrue(app.pages.handleController(.move(.right)))
        XCTAssertEqual(canvas.focusedPageTool,id)
        XCTAssertTrue(app.pages.settingsNavigationFocused)
      }
      XCTAssertEqual(canvas.focusedPageTool,"toolbar.wifi")
      XCTAssertTrue(app.pages.handleController(.activate))
      XCTAssertTrue(app.pages.handleController(.move(.left)))
      XCTAssertTrue(app.pages.handleController(.activate))
      XCTAssertTrue(app.pages.handleController(.move(.left)))
      XCTAssertTrue(app.pages.handleController(.activate))
      XCTAssertEqual(actions,["wifi","bluetooth","audio"])
      XCTAssertTrue(app.pages.handleController(.move(.down)))
      XCTAssertTrue(window.firstResponder === first)
      XCTAssertTrue(app.pages.showingSettingsList)
      @MainActor func key(_ code:UInt16, shift:Bool=false) throws {
        let event = try XCTUnwrap(NSEvent.keyEvent(with:.keyDown,location:.zero,
          modifierFlags:shift ? .shift : [],timestamp:0,windowNumber:window.windowNumber,
          context:nil,characters:"",charactersIgnoringModifiers:"",isARepeat:false,keyCode:code))
        XCTAssertTrue(app.pages.handleSettingsKey(event))
      }
      try key(48,shift:true)
      XCTAssertEqual(canvas.focusedPageTool,"toolbar.wifi")
      try key(48)
      XCTAssertTrue(window.firstResponder === first)
      try key(126)
      XCTAssertTrue(window.firstResponder === back)
      try key(124)
      XCTAssertEqual(canvas.focusedPageTool,"toolbar.record")
      try key(124)
      XCTAssertEqual(canvas.focusedPageTool,"nav.settings")
      try key(123)
      XCTAssertEqual(canvas.focusedPageTool,"toolbar.record")
      try key(123)
      XCTAssertTrue(window.firstResponder === back)
      XCTAssertTrue(app.pages.selectSettingsTab("overview"))
      app.pages.layoutCurrentNow()
      canvas.renderDisplayTick()
      XCTAssertTrue(canvas.pageToolIDs.contains("toolbar.wifi"))
      XCTAssertTrue(canvas.focusPageTool("toolbar.audio"))
      try key(36)
      XCTAssertEqual(actions.last,"audio")
      try key(125)
      XCTAssertEqual((window.firstResponder as? NSView)?.identifier?.rawValue,"ready.settings.overview")
    }
  }

  /// Social is the third tab: the header does not change, the page is below it.
  @MainActor func testSocialKeepsTheHeaderAndWalksItsTabs() throws {
    try withSettingsWindow { app,window in
      let canvas = try XCTUnwrap(app.canvas)
      app.connectLibraryNavigation()
      canvas.redraw()
      canvas.renderDisplayTick()
      let home = canvas.interactionSnapshot.hits.filter { LibraryTabs.controls.contains($0.id) }
      let rasters = canvas.chromeRasters
      let captions = try XCTUnwrap(canvas.layer?.sublayers?.first { $0.name == "Ready.libraryCaptions" })
      @MainActor func openSocial() {
        app.beginPage(.steamAccount)
        app.socialTabs("friends")
        app.pages.present(title:"",message:"",content:ReadySocialView(steamModel:nil),actions:[]) { _ in }
        app.pages.layoutCurrentNow()
        canvas.renderDisplayTick()
      }
      openSocial()
      XCTAssertEqual(canvas.headerTab,.social)
      XCTAssertEqual(canvas.chromeRasters,rasters)
      XCTAssertEqual(captions.opacity,1)
      XCTAssertFalse(captions.isHidden)
      XCTAssertNil(captions.filters)
      XCTAssertEqual(captions.affineTransform(),.identity)
      let hits = canvas.interactionSnapshot.hits
      XCTAssertEqual(hits.map(\.id),home.map(\.id))
      XCTAssertEqual(hits.map(\.rect),home.map(\.rect))
      let sections = try XCTUnwrap(app.pages.displaySocialNavigation as? ReadySocialNavigation)
      XCTAssertEqual(sections.buttons.map(\.frame.minY).min(),88)
      XCTAssertEqual(sections.buttons[0].frame.minX+12,canvas.headerTabs.tabs[0].target.minX+canvas.headerTabs.padding,accuracy:0.5)
      // Every click in the header belongs to the canvas, those below to the page.
      for hit in hits {
        let point = CGPoint(x:hit.rect.midX,y:hit.rect.midY)
        XCTAssertTrue(canvas.hitTest(canvas.convert(point,to:canvas.superview)) === canvas,hit.id)
      }
      let first = sections.buttons[1]
      let middle = sections.convert(CGPoint(x:first.frame.midX,y:first.frame.midY),to:canvas.superview)
      XCTAssertTrue(canvas.hitTest(middle) === first)
      // Up reaches the open tab, left and right the rest of the row.
      XCTAssertTrue(window.makeFirstResponder(sections))
      XCTAssertTrue(app.pages.handleController(.move(.up)))
      XCTAssertEqual(canvas.focusedPageTool,"nav.friends")
      XCTAssertTrue(app.pages.handleController(.move(.right)))
      XCTAssertEqual(canvas.focusedPageTool,"toolbar.record")
      for id in ["nav.friends","nav.browse","nav.library","nav.library"] {
        XCTAssertTrue(app.pages.handleController(.move(.left)))
        XCTAssertEqual(canvas.focusedPageTool,id)
      }
      XCTAssertTrue(app.pages.handleController(.move(.down)))
      XCTAssertTrue(window.firstResponder === sections.buttons[0])
      // A click on the empty header leaves the focus on the canvas. The next
      // move must find the page again.
      let empty = canvas.convert(CGPoint(x:canvas.bounds.width-20,y:10),to:nil)
      canvas.mouseMoved(with:try XCTUnwrap(NSEvent.mouseEvent(with:.mouseMoved,location:empty,modifierFlags:[],timestamp:0,
        windowNumber:window.windowNumber,context:nil,eventNumber:1,clickCount:0,pressure:0)))
      XCTAssertTrue(window.makeFirstResponder(canvas))
      XCTAssertNil(canvas.focusedPageTool)
      XCTAssertTrue(app.pages.handleController(.move(.right)))
      XCTAssertTrue(window.firstResponder === sections.buttons[0])
      // Choosing the open tab keeps the page, its text and its scrolling.
      let surface = app.pages.displaySurface
      app.selectSocialPage()
      XCTAssertTrue(app.pages.displaySurface === surface)
      // Bumpers: the sections, then Home. Backwards: Browse.
      for id in ["requests","add"] {
        app.stepHeaderTab(1)
        XCTAssertEqual(app.pages.displayContent.selected,id)
        XCTAssertEqual(canvas.headerTab,.social)
      }
      app.stepHeaderTab(1)
      XCTAssertEqual(canvas.headerTab,.home)
      XCTAssertFalse(app.pages.isPresenting)
      app.stepHeaderTab(1)
      XCTAssertEqual(canvas.headerTab,.browse)
      openSocial()
      app.stepHeaderTab(-1)
      XCTAssertEqual(canvas.headerTab,.browse)
      openSocial()
      app.selectLibraryTab(.home)
      canvas.renderDisplayTick()
      XCTAssertEqual(canvas.headerTab,.home)
      XCTAssertEqual(canvas.interactionSnapshot.hits.filter { LibraryTabs.controls.contains($0.id) }.map(\.id),home.map(\.id))
      openSocial()
      XCTAssertTrue(app.pages.handleController(.cancel))
      XCTAssertEqual(canvas.section,.library)
    }
  }

  @MainActor func testTitleAndToolbarRemainSeparateAndMotionReversesInPlace() {
    for width:CGFloat in [400,560,590,790,900,1240,1440,1920,2560] {
      for playback in [false,true] {
        let h = SectionHeaderLayout(width:width,playback:playback)
        XCTAssertLessThan(h.back.maxX,h.title.minX)
        XCTAssertEqual(h.back.midY,h.title.midY)
        XCTAssertLessThanOrEqual(h.caption().size().width,h.title.width+1)
        XCTAssertTrue(h.title.maxX <= h.controls.minX || h.title.maxY <= h.controls.minY+1)
      }
    }
    let entry = SettingsTransition(from:0,to:1,start:1)
    let middle = entry.phase(at:1.115)
    let reverse = SettingsTransition(from:middle,to:0,start:1.115)
    XCTAssertEqual(reverse.phase(at:1.115),middle)
    XCTAssertEqual(reverse.phase(at:1.4),0)
    let pending = SettingsTransition(from:0,to:1,start:nil)
    XCTAssertEqual(pending.phase(at:2),0)
    XCTAssertEqual(SettingsTransition.arrival(0,index:0),0)
    XCTAssertLessThan(SettingsTransition.arrival(0.45,index:9),SettingsTransition.arrival(0.45,index:1))
    XCTAssertEqual(SettingsTransition.arrival(1,index:10),1)
    XCTAssertEqual(SettingsTransition.titleOpacity(1),1)
  }

  @MainActor func testSectionTransitionsShareOneShadeAndKeepOutgoingViewsUntilTheirLastFrame() throws {
    guard let device = MTLCreateSystemDefaultDevice() else { throw XCTSkip("No Metal device") }
    let host = MetalCanvas(frame:CGRect(x:0,y:0,width:900,height:620),device:device,
                           artworkCache:ArtworkCache(directory:nil,networkEnabled:false))
    defer { host.releaseGraphics() }
    let layer = try XCTUnwrap(host.layer)
    let animator = host.sectionPresentation
    let settings = NSView(frame:host.bounds), social = NSView(frame:host.bounds)
    let arrow = CALayer(), title = CALayer()
    host.addSubview(settings)
    var level:CGFloat = 0
    animator.mount(.settings,view:settings) { phase in
      level = phase
      let alpha = SettingsTransition.titleOpacity(phase)
      SettingsTransition.title(arrow,opacity:alpha)
      SettingsTransition.title(title,opacity:alpha)
    }
    func render(_ target:LibrarySectionBlend, _ t:Double, animate:Bool = true) {
      animator.present(target,at:t,animate:animate)
    }
    func shade() -> [CALayer] { (layer.sublayers ?? []).filter { $0.name == "Ready.sectionShade" } }
    let fixed = try XCTUnwrap(shade().first)
    render(.preferences,0)
    XCTAssertEqual(animator.current,.home)
    var previous:CGFloat = 0
    for frame in 1...40 {
      render(.preferences,Double(frame)/120)
      let color = try XCTUnwrap(shade().first)
      XCTAssertEqual(shade().count,1)
      XCTAssertGreaterThanOrEqual(level,previous)
      XCTAssertTrue(color === fixed)
      XCTAssertEqual(color.opacity,0.54)
      XCTAssertFalse(color.isHidden)
      XCTAssertEqual(arrow.opacity,title.opacity)
      XCTAssertEqual(arrow.affineTransform(),title.affineTransform())
      if arrow.opacity > 0 && arrow.opacity < 1 {
        XCTAssertEqual(arrow.filters?.count,1)
        XCTAssertEqual(title.filters?.count,1)
      }
      previous=level
    }
    XCTAssertEqual(animator.current,.preferences)
    XCTAssertNil(arrow.filters)
    XCTAssertTrue(animator.retire(settings))
    host.addSubview(social)
    animator.mount(.social,view:social) { _ in }
    for i in 0...30 {
      render(.friends,1+Double(i)/120)
      XCTAssertTrue(settings.superview === host)
      XCTAssertEqual(animator.current.depth,1,accuracy:0.0001)
      XCTAssertEqual(shade().count,1)
      XCTAssertEqual(shade().first?.opacity,0.54)
      XCTAssertEqual(animator.current.homeOpacity,0)
    }
    render(.friends,1.35)
    XCTAssertNil(settings.superview)
    XCTAssertFalse(animator.moving)
    XCTAssertTrue(animator.retire(social))
    render(.home,2)
    render(.home,2.095)
    let turning = animator.current
    XCTAssertTrue(social.superview === host)
    host.addSubview(settings)
    animator.mount(.settings,view:settings) { _ in }
    render(.preferences,2.1)
    XCTAssertEqual(animator.current,turning)
    render(.preferences,2.45)
    XCTAssertNil(social.superview)
    XCTAssertEqual(animator.current,.preferences)
    XCTAssertTrue(animator.retire(settings))
    render(.home,3,animate:false)
    XCTAssertNil(settings.superview)
    XCTAssertEqual(animator.current,.home)
    XCTAssertTrue(shade().first === fixed)
    XCTAssertEqual(fixed.opacity,0.54)
    XCTAssertFalse(animator.moving)
  }

  func testSectionBrightnessAndHeaderCurvesHaveNoIntermediateFlash() {
    var previous:CGFloat = 1
    for frame in 0...120 {
      let phase = CGFloat(frame) / 120
      let blend = LibrarySectionBlend(settings:phase,social:0)
      let home = blend.homeOpacity
      XCTAssertLessThanOrEqual(home,previous)
      XCTAssertGreaterThanOrEqual(home,0)
      XCTAssertEqual(LibrarySectionBlend(settings:1-phase,social:phase).homeOpacity,0,accuracy:0.0001)
      XCTAssertLessThanOrEqual(SettingsTransition.titleOpacity(phase)+SettingsTransition.titleOpacity(1-phase),1.0001)
      previous=home
    }
  }

  @MainActor func testHeaderBlurAndOpacityEaseToBothEndpoints() throws {
    let caption = CALayer()
    let animation = SettingsTransition(from:0,to:1,start:0)
    var previous:CGFloat = 0
    var samples = 0
    for frame in 0...24 {
      let phase = animation.phase(at:Double(frame)/60)
      let amount = SettingsTransition.titleOpacity(phase)
      SettingsTransition.title(caption,opacity:amount)
      XCTAssertGreaterThanOrEqual(amount,previous)
      XCTAssertLessThan(amount-previous,0.1)
      XCTAssertEqual(caption.affineTransform().ty,-3*(1-amount),accuracy:0.001)
      if amount > 0 && amount < 1 {
        samples += 1
        let filter = try XCTUnwrap(caption.filters?.first as? CIFilter)
        let radius = try XCTUnwrap(filter.value(forKey:kCIInputRadiusKey) as? NSNumber)
        XCTAssertEqual(radius.doubleValue,8*(1-amount*amount),accuracy:0.001)
      } else {
        XCTAssertNil(caption.filters)
      }
      previous = amount
    }
    XCTAssertEqual(previous,1)
    XCTAssertGreaterThanOrEqual(samples,15)
  }

  @MainActor func testAccountUsesTheSettingsSurfaceAndShadeWithoutRestarting() throws {
    try withSettingsWindow { app, window in
      let canvas = try XCTUnwrap(app.canvas)
      canvas.theme = .blue
      let root = try XCTUnwrap(canvas.layer)
      window.orderFrontRegardless()
      app.settings()
      canvas.renderDisplayTick()
      let shade = try XCTUnwrap(root.sublayers?.first { $0.name == "Ready.sectionShade" })
      let surface = try XCTUnwrap(root.sublayers?.first { $0.name == "Ready.colorBackdrop" })
      let account = ReadySetupView(canvas:canvas,initial:.init(step:.signIn))
      canvas.addSubview(account)
      account.begin()
      XCTAssertEqual(account.projection?.accountOverlay,true)
      let host = try XCTUnwrap(surface.superlayer)
      XCTAssertTrue(host.superlayer === account.layer)
      XCTAssertNil(host.animation(forKey:"appear"))
      let overlay = try XCTUnwrap(host.sublayers?.first { $0.name == "Ready.sectionShade" })
      XCTAssertEqual(overlay.opacity,shade.opacity)
      XCTAssertEqual(overlay.backgroundColor,shade.backgroundColor)
      XCTAssertEqual(canvas.colorBackdrop.theme,.blue)
      canvas.refresh()
      canvas.renderDisplayTick()
      XCTAssertTrue(surface.superlayer === host)
      account.stop()
      XCTAssertTrue(surface.superlayer === root)
      XCTAssertEqual(root.sublayers?.filter { $0.name == "Ready.colorBackdrop" }.count,1)
      XCTAssertFalse(surface.isHidden)
    }
  }

  @MainActor func testShaderTintStaysBelowHomeAcrossPageLayoutAndResize() throws {
    try withSettingsWindow { app, window in
      let canvas = try XCTUnwrap(app.canvas)
      canvas.refresh()
      canvas.renderDisplayTick()
      let root = try XCTUnwrap(canvas.layer)
      let shade = try XCTUnwrap(root.sublayers?.first { $0.name == "Ready.sectionShade" })
      let home = try XCTUnwrap(root.sublayers?.first { $0.name == "Ready.home" })
      let art = try XCTUnwrap(home.sublayers?.first { $0.name == "Ready.artwork" })
      XCTAssertEqual(art.opacity,0)
      XCTAssertLessThan(shade.zPosition,home.zPosition)
      for width:CGFloat in [900,1240,560] {
        app.settings()
        window.setContentSize(CGSize(width:width,height:620))
        app.pages.layoutCurrentNow()
        canvas.layoutSubtreeIfNeeded()
        canvas.renderDisplayTick()
        XCTAssertEqual(app.pages.displayBackground?.alphaComponent,0)
        XCTAssertTrue(shade.superlayer === root)
        XCTAssertEqual(shade.frame,root.bounds)
        XCTAssertEqual(shade.opacity,0.54)
        XCTAssertFalse(shade.isHidden)
        XCTAssertTrue(app.pages.backFromSettings())
        canvas.renderDisplayTick()
        XCTAssertEqual(canvas.section,.library)
        XCTAssertEqual(art.opacity,0)
        XCTAssertTrue(shade.superlayer === root)
        XCTAssertFalse(shade.isHidden)
        XCTAssertEqual(shade.opacity,0.54)
      }
    }
  }

  @MainActor func testSettingsOpensOnlyTheListUntilConfirmed() throws {
    try withSettingsWindow { app,window in
      app.settings()
      XCTAssertTrue(app.pages.showingSettingsList)
      XCTAssertNil(app.settingsPageSection)
      XCTAssertNil(app.pages.displayDocument)
      XCTAssertNil(app.pages.displayContent.view)
      XCTAssertNil(app.displayPreferencesView)
      let surface = try XCTUnwrap(app.pages.displaySurface)
      let header = try XCTUnwrap(surface.subviews.first { $0.identifier?.rawValue == "ready.settings.navigation" })
      let list = try XCTUnwrap(header.subviews.first { $0.identifier?.rawValue == "ready.settings.list" } as? NSScrollView)
      let items = try XCTUnwrap(list.documentView).subviews.compactMap { $0 as? ReadySettingsTabButton }
      XCTAssertEqual(items.count,SettingsPageSection.allCases.count)
      XCTAssertNil(SettingsPageSection(rawValue:"evaluation"))
      XCTAssertNil(SettingsPageSection(rawValue:"data"))
      XCTAssertTrue(items.allSatisfy{ !$0.selected })
      XCTAssertTrue(window.firstResponder === items.first)
      for size in [CGSize(width:560,height:420),CGSize(width:900,height:620),CGSize(width:1440,height:810)] {
        app.pages.projectionViewport = size
        let overview = try XCTUnwrap(surface.subviews.first { $0.identifier?.rawValue == "ready.page.scroll" })
        XCTAssertLessThan(list.frame.maxX,overview.frame.minX)
        XCTAssertEqual(list.frame.minY,overview.frame.minY)
        XCTAssertFalse(overview.isHidden)
        XCTAssertLessThanOrEqual(list.frame.maxY,size.height)
        XCTAssertTrue(app.pages.moveSettingsTab(-1))
        XCTAssertTrue(window.firstResponder === items.last)
        XCTAssertGreaterThanOrEqual(list.documentVisibleRect.maxY,try XCTUnwrap(items.last).frame.maxY-1)
        XCTAssertTrue(app.pages.moveSettingsTab(1))
        XCTAssertTrue(window.firstResponder === items.first)
      }
      app.pages.projectionViewport = nil
      XCTAssertTrue(app.pages.handleController(.move(.down)))
      XCTAssertEqual(app.pages.settingsListFocus,"accounts")
      XCTAssertTrue(app.pages.handleController(.move(.right)))
      XCTAssertTrue(app.pages.showingSettingsList)
      XCTAssertNil(app.displayPreferencesView)
      XCTAssertTrue(app.pages.handleController(.move(.up)))
      XCTAssertTrue(app.pages.handleController(.activate))
      XCTAssertEqual(app.settingsPageSection,.overview)
      XCTAssertNotNil(app.displayPreferencesView)
      XCTAssertNotNil(app.pages.displayDocument)
      app.settings()
      XCTAssertTrue(app.pages.showingSettingsList)
      XCTAssertEqual(app.canvas.section,.settings)
      XCTAssertTrue(app.pages.backFromSettings())
      XCTAssertEqual(app.canvas.section,.library)
    }
  }

  @MainActor func testMouseOpensChosenCategoryAndTheGearRestoresIt() throws {
    try withSettingsWindow { app,window in
      app.settings()
      let surface = try XCTUnwrap(app.pages.displaySurface)
      let header = try XCTUnwrap(surface.subviews.first { $0.identifier?.rawValue == "ready.settings.navigation" })
      let list = try XCTUnwrap(header.subviews.first { $0.identifier?.rawValue == "ready.settings.list" } as? NSScrollView)
      let hud = try XCTUnwrap(list.documentView?.subviews.first { $0.identifier?.rawValue == "ready.settings.hud" })
      let point = hud.convert(CGPoint(x:hud.bounds.midX,y:hud.bounds.midY),to:nil)
      for type in [NSEvent.EventType.mouseMoved,.leftMouseDown,.leftMouseUp] {
        let event = try XCTUnwrap(NSEvent.mouseEvent(with:type,location:point,modifierFlags:[],timestamp:0,
          windowNumber:window.windowNumber,context:nil,eventNumber:1,clickCount:1,pressure:0))
        if type == .mouseMoved { hud.mouseEntered(with:event) }
        else if type == .leftMouseDown { hud.mouseDown(with:event) }
        else { hud.mouseUp(with:event) }
        if type != .leftMouseUp { XCTAssertNil(app.settingsPageSection) }
      }
      XCTAssertEqual(app.settingsPageSection,.hud)
      XCTAssertFalse(app.pages.showingSettingsList)
      app.settings()
      XCTAssertTrue(app.pages.showingSettingsList)
      XCTAssertEqual(app.pages.settingsListFocus,"hud")
      XCTAssertEqual((window.firstResponder as? NSView)?.identifier?.rawValue,"ready.settings.hud")
      XCTAssertTrue(app.pages.handleController(.activate))
      XCTAssertEqual(app.settingsPageSection,.hud)
    }
  }

  @MainActor func testChangingCategoryKeepsMountedHeaderAndScrolledSidebar() throws {
    try withSettingsWindow { app,window in
      app.pages.projectionViewport = CGSize(width:900,height:410)
      app.showSettingsList(focusing:.hud)
      let surface = try XCTUnwrap(app.pages.displaySurface)
      let header = try XCTUnwrap(surface.subviews.first { $0.identifier?.rawValue == "ready.settings.navigation" })
      let sidebar = try XCTUnwrap(header.subviews.first { $0.identifier?.rawValue == "ready.settings.list" } as? NSScrollView)
      let list = try XCTUnwrap(sidebar.documentView)
      let row = try XCTUnwrap(list.subviews.first { $0.identifier?.rawValue == "ready.settings.hud" })
      let top = sidebar.contentView.bounds.minY
      XCTAssertGreaterThan(top,0)
      let origin = row.convert(row.bounds,to:surface)
      let initial = try XCTUnwrap(surface.subviews.first { $0.identifier?.rawValue == "ready.page.scroll" })
      var updates = 0
      app.pages.onDisplayProjectionChanged = { updates += 1 }
      XCTAssertTrue(app.pages.handleController(.activate))
      XCTAssertEqual(updates,1)
      XCTAssertTrue(surface === app.pages.displaySurface)
      XCTAssertTrue(header.superview === surface && sidebar.superview === header && row.superview === list)
      XCTAssertEqual(sidebar.contentView.bounds.minY,top,accuracy:0.1)
      XCTAssertEqual(row.convert(row.bounds,to:surface),origin)
      XCTAssertNil(initial.superview)
      let detail = try XCTUnwrap(app.pages.displayDocument)
      XCTAssertNotNil(detail.window)
      XCTAssertTrue(app.pages.selectSettingsTab("hud"))
      XCTAssertTrue(detail === app.pages.displayDocument)
      XCTAssertEqual(updates,1)
      app.settings()
      XCTAssertEqual(updates,2)
      XCTAssertTrue(surface === app.pages.displaySurface)
      XCTAssertTrue(window.firstResponder === row)
      XCTAssertTrue(app.pages.showingSettingsList)
      XCTAssertEqual(row.convert(row.bounds,to:surface),origin)
      XCTAssertNil(detail.window)
      XCTAssertFalse(surface.subviews.contains { $0.identifier?.rawValue == "ready.settings.outgoing" })
      XCTAssertTrue(app.pages.backFromSettings())
      XCTAssertNil(surface.superview)
      XCTAssertEqual(app.canvas.section,.library)
    }
  }

  @MainActor func testDetailBlurOnlyAffectsTheTwoViewportsAndCanBeInterrupted() throws {
    let host = NSView(frame:CGRect(x:0,y:0,width:900,height:600))
    host.wantsLayer = true
    let sidebar = NSView(frame:CGRect(x:0,y:84,width:238,height:480))
    sidebar.wantsLayer = true
    host.addSubview(sidebar)
    let change = SettingsDetailTransition()
    func pane() -> NSScrollView {
      let pane = NSScrollView(frame:CGRect(x:280,y:84,width:525,height:480))
      pane.wantsLayer = true
      host.addSubview(pane)
      return pane
    }
    let previous = pane(), current = pane()
    change.replace(previous,with:current,animated:true)
    for (view,entering) in [(previous,false),(current,true)] {
      let layer = try XCTUnwrap(view.layer)
      let animation = try XCTUnwrap(layer.animation(forKey:"Ready.settings.detail") as? CAAnimationGroup)
      XCTAssertEqual(animation.duration,SettingsDetailTransition.duration)
      let effects = try XCTUnwrap(animation.animations as? [CABasicAnimation])
      XCTAssertEqual(effects.compactMap(\.keyPath),["opacity","filters.detailBlur.inputRadius"])
      let start = try XCTUnwrap((effects[1].fromValue as? NSNumber)?.doubleValue)
      let end = try XCTUnwrap((effects[1].toValue as? NSNumber)?.doubleValue)
      XCTAssertEqual(start > end,entering)
      XCTAssertGreaterThan(max(start,end),0)
    }
    XCTAssertNil(sidebar.layer?.animation(forKey:"Ready.settings.detail"))
    XCTAssertNil(host.layer?.animation(forKey:"Ready.settings.detail"))
    let newest = pane()
    change.replace(current,with:newest,animated:true)
    XCTAssertEqual(host.subviews.count,3)
    XCTAssertTrue(host.subviews.last === newest)
    change.finish()
    XCTAssertEqual(host.subviews.count,2)
    XCTAssertNil(newest.layer?.filters)
    XCTAssertNil(newest.layer?.animation(forKey:"Ready.settings.detail"))
    XCTAssertEqual(newest.layer?.opacity,1)
    let immediate = pane()
    change.replace(newest,with:immediate,animated:false)
    XCTAssertNil(newest.superview)
    XCTAssertNil(immediate.layer?.filters)
    XCTAssertNil(immediate.layer?.animation(forKey:"Ready.settings.detail"))
  }

  func testVolumeCapacityAndMemoryUseTheCorrectUnits() throws {
    typealias Volume = SettingsSystemInfo.Volume
    XCTAssertNil(Volume(name:"",capacity:0,available:0))
    XCTAssertNil(Volume(name:"",capacity:10,available:-1))
    XCTAssertEqual(Volume(name:"",capacity:10,available:12)?.used,0)
    XCTAssertEqual(Volume(name:"",capacity:10,available:0)?.used,1)
    XCTAssertEqual(Volume(name:"",capacity:10,available:4)?.used,0.6)
    let machine = Self.computer()
    let memory = try XCTUnwrap(machine.details.first { $0.0 == "Memoria unificata" })
    XCTAssertTrue(memory.1.hasPrefix("16"))
    XCTAssertTrue(machine.volumes[4].space.contains("100"))
    XCTAssertFalse(machine.loading)
  }

  @MainActor func testSummaryScrollsIndependentlyAndDoesNotTriggerASelection() throws {
    try withSettingsWindow { app,window in
      let ready = expectation(description:"inventory updated")
      ready.assertForOverFulfill = false
      app.pages.onDisplayProjectionChanged = { [weak app] in
        if MainActor.assumeIsolated({ app?.pages.displayedSummary?.title }) == "Test Mac" { ready.fulfill() }
      }
      app.showSettingsList(focusing:.hud)
      XCTAssertTrue(app.pages.showingSettingsList)
      let initial = try XCTUnwrap(app.pages.displayedSummary)
      XCTAssertTrue(initial.elements.contains { $0.title == "CPU" })
      wait(for:[ready],timeout:3)
      let surface = try XCTUnwrap(app.pages.displaySurface)
      let scroll = try XCTUnwrap(surface.subviews.first { $0.identifier?.rawValue == "ready.page.scroll" } as? NSScrollView)
      let sidebar = try XCTUnwrap(surface.subviews.first { $0.identifier?.rawValue == "ready.settings.navigation" })
      let list = try XCTUnwrap(sidebar.subviews.first { $0.identifier?.rawValue == "ready.settings.list" })
      let before = list.frame
      let info = try XCTUnwrap(app.pages.displayedSummary)
      XCTAssertTrue(info.elements.allSatisfy { $0.role == "label" || $0.role == "panel" })
      XCTAssertEqual(info.elements.filter { $0.title == "GPU esterna" }.count,2)
      XCTAssertTrue(info.elements.contains { $0.title == "Drive 11" })
      XCTAssertGreaterThan(info.height,scroll.contentSize.height)
      let focus = window.firstResponder
      XCTAssertTrue(app.pages.handleController(.move(.right)))
      XCTAssertGreaterThan(scroll.contentView.bounds.minY,0)
      XCTAssertTrue(window.firstResponder === focus)
      XCTAssertEqual(list.frame,before)
      XCTAssertTrue(app.pages.handleController(.move(.left)))
      XCTAssertEqual(scroll.contentView.bounds.minY,0,accuracy:1)
      XCTAssertEqual(app.pages.settingsListFocus,"hud")
      XCTAssertTrue(app.pages.handleController(.activate))
      app.pages.layoutCurrentNow()
      XCTAssertNil(app.pages.displayedSummary)
      XCTAssertEqual(app.settingsPageSection,.hud)
      let next = try XCTUnwrap(app.pages.displaySurface)
      let header = try XCTUnwrap(next.subviews.first { $0.identifier?.rawValue == "ready.settings.navigation" })
      let rail = try XCTUnwrap(header.subviews.first { $0.identifier?.rawValue == "ready.settings.sidebar" })
      XCTAssertEqual(rail.frame,before)
      app.settings()
      XCTAssertEqual(app.pages.displayedSummary?.title,"Test Mac")
      XCTAssertEqual(app.pages.settingsListFocus,"hud")
    }
  }

  @MainActor func testCategoryDoesNotRepeatHeadingButNestedDialogKeepsItsTitle() throws {
    try withSettingsWindow { app,_ in
      app.beginSettingsSection(.storage)
      let first = NSView(frame:CGRect(x:0,y:0,width:400,height:120))
      app.pages.present(title:"Storage title",message:"Storage introduction",content:first,
        actions:[.init("Add",role:.primary)]) { _ in }
      app.pages.layoutCurrentNow()
      let display = DisplayPageControls()
      display.select(app.pages.displayDocument,title:"",message:"")
      let panel = try XCTUnwrap(display.capture())
      XCTAssertFalse(panel.elements.contains { $0.title == "Storage title" || $0.title == "Storage introduction" })
      XCTAssertLessThan(first.frame.minY,10)
      app.pages.present(title:"Confirm",message:"Important warning",content:nil,
        actions:[.init("Cancel",role:.cancel)]) { _ in }
      app.pages.layoutCurrentNow()
      display.select(app.pages.displayDocument,title:"",message:"")
      let confirmation = try XCTUnwrap(display.capture())
      XCTAssertTrue(confirmation.elements.contains { $0.title == "Confirm" })
      XCTAssertTrue(confirmation.elements.contains { $0.title == "Important warning" })
    }
  }

  @MainActor func testSlowReadCannotReplaceAnOpenCategory() throws {
    try withSettingsWindow { app,_ in
      let started = expectation(description:"read started")
      let end = expectation(description:"background work finished")
      let release = DispatchSemaphore(value:0)
      app.pages.systemInfoReader = {
        started.fulfill()
        _ = release.wait(timeout:.now()+2)
        end.fulfill()
        return Self.computer(model:"Late result")
      }
      app.settings()
      wait(for:[started],timeout:2)
      XCTAssertTrue(app.pages.selectSettingsTab("overview"))
      release.signal()
      wait(for:[end],timeout:2)
      XCTAssertNil(app.pages.displayedSummary)
      XCTAssertEqual(app.settingsPageSection,.overview)
      XCTAssertNotNil(app.displayPreferencesView)
    }
  }

  @MainActor func testListProjectionOmitsPreviousDetailAndPreferences() throws {
    try withSettingsWindow { app,_ in
      app.showSettingsList(focusing:.performance)
      let display = try DisplayLibraryState(canvas:app.canvas)
      defer { display.close() }
      display.settingsListFocus = { app.pages.settingsListFocus }
      display.settingsSummary = { app.pages.displayedSummary }
      display.preferencesView = { XCTFail("The index must not construct General"); return nil }
      display.pageDocument = { XCTFail("The index must not capture a detail"); return (nil,nil) }
      try display.write(page:"settings-list",activeGame:"")
      let model = try XCTUnwrap(JSONSerialization.jsonObject(with:Data(contentsOf:display.model)) as? [String:Any])
      XCTAssertEqual(model["settingsListFocus"] as? String,"performance")
      XCTAssertEqual(model["settingsTab"] as? String,"")
      XCTAssertNil(model["preferences"])
      XCTAssertNil(model["nativePage"])
      let summary = try XCTUnwrap(model["settingsSummary"] as? [String:Any])
      let elements = try XCTUnwrap(summary["elements"] as? [[String:Any]])
      XCTAssertTrue(elements.contains { $0["title"] as? String == "SoC" })
      XCTAssertFalse(elements.contains { $0["role"] as? String == "button" })
      XCTAssertEqual(model["nativePageCoversContent"] as? Bool,false)
      let tabs = try XCTUnwrap(model["settingsTabs"] as? [[String:Any]])
      XCTAssertEqual(tabs.compactMap { $0["id"] as? String },SettingsPageSection.allCases.map(\.rawValue))
    }
  }

  @MainActor func testCloseButtonAndBackLeaveARootDetailOnlyOnce() throws {
    try withSettingsWindow { app,_ in
      for useButton in [false,true] {
        app.beginSettingsSection(.interface)
        var cancelled = 0
        app.pages.present(title:"",message:"",content:nil,actions:[.init("Close",role:.cancel)]) { index in
          XCTAssertEqual(index,0)
          cancelled += 1
        }
        app.pages.layoutCurrentNow()
        if useButton {
          let document = try XCTUnwrap(app.pages.displayDocument)
          let close = try XCTUnwrap(document.subviews.compactMap { $0 as? NSButton }.first { $0.title == "Close" })
          close.performClick(nil)
        } else {
          XCTAssertTrue(app.pages.backFromSettings())
        }
        XCTAssertEqual(cancelled,1)
        XCTAssertFalse(app.pages.isPresenting)
        XCTAssertEqual(app.canvas.section,.library)
      }
    }
  }

  @MainActor func testSettingsOpenedFromAnotherPageKeepsItsOwnBackAction() throws {
    try withSettingsWindow { app,_ in
      var returned = false
      app.beginSettingsSection(.controllers,onBack:{ returned = true })
      app.pages.present(title:"",message:"",content:NSView(),actions:[]) { _ in }
      XCTAssertTrue(app.pages.backFromSettings())
      XCTAssertTrue(returned)
      XCTAssertFalse(app.pages.showingSettingsList)
    }
  }

  @MainActor func testCustomDropdownScrollingAndListReplacement() throws {
    _ = NSApplication.shared
    let window = ReadyWindow(contentRect: NSRect(x: 0, y: 0, width: 390, height: 240),
                             styleMask: [.borderless], backing: .buffered, defer: false)
    let host = try XCTUnwrap(window.contentView)
    let menu = SettingsDropdown()
    menu.frame = NSRect(x: 240, y: 14, width: 140, height: 32)
    host.addSubview(menu)
    for value in 0..<18 { menu.addOption("Voce \(value)", value: value) }
    var selected = [Int]()
    menu.onSelect = { selected.append($0) }
    func open() throws -> MetalDropdownOverlay {
      let face = try XCTUnwrap(menu.focusableControl as? ReadyActionView)
      face.activate()
      return try XCTUnwrap(host.subviews.compactMap { $0 as? MetalDropdownOverlay }.first)
    }
    menu.selectedIndex = 99
    let overlay = try open()
    XCTAssertTrue(overlay.handleController(.move(.up)))
    let body = try XCTUnwrap(overlay.subviews.first)
    XCTAssertTrue(overlay.bounds.contains(body.frame))
    let scroll = try XCTUnwrap(body.subviews.compactMap { $0 as? NSScrollView }.first)
    XCTAssertFalse(scroll.hasVerticalScroller)
    XCTAssertGreaterThan(scroll.contentView.bounds.minY, 0)
    XCTAssertTrue(overlay.handleController(.activate))
    XCTAssertEqual(menu.selectedValue as? Int, 17)
    XCTAssertEqual(selected, [17])
    let previous = try open()
    menu.removeAllItems()
    menu.addOption("Nuovo", value: 42)
    XCTAssertNil(previous.superview)
    XCTAssertTrue(previous.handleController(.activate))
    XCTAssertEqual(selected, [17])
    let final = try open()
    XCTAssertTrue(final.handleController(.cancel))
    XCTAssertNil(final.superview)
    XCTAssertEqual(menu.selectedValue as? Int, 42)
    XCTAssertEqual(selected, [17])
  }

  func testSettingsTabsKeepBackActionAndExportFixtures() async throws {
    try await MainActor.run {
      _ = NSApplication.shared
      let window = ReadyWindow(
        contentRect: NSRect(x: 0, y: 0, width: 1240, height: 760),
        styleMask: [.borderless], backing: .buffered, defer: false)
      let host = try XCTUnwrap(window.contentView)
      let presenter = ReadyPagePresenter(window: { window }, host: { host })
      let sections = SettingsPageSection.allCases
      var path: [SettingsPageSection] = []
      var returned = false

      @MainActor func show(
        _ section: SettingsPageSection, layout: PerformanceOverlaySettings.Layout = .column
      ) {
        path.append(section)
        let (content, message) = fixture(for: section, layout: layout)
        presenter.configureNavigation(
          title: "",
          tabs: sections.map { entry in
            ReadyPageTab(
              id: entry.rawValue, title: entry.title,
              action: { MainActor.assumeIsolated { show(entry) } })
          }, selected: section.rawValue, onBack: { returned = true }, settings: true)
        presenter.present(
          title: section.title, message: message,
          content: content, actions: []
        ) { _ in }
        presenter.layoutCurrentNow()
      }

      show(.overview)
      for width: CGFloat in [560, 900, 1240] {
        window.setContentSize(NSSize(width: width, height: 620))
        presenter.layoutCurrentNow()
        let surface = try XCTUnwrap(presenter.displaySurface)
        let navigation = try XCTUnwrap(surface.subviews.first {
          $0.identifier?.rawValue == "ready.settings.navigation"
        })
        let sidebar = try XCTUnwrap(navigation.subviews.first {
          $0.identifier?.rawValue == "ready.settings.sidebar"
        })
        let details = try XCTUnwrap(surface.subviews.first {
          $0.identifier?.rawValue == "ready.page.scroll"
        })
        XCTAssertEqual(surface.frame.width, host.bounds.width)
        XCTAssertLessThan(sidebar.frame.maxX, details.frame.minX)
        XCTAssertEqual(sidebar.frame.minY, details.frame.minY)
        XCTAssertGreaterThan(details.frame.width, sidebar.frame.width)
        XCTAssertLessThanOrEqual(details.frame.maxX, surface.bounds.maxX)
      }
      window.setContentSize(NSSize(width: 1240, height: 760))
      presenter.layoutCurrentNow()
      if let directory = ProcessInfo.processInfo.environment["READY_SETTINGS_PREVIEW"] {
        let root = URL(fileURLWithPath: directory, isDirectory: true)
        @MainActor func export(_ name: String, title: String) throws {
          let surface = try XCTUnwrap(presenter.displaySurface)
          let bitmap = try XCTUnwrap(surface.bitmapImageRepForCachingDisplay(in: surface.bounds))
          surface.cacheDisplay(in: surface.bounds, to: bitmap)
          let png = try XCTUnwrap(bitmap.representation(using: .png, properties: [:]))
          try png.write(to: root.appendingPathComponent("mac-\(name).png"))
          let projection = DisplayPageControls()
          projection.select(
            presenter.displayDocument, title: title,
            message: presenter.displayContent.message, background: presenter.displayBackground)
          let model = try XCTUnwrap(projection.capture())
          try JSONEncoder().encode(model).write(
            to: root.appendingPathComponent("page-\(name).json"))
        }
        for section in sections {
          XCTAssertTrue(presenter.selectSettingsTab(section.rawValue))
          try export(section.rawValue, title: section.title)
        }
        show(.hud, layout: .row)
        try export("hud-row", title: SettingsPageSection.hud.title)
        show(.overview)
      }
      XCTAssertTrue(presenter.moveSettingsTab(-1))
      XCTAssertEqual(path.last, .privacy)
      XCTAssertTrue(presenter.moveSettingsTab(1))
      XCTAssertEqual(path.last, .overview)
      XCTAssertTrue(presenter.selectSettingsTab("storage"))
      XCTAssertEqual(path.last, .storage)
      XCTAssertFalse(presenter.selectSettingsTab("missing"))
      window.setContentSize(NSSize(width: 900, height: 620))
      XCTAssertTrue(presenter.selectSettingsTab("display"))
      XCTAssertEqual(path.last, .display)
      let projection = DisplayPageControls()
      @MainActor func currentPage() throws -> DisplayPageProjection {
        projection.select(presenter.displayDocument, title: "", message: "")
        return try XCTUnwrap(projection.capture())
      }
      XCTAssertTrue(presenter.selectSettingsTab("network"))
      XCTAssertEqual(path.last, .network)
      let network = try currentPage()
      XCTAssertTrue(network.elements.contains { $0.role == "menu" && $0.options.first?.title == "Automatica" })

      XCTAssertTrue(presenter.selectSettingsTab("overview"))
      let general = try currentPage()
      XCTAssertTrue(general.elements.contains { $0.title == "Lingua" })
      XCTAssertTrue(general.elements.contains { $0.title == "Metti in pausa i download durante il gioco" })
      XCTAssertFalse(general.elements.contains { $0.title.contains("Profilo") || $0.title.contains("Motore") })

      XCTAssertTrue(presenter.selectSettingsTab("display"))
      let display = try currentPage()
      XCTAssertTrue(display.elements.contains { $0.options.contains { $0.title == "2560×1440 @ 144 Hz" } })
      XCTAssertTrue(display.elements.contains { $0.options.contains { $0.title == "PyroWave" } })
      XCTAssertTrue(display.elements.contains { $0.options.contains { $0.title == "FIFO · VSync" } })
      XCTAssertFalse(display.elements.contains { $0.options.map(\.title) == ["Spenta", "Attiva", "Ultra"] })

      XCTAssertTrue(presenter.moveSettingsTab(1))
      XCTAssertEqual(path.last, .interface)
      let appearance = try currentPage()
      for choice in ReadySizePreset.allCases {
        XCTAssertTrue(appearance.elements.contains { $0.role == "button" && $0.title.hasPrefix(choice.title + " · ") })
      }
      for color in ReadyTheme.allCases {
        XCTAssertTrue(appearance.elements.contains { $0.role == "button" && $0.title == color.title })
      }
      XCTAssertTrue(presenter.moveSettingsTab(1))
      XCTAssertEqual(path.last, .performance)
      let performance = try currentPage()
      XCTAssertTrue(performance.elements.contains { $0.options.map(\.title) == ["Spenta", "Attiva", "Ultra"] })
      XCTAssertTrue(performance.elements.contains { $0.title == "Rinomina" })
      XCTAssertFalse(performance.elements.contains { $0.options.contains { $0.title == "PyroWave" } })

      XCTAssertTrue(presenter.moveSettingsTab(1))
      XCTAssertEqual(path.last, .hud)
      XCTAssertFalse(try currentPage().elements.contains { $0.title.contains("PyroWave") })
      window.makeFirstResponder(host)
      var firstSelector: PerformancePickerButton?
      for _ in 0..<16 {
        XCTAssertTrue(presenter.handleController(.move(.down)))
        if let button = window.firstResponder as? PerformancePickerButton,
          button.identifier?.rawValue.hasPrefix("performance.picker.menu.") == true
        {
          firstSelector = button
          break
        }
      }
      let selector = try XCTUnwrap(firstSelector)
      XCTAssertTrue(presenter.handleController(.activate))
      XCTAssertTrue(selector.menuExpanded)
      XCTAssertTrue(presenter.handleController(.cancel))
      XCTAssertFalse(selector.menuExpanded)
      XCTAssertEqual(presenter.displayContent.title, SettingsPageSection.hud.title)
      XCTAssertTrue(presenter.selectSettingsTab("storage"))

      presenter.present(
        title: "Aggiornamenti Epic Games", message: "Aggiornamenti della libreria",
        content: nil, actions: [.init("Indietro", role: .cancel)]
      ) { index in
        if index == 0 { MainActor.assumeIsolated { show(.storage) } }
      }
      XCTAssertTrue(presenter.backFromSettings())
      XCTAssertEqual(presenter.displayContent.title, SettingsPageSection.storage.title)
      XCTAssertFalse(returned)
      XCTAssertTrue(presenter.backFromSettings())
      XCTAssertTrue(returned)
      XCTAssertFalse(presenter.isPresenting)
    }
  }
  @MainActor private func fixture(
    for section: SettingsPageSection,
    layout: PerformanceOverlaySettings.Layout
  ) -> (NSView, String) {
    switch section {
    case .hud:
      var settings = PerformanceOverlaySettings()
      settings.layout = layout
      settings.sensors = [
        "fps", "frametime", "gpu.load", "gpu.temperature", "system.cpu", "system.memory",
      ]
      let customize = PerformanceCustomizeView(settings: settings, showsStreamControls: false)
      var snapshot = PerformanceSnapshot()
      snapshot.values = [
        "fps": 120, "frametime": 8.33, "gpu.load": 85, "gpu.temperature": 61, "system.cpu": 25,
        "system.memory": 12,
      ]
      snapshot.systemChannels = ["system.cpu", "system.memory"]
      let profile = GPUCounterProfile(wire: "v1 4318 7687 nvidia-620.85.02 16017685339761919 0")
      snapshot.gpuVendor = profile?.vendor ?? 0
      snapshot.gpuDevice = profile?.device ?? 0
      snapshot.gpuDriver = profile?.driver ?? ""
      snapshot.gpuProfile = profile
      customize.refreshChannels(snapshot, force: true)
      return (
        ReadyHUDSettingsView(recordingEnabled: false, customize: customize),
        "Scegli quali contatori mostrare durante il gioco e personalizza il loro aspetto."
      )
    case .overview:
      return (ReadyPreferencesView(downloadsEnabled: false), "")
    case .network:
      return (WineNetworkSettingsView(service: .shared), "")
    case .recording:
      return (RecordingSettingsView(permissions: ReadySystemPermissions(), defaults: UserDefaults(suiteName: "ready-settings-fixture")!), "")
    case .performance:
      return (ReadyPerformanceSettingsView(tuning: GPUTuningView(place: .settings, store: GPUTuningStore())), "")
    case .interface:
      return (InterfaceSettingsView(theme:.blue,chooseScale:{ _ in },chooseTheme:{ _ in true }), "")
    case .display:
      let inventory = DisplayOutputInventory(
        connector: "DP-1", mode: "2560×1440 @ 144 Hz",
        modes: ["2560×1440 @ 144 Hz", "2560×1440 @ 60 Hz", "1920×1080 @ 60 Hz"],
        connectors: ["DP-1", "HDMI-A-1"])
      let configuration = DisplayOutputConfiguration(connector: "DP-1", mode: inventory.mode)
      let view = DisplayOutputSettingsView(
        devices: [], inventory: inventory, configuration: configuration)
      return (view, "Scegli la GPU esterna, l’uscita video e la risoluzione di Ready.")
    default:
      return (FixtureContent(), "Impostazioni di esempio per la verifica offline.")
    }
  }

}

@MainActor
private final class FixtureContent: NSView {
  private let heading = NSTextField(labelWithString: "Configurazione")
  private let dropdown = SettingsDropdown()
  private let toggle = MetalToggleSwitch(isOn: true)

  init() {
    super.init(frame: NSRect(x: 0, y: 0, width: 680, height: 160))
    heading.font = .systemFont(ofSize: 16, weight: .semibold)
    heading.textColor = .white
    dropdown.addOption("Automatica", value: 0)
    dropdown.addOption("Personalizzata", value: 1)
    addSubview(heading)
    addSubview(dropdown)
    addSubview(toggle)
  }

  required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }
  override var isFlipped: Bool { true }
  override func layout() {
    super.layout()
    heading.frame = NSRect(x: 0, y: 20, width: 160, height: 25)
    dropdown.frame = NSRect(x: 0, y: 54, width: 220, height: 30)
    toggle.frame = NSRect(x: 0, y: 106, width: 46, height: 26)
  }
}

// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore
import Metal
import XCTest

@testable import ReadyLauncher

final class LibraryTabsTests: XCTestCase {
  @MainActor func testEveryLanguageKeepsHoverAndIndicatorOnTheLabel() throws {
    _ = NSApplication.shared
    for language in ReadyLanguage.allCases {
      for width: CGFloat in [900, 1024, 1240, 1440, 1920, 2560] {
        let header = LibraryTabs(width:width, titles:["Home","Sfoglia","Social"].map { Localization.text($0,in:language) })
        XCTAssertEqual(header.tabs.map(\.section),[.home,.browse,.social])
        let home = header.tabs[0], browse = header.tabs[1], social = header.tabs[2]
        XCTAssertLessThan(home.target.maxX,browse.target.minX)
        XCTAssertLessThan(browse.target.maxX,social.target.minX)
        XCTAssertEqual(browse.target.minX - home.target.maxX,social.target.minX - browse.target.maxX,accuracy:0.01)
        let gap = (home.target.maxX + browse.target.minX) / 2
        XCTAssertTrue(header.containsPointer(CGPoint(x:gap,y:40),hits:[]))
        XCTAssertFalse(header.containsPointer(CGPoint(x:gap,y:75),hits:[]))
        // The widget keeps its longest title and the source picker beside
        // the widest count.
        let right = HeaderTools(width:width,playback:true).playerRight
        let player = try XCTUnwrap(MediaWidgetLayout(right:right,available:right - round(width*0.048) - LibraryTabs.room,
                                                     title:.greatestFiniteMagnitude,picker:true))
        XCTAssertLessThan(header.badge(count:100).maxX + 8, player.frame.minX, "\(language) at \(width)")
        XCTAssertLessThanOrEqual(header.badge(count:100).maxX, social.target.maxX - header.padding + ReadySocialBadge.room)
        for tab in header.tabs {
          let area = tab.target
          XCTAssertEqual(area.midY,40)
          XCTAssertEqual(tab.underline.midX,area.midX,accuracy:0.01)
          XCTAssertGreaterThan(tab.underline.minY,area.maxY)
          XCTAssertLessThanOrEqual(tab.underline.maxY,68)
          XCTAssertEqual(tab.underline.width,ceil(tab.active.size().width))
          for active in [false,true] {
            let frame = CGRect(origin:tab.origin(active:active), size:tab.label(active:active).size())
            XCTAssertTrue(area.contains(frame))
            XCTAssertEqual(frame.midX,area.midX,accuracy:0.01)
            XCTAssertEqual(frame.midY,area.midY,accuracy:0.01)
            XCTAssertGreaterThanOrEqual(frame.minX-area.minX,11.9)
            XCTAssertLessThan(frame.minX-area.minX,17)
          }
          XCTAssertEqual((tab.normal.attribute(.kern,at:0,effectiveRange:nil) as? NSNumber)?.doubleValue,0.45)
        }
      }
    }
  }

  @MainActor func testUnderlineRetargetsWithoutAnimatingLayoutOrReducedMotion() throws {
    _ = NSApplication.shared
    let layer = CALayer()
    layer.bounds = CGRect(x:0,y:0,width:1240,height:760)
    let marker = TabUnderline()
    let tabs = LibraryTabs(width:layer.bounds.width)
    func show(_ tab:HeaderTab, animate:Bool = true, progress:CGFloat = 1) {
      marker.present(tabs.indicator(for:tab),in:layer,progress:progress,animate:animate)
    }
    show(.home)
    XCTAssertNil(marker.layer.animationKeys())
    show(.browse)
    XCTAssertEqual(marker.layer.frame,tabs.indicator(for:.browse))
    for key in ["position.x","bounds.size.width"] {
      let motion = try XCTUnwrap(marker.layer.animation(forKey:key) as? CABasicAnimation)
      XCTAssertTrue((0.165...0.255).contains(motion.duration))
      XCTAssertNotEqual(motion.fromValue as? CGFloat, motion.toValue as? CGFloat)
    }
    show(.home)
    XCTAssertEqual(layer.sublayers?.count,1)
    XCTAssertEqual(marker.layer.frame,tabs.indicator(for:.home))
    show(.browse,animate:false)
    XCTAssertNil(marker.layer.animationKeys())
    layer.bounds.size.width = 900
    marker.present(LibraryTabs(width:900).indicator(for:.home),in:layer,progress:1,animate:true)
    XCTAssertNil(marker.layer.animationKeys())
    show(.home,progress:0)
    XCTAssertTrue(marker.layer.isHidden)
    marker.reset()
    XCTAssertNil(marker.layer.superlayer)
  }

  @MainActor func testCrossingGapsRetainsTheDestinationAndCanCancelTheReturn() async throws {
    _ = NSApplication.shared
    let layer = CALayer()
    layer.bounds = CGRect(x:0,y:0,width:1240,height:760)
    let marker = TabUnderline()
    let tabs = LibraryTabs(width:1240)
    let home = tabs.indicator(for:.home), browse = tabs.indicator(for:.browse)
    marker.present(home,in:layer,animate:true)
    marker.present(browse,in:layer,animate:true)
    marker.present(home,in:layer,animate:true,returning:true)
    XCTAssertEqual(marker.layer.frame,browse)
    let tool = CGRect(x:875,y:62,width:22,height:2.5)
    marker.present(tool,in:layer,animate:true)
    try await Task.sleep(nanoseconds:110_000_000)
    XCTAssertEqual(marker.layer.frame,tool)
    marker.present(home,in:layer,animate:true,returning:true)
    try await Task.sleep(nanoseconds:110_000_000)
    XCTAssertEqual(marker.layer.frame,home)
    marker.present(browse,in:layer,animate:true,returning:true)
    marker.reset()
    try await Task.sleep(nanoseconds:110_000_000)
    XCTAssertNil(marker.layer.superlayer)
  }

  @MainActor func testLeavingFocusFadesInPlaceAndDoesNotInterruptCrossingAGap() async throws {
    let layer = CALayer()
    layer.bounds = CGRect(x:0,y:0,width:1240,height:760)
    let marker = TabUnderline()
    let tabs = LibraryTabs(width:1240)
    marker.present(nil,in:layer,animate:true)
    XCTAssertNil(marker.layer.superlayer)
    marker.present(tabs.indicator(for:.home),in:layer,animate:true)
    marker.present(nil,in:layer,animate:true,returning:true)
    XCTAssertTrue(marker.crossingGap)
    marker.present(tabs.indicator(for:.browse),in:layer,animate:true)
    try await Task.sleep(nanoseconds:110_000_000)
    XCTAssertEqual(marker.layer.opacity,1)
    // Keep an explicit outer transaction. The offscreen layer has no
    // window server to retain animations once the transaction commits.
    CATransaction.begin()
    defer { CATransaction.commit() }
    marker.present(nil,in:layer,animate:true)
    XCTAssertEqual(marker.layer.opacity,0)
    XCTAssertNil(marker.layer.animation(forKey:"position.x"))
    XCTAssertNotNil(marker.layer.animation(forKey:"opacity"))
    marker.present(tabs.indicator(for:.home),in:layer,animate:true)
    XCTAssertEqual(marker.layer.opacity,1)
    XCTAssertEqual(marker.layer.frame,tabs.indicator(for:.home))
    marker.present(nil,in:layer,animate:false)
    XCTAssertNil(marker.layer.superlayer)
  }

  @MainActor func testFastRowChangeFadesInPlaceAndCancelsPendingReturn() throws {
    let parent = CALayer()
    parent.bounds = CGRect(x:0,y:0,width:1000,height:600)
    let marker = TabUnderline()
    let steam = CGRect(x:230,y:424,width:68,height:2.5)
    let epic = CGRect(x:650,y:424,width:130,height:2.5)
    let back = CGRect(x:380,y:578,width:82,height:2.5)
    CATransaction.begin()
    defer { CATransaction.commit() }
    marker.present(steam,in:parent,animate:true)
    marker.present(epic,in:parent,animate:true)
    XCTAssertNotNil(marker.layer.animation(forKey:"position.x"))
    marker.present(nil,in:parent,animate:true,returning:true)
    XCTAssertTrue(marker.crossingGap)
    marker.present(back,in:parent,animate:true)
    XCTAssertFalse(marker.crossingGap)
    XCTAssertEqual(marker.layer.frame,back)
    XCTAssertNil(marker.layer.animation(forKey:"position.x"))
    XCTAssertNil(marker.layer.animation(forKey:"position.y"))
    XCTAssertNil(marker.layer.animation(forKey:"bounds.size.width"))
    let position = try XCTUnwrap(marker.layer.animation(forKey:"position") as? CABasicAnimation)
    XCTAssertEqual(position.fromValue as? NSValue,position.toValue as? NSValue)
    let fade = try XCTUnwrap(marker.layer.animation(forKey:"opacity") as? CAKeyframeAnimation)
    XCTAssertEqual(fade.values as? [NSNumber],[1,0,0,1])
    XCTAssertEqual(position.duration,fade.duration/2,accuracy:0.001)
    marker.present(steam,in:parent,animate:false)
    XCTAssertNil(marker.layer.animationKeys())
    XCTAssertEqual(marker.layer.frame,steam)
  }

  @MainActor func testPointerCoversEveryTabAndNotTheGap() throws {
    _ = NSApplication.shared
    let rect = CGRect(x:0,y:0,width:900,height:620)
    let window = ReadyWindow(contentRect:rect,styleMask:.borderless,backing:.buffered,defer:true)
    window.isReleasedWhenClosed = false
    guard let device = MTLCreateSystemDefaultDevice() else { throw XCTSkip("No Metal device") }
    let desc = MTLTextureDescriptor.texture2DDescriptor(pixelFormat:.bgra8Unorm,width:900,height:620,mipmapped:false)
    desc.usage = [.renderTarget,.shaderRead]
    let target = try XCTUnwrap(device.makeTexture(descriptor:desc))
    let canvas = MetalCanvas(frame:rect,device:device,artworkCache:ArtworkCache(directory:nil,networkEnabled:false),
                             offscreenShellTarget:target)
    window.contentView = canvas
    defer { canvas.releaseGraphics();window.contentView=nil;window.close() }
    canvas.redraw()
    canvas.renderDisplayTick()
    let tabs = canvas.headerTabs.tabs
    func hover(_ point: CGPoint) throws {
      let event = try XCTUnwrap(NSEvent.mouseEvent(with:.mouseMoved,location:canvas.convert(point,to:nil),
        modifierFlags:[],timestamp:0,windowNumber:window.windowNumber,context:nil,eventNumber:1,clickCount:0,pressure:0))
      canvas.mouseMoved(with:event)
      canvas.renderDisplayTick()
    }
    XCTAssertNil(canvas.headerIndicatorFrame)
    let initial = canvas.chromeRasters
    for tab in tabs {
      try hover(.init(x:tab.target.midX,y:tab.target.midY))
      XCTAssertEqual(canvas.interactionSnapshot.hover,tab.section.id)
      XCTAssertTrue(canvas.shellFeedbackFrames.isEmpty)
      XCTAssertEqual(canvas.headerIndicatorFrame,tab.underline)
      XCTAssertEqual(canvas.libraryTab,.home)
    }
    try hover(.init(x:(tabs[0].target.maxX+tabs[1].target.minX)/2,y:40))
    XCTAssertNil(canvas.interactionSnapshot.hover)
    XCTAssertTrue(canvas.shellFeedbackFrames.isEmpty)
    XCTAssertNil(canvas.headerIndicatorFrame)
    for id in ["toolbar.record","nav.settings","toolbar.audio","toolbar.bluetooth","toolbar.wifi"] {
      let hit = try XCTUnwrap(canvas.interactionSnapshot.hits.first { $0.id == id })
      try hover(.init(x:hit.rect.midX,y:hit.rect.midY))
      let frame = try XCTUnwrap(canvas.headerIndicatorFrame)
      XCTAssertTrue(canvas.shellFeedbackFrames.isEmpty)
      XCTAssertEqual(frame.midX,hit.rect.midX,accuracy:0.1)
      XCTAssertEqual(frame.width,18, "a little shorter where the tools stand closer")
      XCTAssertGreaterThanOrEqual(frame.minY,hit.rect.maxY)
      XCTAssertEqual(canvas.libraryTab,.home)
    }
    // A panel that closes still has its blur over the tools and its icon on
    // the way. There, the line would look like a second, blurred icon.
    let wifi = try XCTUnwrap(canvas.interactionSnapshot.hits.first { $0.id == "toolbar.wifi" }).rect, stage = CALayer()
    canvas.lendHeader(to:stage)
    canvas.redraw()
    canvas.renderDisplayTick()
    XCTAssertEqual(canvas.interactionSnapshot.hover,"toolbar.wifi")
    XCTAssertNil(canvas.headerIndicatorFrame)
    try hover(.init(x:tabs[0].target.midX,y:40))
    XCTAssertEqual(canvas.headerIndicatorFrame,tabs[0].underline,"the tabs are not below it")
    try hover(.init(x:wifi.midX,y:wifi.midY))
    XCTAssertNil(canvas.headerIndicatorFrame)
    withExtendedLifetime(stage) { canvas.lendHeader(to:nil) }
    canvas.renderDisplayTick()
    XCTAssertEqual(try XCTUnwrap(canvas.headerIndicatorFrame).midX,wifi.midX,accuracy:0.1,"without another movement")
    XCTAssertTrue(window.makeFirstResponder(canvas))
    for (direction, expected) in [(ControllerNavigation.Direction.up, "nav.library"),(.right,"nav.browse"),
                                  (.right,"nav.friends"),(.right,"toolbar.record"),(.left,"nav.friends"),(.left,"nav.browse")] {
      XCTAssertTrue(canvas.handleHomeNavigation(.move(direction)))
      canvas.renderDisplayTick()
      XCTAssertEqual(canvas.interactionSnapshot.focus,expected)
      XCTAssertNil(canvas.interactionSnapshot.hover)
      let hit = try XCTUnwrap(canvas.interactionSnapshot.hits.first { $0.id == expected })
      XCTAssertEqual(canvas.headerIndicatorFrame,canvas.headerTabs.indicator(at:hit))
      XCTAssertTrue(canvas.shellFeedbackFrames.isEmpty)
      XCTAssertEqual(canvas.libraryTab,.home)
    }
    XCTAssertTrue(canvas.handleHomeNavigation(.move(.down)))
    canvas.renderDisplayTick()
    XCTAssertNil(canvas.headerIndicatorFrame)
    try hover(.init(x:tabs[1].target.midX,y:40))
    XCTAssertEqual(canvas.headerIndicatorFrame,tabs[1].underline)
    XCTAssertNil(canvas.interactionSnapshot.focus)
    XCTAssertEqual(canvas.chromeRasters,initial)
    try hover(.init(x:500,y:400))
    XCTAssertNil(canvas.headerIndicatorFrame)
    XCTAssertTrue(canvas.handleHomeNavigation(.nextStore))
    canvas.renderDisplayTick()
    XCTAssertEqual(canvas.libraryTab,.browse)
    XCTAssertNil(canvas.headerIndicatorFrame)
    XCTAssertTrue(canvas.handleHomeNavigation(.move(.up)))
    canvas.renderDisplayTick()
    XCTAssertEqual(canvas.headerIndicatorFrame,tabs[1].underline)
    var opened = 0
    canvas.onAction = { if case .steamAccount = $0 { opened += 1 } else { XCTFail("Not Social") } }
    XCTAssertTrue(canvas.handleHomeNavigation(.nextStore))
    XCTAssertEqual(opened,1)
    XCTAssertEqual(canvas.libraryTab,.browse)
    XCTAssertTrue(canvas.handleHomeNavigation(.previousStore))
    XCTAssertEqual(canvas.libraryTab,.home)
    XCTAssertTrue(canvas.handleHomeNavigation(.previousStore))
    XCTAssertEqual(opened,2)
    XCTAssertEqual(canvas.libraryTab,.home)
    canvas.externalLibraryActive = true
    XCTAssertNil(canvas.layer?.sublayers?.first { $0.name == "Ready.activeTab" })
  }
}

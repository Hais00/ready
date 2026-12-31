// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import Metal
import XCTest

@testable import ReadyLauncher

final class VerticalListFocusTests: XCTestCase {
  @MainActor private func withWindow(_ body:(ReadyWindow,NSView)throws -> Void) throws {
    _ = NSApplication.shared
    let window = ReadyWindow(contentRect:NSRect(x:0,y:0,width:900,height:620),
                             styleMask:.borderless,backing:.buffered,defer:false)
    window.isReleasedWhenClosed = false
    defer { window.close() }
    try body(window, XCTUnwrap(window.contentView))
  }

  @MainActor private func move(in window:ReadyWindow, to point:CGPoint, from view:NSView) throws {
    let p = view.convert(point,to:nil)
    let event = try XCTUnwrap(NSEvent.mouseEvent(with:.mouseMoved,location:p,modifierFlags:[],timestamp:0,
      windowNumber:window.windowNumber,context:nil,eventNumber:1,clickCount:0,pressure:0))
    window.sendEvent(event)
  }

  @MainActor func testSingleIndicatorFollowsSettingsFocusAndDoesNotActivateRows() throws {
    try withWindow { window,host in
      let presenter = ReadyPagePresenter(window:{window},host:{host})
      defer { _ = presenter.detachForSession() }
      var opened = [String]()
      let tabs = SettingsPageSection.allCases.map { section in
        ReadyPageTab(id:section.rawValue,title:section.title,action:{ opened.append(section.rawValue) })
      }
      presenter.configureNavigation(title:"",tabs:tabs,selected:nil,settings:true)
      presenter.present(title:"",message:"",content:nil,actions:[]) { _ in }
      presenter.layoutCurrentNow()
      host.layoutSubtreeIfNeeded()
      let surface = try XCTUnwrap(presenter.displaySurface)
      let header = try XCTUnwrap(surface.subviews.first { $0.identifier?.rawValue == "ready.settings.navigation" })
      let scroll = try XCTUnwrap(header.subviews.first { $0.identifier?.rawValue == "ready.settings.list" } as? NSScrollView)
      let document = try XCTUnwrap(scroll.documentView)
      let rows = document.subviews.compactMap { $0 as? ReadySettingsTabButton }
      XCTAssertEqual(window.listFocus.row,rows[0].frame)
      let bar = try XCTUnwrap(document.layer?.sublayers?.first { $0.name == "Ready.list.bar" })
      let wash = try XCTUnwrap(document.layer?.sublayers?.first { $0.name == "Ready.list.wash" } as? CAGradientLayer)
      XCTAssertEqual(bar.bounds.width,3)
      XCTAssertLessThan(wash.frame.width,rows[0].bounds.width*0.7)
      XCTAssertEqual(wash.frame.minX-bar.frame.maxX,4,accuracy:0.01)
      XCTAssertNil(document.layer?.sublayers?.first { $0.name == "Ready.list.selection" })
      XCTAssertEqual(wash.startPoint.x,0)
      XCTAssertEqual(wash.endPoint.x,1)
      for i in [3,5,2,6] {
        let target = rows[i].frame
        try move(in:window,to:CGPoint(x:target.midX,y:target.midY),from:document)
        XCTAssertEqual(window.listFocus.row,target)
        XCTAssertEqual(document.convertFromLayer(bar.frame).midY,target.midY,accuracy:0.1)
        XCTAssertEqual(document.layer?.sublayers?.filter { $0.name == "Ready.list.bar" }.count,1)
      }
      XCTAssertTrue(presenter.handleController(.move(.down)))
      XCTAssertEqual(window.listFocus.row,rows[1].frame)
      let entry = try XCTUnwrap(NSEvent.enterExitEvent(with:.mouseEntered,
        location:rows[3].convert(CGPoint(x:20,y:12),to:nil),modifierFlags:[],timestamp:0,
        windowNumber:window.windowNumber,context:nil,eventNumber:1,trackingNumber:1,userData:nil))
      rows[3].mouseEntered(with:entry)
      XCTAssertEqual(window.listFocus.row,rows[3].frame)
      XCTAssertFalse(wash.isHidden)
      XCTAssertEqual(wash.frame.midY,bar.frame.midY,accuracy:0.01)
      XCTAssertTrue(opened.isEmpty)
      try move(in:window,to:CGPoint(x:5,y:5),from:host)
      XCTAssertNil(window.listFocus.row)
      XCTAssertNil(bar.superlayer)
      XCTAssertNil(wash.superlayer)
    }
  }

  @MainActor func testOnlyTheOpenCategoryFinishesTheHighlight() throws {
    try withWindow { window, host in
      let presenter = ReadyPagePresenter(window:{window},host:{host})
      defer { _ = presenter.detachForSession() }
      let tabs = SettingsPageSection.allCases.map { ReadyPageTab(id:$0.rawValue,title:$0.title,action:{}) }
      presenter.configureNavigation(title:"",tabs:tabs,selected:"storage",settings:true)
      presenter.present(title:"",message:"",content:NSView(),actions:[]) { _ in }
      presenter.layoutCurrentNow()
      host.layoutSubtreeIfNeeded()
      let surface = try XCTUnwrap(presenter.displaySurface)
      let header = try XCTUnwrap(surface.subviews.first { $0.identifier?.rawValue == "ready.settings.navigation" })
      let scroll = try XCTUnwrap(header.subviews.first { $0.identifier?.rawValue == "ready.settings.sidebar" } as? NSScrollView)
      let doc = try XCTUnwrap(scroll.documentView)
      let rows = doc.subviews.compactMap { $0 as? ReadySettingsTabButton }
      let fill = try XCTUnwrap(doc.layer?.sublayers?.first { $0.name == "Ready.list.selection" } as? CAGradientLayer)
      XCTAssertEqual(doc.convertFromLayer(fill.frame).midY,rows[2].frame.midY,accuracy:0.1)
      XCTAssertEqual(fill.frame.maxX,rows[2].frame.maxX,accuracy:0.1)
      let stops = try XCTUnwrap(fill.colors as? [CGColor])
      XCTAssertEqual(stops.first?.alpha,stops.last?.alpha)
      XCTAssertGreaterThan(stops.last?.alpha ?? 0,0.1)
      try move(in:window,to:CGPoint(x:18,y:rows[1].frame.midY),from:doc)
      let wash = try XCTUnwrap(doc.layer?.sublayers?.first { $0.name == "Ready.list.wash" })
      XCTAssertFalse(wash.isHidden)
      XCTAssertLessThan(wash.frame.width,rows[1].bounds.width*0.7)
      let bar = try XCTUnwrap(doc.layer?.sublayers?.first { $0.name == "Ready.list.bar" })
      XCTAssertEqual(wash.frame.minX-bar.frame.maxX,4,accuracy:0.01)
      XCTAssertEqual(fill.frame.minX,wash.frame.minX,accuracy:0.01)
      XCTAssertEqual(doc.convertFromLayer(fill.frame).midY,rows[2].frame.midY,accuracy:0.1)
      try move(in:window,to:CGPoint(x:18,y:rows[2].frame.midY),from:doc)
      XCTAssertTrue(wash.isHidden)
      try move(in:window,to:CGPoint(x:5,y:5),from:host)
      XCTAssertNotNil(fill.superlayer)
      XCTAssertTrue(rows[2].selected)
      presenter.projectionViewport = CGSize(width:1240,height:760)
      XCTAssertNil(fill.superlayer)
    }
  }

  @MainActor func testMenuPointingLeavesTheCommittedChoiceAlone() throws {
    try withWindow { window,host in
      let overlay = MetalDropdownOverlay(items:["One","Two","Three"],selectedIndex:1,
        anchorRect:NSRect(x:65,y:380,width:205,height:36),hostView:host)
      var values = [Int]()
      overlay.onSelect = { values.append($0) }
      overlay.present(in:host)
      host.layoutSubtreeIfNeeded()
      let card = try XCTUnwrap(overlay.subviews.first)
      let scroll = try XCTUnwrap(card.subviews.compactMap { $0 as? NSScrollView }.first)
      let document = try XCTUnwrap(scroll.documentView)
      let rows = document.subviews.compactMap { $0 as? MetalDropdownRowView }
      XCTAssertEqual(window.listFocus.row,rows[1].frame)
      try move(in:window,to:CGPoint(x:50,y:rows[0].frame.midY),from:document)
      XCTAssertTrue(rows[1].isItemSelected)
      XCTAssertEqual(window.listFocus.row,rows[0].frame)
      XCTAssertTrue(overlay.handleController(.move(.down)))
      XCTAssertEqual(window.listFocus.row,rows[2].frame)
      XCTAssertTrue(rows[1].isItemSelected)
      XCTAssertTrue(values.isEmpty)
      XCTAssertTrue(overlay.handleController(.activate))
      XCTAssertEqual(values,[2])
      XCTAssertNil(window.listFocus.row)
    }
  }

  @MainActor func testSystemChoicesKeepTheSamePixelsAndOnlyMoveTheIndicator() throws {
    func frame(_ highlight:ControlItem?) throws -> ControlFrame {
      let painter = try XCTUnwrap(ControlPopoverDrawing(height:224,highlight:highlight))
      painter.option("First",index:0,y:81,checked:true)
      painter.option("Second",index:1,y:131,checked:false)
      return try XCTUnwrap(painter.finish())
    }
    let first = try frame(.choice(0)), second = try frame(.choice(1))
    let before = try XCTUnwrap(first.image.dataProvider?.data)
    let after = try XCTUnwrap(second.image.dataProvider?.data)
    XCTAssertEqual(before as Data,after as Data)
    XCTAssertEqual(first.hit(CGPoint(x:48,y:100)),.choice(0))
    XCTAssertEqual(second.hit(CGPoint(x:48,y:150)),.choice(1))
  }

  @MainActor func testIndicatorGeometryAndCancellation() throws {
    let host = CALayer()
    host.bounds = CGRect(x:0,y:0,width:500,height:300)
    let marker = ReadyListIndicator()
    CATransaction.begin()
    defer { CATransaction.commit() }
    let row = CGRect(x:16,y:20,width:400,height:48)
    marker.show(row,in:host,animate:true)
    let bar = try XCTUnwrap(host.sublayers?.first { $0.name == "Ready.list.bar" })
    let wash = try XCTUnwrap(host.sublayers?.first { $0.name == "Ready.list.wash" })
    let expansion = try XCTUnwrap(wash.animation(forKey:"bounds.size.width") as? CABasicAnimation)
    XCTAssertEqual(wash.anchorPoint.x,0)
    XCTAssertLessThan(try XCTUnwrap(expansion.fromValue as? CGFloat),try XCTUnwrap(expansion.toValue as? CGFloat))
    marker.show(row.offsetBy(dx:0,dy:58),in:host,animate:true)
    let lineMove = try XCTUnwrap(bar.animation(forKey:"position.y") as? CABasicAnimation)
    let washMove = try XCTUnwrap(wash.animation(forKey:"position.y") as? CABasicAnimation)
    XCTAssertEqual(lineMove.duration,washMove.duration)
    XCTAssertEqual(washMove.duration,expansion.duration)
    XCTAssertEqual(lineMove.beginTime,washMove.beginTime)
    XCTAssertEqual(lineMove.fromValue as? CGFloat,washMove.fromValue as? CGFloat)
    XCTAssertEqual(lineMove.toValue as? CGFloat,washMove.toValue as? CGFloat)
    XCTAssertEqual(wash.frame.midY,bar.frame.midY)
    XCTAssertNil(wash.animation(forKey:"opacity"))
    XCTAssertEqual(wash.opacity,1)
    XCTAssertEqual(bar.frame.midY,row.midY+58)
    marker.show(row,in:host,animate:false)
    XCTAssertNil(wash.animationKeys())
    XCTAssertNil(bar.animationKeys())
    marker.clear()
    XCTAssertTrue(host.sublayers?.isEmpty ?? true)
  }

  @MainActor private final class Rows: NSObject, NSTableViewDataSource, NSTableViewDelegate {
    func numberOfRows(in tableView:NSTableView) -> Int { 8 }
    func tableView(_ tableView:NSTableView,shouldSelectRow index:Int) -> Bool { index != 0 }
  }

  @MainActor func testTableSkipsGroupHeadingsAndKeepsSelectionIndependentFromHover() throws {
    try withWindow { window,host in
      let source = Rows()
      let scroll = NSScrollView(frame:NSRect(x:120,y:150,width:360,height:160))
      let table = ReadyListTable()
      table.style = .plain
      table.intercellSpacing = .zero
      table.addTableColumn(NSTableColumn(identifier:.init("single")))
      table.headerView = nil
      table.rowHeight = 44
      table.delegate = source
      table.dataSource = source
      scroll.documentView = table
      host.addSubview(scroll)
      defer { table.dataSource = nil; table.delegate = nil; scroll.removeFromSuperview() }
      table.reloadData()
      host.layoutSubtreeIfNeeded()
      table.selectRowIndexes([1],byExtendingSelection:false)
      XCTAssertTrue(window.makeFirstResponder(table))
      XCTAssertEqual(window.listFocus.row,table.rect(ofRow:1))
      try move(in:window,to:CGPoint(x:40,y:table.rect(ofRow:2).midY),from:table)
      XCTAssertEqual(window.listFocus.row,table.rect(ofRow:2))
      XCTAssertEqual(table.selectedRow,1)
      try move(in:window,to:CGPoint(x:40,y:table.rect(ofRow:0).midY),from:table)
      XCTAssertNil(window.listFocus.row)
      XCTAssertEqual(table.selectedRow,1)
      table.selectRowIndexes([7],byExtendingSelection:false)
      table.scrollRowToVisible(7)
      XCTAssertEqual(window.listFocus.row,table.rect(ofRow:7))
      XCTAssertTrue(table.visibleRect.intersects(table.rect(ofRow:7)))
      scroll.removeFromSuperview()
      XCTAssertNil(window.listFocus.row)
      withExtendedLifetime(source) {}
    }
  }
}

// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import QuartzCore
import XCTest

@testable import ReadyLauncher

final class SceneTextTests: XCTestCase {
  /// The letter of a tile that grows, changed while a transaction is open.
  @MainActor private func grown(_ layer: CATextLayer) -> [String] {
    _ = NSApplication.shared
    let window = NSWindow(contentRect: CGRect(x: 0, y: 0, width: 300, height: 300), styleMask: .borderless,
                          backing: .buffered, defer: false)
    let view = NSView(frame: CGRect(x: 0, y: 0, width: 300, height: 300))
    view.wantsLayer = true
    window.contentView = view
    window.alphaValue = 0
    window.ignoresMouseEvents = true
    window.orderBack(nil)
    defer { window.orderOut(nil) }
    view.layer?.addSublayer(layer)
    for side in [128.0, 208.0] {
      view.layer?.opacity = side == 128 ? 0.9 : 1
      CATransaction.begin(); CATransaction.setDisableActions(true)
      LibraryScene.label(layer, text: "R", frame: CGRect(x: 0, y: 0, width: side, height: side), size: side * 0.31, scale: 2)
      CATransaction.commit()
      CATransaction.flush()
      RunLoop.current.run(until: Date(timeIntervalSinceNow: 0.05))
    }
    return layer.animationKeys() ?? []
  }

  @MainActor func testAGrowingLetterDoesNotShowItsOldPicture() {
    XCTAssertEqual(grown(CATextLayer()), ["contents"], "macOS no longer fades a plain text layer")
    XCTAssertEqual(grown(SceneText()), [])
  }

  func testOnlyTheTextLosesItsFade() {
    XCTAssertTrue(SceneText.defaultAction(forKey: "contents") is NSNull)
    XCTAssertEqual(SceneText.defaultAction(forKey: "opacity") == nil, CATextLayer.defaultAction(forKey: "opacity") == nil)
  }
}

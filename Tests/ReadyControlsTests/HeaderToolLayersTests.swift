// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import XCTest
@testable import ReadyLauncher

/// The header's icons are the same layers before, during and after a panel.
@MainActor final class HeaderToolLayersTests: XCTestCase {
  private func present(_ icons: HeaderToolLayers, in parent: CALayer, record: Bool = true, enabled: Bool = true, opacity: CGFloat = 1) {
    icons.present(HeaderTools(width: 1200, playback: false), bluetoothOff: false, record: record, recordEnabled: enabled, clock: "12:34",
                  in: parent, scale: 2, slide: 0, opacity: opacity) { $0 }
  }

  func testEachIconHasItsPlaceOnWholePixels() throws {
    let icons = HeaderToolLayers(), page = CALayer(), header = HeaderTools(width: 1200, playback: false)
    present(icons, in: page)
    XCTAssertTrue(icons.layer.superlayer === page)
    let parts = try XCTUnwrap(icons.layer.sublayers)
    XCTAssertEqual(parts.count, header.tools.count + 1, "and the clock")
    for part in parts {
      let place = part.convert(part.bounds, to: page), image = try XCTUnwrap(part.contents) as! CGImage
      XCTAssertEqual(place.minX * 2, (place.minX * 2).rounded())
      XCTAssertEqual(place.minY * 2, (place.minY * 2).rounded())
      XCTAssertEqual(CGFloat(image.width), place.width * 2)
      XCTAssertEqual(CGFloat(image.height), place.height * 2)
    }
    for tool in header.tools {
      let rect = header.frame(tool)
      XCTAssertEqual(parts.filter { $0.convert($0.bounds, to: page).insetBy(dx: 27, dy: 27).contains(CGPoint(x: rect.midX, y: rect.midY)) }.count, 1, tool.id)
    }
    // The button of a recording stands in the place of its icon.
    present(icons, in: page, record: false)
    XCTAssertEqual(icons.layer.sublayers?.count, header.tools.count)
  }

  func testAPanelTakesOneIconAndTheOthersComeBack() throws {
    let icons = HeaderToolLayers(), page = CALayer(), stage = CALayer()
    present(icons, in: page)
    let parts = try XCTUnwrap(icons.layer.sublayers), pictures = parts.map { $0.contents as AnyObject }
    icons.leave(with: .audio, animate: true, still: false)
    XCTAssertEqual(icons.taken, .audio)
    XCTAssertTrue(parts.allSatisfy { $0.opacity == 0 })
    XCTAssertEqual(parts.filter { $0.animation(forKey: "opacity") != nil }.count, parts.count - 1, "its own goes at once")
    // Over the blur of the panel these are still the same layers.
    present(icons, in: stage)
    XCTAssertTrue(icons.layer.superlayer === stage)
    icons.comeBack(animate: true, still: false)
    XCTAssertEqual(parts.filter { $0.opacity == 1 }.count, parts.count - 1, "its own is still on its way")
    icons.complete()
    XCTAssertTrue(parts.allSatisfy { $0.opacity == 1 })
    XCTAssertNil(icons.taken)
    present(icons, in: page)
    XCTAssertEqual(icons.layer.sublayers, parts)
    XCTAssertTrue(zip(parts, pictures).allSatisfy { $0.contents as AnyObject === $1 }, "nothing is drawn again")
  }
}

// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import Metal
import QuartzCore
import XCTest
@testable import ReadyLauncher

/// The recording button of the header: its red holds the time while it counts
/// down and while it records.
@MainActor final class RecordingTimerTests: XCTestCase {
  private let begin = 1_766_000_000.0
  private func at(_ seconds: Double) -> Date { Date(timeIntervalSince1970: begin + seconds) }

  func testTheSecondsBeforeAndTheTimeAfter() {
    let counting = RecordingIndicator(until: begin + 5)
    XCTAssertEqual([0, 0.5, 1, 2.2, 3.99, 4.5, 5, 7].map { counting.clock(at: at($0)) }, ["5", "5", "4", "3", "1", "1", "1", "1"])
    XCTAssertEqual(RecordingIndicator(busy: true, enabled: false, starting: true).clock(), "0:00")
    let running = RecordingIndicator(recording: true, since: begin)
    XCTAssertEqual([-1, 0, 0.99, 7, 59.5, 60, 754, 3599, 3600, 3753, 36_000].map { running.clock(at: at($0)) },
                   ["0:00", "0:00", "0:01", "0:07", "0:59", "1:00", "12:34", "59:59", "1:00:00", "1:02:33", "10:00:00"])
    for other in [RecordingIndicator(), RecordingIndicator(busy: true, enabled: false)] {
      XCTAssertNil(other.clock())
      XCTAssertNil(other.nextTick())
    }
    // The next look at it always finds something new, and never waits longer.
    for indicator in [counting, running] {
      for moment in stride(from: 0.0, to: 4, by: 0.13) {
        let wait = indicator.nextTick(at: at(moment))!
        XCTAssertGreaterThan(wait, 0)
        XCTAssertLessThanOrEqual(wait, 1.021)
        XCTAssertNotEqual(indicator.clock(at: at(moment)), indicator.clock(at: at(moment + wait)), "\(indicator) \(moment)")
      }
    }
  }

  func testTheRedCoversNothingElseInTheHeader() throws {
    for width in stride(from: CGFloat(340), through: 2560, by: 20) {
      for playback in [false, true] {
        let header = HeaderTools(width: width, playback: playback), tabs = LibraryTabs(width: width)
        guard header.tools.contains(.record) else { continue }
        for clock in ["5", "0:07", "59:59", "1:02:33", "10:00:00"] {
          let layout = RecordingTimerLayout(header, clock: clock), text = layout.place(layout.label(clock)), name = "\(width) \(playback) \(clock)"
          XCTAssertEqual(layout.text.width, text.width, accuracy: 0.7, name)
          XCTAssertTrue(layout.button.insetBy(dx: 5, dy: 0).contains(text), name)
          XCTAssertTrue(layout.target.contains(layout.button), name)
          XCTAssertLessThan(layout.button.maxX, header.frame(.settings).midX - 11, name)
          XCTAssertGreaterThanOrEqual(layout.button.minX, 0, name)
          if layout.wide {
            // The square is at its right, and stays where the glyph was.
            XCTAssertLessThan(text.maxX, layout.center.x - RecordingTimerLayout.square / 2 - 6, name)
            XCTAssertLessThanOrEqual(layout.room, RecordingTimerLayout.room + 1, name)
          }
          guard clock.count < 8 else { continue }
          if !header.stacked { XCTAssertGreaterThan(layout.button.minX, tabs.badge(count: 100).maxX, name) }
          if header.player, layout.wide || clock == "5" {
            let right = header.playerRight - layout.room
            XCTAssertLessThan(right, layout.button.minX - 12, name)
            XCTAssertNotNil(MediaWidgetLayout(right: right, available: right - (width * 0.048).rounded() - LibraryTabs.room, title: 500, picker: layout.wide), name)
          }
        }
      }
    }
    XCTAssertTrue(HeaderTools(width: 900, playback: false).holdsTimer)
    XCTAssertTrue(HeaderTools(width: 1240, playback: true).holdsTimer)
    XCTAssertFalse(HeaderTools(width: 900, playback: true).holdsTimer)
  }

  func testTheHeaderHandsItsGlyphOverAndTakesItBack() throws {
    _ = NSApplication.shared
    guard let device = MTLCreateSystemDefaultDevice() else { throw XCTSkip("No Metal device") }
    let frame = CGRect(x: 0, y: 0, width: 1240, height: 760)
    let window = ReadyWindow(contentRect: frame, styleMask: .borderless, backing: .buffered, defer: false)
    window.isReleasedWhenClosed = false
    let canvas = MetalCanvas(frame: frame, device: device, artworkCache: ArtworkCache(directory: nil, networkEnabled: false))
    window.contentView = canvas
    defer { canvas.releaseGraphics(); window.contentView = nil; window.close() }
    func clock() -> CALayer? { canvas.layer?.sublayers?.lazy.compactMap { self.find("Ready.recordingTimer", in: $0) }.first }
    func target() throws -> CGRect { try XCTUnwrap(canvas.interactionSnapshot.hits.first { $0.id == "toolbar.record" }).rect }
    func tick(_ until: () throws -> Bool) rethrows {
      let limit = Date().addingTimeInterval(1)
      while try !until(), Date() < limit { canvas.renderDisplayTick(); RunLoop.main.run(until: Date().addingTimeInterval(0.01)) }
    }
    canvas.redraw(); canvas.renderDisplayTick()
    XCTAssertNil(clock())
    let home = try target()
    canvas.recording = RecordingIndicator(until: Date().timeIntervalSince1970 + 5)
    canvas.renderDisplayTick()
    let layer = try XCTUnwrap(clock())
    let red = try XCTUnwrap(layer.sublayers?.first { $0.backgroundColor == HeaderTools.recordingTint.cgColor })
    let counting = red.bounds.width
    XCTAssertEqual(red.bounds.maxX, 14, accuracy: 0.01)
    XCTAssertEqual(try target().maxX, home.maxX, accuracy: 0.01)
    canvas.recording = RecordingIndicator(recording: true, since: Date().timeIntervalSince1970 - 100)
    try tick { try target().minX < home.minX - 20 }
    XCTAssertGreaterThan(red.bounds.width, counting + 20, "the red grows with its time")
    XCTAssertEqual(red.bounds.maxX, 14, accuracy: 0.01, "to the left")
    XCTAssertEqual(try target().maxX, home.maxX, accuracy: 0.01)
    let rasters = canvas.chromeRasters
    canvas.recording = RecordingIndicator(recording: true, since: Date().timeIntervalSince1970 - 150)
    canvas.renderDisplayTick()
    XCTAssertEqual(canvas.chromeRasters, rasters, "for another second only the layers change")
    canvas.recording = RecordingIndicator()
    try tick { try clock() == nil && target() == home }
    XCTAssertNil(clock())
    XCTAssertEqual(try target(), home)
  }
  private func find(_ name: String, in layer: CALayer) -> CALayer? {
    layer.name == name ? layer : layer.sublayers?.lazy.compactMap { self.find(name, in: $0) }.first
  }
}

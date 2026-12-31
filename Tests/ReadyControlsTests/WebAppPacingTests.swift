// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import XCTest
@testable import ReadyLauncher

/// A virtual monotonic clock and simulated callback ordering. No window,
/// hardware owner, WebKit connection or display service is required.
final class WebAppPacingTests: XCTestCase {
  func testFractionalModesDoNotDriftWithTimerJitter() {
    for rate in [23.976, 59.94, 120, 143.982, 240, 1000] {
      var clock = WebAppPacing(mode: "3840x2160@\(rate)")
      XCTAssertEqual(clock.hertz, rate)
      clock.wake(at: 100)
      clock.started(at: 100, limited: false)
      for tick in 1...1000 {
        let expected = 100 + Double(tick) / rate
        let now = expected + 0.1 / rate
        clock.changed(at: now)
        clock.wake(at: now)
        XCTAssertEqual(clock.next(at: now, limited: false), expected, accuracy: 1e-8)
        clock.started(at: now, limited: false)
      }
    }
    for mode in ["", "auto", "1920x1080@", "4x4@nan", "4x4@inf", "4x4@0", "4x4@60000", "4x4@2@1"] {
      XCTAssertEqual(WebAppPacing(mode: mode).hertz, 60)
    }
  }

  func testIdleInputAndBackpressure() {
    var clock = WebAppPacing(mode: "2560x1440@240")
    clock.wake(at: 42)
    // 24 fps repeats one image across ten refreshes. Do not become idle.
    for i in 0...240 {
      let now = 42 + Double(i) / 240
      if i.isMultiple(of: 10) { clock.changed(at: now) }
      XCTAssertEqual(clock.next(at: now, limited: false), now, accuracy: 1e-8)
      clock.started(at: now, limited: false)
    }
    XCTAssertEqual(clock.next(at: 43.2, limited: false), 43.1, accuracy: 1e-8)
    clock.started(at: 43.2, limited: false)
    XCTAssertEqual(clock.next(at: 43.62, limited: false), 44, accuracy: 1e-8)
    clock.wake(at: 43.62)
    XCTAssertEqual(clock.next(at: 43.62, limited: false), 43.62, accuracy: 1e-8)
    clock.started(at: 43.62, limited: false)
    clock.wake(at: 43.621)
    XCTAssertEqual(clock.next(at: 43.621, limited: false), 43.62 + 1.0/240, accuracy: 1e-8)
    XCTAssertEqual(clock.next(at: 43.621, limited: true), 43.62 + 1.0/24, accuracy: 1e-8)
    clock.changed(at: 46)
    clock.started(at: 46, limited: false)
    XCTAssertEqual(clock.next(at: 46, limited: false), 46 + 1.0/240, accuracy: 1e-8)
  }

  func testRepeatDuringAnimationMovesTheNextCaptureOffTheBoundary() {
    var clock = WebAppPacing(mode: "3840x2160@120")
    let period = clock.period
    clock.wake(at: 100)
    for i in 0..<8 {
      let now = 100 + Double(i) * period
      clock.started(at: now, limited: false)
      clock.changed(at: now)
    }
    let time = 100 + 8 * period
    clock.started(at: time, limited: false)
    clock.repeated(at: time + 0.001)
    let shifted = clock.next(at: time, limited: false)
    XCTAssertEqual(shifted, time + period * 0.6, accuracy: 1e-8)
    clock.started(at: shifted, limited: false)
    clock.repeated(at: shifted + 0.001)
    XCTAssertEqual(clock.next(at: shifted, limited: false), shifted + period, accuracy: 1e-8)
    clock.reset()
    clock.wake(at: 101)
    clock.started(at: 101, limited: false)
    clock.repeated(at: 101)
    XCTAssertEqual(clock.next(at: 101, limited: false), 101 + period, accuracy: 1e-8)
  }

  func testLowFrameRateVideoDoesNotPullTheClockForward() {
    var clock = WebAppPacing(mode: "2560x1440@144")
    for i in 0..<300 {
      let time = 40 + Double(i) * clock.period
      clock.started(at: time, limited: false)
      if i.isMultiple(of: 3) { clock.changed(at: time) }
      else { clock.repeated(at: time) }
      XCTAssertEqual(clock.next(at: time, limited: false), time + clock.period, accuracy: 1e-8)
    }
  }

  func testRecordingAndRenderingMayBothFinishOutOfOrder() throws {
    var queue = WebAppDrawQueue<Int>()
    let first = try XCTUnwrap(queue.start(at: 10))
    let second = try XCTUnwrap(queue.start(at: 10.01))
    let third = try XCTUnwrap(queue.start(at: 10.02))
    XCTAssertNil(queue.start(at: 10.03))
    XCTAssertTrue(queue.recorded(third, commands: Data([3])))
    XCTAssertTrue(queue.recorded(second, commands: Data([2])))
    XCTAssertNil(queue.takeSubmission(at: 10.04))
    XCTAssertEqual(queue.timeout, 10.4)
    XCTAssertTrue(queue.recorded(first, commands: Data([1])))
    XCTAssertFalse(queue.recorded(first, commands: Data([9])))
    for expected in [1, 2, 3] {
      let (ticket, data) = try XCTUnwrap(queue.takeSubmission(at: 10.05))
      XCTAssertEqual(ticket, UInt64(expected))
      XCTAssertEqual(data, Data([UInt8(expected)]))
    }
    XCTAssertNil(queue.takeSubmission(at: 10.05))
    XCTAssertTrue(queue.rendered(third, image: 3))
    XCTAssertTrue(queue.rendered(second, image: nil))
    XCTAssertNil(queue.takeDelivery())
    XCTAssertTrue(queue.full)
    XCTAssertTrue(queue.rendered(first, image: 1))
    XCTAssertEqual(queue.takeDelivery()?.image, 1)
    XCTAssertNil(try XCTUnwrap(queue.takeDelivery()).image)
    XCTAssertEqual(queue.takeDelivery()?.image, 3)
    XCTAssertTrue(queue.isEmpty)
    XCTAssertNil(queue.timeout)
  }

  func testLateCallbacksCannotCompleteAReplacement() throws {
    var queue = WebAppDrawQueue<Int>()
    let old = try XCTUnwrap(queue.start(at: 0))
    let pending = try XCTUnwrap(queue.start(at: 0.01))
    XCTAssertTrue(queue.recorded(old, commands: Data([1])))
    XCTAssertEqual(queue.takeSubmission(at: 0.01)?.0, old)
    queue.discard()
    let fresh = try XCTUnwrap(queue.start(at: 1))
    XCTAssertFalse(queue.recorded(pending, commands: Data([2])))
    XCTAssertFalse(queue.rendered(old, image: 1))
    XCTAssertTrue(queue.recorded(fresh, commands: Data([3])))
    XCTAssertEqual(queue.takeSubmission(at: 1.1)?.0, fresh)
    XCTAssertEqual(queue.timeout, 4.1)
    XCTAssertTrue(queue.rendered(fresh, image: 3))
    XCTAssertFalse(queue.rendered(fresh, image: 4))
    XCTAssertEqual(queue.takeDelivery()?.image, 3)
    XCTAssertNil(queue.takeDelivery())
  }
}

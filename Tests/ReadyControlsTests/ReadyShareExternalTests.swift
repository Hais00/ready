// SPDX-License-Identifier: GPL-3.0-only
import CoreGraphics
import Darwin
import Foundation
import ReadyHostedView
import XCTest
@testable import ReadyLauncher

/// No screen access or second GPU. The same socket and compressed frames
/// used by the recorder feed the browser in memory.
final class ReadyShareExternalTests: XCTestCase {
  @MainActor private func waitFor(_ predicate: () -> Bool, file: StaticString = #filePath, line: UInt = #line) async throws {
    let end = Date().addingTimeInterval(6)
    while !predicate() && Date() < end { try await Task.sleep(nanoseconds: 10_000_000) }
    XCTAssertTrue(predicate(), file: file, line: line)
  }

  @MainActor func testVideoOnlyAndOwnerLoss() async throws {
    for codec in RecordingSettings.Codec.allCases {
      let pictures = try RecordingTest.encode(1..<4, codec: codec, from: RecordingClock.now + 5_000_000_000)
      let card = FakeCard { card in
        card.format(pictures[0])
        for picture in pictures { card.picture(picture) }
        let deadline = Date().addingTimeInterval(8)
        while !card.isStopped && Date() < deadline { usleep(1000) }
        card.send(READY_RECORDING_END)
      }
      var socket = "owner", frames = [CGImage](), failures = 0
      let feed = ReadyShareExternal(current: { socket }, open: { _ in card.endpoint },
                                    frame: { frames.append($0) }, failed: { failures += 1 })
      defer { feed.stop() }
      feed.start()
      try await waitFor { !frames.isEmpty || failures > 0 }
      let image = try XCTUnwrap(frames.first)
      XCTAssertEqual(image.width, 640)
      XCTAssertEqual(image.height, 360)
      XCTAssertEqual(card.request?.duration_ns, 1_000_000_000 / 30)
      XCTAssertEqual(card.request?.codec, UInt32(READY_RECORDING_H264))
      XCTAssertEqual(failures, 0)
      let count = frames.count
      socket = "another owner"
      try await waitFor { failures == 1 && card.isStopped }
      feed.stop()
      XCTAssertEqual(frames.count, count)
      XCTAssertEqual(failures, 1)
    }
  }

  @MainActor func testWithholdsScanoutFromBeforeConsent() async throws {
    let pictures = try RecordingTest.encode(0..<2, codec: .h264, from: 1)
    let card = FakeCard { card in
      card.format(pictures[0])
      pictures.forEach { card.picture($0) }
      card.send(READY_RECORDING_END)
    }
    var ended = false
    let feed = ReadyShareExternal(current: { "owner" }, open: { _ in card.endpoint },
                                  frame: { _ in XCTFail("pre-consent frame") }, failed: { ended = true })
    feed.start()
    try await waitFor { ended }
    feed.stop()
  }

  @MainActor func testStopWhileOpeningClosesTheLateEndpoint() async throws {
    var pair = [Int32](repeating: -1, count: 2)
    XCTAssertEqual(socketpair(AF_UNIX, SOCK_STREAM, 0, &pair), 0)
    defer { close(pair[1]) }
    var reply: CheckedContinuation<RecordingStreamEndpoint?, Never>?
    let feed = ReadyShareExternal(current: { "owner" }, open: { _ in
      await withCheckedContinuation { reply = $0 }
    }, frame: { _ in XCTFail("late frame") }, failed: { XCTFail("late failure") })
    feed.start()
    try await waitFor { reply != nil }
    feed.stop()
    try XCTUnwrap(reply).resume(returning: .init(socket: pair[0], width: 640, height: 360, refresh: 60))
    var byte: UInt8 = 0
    try await waitFor { recv(pair[1], &byte, 1, MSG_DONTWAIT) == 0 }
  }

  @MainActor func testChangedOwnerCannotStart() {
    var socket: String? = "original", failures = 0
    let feed = ReadyShareExternal(current: { socket }, open: { _ in XCTFail("opened a different source"); return nil },
                                  frame: { _ in XCTFail("unexpected frame") }, failed: { failures += 1 })
    socket = nil
    feed.start()
    feed.start()
    XCTAssertEqual(failures, 1)
  }

  @MainActor func testLostStreamDoesNotSwitchToDesktop() async throws {
    let card = FakeCard { $0.send(READY_RECORDING_END) }
    var failures = 0
    let feed = ReadyShareExternal(current: { "owner" }, open: { _ in card.endpoint },
                                  frame: { _ in XCTFail("unexpected frame") }, failed: { failures += 1 })
    feed.start()
    try await waitFor { failures == 1 }
    feed.stop()
    XCTAssertEqual(failures, 1)
  }
}

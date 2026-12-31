// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import XCTest
@testable import ReadyLauncher

final class DisplayColorTests: XCTestCase {
  func testAutomaticDepthAndPreviousHDRPreference() throws {
    let suite = "ready.tests.display." + UUID().uuidString
    let defaults = try XCTUnwrap(UserDefaults(suiteName: suite))
    defer { defaults.removePersistentDomain(forName: suite) }
    var color = DisplayColorSettings(environment: [:], defaults: defaults)
    XCTAssertEqual(color[.hdr], 0)
    XCTAssertEqual(color[.depth], 0)
    XCTAssertEqual(color[.gamut], 0)
    XCTAssertEqual(color[.dither], 1)
    defaults.set(true, forKey: EngineVideoOutput.hdrKey)
    color = DisplayColorSettings(environment: [:], defaults: defaults)
    XCTAssertEqual(color[.hdr], 1)
    DisplayColorSettings.Control.hdr.save(0, defaults: defaults)
    XCTAssertEqual(DisplayColorSettings(environment: [:], defaults: defaults)[.hdr], 0)
  }

  func testAllIndependentRequestsRoundTripWithoutChangingOtherOutputs() throws {
    let suite = "ready.tests.display." + UUID().uuidString
    let defaults = try XCTUnwrap(UserDefaults(suiteName: suite))
    defer { defaults.removePersistentDomain(forName: suite) }
    typealias Control = DisplayColorSettings.Control
    for hdr in [0, 1, 2] {
      for depth in [0, 8, 10, 12] {
        for gamut in [0, 1, 2, 3] {
          for dither in [0, 1] {
            Control.hdr.save(hdr, defaults: defaults)
            Control.depth.save(depth, defaults: defaults)
            Control.gamut.save(gamut, defaults: defaults)
            Control.dither.save(dither, defaults: defaults)
            var env = ["READY_DISPLAY_MODE": "3840x2160@60"]
            DisplayColorSettings(environment: env, defaults: defaults).apply(to: &env)
            XCTAssertEqual(env, ["READY_DISPLAY_MODE": "3840x2160@60", "READY_DISPLAY_HDR": String(hdr),
                                 "READY_DISPLAY_GAMUT": String(gamut), "READY_DISPLAY_DEPTH": String(depth),
                                 "READY_DISPLAY_DITHER": String(dither)])
          }
        }
      }
    }
    let overrides = DisplayColorSettings(environment: ["READY_DISPLAY_DEPTH": "10", "READY_DISPLAY_HDR": "0",
                                                       "READY_DISPLAY_GAMUT": "7", "READY_DISPLAY_DITHER": "0"], defaults: defaults)
    XCTAssertEqual(overrides[.depth], 10)
    XCTAssertEqual(overrides[.hdr], 0)
    XCTAssertEqual(overrides[.gamut], 0)
    XCTAssertEqual(overrides[.dither], 0)
    XCTAssertEqual(DisplayColorSettings(environment: [:], defaults: defaults)[.depth], 12)
  }

  func testFramebufferIsIndependentFromConnectorRequest() throws {
    let raw = Data(#"{"connector":"DP-1","mode":"3840x2160@60","modes":[],"hdr":false,"frameBits":10,"linkRequest":12,"colorFlags":1,"colorSpace":2}"#.utf8)
    var info = try JSONDecoder().decode(DisplayOutputInventory.self, from: raw)
    XCTAssertEqual(info.activeColor, .init(depth: 10, space: 2, hdr: false))
    XCTAssertTrue(info.colorSummary?.contains("12") == true)
    info.colorSpace = 3
    info.hdr = true
    XCTAssertEqual(info.activeColor, .hdr10)
    info.frameBits = 8
    XCTAssertFalse(info.activeColor.hdr)
    info.hdr = false
    info.frameBits = nil
    XCTAssertEqual(info.activeColor, .native)
    XCTAssertNil(info.colorSummary)
  }
}

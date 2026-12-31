// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import XCTest
@testable import ReadyLauncher

final class ResidentVideoTests: XCTestCase {
  func testScreenCombinations() {
    for transport in StreamSettings.Return.allCases {
      for library in EngineVideoOutput.allCases {
        for game in EngineVideoOutput.allCases {
          let route = ResidentVideoRoute(library: library, game: game, stream: transport)
          XCTAssertEqual(route.transport, transport)
          switch (library, game) {
          case (.mac, .monitor):
            XCTAssertTrue(route.macLibrary)
            XCTAssertFalse(route.macGame)
          case (.monitor, .mac):
            XCTAssertFalse(route.macLibrary)
            XCTAssertTrue(route.macGame)
          case (.mac, _), (_, .mac):
            XCTAssertTrue(route.macLibrary)
            XCTAssertTrue(route.macGame)
          default:
            XCTAssertFalse(route.macLibrary)
            XCTAssertFalse(route.macGame)
          }
        }
      }
    }
  }

  func testNativeGameCanReturnToMacWithAnIndependentLibraryMonitor() {
    for transport in StreamSettings.Return.allCases {
      let local: PresentationSettings.Output = transport == .pyrowave ? .pyrowave : .framebuffer
      for library in EngineVideoOutput.allCases {
        let forcedMac = ResidentVideoRoute(library: library, game: .mac, stream: transport)
        XCTAssertEqual(PresentationSettings.Output(route: forcedMac, monitorAvailable: true), local)
        let monitor = ResidentVideoRoute(library: library, game: .monitor, stream: transport)
        XCTAssertEqual(PresentationSettings.Output(route: monitor, monitorAvailable: true), .monitor)
        XCTAssertEqual(PresentationSettings.Output(route: monitor, monitorAvailable: false), local)
        let automatic = ResidentVideoRoute(library: library, game: .automatic, stream: transport)
        XCTAssertEqual(PresentationSettings.Output(route: automatic, monitorAvailable: false), local)
        XCTAssertEqual(PresentationSettings.Output(route: automatic, monitorAvailable: true),
                       library == .mac ? local : .monitor)
      }
    }
  }

  func testLegacyAndNewStreamChoices() throws {
    let decoder = JSONDecoder()
    var settings = try decoder.decode(StreamSettings.self, from: Data(#"{"megabitsPerSecond":1250}"#.utf8))
    XCTAssertEqual(settings.megabitsPerSecond, 1250)
    XCTAssertEqual(settings.chroma, 444)
    XCTAssertEqual(settings.transport, .pyrowave)
    settings.transport = .framebuffer
    settings.chroma = 420
    let restored = try decoder.decode(StreamSettings.self, from: JSONEncoder().encode(settings))
    XCTAssertEqual(restored, settings)
    let invalid = try decoder.decode(StreamSettings.self, from: Data(#"{"chroma":111,"transport":"invalid"}"#.utf8))
    XCTAssertEqual(invalid, StreamSettings())
  }
  func testAutoAndCustomVideoRates() throws {
    var settings = try JSONDecoder().decode(StreamSettings.self, from: Data(#"{"megabitsPerSecond":50}"#.utf8))
    XCTAssertEqual(settings.preset, .auto)
    XCTAssertEqual(settings.megabitsPerSecond, 50)
    for (width, height, mbps, chroma) in [
      (1280,720,225,420), (1920,1080,500,420), (2560,1440,900,444), (3840,2160,2000,444),
      (1280,800,250,420), (1920,1200,556,420), (2560,1600,1000,444), (3840,2400,2222,444),
      (2560,1080,667,420), (3440,1440,1209,444), (5120,1440,1800,444), (2160,3840,2000,444)
    ] {
      let value = settings.resolved(width:width, height:height)
      XCTAssertEqual(Int(value.mbps), mbps)
      XCTAssertEqual(Int(value.chroma), chroma)
    }
    settings.preset = .custom
    settings.megabitsPerSecond = 1337
    settings.chroma = 420
    for (width, height) in [(1280,720), (1920,1200), (3440,1440), (3840,2160)] {
      let value = settings.resolved(width:width, height:height)
      XCTAssertEqual(value.mbps, 1337)
      XCTAssertEqual(value.chroma, 420)
    }
    XCTAssertEqual(try JSONDecoder().decode(StreamSettings.self, from: JSONEncoder().encode(settings)), settings)
  }

}

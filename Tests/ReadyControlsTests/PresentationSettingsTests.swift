// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import XCTest
@testable import ReadyLauncher

final class PresentationSettingsTests: XCTestCase {
  private typealias Policy = PresentationSettings

  func testAutomaticAndIndependentOutputProfiles() throws {
    let name = "PresentationSettingsTests." + UUID().uuidString
    let defaults = try XCTUnwrap(UserDefaults(suiteName: name))
    defer { defaults.removePersistentDomain(forName: name) }
    for output in Policy.Output.allCases {
      var policy = Policy.load(for: output, defaults: defaults)
      XCTAssertEqual(policy.environment, [
        "READY_PRESENT_MODE": "auto", "READY_SWAPCHAIN_IMAGES": "0", "READY_RENDER_QUEUE": "0",
        "READY_FRAMES_IN_FLIGHT": "0", "READY_PRESENT_ASYNC": "auto"
      ])
      for (preset, depth, frames) in [(Policy.Preset.performance, 3, 3), (.lowLatency, 1, 2), (.ultra, 1, 1)] {
        policy.preset = preset
        let mode = output == .monitor ? "auto" : (preset == .ultra ? "immediate" : "mailbox")
        XCTAssertEqual(policy.environment, [
          "READY_PRESENT_MODE": mode, "READY_SWAPCHAIN_IMAGES": "3", "READY_RENDER_QUEUE": String(depth),
          "READY_FRAMES_IN_FLIGHT": String(frames), "READY_PRESENT_ASYNC": "on"
        ])
      }
      policy.customize { $0.images = 2 }
      XCTAssertEqual(policy.preset, .custom)
      XCTAssertEqual(policy.values.inFlight, 1)
      policy.preset = .auto
      policy.save(defaults: defaults)
      var restored = Policy.load(for: output, defaults: defaults)
      XCTAssertEqual(restored, policy)
      restored.preset = .custom
      XCTAssertEqual(restored.values.images, 2)
      restored.preset = output == .monitor ? .performance : (output == .pyrowave ? .lowLatency : .ultra)
      restored.save(defaults: defaults)
    }
    XCTAssertEqual(Policy.load(for: .monitor, defaults: defaults).values.inFlight, 3)
    XCTAssertEqual(Policy.load(for: .pyrowave, defaults: defaults).values.inFlight, 2)
    XCTAssertEqual(Policy.load(for: .framebuffer, defaults: defaults).values.inFlight, 1)
  }

  func testOutputFollowsGameRatherThanLibrary() {
    XCTAssertEqual(Policy.Output(route: .init(library: .monitor, game: .mac, stream: .framebuffer)), .framebuffer)
    XCTAssertEqual(Policy.Output(route: .init(library: .mac, game: .monitor, stream: .pyrowave)), .monitor)
    XCTAssertEqual(Policy.Output(route: .init(library: .mac, game: .automatic, stream: .pyrowave)), .pyrowave)
    XCTAssertEqual(Policy.Output(route: .init(library: .automatic, game: .automatic, stream: .pyrowave)), .monitor)
  }

  func testInvalidPreferencesFallBackSafely() throws {
    let name = "PresentationSettingsTests." + UUID().uuidString
    let defaults = try XCTUnwrap(UserDefaults(suiteName: name))
    defer { defaults.removePersistentDomain(forName: name) }
    let payload = #"{"preset":"custom","custom":{"images":1,"inFlight":4,"mode":"fifo","renderQueue":-1,"scheduling":"off"}}"#
    defaults.set(Data(payload.utf8), forKey: Policy.Output.monitor.key)
    let restored = Policy.load(for: .monitor, defaults: defaults)
    XCTAssertEqual(restored.values, .init(mode: .fifo, scheduling: .off))
    defaults.set(Data("broken".utf8), forKey: Policy.Output.monitor.key)
    XCTAssertEqual(Policy.load(for: .monitor, defaults: defaults).preset, .auto)
  }

  @MainActor func testProjectedMenusPersistAndSwitchOutputs() throws {
    _ = NSApplication.shared
    let name = "PresentationSettingsTests." + UUID().uuidString
    let defaults = try XCTUnwrap(UserDefaults(suiteName: name))
    defer { defaults.removePersistentDomain(forName: name) }
    let card = PresentationSettingsCard(editing: .monitor, defaults: defaults)
    let bounds = NSRect(x: 0, y: 0, width: 520, height: card.preferredHeight(for: 520))
    let window = NSWindow(contentRect: bounds, styleMask: .borderless, backing: .buffered, defer: true)
    window.contentView = card
    defer { window.contentView = nil }
    let projection = DisplayPageControls()
    projection.select(card, title: "", message: "")
    func choose(_ title: String, onMenuWith option: String, choices: Int? = nil) throws {
      let page = try XCTUnwrap(projection.capture())
      let menus = page.elements.filter { $0.role == "menu" }
      XCTAssertEqual(menus.count, 7)
      XCTAssertTrue(menus.allSatisfy { $0.y > 0 && $0.y + $0.height <= page.height })
      let menu = try XCTUnwrap(menus.first { item in
        (choices == nil || choices == item.options.count) && item.options.contains { $0.title == option }
      })
      let index = try XCTUnwrap(menu.options.firstIndex { $0.title == title })
      projection.invoke(.init(version: page.version, id: menu.id, value: Double(index),
                              text: nil, activate: nil, context: nil, scroll: nil))
    }
    try choose("Prestazioni", onMenuWith: "Ultra")
    try choose("Mac · PyroWave", onMenuWith: "Monitor della GPU")
    try choose("Mailbox", onMenuWith: "FIFO · VSync")
    try choose("2 · Doppio", onMenuWith: "3 · Triplo")
    try choose("8 frame", onMenuWith: "8 frame")
    try choose("2 frame", onMenuWith: "3 frame", choices: 4)
    try choose("Asincrona", onMenuWith: "Sincrona")
    let pyro = Policy.load(for: .pyrowave, defaults: defaults)
    XCTAssertEqual(pyro.values, .init(mode: .mailbox, images: 2, renderQueue: 8, inFlight: 2, scheduling: .on))
    XCTAssertEqual(Policy.load(for: .monitor, defaults: defaults).preset, .performance)
    XCTAssertEqual(Policy.load(for: .framebuffer, defaults: defaults).preset, .auto)
  }
}

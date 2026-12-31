// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import ReadyHostedView
import XCTest
@testable import ReadyLauncher

final class ResidentAtlasTests: XCTestCase {
  func testOnlyTheDirectOwnerDrawsTheMonitorPanel() {
    XCTAssertTrue(HostedGamePresentationController.monitorDrawsHUD(inputOnly: true, streamsToMac: false))
    // The view can also be input-only when a separate Metal layer receives the stream.
    XCTAssertFalse(HostedGamePresentationController.monitorDrawsHUD(inputOnly: true, streamsToMac: true))
    XCTAssertFalse(HostedGamePresentationController.monitorDrawsHUD(inputOnly: false, streamsToMac: false))
    XCTAssertFalse(HostedGamePresentationController.monitorDrawsHUD(inputOnly: true, streamsToMac: nil))
    XCTAssertTrue(ResidentHUDAtlas.enabled(resident: true, choice: nil))
    XCTAssertTrue(ResidentHUDAtlas.enabled(resident: true, choice: "atlas"))
    XCTAssertFalse(ResidentHUDAtlas.enabled(resident: false, choice: "atlas"))
    XCTAssertFalse(ResidentHUDAtlas.enabled(resident: true, choice: "0"))
    XCTAssertFalse(ResidentHUDAtlas.enabled(resident: true, choice: "1"))
  }

  @MainActor func testHUDShortcutKeepsTheSavedPresetAndIgnoresKeyRepeat() throws {
    _ = NSApplication.shared
    let suite = "ready.hud.shortcut." + UUID().uuidString
    let defaults = try XCTUnwrap(UserDefaults(suiteName: suite))
    defer { defaults.removePersistentDomain(forName: suite) }

    PerformanceOverlaySettings.migrateLegacyHUD(in: defaults)
    XCTAssertTrue(PerformanceOverlaySettings.load(from: defaults).showOnGame)

    var preset = PerformanceOverlaySettings()
    preset.sensors = ["system.cpu", "fps"]
    preset.corner = .bottomRight
    preset.size = .large
    preset.showGraph = false
    preset.save(to: defaults)
    PerformanceOverlaySettings.migrateLegacyHUD(in: defaults)
    XCTAssertEqual(PerformanceOverlaySettings.load(from: defaults), preset)

    let window = ReadyWindow(contentRect: NSRect(x: 0, y: 0, width: 120, height: 100),
                             styleMask: .borderless, backing: .buffered, defer: true)
    var toggles = 0
    window.toggleGameHUD = { event in
      if !event.isARepeat {
        var settings = PerformanceOverlaySettings.load(from: defaults)
        settings.showOnGame.toggle()
        settings.save(to: defaults)
        toggles += 1
      }
      return true
    }
    func key(_ flags: NSEvent.ModifierFlags, repeating: Bool = false) throws -> NSEvent {
      try XCTUnwrap(NSEvent.keyEvent(with: .keyDown, location: .zero, modifierFlags: flags,
        timestamp: 0, windowNumber: window.windowNumber, context: nil,
        characters: "m", charactersIgnoringModifiers: "m", isARepeat: repeating, keyCode: 46))
    }
    XCTAssertFalse(ReadyWindow.isGameHUDShortcut(try key([.control, .option, .command])))
    window.sendEvent(try key([.control, .option]))
    window.sendEvent(try key([.control, .option], repeating: true))
    XCTAssertEqual(toggles, 1)
    preset.showOnGame = true
    XCTAssertEqual(PerformanceOverlaySettings.load(from: defaults), preset)
  }

  func testBorrowedPanelMatchesProjectedLabelsAndTimeSeries() {
    var settings = PerformanceOverlaySettings()
    settings.showOnGame = true
    settings.sensors = ["fps", "frametime", "fps.liveLow1", "stream.fps", "gpu.temperature"]
    var snapshot = PerformanceSnapshot()
    snapshot.graphEnd = 1_000_000_000
    let game = [FrameSample(end: 120_000_000, ms: 5.25), FrameSample(end: 920_000_000, ms: 10.1)]
    snapshot.streamFrameTimes = [FrameSample(end: 820_000_000, ms: 8.3)]
    snapshot.gpuFrameTimes = [FrameSample(end: 500_000_000, ms: 3.64)]
    for layout in PerformanceOverlaySettings.Layout.allCases {
      settings.layout = layout
      for source in PerformanceOverlaySettings.GraphSource.allCases {
        settings.graphSource = source
        for size in PerformanceOverlaySettings.Size.allCases {
          settings.size = size
          settings.corner = layout == .row ? .bottomRight : .topLeft
          let panel = ResidentHUDPanel(settings)
          for tick in 0...3 {
            snapshot.frameTimes = tick == 0 ? [] : game
            snapshot.texts["fps"] = tick == 3 ? "—" : nil
            snapshot.values["fps"] = tick < 2 ? 99 : 360
            snapshot.values["frametime"] = tick == 0 ? nil : 2.785
            snapshot.values["gpu.temperature"] = 58
            let reference = DisplayPerformanceContent(snapshot, settings: settings, widgetWidth: nil).osd!
            XCTAssertTrue(panel.withModel(snapshot) { buffer in
              let m = buffer.pointee
              XCTAssertEqual(Int(m.size), MemoryLayout<ReadyHUDModel>.size)
              XCTAssertEqual(m.width, reference.width)
              XCTAssertEqual(m.height, reference.height)
              XCTAssertEqual(m.left != 0, reference.left)
              XCTAssertEqual(m.top != 0, reference.top)
              XCTAssertEqual(m.margin, reference.margin)
              XCTAssertEqual(m.opacity, reference.opacity)
              let pool = UnsafeBufferPointer(start: m.text, count: Int(m.textBytes))
              func string(_ start: UInt32, _ length: UInt32) -> String {
                String(decoding: pool[Int(start)..<Int(start + length)], as: UTF8.self)
              }
              let items = UnsafeBufferPointer(start: m.labels, count: Int(m.labelCount))
              XCTAssertEqual(items.count, reference.labels.count)
              for (field, label) in zip(items, reference.labels) {
                XCTAssertEqual(string(field.offset, field.length), label.title)
                XCTAssertEqual(field.box.x, label.rect.x)
                XCTAssertEqual(field.box.y, label.rect.y)
                XCTAssertEqual(field.box.width, label.rect.width)
                XCTAssertEqual(field.box.height, label.rect.height)
                XCTAssertEqual(field.fontSize, label.fontSize, accuracy: 0.0001)
                XCTAssertEqual(field.color, UInt32(label.color.dropFirst(), radix: 16))
                XCTAssertEqual(field.digits != 0, label.digits)
                XCTAssertEqual(field.weight, label.weight == "bold" ? 1 : 2)
              }
              let graph = reference.graph!
              XCTAssertEqual(string(m.caption, m.captionBytes), graph.label)
              XCTAssertEqual(Int(m.firstCount), graph.lines.first?.positions.count ?? 0)
              XCTAssertEqual(Int(m.secondCount), graph.lines.dropFirst().first?.positions.count ?? 0)
              let points = UnsafeBufferPointer(start: m.points, count: Int(m.firstCount + m.secondCount))
              XCTAssertEqual(points.map(\.position), graph.lines.flatMap(\.positions))
              XCTAssertEqual(points.map(\.height), graph.lines.flatMap(\.heights))
              for (line, color) in zip(graph.lines, [m.firstColor, m.secondColor]) {
                XCTAssertEqual(color, UInt32(line.color.dropFirst(), radix: 16))
              }
              return true
            })
          }
        }
      }
    }
  }

  func testEmptySelectionAndDisabledGraph() {
    var settings = PerformanceOverlaySettings()
    settings.showOnGame = true
    settings.showGraph = false
    settings.sensors = []
    XCTAssertFalse(ResidentHUDPanel(settings).withModel(PerformanceSnapshot()) { _ in true })
    settings.sensors = ["fps"]
    XCTAssertTrue(ResidentHUDPanel(settings).withModel(PerformanceSnapshot()) { m in
      m.pointee.labelCount == 3 && m.pointee.firstCount == 0 && m.pointee.secondCount == 0
    })
  }

  func testModelUsesSelectedGroupsAcrossPresentationRoutes() throws {
    var settings = PerformanceOverlaySettings()
    settings.showOnGame = true
    settings.showGraph = false
    settings.sensors = ["fps", "gpu.load", "stream.encode", "system.cpu", "stream.fps", "frametime", "game.cpu"]
    settings.moveGroup(.system, by: -3, among: PerformanceSensorGroup.allCases)
    settings.moveGroup(.frames, by: -1, among: PerformanceSensorGroup.allCases)
    var snapshot = PerformanceSnapshot()
    snapshot.gpuProfile = try XCTUnwrap(GPUCounterProfile(wire: "v1 4318 7687 nvidia 32 0"))
    for (transport, groups, sensorCount) in [
      (StreamInfo.Transport.apple, [PerformanceSensorGroup.system, .frames, .stream, .game], 5),
      (.framebuffer, [.system, .gpu, .frames, .stream, .game], 6),
      (.display, [.system, .gpu, .frames, .stream, .game], 6),
      (.pyrowave, [.system, .gpu, .frames, .stream, .game], 7),
    ] {
      snapshot.streamInfo.transport = transport
      let projected = DisplayPerformanceContent(snapshot, settings: settings, widgetWidth: 640)
      let headings = groups.map { $0.title(in: snapshot.availableChannels) }
      let osd = try XCTUnwrap(projected.osd)
      let widget = try XCTUnwrap(projected.widget)
      XCTAssertEqual(osd.labels.map(\.title).filter { headings.contains($0) }, headings)
      XCTAssertEqual(widget.headings.map(\.title), headings)
      XCTAssertEqual(widget.tiles.count, sensorCount)
      XCTAssertNil(widget.graph)
      XCTAssertNil(osd.graph)
    }
  }

  @MainActor
  func testDenseHUDStaysInsideDirectOutputAndBitmapBudget() throws {
    var settings = PerformanceOverlaySettings()
    settings.showOnGame = true
    settings.sensors = PerformanceSensors.all.map(\.id)
    settings.size = .large
    settings.corner = .bottomRight
    var snapshot = PerformanceSnapshot()
    snapshot.gpuProfile = try XCTUnwrap(GPUCounterProfile(wire: "v1 4318 7687 nvidia \(GPUCounterProfile.known) 0"))
    snapshot.streamInfo.transport = .pyrowave
    snapshot.streamInfo.outputWidth = 1280
    snapshot.streamInfo.outputHeight = 720
    snapshot.texts["stream.transport"] = "PyroWave 4:4:4"
    let width = Int(snapshot.streamInfo.outputWidth), height = Int(snapshot.streamInfo.outputHeight)
    for layout in PerformanceOverlaySettings.Layout.allCases {
      settings.layout = layout
      let content = try XCTUnwrap(DisplayPerformanceContent(snapshot, settings: settings, widgetWidth: 290, hudScale: 2).osd)
      let limit = PerformanceOSDLayout.Limits.output(width: width, height: height, scale: 2)
      let panel = PerformanceOSDLayout(snapshot, settings: settings, limits: limit)
      let layer = try XCTUnwrap(panel.presentLayer(snapshot, outputWidth: width, outputHeight: height, scale: 2))
      XCTAssertEqual(content.labels.count, snapshot.selectedSensorSections(settings).reduce(0) { $0 + 1 + $1.sensors.count * 2 })
      XCTAssertEqual(Int(layer.x) + Int(layer.width) + 28, width)
      XCTAssertEqual(Int(layer.y) + Int(layer.height) + 28, height)
      XCTAssertGreaterThanOrEqual(layer.x, 28)
      XCTAssertGreaterThanOrEqual(layer.y, 28)
      XCTAssertEqual(layer.pixels.count, Int(layer.width) * Int(layer.height) * 4)
      XCTAssertLessThanOrEqual(layer.pixels.count, 4 * 1024 * 1024)
      XCTAssertTrue(layer.pixels.enumerated().contains { $0.offset % 4 == 3 && $0.element > 0 })
      for label in content.labels {
        XCTAssertGreaterThanOrEqual(label.rect.x, 0)
        XCTAssertGreaterThanOrEqual(label.rect.y, 0)
        XCTAssertLessThanOrEqual(label.rect.x + label.rect.width, content.width + 0.001)
        XCTAssertLessThanOrEqual(label.rect.y + label.rect.height, content.height + 0.001)
      }
    }
  }
}

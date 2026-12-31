// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import ReadyTelemetry
import XCTest
@testable import ReadyLauncher

final class PerformancePickerTests: XCTestCase {
  @MainActor func testProfileActionsUseReadyControlsAndRespectDisabledState() throws {
    let host = NSView(frame: NSRect(x: 0, y: 0, width: 400, height: 100))
    let action = PerformancePillButton("Profilo")
    action.frame = NSRect(x: 10, y: 10, width: action.preferredWidth, height: 34)
    host.addSubview(action)
    let projection = DisplayPageControls()
    projection.select(host, title: "", message: "")
    var taps = 0
    action.invoke = { taps += 1 }
    XCTAssertFalse(host.subviews.contains { $0 is NSControl })
    let original = try XCTUnwrap(projection.capture()?.elements.first { $0.title == "Profilo" })
    XCTAssertTrue(original.enabled)
    XCTAssertEqual(original.role, "button")
    action.activate()
    XCTAssertEqual(taps, 1)
    action.selectedLook = true
    let selected = try XCTUnwrap(projection.capture()?.elements.first { $0.title == "Profilo" })
    XCTAssertNotEqual(original.color, selected.color)
    action.isEnabled = false
    action.activate()
    XCTAssertFalse(action.accessibilityPerformPress())
    XCTAssertEqual(taps, 1)
    XCTAssertFalse(try XCTUnwrap(projection.capture()?.elements.first { $0.title == "Profilo" }).enabled)
  }

  func testOrderAndSelectionSurviveCapabilityChangesAndSave() throws {
    let data = Data(#"{"sensors":["fps","system.memory","gpu.load","gpu.hotspot","gpu.temperature","frametime","future.counter"]}"#.utf8)
    var settings = try JSONDecoder().decode(PerformanceOverlaySettings.self, from: data)
    var snapshot = PerformanceSnapshot()
    snapshot.systemChannels = ["system.memory"]
    let basic = GPUCounters.bit(READY_GPU_LOAD_PERCENT) | GPUCounters.bit(READY_GPU_TEMPERATURE_C)
    snapshot.gpuProfile = GPUCounterProfile(vendor: 0x1234, device: 0x5678, driver: "fixture", supported: basic)
    XCTAssertEqual(snapshot.selectedSensorSections(settings).map(\.group), [.frames, .stream, .system, .gpu])
    let gpu = try XCTUnwrap(snapshot.availableSensorSections.first { $0.group == .gpu })
    XCTAssertEqual(gpu.title, "GPU 1234:5678")
    XCTAssertEqual(gpu.sensors.map(\.id), ["gpu.load", "gpu.temperature"])
    settings.move("gpu.temperature", by: -1, among: gpu.sensors.map(\.id))
    settings.moveGroup(.gpu, by: -1, among: [.frames, .stream, .system, .gpu])
    settings.toggle("gpu.temperature")
    XCTAssertFalse(settings.sensors.contains("gpu.temperature"))
    settings.toggle("gpu.temperature")
    XCTAssertEqual(settings.sensors.filter { $0.hasPrefix("gpu.") }, ["gpu.temperature", "gpu.hotspot", "gpu.load"])
    XCTAssertEqual(snapshot.selectedSensorSections(settings).map(\.group), [.frames, .stream, .gpu, .system])
    XCTAssertEqual(snapshot.selectedSensorSections(settings).first { $0.group == .gpu }?.sensors.map(\.id),
      ["gpu.temperature", "gpu.load"])
    let suite = "ready.picker.tests.\(UUID().uuidString)"
    let defaults = try XCTUnwrap(UserDefaults(suiteName: suite))
    defer { defaults.removePersistentDomain(forName: suite) }
    settings.save(to: defaults)
    let saved = PerformanceOverlaySettings.load(from: defaults)
    XCTAssertEqual(saved, settings)
    snapshot.gpuProfile = GPUCounterProfile(vendor: 0x4321, device: 0x8765, driver: "fixture",
      supported: basic | GPUCounters.bit(READY_GPU_HOTSPOT_C))
    let restored = try XCTUnwrap(snapshot.selectedSensorSections(saved).first { $0.group == .gpu })
    XCTAssertEqual(restored.title, "GPU 4321:8765")
    XCTAssertEqual(restored.sensors.map(\.id), ["gpu.temperature", "gpu.hotspot", "gpu.load"])
  }

  @MainActor func testProjectedSelectorUsesTheSameActionsAndFiltersAsMac() throws {
    var settings = PerformanceOverlaySettings()
    settings.sensors = ["fps", "gpu.load", "gpu.temperature", "gpu.hotspot"]
    var snapshot = PerformanceSnapshot()
    snapshot.systemChannels = ["system.cpu"]
    snapshot.gpuProfile = GPUCounterProfile(vendor: 0x1234, device: 0x5678, driver: "fixture",
      supported: GPUCounters.bit(READY_GPU_LOAD_PERCENT) | GPUCounters.bit(READY_GPU_TEMPERATURE_C))
    let picker = PerformanceCustomizeView(settings: settings)
    picker.refreshChannels(snapshot)
    let projection = DisplayPageControls()
    projection.select(picker, title: "", message: "")
    func capture() throws -> DisplayPageProjection {
      picker.setFrameSize(CGSize(width: 710, height: picker.preferredHeight(for: 710)))
      return try XCTUnwrap(projection.capture())
    }
    func button(_ key: String) throws -> PerformancePickerButton {
      try XCTUnwrap(picker.focusableControls.compactMap { $0 as? PerformancePickerButton }
        .first { $0.identifier?.rawValue == "performance.picker." + key })
    }
    func has(_ projected: DisplayPageProjection, _ key: String) -> Bool {
      projected.elements.contains { $0.focusKey == "performance.picker." + key }
    }

    let collapsed = try capture()
    XCTAssertFalse(picker.subviews.contains { $0 is NSControl })
    XCTAssertTrue(has(collapsed, "menu.gpu"))
    XCTAssertFalse(has(collapsed, "sensor.gpu.load"))
    let compactPreview = try XCTUnwrap(collapsed.elements.first { $0.role == "performancePreview" })
    XCTAssertNotNil(compactPreview.preview)
    try button("preview-size").activate()
    let larger = try capture()
    XCTAssertGreaterThan(try XCTUnwrap(larger.elements.first { $0.role == "performancePreview" }).height, compactPreview.height)
    try button("preview-size").activate()
    try button("opacity-up").activate()
    let opacityChange = try capture()
    XCTAssertEqual(opacityChange.elements.first { $0.role == "performancePreview" }?.preview?.opacity, 0.5)
    XCTAssertEqual(opacityChange.elements.first { $0.role == "slider" && $0.maximum == 0.9 }?.step, 0.05)
    try button("menu.gpu").activate()
    let expanded = try capture()
    XCTAssertGreaterThan(expanded.height, opacityChange.height)
    XCTAssertTrue(has(expanded, "sensor.gpu.temperature"))
    XCTAssertFalse(has(expanded, "sensor.gpu.hotspot"))
    XCTAssertEqual(expanded.elements.filter { $0.context == "performanceMenuOpen" }.map(\.focusKey),
      ["performance.picker.menu.gpu"])
    try button("sensor.gpu.temperature.up").activate()
    let reordered = try capture()
    XCTAssertLessThan(try XCTUnwrap(reordered.elements.first { $0.focusKey == "performance.picker.sensor.gpu.temperature" }).y,
      try XCTUnwrap(reordered.elements.first { $0.focusKey == "performance.picker.sensor.gpu.load" }).y)
    try button("sensor.gpu.load").activate()
    let edited = try capture()
    XCTAssertEqual(edited.elements.first { $0.focusKey == "performance.picker.sensor.gpu.load" }?.accessory, "+")
    XCTAssertEqual(edited.elements.first { $0.role == "performancePreview" }?.preview?.labels.contains { $0.title == "GPU" }, false)
    XCTAssertTrue(try picker.dismissOpenMenu(focused: button("sensor.gpu.load")))
    XCTAssertFalse(has(try capture(), "sensor.gpu.load"))

    let editor = PerformanceCustomizeView(settings: settings, showsStreamControls: false, showsUnavailableSensors: true)
    editor.refreshChannels(PerformanceSnapshot())
    let gpuMenu = try XCTUnwrap(editor.focusableControls.compactMap { $0 as? PerformancePickerButton }
      .first { $0.identifier?.rawValue == "performance.picker.menu.gpu" })
    gpuMenu.activate()
    let hotspot = try XCTUnwrap(editor.focusableControls.compactMap { $0 as? PerformancePickerButton }
      .first { $0.identifier?.rawValue == "performance.picker.sensor.gpu.hotspot" })
    XCTAssertTrue(hotspot.accessory.contains("Non disponibile"))
    XCTAssertTrue(hotspot.emphasized)
    hotspot.activate()
    XCTAssertFalse(hotspot.emphasized)
  }
}

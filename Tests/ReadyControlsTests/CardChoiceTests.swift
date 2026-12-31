// SPDX-License-Identifier: GPL-3.0-only
import LauncherCore
import XCTest

@testable import ReadyLauncher

/// The card of a game and of the library, with other cards attached than the saved one.
final class CardChoiceTests: XCTestCase {
  // Registry numbers that no Mac has: the saved key is then made of the bus and the slot.
  private let rtx = ExternalGPUDeviceInfo(vendorID: 0x10de, deviceID: 0x1e07, pciRegistryID: .max - 1, pciBus: 5, pciSlot: "Slot-1", isTunnelled: true)
  private let vega = ExternalGPUDeviceInfo(vendorID: 0x1002, deviceID: 0x687f, pciRegistryID: .max - 2, pciBus: 9, pciSlot: "Slot-2", isTunnelled: true)
  private let other = ExternalGPUDeviceInfo(vendorID: 0x8086, deviceID: 0x56a0, pciRegistryID: .max - 3, pciBus: 3, pciSlot: "Slot-3", isTunnelled: true)

  private func game(_ choice: EngineGPUChoice, _ devices: [ExternalGPUDeviceInfo], _ start: [String: String] = [:]) -> [String: String] {
    var environment = start
    choice.apply(to: &environment, devices: devices)
    return environment
  }

  func testGameUsesItsCardWhenItIsAttached() {
    XCTAssertEqual(game(.external(vendorID: 0x10de), [vega, rtx]), ["READY_WINE_GPU": "1", "READY_LINUX_GPU_VENDOR": "10de"])
    XCTAssertEqual(game(.external(vendorID: 0x1002), [rtx, vega]), ["READY_WINE_GPU": "1", "READY_LINUX_GPU_VENDOR": "1002"])
  }

  func testGameUsesTheAttachedCardWhileItsOwnIsAway() {
    XCTAssertEqual(game(.external(vendorID: 0x10de), [vega])["READY_LINUX_GPU_VENDOR"], "1002")
    XCTAssertEqual(game(.external(vendorID: 0x1002), [other, rtx])["READY_LINUX_GPU_VENDOR"], "10de")
  }

  func testGameWithoutAnyCardStillAsksForItsOwn() {
    XCTAssertEqual(game(.external(vendorID: 0x10de), []), ["READY_WINE_GPU": "1", "READY_LINUX_GPU_VENDOR": "10de"])
    XCTAssertEqual(game(.external(vendorID: 0x10de), [other])["READY_LINUX_GPU_VENDOR"], "10de")
  }

  func testOtherChoicesAndTheEnvironmentStay() {
    XCTAssertEqual(game(.automatic, [vega]), [:])
    XCTAssertEqual(game(.apple, [vega]), ["READY_WINE_GPU": "0"])
    XCTAssertEqual(game(.external(vendorID: 0x10de), [vega], ["READY_LINUX_GPU_VENDOR": "nvidia"])["READY_LINUX_GPU_VENDOR"], "nvidia")
  }

  func testAutomaticGameFollowsTheLibrary() {
    XCTAssertEqual(ReadyWineRoute.first([rtx, vega], library: { $0 == self.vega.pciRegistryID }), vega)
    XCTAssertEqual(ReadyWineRoute.first([vega, rtx], library: { _ in false }), rtx)
    XCTAssertEqual(ReadyWineRoute.first([vega], library: { _ in false }), vega)
    XCTAssertNil(ReadyWineRoute.first([], library: { _ in true }))
  }

  private func library(_ saved: DisplayOutputConfiguration, _ devices: [ExternalGPUDeviceInfo], _ start: [String: String] = [:]) -> [String: String] {
    var environment = start
    environment["READY_DISPLAY_LIBRARY_SCALE"] = "1"
    saved.apply(to: &environment, devices: devices)
    environment["READY_DISPLAY_LIBRARY_SCALE"] = nil
    return environment
  }

  private func saved(_ card: ExternalGPUDeviceInfo) -> DisplayOutputConfiguration {
    DisplayOutputConfiguration(gpu: DisplayOutputConfiguration.key(for: card), connector: "DP-2", mode: "3840x2160@144")
  }

  func testLibraryKeepsItsCardWithItsOutput() {
    let expected = ["READY_LINUX_GPU_PCI_ID": String(rtx.pciRegistryID), "READY_DISPLAY_CONNECTOR": "DP-2",
                    "READY_DISPLAY_MODE": "3840x2160@144", "READY_DISPLAY_SAVED_MODE": "1"]
    XCTAssertEqual(library(saved(rtx), [vega, rtx]), expected)
    // The same card at another port of the Mac.
    let moved = ExternalGPUDeviceInfo(vendorID: 0x10de, deviceID: 0x1e07, pciRegistryID: rtx.pciRegistryID, pciBus: 60, pciSlot: "Slot-7", isTunnelled: true)
    XCTAssertEqual(library(saved(rtx), [vega, moved]), expected)
  }

  func testLibraryUsesTheAttachedCardWithoutTheOutputOfTheOther() {
    XCTAssertEqual(library(saved(rtx), [other, vega]), ["READY_LINUX_GPU_PCI_ID": String(vega.pciRegistryID)])
    XCTAssertEqual(library(saved(rtx), [vega], ["READY_LINUX_GPU_VENDOR": "1002"]), ["READY_LINUX_GPU_VENDOR": "1002"])
    XCTAssertEqual(library(saved(rtx), []).filter { $0.key == "READY_LINUX_GPU_PCI_ID" }, ["READY_LINUX_GPU_PCI_ID": "0"])
    XCTAssertEqual(library(DisplayOutputConfiguration(), []), [:])
  }

  func testTwoCardsOfOneModelKeepTheSavedPort() {
    let second = ExternalGPUDeviceInfo(vendorID: 0x10de, deviceID: 0x1e07, pciRegistryID: .max - 4, pciBus: 70, pciSlot: "Slot-8", isTunnelled: true)
    XCTAssertEqual(saved(second).card(in: [rtx, second]), second)
    XCTAssertEqual(saved(rtx).card(in: [second, rtx]), rtx)
    XCTAssertNil(saved(rtx).card(in: [vega]))
  }

  @MainActor func testSettingsShowTheCardInUseWhileTheSavedOneIsAway() {
    let monitor = DisplayOutputInventory(connector: "HDMI-A-1", mode: "2560x1440@144", modes: ["2560x1440@144"], connectors: ["HDMI-A-1"])
    // The RTX is saved, the Vega has the library: Applica is for the Vega, without the RTX's output.
    var view = DisplayOutputSettingsView(devices: [vega], inventory: monitor, running: vega.pciRegistryID, configuration: saved(rtx))
    XCTAssertEqual(view.selection(), DisplayOutputConfiguration(gpu: DisplayOutputConfiguration.key(for: vega)))
    // The RTX came back: it is selected, and gets none of the Vega's modes.
    view = DisplayOutputSettingsView(devices: [vega, rtx], inventory: monitor, running: vega.pciRegistryID, configuration: saved(rtx))
    view.updateInventory(monitor)
    XCTAssertEqual(view.selection(), DisplayOutputConfiguration(gpu: DisplayOutputConfiguration.key(for: rtx)))
    // Nothing attached: the saved choice stays as it is.
    view = DisplayOutputSettingsView(devices: [], inventory: nil, configuration: saved(rtx))
    XCTAssertEqual(view.selection().gpu, saved(rtx).gpu)
  }

  func testOptionsNameTheCardInUse() {
    let away = EngineGPUOption.unavailable(.external(vendorID: 0x10de), devices: [vega])
    XCTAssertEqual(away?.detail.contains(ExternalGPUDescription(vega).name), true)
    XCTAssertEqual(EngineGPUOption.unavailable(.external(vendorID: 0x10de))?.detail.contains("Collegala"), true)
  }
}

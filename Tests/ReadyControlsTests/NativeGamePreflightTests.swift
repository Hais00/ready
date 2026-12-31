// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore
import XCTest
@testable import ReadyLauncher

final class NativeGamePreflightTests: XCTestCase {
  private func card(_ id: UInt64, amd: Bool = false, bus: UInt32 = 5) -> ExternalGPUDeviceInfo {
    ExternalGPUDeviceInfo(vendorID: amd ? 0x1002 : 0x10de, deviceID: amd ? 0x687f : 0x1e07,
      pciRegistryID: id, pciBus: bus, pciSlot: "Slot-1", isTunnelled: true)
  }

  func testHardenedRuntimeRequiresBothBooleanGrants() {
    let dyld = "com.apple.security.cs.allow-dyld-environment-variables"
    let validation = "com.apple.security.cs.disable-library-validation"
    let runtime: UInt32 = 0x10000
    let grants = [dyld: true, validation: true]
    XCTAssertNoThrow(try NativeGamePreflight.validate(flags: runtime, entitlements: grants))
    XCTAssertNoThrow(try NativeGamePreflight.validate(flags: 0, entitlements: [:]))
    XCTAssertNoThrow(try NativeGamePreflight.validate(flags: 0x2000, entitlements: [validation: true]))
    XCTAssertThrowsError(try NativeGamePreflight.validate(flags: 0x2000, entitlements: [dyld: true]))
    for missing in [dyld, validation] {
      XCTAssertThrowsError(try NativeGamePreflight.validate(flags: runtime, entitlements: [missing: true]))
      var malformed: [String: Any] = grants
      malformed[missing] = 1
      XCTAssertThrowsError(try NativeGamePreflight.validate(flags: runtime, entitlements: malformed))
    }
    XCTAssertThrowsError(try NativeGamePreflight.validate(flags: 0x0800, entitlements: grants))
    XCTAssertThrowsError(try NativeGamePreflight.validate(flags: runtime, entitlements: grants.merging(
      ["com.apple.security.app-sandbox": true], uniquingKeysWith: { $1 })))
  }

  func testAntiCheatAndUnfinishedScansStopBothHosts() throws {
    let folder = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
    try FileManager.default.createDirectory(at: folder, withIntermediateDirectories: false)
    defer { try? FileManager.default.removeItem(at: folder) }
    let file = folder.appendingPathComponent("Game")
    var linkage = NativeWindowBridgeMode.Linkage()
    try NativeGamePreflight.checkProtection(nil, linkage: linkage, executable: file)
    for scan in [
      InstallationAntiCheat(providers: [.easyAntiCheat], scanComplete: true, protectedBootstrap: false),
      InstallationAntiCheat(providers: [.battlEye], scanComplete: true, protectedBootstrap: false),
      InstallationAntiCheat(providers: [], scanComplete: true, protectedBootstrap: true),
      InstallationAntiCheat(providers: [], scanComplete: false, protectedBootstrap: false),
    ] { XCTAssertThrowsError(try NativeGamePreflight.checkProtection(scan, linkage: linkage, executable: file)) }
    linkage.record("@rpath/EasyAntiCheat.framework/EasyAntiCheat")
    XCTAssertThrowsError(try NativeGamePreflight.checkProtection(nil, linkage: linkage, executable: file))
    try Data().write(to: folder.appendingPathComponent("BattlEye"))
    XCTAssertThrowsError(try NativeGamePreflight.checkProtection(nil, linkage: .init(), executable: file))
  }

  /// A synthetic arm64 Mach-O with LC_BUILD_VERSION and dynamically loaded
  /// frameworks. No system or game libraries are opened by the parser.
  private func image(_ paths: [String]) -> Data {
    func words(_ words: [UInt32]) -> Data {
      words.reduce(into: Data()) { data, word in
        withUnsafeBytes(of: word.littleEndian) { data.append(contentsOf: $0) }
      }
    }
    var commands = words([0x32, 24, 1, 0, 0, 0])
    for path in paths {
      let size = (24 + path.utf8.count + 8) & ~7
      commands.append(words([0xc, UInt32(size), 24, 0, 0, 0]))
      commands.append(contentsOf: path.utf8)
      commands.append(Data(repeating: 0, count: size - 24 - path.utf8.count))
    }
    return words([0xfeedfacf, 0x0100000c, 0, 2, UInt32(1 + paths.count), UInt32(commands.count), 0, 0]) + commands
  }

  func testGraphicsHintsDistinguishVulkanOpenGLAndMetal() throws {
    let data = image(["@rpath/libvulkan.1.dylib", "/System/Library/Frameworks/OpenGL.framework/OpenGL",
      "/System/Library/Frameworks/AppKit.framework/AppKit"])
    XCTAssertEqual(try NativeBinaryProbe.inspect(data), .arm64)
    XCTAssertEqual(NativeWindowBridgeMode.linkage(data)?.graphics, [.vulkan, .openGL, .appKit])
    XCTAssertEqual(NativeWindowBridgeMode.linkage(image(["@rpath/MoltenVK.framework/MoltenVK"]))?.graphics, [.vulkan])
    XCTAssertEqual(NativeWindowBridgeMode.linkage(image(["@rpath/Metal.framework/Metal"]))?.graphics, [.metal])
    XCTAssertEqual(NativeWindowBridgeMode.linkage(image(["@rpath/NotMetal.framework/NotMetal"]))?.graphics, [])
    XCTAssertNil(NativeWindowBridgeMode.linkage(data.dropLast()))
  }

  func testOnlyMetalCanRequestExternalSurface() throws {
    let metal = NativeGamePreflight(architecture: .universal, graphics: [.metal, .appKit])
    let request = NativeGPUChoice.external(vendorID: 0x1002, registryID: .max)
    let cards = [card(.max, amd: true)]
    XCTAssertEqual(try metal.mode(choice: .automatic, devices: []), .metalLayer)
    XCTAssertEqual(try metal.mode(choice: .apple, devices: cards), .metalLayer)
    XCTAssertEqual(try metal.mode(choice: .apple, devices: cards, forceSurface: true), .metalSurface)
    XCTAssertEqual(try metal.mode(choice: .automatic, devices: cards), .externalMetal)
    XCTAssertEqual(try metal.mode(choice: .automatic, devices: [card(.max)]), .externalMetal)
    XCTAssertEqual(try metal.mode(choice: request, devices: cards), .externalMetal)
    XCTAssertEqual(try metal.mode(choice: .apple, devices: cards, forceWindows: true), .windows)
    let ambiguous = NativeGamePreflight(architecture: .arm64, graphics: [.metal, .vulkan])
    XCTAssertEqual(try ambiguous.mode(choice: .automatic, devices: cards), .metalLayer)
    XCTAssertEqual(try ambiguous.mode(choice: request, devices: cards), .externalMetal)
    for candidate in [
      NativeGamePreflight(architecture: .x86_64, graphics: .metal),
      NativeGamePreflight(architecture: .arm64, graphics: .openGL),
      NativeGamePreflight(architecture: .arm64, graphics: .appKit),
      NativeGamePreflight(architecture: .arm64, graphics: .vulkan),
    ] {
      XCTAssertEqual(try candidate.mode(choice: .automatic, devices: cards), .windows)
      XCTAssertThrowsError(try candidate.mode(choice: request, devices: cards))
    }
  }

  func testRemovableMetalRequiresTheCorrespondingPCIEntry() throws {
    let metal = NativeGamePreflight(architecture: .arm64, graphics: [.metal])
    let cards = [card(.max), card(.max - 1, bus: 8)]
    let requested = NativeGPUChoice.external(vendorID: 0x10de, registryID: .max)
    let removable = [NativeMetalDevice(pciRegistryID: .max - 1, registryID: 41)]
    XCTAssertEqual(try metal.mode(choice: .automatic, devices: cards, removable: removable), .removableMetal(registryID: 41))
    XCTAssertEqual(try metal.mode(choice: .apple, devices: cards, removable: removable), .metalLayer)
    XCTAssertEqual(try metal.mode(choice: requested, devices: cards, removable: removable), .externalMetal)
    XCTAssertEqual(try metal.mode(choice: .external(vendorID: 0x10de, registryID: .max - 1),
                                  devices: cards, removable: removable), .removableMetal(registryID: 41))
    XCTAssertEqual(try metal.mode(choice: .automatic, devices: [], removable: removable), .metalLayer)
  }

  func testNativeCardFollowsPortAfterRegistryIDChangesAndKeepsWinePreference() throws {
    let name = "native-game-tests." + UUID().uuidString
    let defaults = try XCTUnwrap(UserDefaults(suiteName: name))
    defer { defaults.removePersistentDomain(forName: name) }
    let profile = UUID(), game = "local:test"
    let windowsKey = "engineGPU." + profile.uuidString + "." + game
    defaults.set("apple", forKey: windowsKey)
    let choice = NativeGPUChoice.external(vendorID: 0x10de, registryID: .max)
    choice.save(profile: profile, gameID: game, defaults: defaults, devices: [card(.max)])
    let devices = [card(.max, bus: 8), card(.max - 1)]
    XCTAssertEqual(NativeGPUChoice.load(profile: profile, gameID: game, defaults: defaults, devices: devices),
                   .external(vendorID: 0x10de, registryID: .max - 1))
    XCTAssertEqual(NativeGPUChoice.load(profile: UUID(), gameID: game, defaults: defaults, devices: devices), .automatic)
    XCTAssertEqual(NativeGPUChoice.load(profile: profile, gameID: game, defaults: defaults, devices: []), choice)
    XCTAssertEqual(NativeGPUOption.available(devices: [], saved: choice).last?.choice, choice)
    NativeGPUChoice.automatic.save(profile: profile, gameID: game, defaults: defaults)
    XCTAssertEqual(NativeGPUChoice.load(profile: profile, gameID: game, defaults: defaults, devices: devices), .automatic)
    XCTAssertEqual(defaults.string(forKey: windowsKey), "apple")
  }

  @MainActor func testMacOptionsOfferCardsIndividuallyAndKeepWineControlsSeparate() throws {
    let mac = GameVariant(id: "m", platform: .macOS, executable: "/test/Game.app", installed: true)
    let windows = GameVariant(id: "w", platform: .windows, executable: "/test/Game.exe", installed: true)
    let game = Game(id: "local:gpu", store: .local, storeID: "", title: "Test", variants: [mac, windows])
    let cards = [card(.max), card(.max - 1, bus: 9), card(.max - 2, amd: true)]
    let popup = GameOptionsPopup(game: game, selectedVariantID: "m",
      engineGPUOptions: EngineGPUOption.available(devices: cards), savedEngineGPU: .apple,
      nativeGPUDevices: cards, rendererOptions: { _ in [] })
    popup.frame = NSRect(x: 0, y: 0, width: 1000, height: 700)
    popup.focusInitial()
    _ = popup.handleController(.move(.down))
    XCTAssertEqual(popup.draftSnapshot.section, "graphics")
    func buttons(_ view: NSView) -> [NSButton] { (view as? NSButton).map { [$0] } ?? view.subviews.flatMap(buttons) }
    let options = buttons(popup).filter { $0.identifier?.rawValue.hasPrefix("game.options.native.gpu.") == true }
    XCTAssertEqual(options.count, 5)
    XCTAssertEqual(popup.selection?.nativeGPU, .automatic)
    XCTAssertNil(popup.selection?.engineGPU)
    try XCTUnwrap(options.first { $0.identifier?.rawValue == "game.options.native.gpu.3" }).performClick(nil)
    XCTAssertEqual(popup.selection?.nativeGPU, .external(vendorID: 0x10de, registryID: .max - 1))
    _ = popup.handleController(.move(.up))
    try XCTUnwrap(buttons(popup).first { $0.identifier?.rawValue == "game.options.variant.w" }).performClick(nil)
    XCTAssertNil(popup.selection?.nativeGPU)
    XCTAssertEqual(popup.selection?.engineGPU, .apple)
  }
}

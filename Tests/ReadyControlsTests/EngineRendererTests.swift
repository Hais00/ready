// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import XCTest

@testable import LauncherCore
@testable import ReadyLauncher

/// What draws a Windows game on the Apple GPU or on a card, in both Wines.
final class EngineRendererTests: XCTestCase {
  private typealias Machine = EngineRenderer.Machine
  private let all = Set(EngineRenderer.allCases)

  func testACardHasOnlyItsVulkanDriver() {
    for wine in [EngineRenderer.Wine.darwin, .linux] {
      let machine = Machine(wine: wine, gpu: .card, installed: all)
      for choice in EngineRenderer.allCases {
        for apis in [[], ["d3d9"], ["d3d11"], ["d3d12"], ["vulkan"]] {
          XCTAssertEqual(choice.resolved(on: machine, apis: apis, failed: [.vulkan]), .vulkan)
        }
      }
      // Nothing of the Mac's GPU is needed for a card.
      XCTAssertEqual(EngineRenderer.automatic.resolved(on: Machine(wine: wine, gpu: .card, installed: [])), .vulkan)
    }
  }

  func testAutomaticOnTheAppleGPU() {
    func pick(_ wine: EngineRenderer.Wine, _ apis: [String], _ architecture: BinaryArchitecture = .x86_64,
              _ installed: Set<EngineRenderer>? = nil, _ failed: Set<EngineRenderer> = []) -> EngineRenderer? {
      EngineRenderer.automatic.resolved(on: Machine(wine: wine, gpu: .apple, installed: installed ?? all), apis: apis,
                                        architecture: architecture, failed: failed)
    }
    XCTAssertEqual(pick(.darwin, ["d3d12"]), .d3dMetal)
    XCTAssertEqual(pick(.darwin, ["d3d11", "d3d9"]), .d3dMetal)
    XCTAssertEqual(pick(.darwin, []), .d3dMetal, "an API chosen while the game runs")
    XCTAssertEqual(pick(.darwin, ["d3d11"], .x86), .vulkan, "D3DMetal is 64-bit only")
    for apis in [["d3d8"], ["d3d9"], ["d3d10"], ["vulkan"]] { XCTAssertEqual(pick(.darwin, apis), .vulkan) }
    XCTAssertEqual(pick(.darwin, ["d3d12"], .x86_64, [.vulkan]), .vulkan)
    XCTAssertNil(pick(.darwin, ["d3d12"], .x86_64, []))
    for apis in [[], ["d3d9"], ["d3d11"], ["d3d12"], ["vulkan"]] { XCTAssertEqual(pick(.linux, apis), .vulkan) }
    XCTAssertEqual(pick(.linux, [], .x86_64, [.dxmt]), .dxmt)
    // After a failure the next one that can serve the game, and the best again when none is left.
    XCTAssertEqual(pick(.darwin, ["d3d12"], .x86_64, nil, [.d3dMetal]), .vulkan)
    XCTAssertEqual(pick(.darwin, ["d3d12"], .x86_64, nil, [.d3dMetal, .vulkan]), .d3dMetal)
    XCTAssertEqual(pick(.darwin, ["d3d9"], .x86_64, nil, [.vulkan]), .vulkan, "D3DMetal has no Direct3D 9")
    XCTAssertEqual(pick(.linux, ["d3d11"], .x86_64, nil, [.vulkan]), .vulkan, "DXMT has another prefix, with other saves")
  }

  /// The renderers of the Linux Wine have a prefix each, with its own saves: Automatic stays where the game was played.
  func testALinuxTitleStaysWithTheRendererItUsedLast() throws {
    let linux = Machine(wine: .linux, gpu: .apple, installed: all)
    XCTAssertEqual(EngineRenderer.automatic.resolved(on: linux, current: .dxmt), .dxmt)
    XCTAssertEqual(EngineRenderer.automatic.resolved(on: linux, failed: [.dxmt], current: .dxmt), .dxmt)
    XCTAssertEqual(EngineRenderer.vulkan.resolved(on: linux, current: .dxmt), .vulkan, "the player's choice")
    XCTAssertEqual(EngineRenderer.automatic.resolved(on: Machine(wine: .linux, gpu: .apple, installed: [.vulkan]), current: .dxmt), .vulkan)
    XCTAssertEqual(EngineRenderer.automatic.resolved(on: Machine(wine: .linux, gpu: .card, installed: all), current: .dxmt), .vulkan)
    XCTAssertEqual(EngineRenderer.automatic.resolved(on: Machine(wine: .darwin, gpu: .apple, installed: all), current: .vulkan), .d3dMetal)

    let fm = FileManager.default
    let home = fm.temporaryDirectory.appendingPathComponent("ready-last-" + UUID().uuidString)
    defer { try? fm.removeItem(at: home) }
    func play(_ prefix: LinuxWinePrefix, _ time: TimeInterval) throws {
      let folder = home.appendingPathComponent(prefix.rawValue)
      try fm.createDirectory(at: folder, withIntermediateDirectories: true)
      let registry = folder.appendingPathComponent("user.reg")
      try Data().write(to: registry)
      try fm.setAttributes([.modificationDate: Date(timeIntervalSince1970: time)], ofItemAtPath: registry.path)
    }
    XCTAssertNil(ReadyLinuxWineProfile.lastRenderer(home: home))
    try play(.apple, 100)
    XCTAssertEqual(ReadyLinuxWineProfile.lastRenderer(home: home), .dxmt)
    try play(.vulkan, 200)
    XCTAssertEqual(ReadyLinuxWineProfile.lastRenderer(home: home), .vulkan)
    try play(.apple, 300)
    XCTAssertEqual(ReadyLinuxWineProfile.lastRenderer(home: home), .dxmt)
  }

  /// A prefix with a save linked to the cloud was in use: the other renderer's older save must not go there.
  func testALinkedSaveIsSeenForItsOwnPrefixOnly() throws {
    let root = FileManager.default.temporaryDirectory.resolvingSymlinksInPath().appendingPathComponent("ready-linked-" + UUID().uuidString)
    defer { try? FileManager.default.removeItem(at: root) }
    let person = UUID()
    func linked(_ store: Store, _ app: String, _ prefix: LinuxWinePrefix) -> Bool {
      GameCloudSyncStore.isLinked(root: root, profile: person, store: store, appID: app, prefix: prefix)
    }
    XCTAssertFalse(linked(.steam, "10", .vulkan))
    for (provider, app) in [("SteamCloud", "10"), ("EpicCloud", SafePath.key("Sugar"))] {
      let folder = root.appendingPathComponent("Profiles/\(person.uuidString)/\(provider)/account/\(app)")
      try FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
      try Data("[]".utf8).write(to: folder.appendingPathComponent("w.linux-prefix-vulkan.json"))
    }
    XCTAssertTrue(linked(.steam, "10", .vulkan))
    XCTAssertTrue(linked(.epic, "Sugar", .vulkan))
    XCTAssertFalse(linked(.steam, "10", .apple))
    XCTAssertFalse(linked(.steam, "11", .vulkan))
    XCTAssertFalse(linked(.local, "10", .vulkan))
  }

  func testThePlayersChoiceWinsWhereItExists() {
    let darwin = Machine(wine: .darwin, gpu: .apple, installed: all), linux = Machine(wine: .linux, gpu: .apple, installed: all)
    XCTAssertEqual(EngineRenderer.vulkan.resolved(on: darwin, apis: ["d3d12"], failed: [.vulkan]), .vulkan)
    XCTAssertEqual(EngineRenderer.d3dMetal.resolved(on: darwin, apis: ["d3d9"]), .d3dMetal)
    XCTAssertEqual(EngineRenderer.dxmt.resolved(on: linux, apis: ["d3d12"]), .dxmt)
    // Chosen for the other Wine, or no longer in this app: as in Automatic.
    XCTAssertEqual(EngineRenderer.dxmt.resolved(on: darwin, apis: ["d3d12"]), .d3dMetal)
    XCTAssertEqual(EngineRenderer.d3dMetal.resolved(on: linux), .vulkan)
    XCTAssertEqual(EngineRenderer.d3dMetal.resolved(on: Machine(wine: .darwin, gpu: .apple, installed: [.vulkan])), .vulkan)
  }

  func testFailuresAreKeptPerGameUntilTheChoiceChanges() throws {
    let suite = "renderer-" + UUID().uuidString
    let defaults = try XCTUnwrap(UserDefaults(suiteName: suite))
    defer { defaults.removePersistentDomain(forName: suite) }
    let person = UUID()
    func failed(_ game: String = "a") -> Set<EngineRenderer> { EngineRendererChoice.failed(profile: person, gameID: game, defaults: defaults) }
    XCTAssertEqual(EngineRendererChoice.load(profile: person, gameID: "a", defaults: defaults), .automatic)
    EngineRendererChoice.recordFailure(.d3dMetal, profile: person, gameID: "a", defaults: defaults)
    EngineRendererChoice.recordFailure(.vulkan, profile: person, gameID: "a", defaults: defaults)
    XCTAssertEqual(failed(), [.d3dMetal, .vulkan])
    XCTAssertEqual(failed("b"), [])
    // Saving the options without touching the renderer keeps what was learned.
    EngineRendererChoice.save(.automatic, profile: person, gameID: "a", defaults: defaults)
    XCTAssertEqual(failed(), [.d3dMetal, .vulkan])
    EngineRendererChoice.save(.vulkan, profile: person, gameID: "a", defaults: defaults)
    XCTAssertEqual(EngineRendererChoice.load(profile: person, gameID: "a", defaults: defaults), .vulkan)
    XCTAssertEqual(failed(), [])
    // Another build of Ready tries everything again.
    defaults.set(["another build", "vulkan"], forKey: "engineRenderer.\(person.uuidString).a.failed")
    XCTAssertEqual(failed(), [])
  }

  func testALinuxTitleWithoutACardUsesNoCardSwitches() {
    XCTAssertEqual(ReadyWineRoute.apple.selection, ["READY_WINE_GPU": "0", "READY_APPLE_VULKAN": "1"])
    XCTAssertNil(ReadyWineRoute.apple.card)
    XCTAssertFalse(ReadyWineRoute.apple.sharedLinux)
    XCTAssertFalse(ReadyWineRoute.apple.monitor)
  }

  /// The user's folder follows the first launch with the other renderer, whole, and never again.
  func testTheOtherPrefixStartsWithTheSameUserFolder() throws {
    let fm = FileManager.default
    let home = fm.temporaryDirectory.resolvingSymlinksInPath().appendingPathComponent("ready-renderer-" + UUID().uuidString)
    defer { try? fm.removeItem(at: home) }
    let save = "drive_c/users/steamuser/Saved Games/slot.sav"
    func file(_ prefix: LinuxWinePrefix) -> URL { home.appendingPathComponent(prefix.rawValue + "/" + save) }
    try fm.createDirectory(at: file(.apple).deletingLastPathComponent(), withIntermediateDirectories: true, attributes: [.posixPermissions: 0o700])
    try Data("uno".utf8).write(to: file(.apple))
    try ReadyLinuxWineProfile.adoptUserFiles(home: home, prefix: .vulkan)
    XCTAssertEqual(try String(contentsOf: file(.vulkan), encoding: .utf8), "uno")
    XCTAssertEqual(try fm.contentsOfDirectory(atPath: home.appendingPathComponent(LinuxWinePrefix.vulkan.rawValue).path), ["drive_c"])
    try Data("due".utf8).write(to: file(.apple))
    try ReadyLinuxWineProfile.adoptUserFiles(home: home, prefix: .vulkan)
    XCTAssertEqual(try String(contentsOf: file(.vulkan), encoding: .utf8), "uno")
    XCTAssertEqual(try String(contentsOf: file(.apple), encoding: .utf8), "due")
  }

  @MainActor func testOptionsOfferARendererOnlyOnTheAppleGPU() throws {
    let windows = GameVariant(id: "w", platform: .windows, executable: "/g/a.exe", installed: true)
    let game = Game(id: "local:1", store: .local, storeID: "", title: "Gioco di prova", variants: [windows])
    let person = UUID()
    defer { EngineRendererChoice.save(.automatic, profile: person, gameID: game.id) }
    EngineRendererChoice.save(.vulkan, profile: person, gameID: game.id)
    let card = ExternalGPUDeviceInfo(vendorID: 0x10de, deviceID: 0x1e07, pciRegistryID: .max - 1, pciBus: 5, pciSlot: "Slot-1", isTunnelled: true)
    func popup(_ devices: [ExternalGPUDeviceInfo], _ gpu: EngineGPUChoice) -> GameOptionsPopup {
      GameOptionsPopup(game: game, selectedVariantID: "w", profileID: person, engineGPUOptions: EngineGPUOption.available(devices: devices),
                       savedEngineGPU: gpu, rendererOptions: { wine in
        (wine == .darwin ? [.automatic, .vulkan, .d3dMetal] : [.automatic, .vulkan, .dxmt]).map { EngineRendererOption($0, wine: wine) }
      })
    }
    func shown(_ options: GameOptionsPopup) -> [String] {
      options.frame = NSRect(x: 0, y: 0, width: 1000, height: 700)
      options.focusInitial()
      _ = options.handleController(.move(.down))
      XCTAssertEqual(options.draftSnapshot.section, "graphics")
      func buttons(_ view: NSView) -> [NSButton] { (view as? NSButton).map { [$0] } ?? view.subviews.flatMap(buttons) }
      return buttons(options).filter { !$0.isHidden }.compactMap(\.identifier?.rawValue)
        .filter { $0.hasPrefix("game.options.renderer.") }.map { String($0.dropFirst("game.options.renderer.".count)) }
    }
    XCTAssertEqual(shown(popup([], .automatic)), ["automatic", "vulkan", "d3dMetal"])
    XCTAssertEqual(shown(popup([card], .apple)), ["automatic", "vulkan", "d3dMetal"])
    XCTAssertEqual(shown(popup([card], .automatic)), [])
    XCTAssertEqual(shown(popup([card], .external(vendorID: 0x10de))), [])
    XCTAssertEqual(shown(popup([], .external(vendorID: 0x10de))), [], "its card is away, and the launch asks for it")
    // Without D3DMetal there is one renderer, and the page does not ask for a choice.
    func asks(_ options: GameOptionsPopup) -> Bool {
      _ = shown(options)
      func texts(_ view: NSView) -> [String] { ((view as? NSTextField).map { [$0.stringValue] } ?? []) + view.subviews.flatMap(texts) }
      return texts(options).contains(loc("Scegli la GPU per la versione Windows e che cosa disegna il gioco sulla GPU Apple."))
    }
    XCTAssertFalse(asks(GameOptionsPopup(game: game, selectedVariantID: "w", profileID: person, engineGPUOptions: EngineGPUOption.available(devices: []),
                                         savedEngineGPU: .automatic, rendererOptions: { _ in [] })))
    XCTAssertTrue(asks(popup([], .automatic)))
    // DLSS on MetalFX: only where D3DMetal can draw, off until asked.
    func metalFX(_ options: GameOptionsPopup) -> NSButton? {
      _ = shown(options)
      func buttons(_ view: NSView) -> [NSButton] { (view as? NSButton).map { [$0] } ?? view.subviews.flatMap(buttons) }
      return buttons(options).first { $0.identifier?.rawValue == "game.options.metalfx" && !$0.isHidden }
    }
    XCTAssertNil(metalFX(popup([], .automatic)), "Vulkan is chosen")
    EngineRendererChoice.save(.automatic, profile: person, gameID: game.id)
    XCTAssertNil(metalFX(popup([card], .automatic)), "the card draws")
    let options = popup([], .automatic)
    let button = try XCTUnwrap(metalFX(options))
    XCTAssertEqual(options.selection?.metalFX, false)
    button.performClick(nil)
    XCTAssertEqual(options.selection?.metalFX, true)
    defer { EngineRendererChoice.saveMetalFX(false, profile: person, gameID: game.id) }
    EngineRendererChoice.saveMetalFX(true, profile: person, gameID: game.id)
    XCTAssertEqual(popup([], .automatic).selection?.metalFX, true)
    EngineRendererChoice.save(.vulkan, profile: person, gameID: game.id)
    // The same button serves both Wines, each with its own words.
    XCTAssertNotEqual(EngineRendererOption(.automatic, wine: .darwin).detail, EngineRendererOption(.automatic, wine: .linux).detail)
    // The saved choice is kept, card or not.
    XCTAssertEqual(popup([], .automatic).selection?.engineRenderer, .vulkan)
    XCTAssertEqual(popup([card], .automatic).selection?.engineRenderer, .vulkan)
    XCTAssertNil(GameOptionsPopup(game: game, selectedVariantID: "w", profileID: person).selection?.engineRenderer)
  }
}

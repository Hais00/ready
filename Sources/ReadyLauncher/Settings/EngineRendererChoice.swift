// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import LauncherCore

/// The renderer of a Windows game in Ready's engine (Opzioni del gioco › Grafica), per profile and game. It is
/// kept while a card draws the game, which has only its Vulkan driver, and applies on the Apple GPU.
enum EngineRendererChoice {
  private static func key(_ profile: UUID, _ gameID: String) -> String { "engineRenderer." + profile.uuidString + "." + gameID }

  static func load(profile: UUID, gameID: String, defaults: UserDefaults = .standard) -> EngineRenderer {
    defaults.string(forKey: key(profile, gameID)).flatMap(EngineRenderer.init(rawValue:)) ?? .automatic
  }

  static func save(_ choice: EngineRenderer, profile: UUID, gameID: String, defaults: UserDefaults = .standard) {
    let key = key(profile, gameID)
    // A choice made now is worth a new try of what failed before.
    if choice != load(profile: profile, gameID: gameID, defaults: defaults) { defaults.removeObject(forKey: key + ".failed") }
    if choice == .automatic { defaults.removeObject(forKey: key) } else { defaults.set(choice.rawValue, forKey: key) }
  }

  /// Apple's DLSS on MetalFX, for the games that have DLSS. Off unless asked: with it D3DMetal calls itself an NVIDIA card.
  static func metalFX(profile: UUID, gameID: String, defaults: UserDefaults = .standard) -> Bool {
    defaults.bool(forKey: key(profile, gameID) + ".metalFX")
  }

  static func saveMetalFX(_ on: Bool, profile: UUID, gameID: String, defaults: UserDefaults = .standard) {
    let key = key(profile, gameID) + ".metalFX"
    if on { defaults.set(true, forKey: key) } else { defaults.removeObject(forKey: key) }
  }

  // MARK: What this app has

  static func machine(wine: EngineRenderer.Wine, gpu: EngineRenderer.GPU) -> EngineRenderer.Machine {
    .init(wine: wine, gpu: gpu, installed: wine == .darwin ? darwin : linux)
  }

  private static let contents = Bundle.main.bundleURL.appendingPathComponent("Contents", isDirectory: true)

  /// Mesa's Vulkan driver on Metal, for both Wines (Engine/KosmicKrisp).
  static let kosmicKrisp = ["Resources/Engine/apple/kosmickrisp_icd.json", "Frameworks/libvulkan_kosmickrisp.dylib"]
    .allSatisfy { FileManager.default.isReadableFile(atPath: contents.appendingPathComponent($0).path) }

  /// D3DMetal arrives with Ready's setup, and the player can remove it. What it does not draw needs KosmicKrisp.
  private static var darwin: Set<EngineRenderer> {
    !kosmicKrisp ? [] : D3DMetalToolkit.isInstalled() ? [.vulkan, .d3dMetal] : [.vulkan]
  }

  private static let linux: Set<EngineRenderer> = {
    let has = ReadyLinuxWineProfile.packagedRenderers()
    return kosmicKrisp ? has : has.subtracting([.vulkan])
  }()

  // MARK: Automatic

  /// The renderer of the next launch. Nil: this app has none for the game.
  static func resolved(profile: UUID, gameID: String, wine: EngineRenderer.Wine, gpu: EngineRenderer.GPU, apis: [String] = [],
                       architecture: BinaryArchitecture = .unknown, current: EngineRenderer? = nil) -> EngineRenderer? {
    load(profile: profile, gameID: gameID).resolved(on: machine(wine: wine, gpu: gpu), apis: apis, architecture: architecture,
                                                    failed: failed(profile: profile, gameID: gameID), current: current)
  }

  /// Renderers that ended this game before its first frame, with this build of Ready: another may do better.
  static func failed(profile: UUID, gameID: String, defaults: UserDefaults = .standard) -> Set<EngineRenderer> {
    guard let saved = defaults.stringArray(forKey: key(profile, gameID) + ".failed"), saved.first == build else { return [] }
    return Set(saved.dropFirst().compactMap(EngineRenderer.init(rawValue:)))
  }

  static func recordFailure(_ renderer: EngineRenderer, profile: UUID, gameID: String, defaults: UserDefaults = .standard) {
    let all = failed(profile: profile, gameID: gameID, defaults: defaults).union([renderer])
    defaults.set([build] + all.map(\.rawValue).sorted(), forKey: key(profile, gameID) + ".failed")
  }

  private static let build = Bundle.main.object(forInfoDictionaryKey: "CFBundleVersion") as? String ?? "development"
}

/// One renderer in the game options.
struct EngineRendererOption: Equatable {
  let choice: EngineRenderer
  let title: String
  let detail: String

  /// Automatic and what this Wine has for the Apple GPU. Empty when there is nothing to choose.
  static func available(wine: EngineRenderer.Wine) -> [EngineRendererOption] {
    let present = EngineRendererChoice.machine(wine: wine, gpu: .apple).renderers
    return present.count < 2 ? [] : ([.automatic] + present).map { Self($0, wine: wine) }
  }

  init(_ choice: EngineRenderer, wine: EngineRenderer.Wine) {
    self.choice = choice
    title = loc("Renderer · %1$@", choice.name)
    switch choice {
    case .automatic:
      detail = wine == .linux ? loc("Il più adatto al gioco.") : loc("Il più adatto al gioco. Se il gioco si chiude prima della prima immagine, il prossimo avvio prova quello successivo.")
    case .vulkan:
      detail = loc("Direct3D 8–12 e Vulkan con KosmicKrisp.")
    case .d3dMetal:
      detail = loc("Direct3D 11 e 12 a 64 bit con il Game Porting Toolkit. Il resto usa KosmicKrisp.")
    case .dxmt:
      detail = loc("Solo Direct3D 10 e 11, su Metal. Impostazioni e salvataggi locali restano separati da quelli dell’altro renderer.")
    }
  }
}

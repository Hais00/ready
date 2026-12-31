// SPDX-License-Identifier: GPL-3.0-only
import Foundation

/// What draws a Windows game in Ready's own engine. A renderer serves every graphics API: a game picks its
/// API while it runs, often after its launcher or from its own settings, so the choice never depends on
/// having guessed it.
public enum EngineRenderer: String, Codable, CaseIterable, Sendable {
  /// The best renderer for this game, Wine and GPU, and the next one after a failure.
  case automatic
  /// DXVK (Direct3D 8 to 11) and vkd3d-proton (12) on the GPU's Vulkan driver, which Vulkan games use as it is:
  /// NVIDIA's or RADV on an external card, KosmicKrisp on the Apple GPU.
  case vulkan
  /// Apple's D3DMetal for 64-bit Direct3D 10, 11 and 12. Everything else goes as in `vulkan`.
  case d3dMetal
  /// DXMT, Direct3D 10 and 11 on Metal, in the Linux Wine. Wine's own wined3d is in neither list: it needs the
  /// Mac's OpenGL, which Ready's window cannot host, and covers less than DXVK.
  case dxmt

  /// Proper names, the same in every language.
  public var name: String {
    switch self {
    case .automatic: return loc("Automatico")
    case .vulkan: return "DXVK · VKD3D"
    case .d3dMetal: return "D3DMetal"
    case .dxmt: return "DXMT"
    }
  }

  public enum Wine: Sendable { case darwin, linux }
  public enum GPU: Sendable { case apple, card }

  /// One launch: where the game runs and what this app has for it.
  public struct Machine: Sendable {
    public var wine: Wine
    public var gpu: GPU
    public var installed: Set<EngineRenderer>
    public init(wine: Wine, gpu: GPU, installed: Set<EngineRenderer>) {
      self.wine = wine
      self.gpu = gpu
      self.installed = installed
    }

    /// Best first. A card has its Vulkan driver and nothing else: the others draw on the Mac's GPU.
    public var renderers: [EngineRenderer] {
      let all: [EngineRenderer]
      switch (gpu, wine) {
      case (.card, _): return [.vulkan]
      case (.apple, .darwin): all = [.d3dMetal, .vulkan]
      case (.apple, .linux): all = [.vulkan, .dxmt]
      }
      return all.filter(installed.contains)
    }
  }

  /// Whether the renderer has something of its own for a game with these APIs. Empty: not known, so it may.
  func serves(_ apis: Set<String>, _ architecture: BinaryArchitecture) -> Bool {
    switch self {
    case .automatic: return false
    case .vulkan: return true
    case .d3dMetal: return architecture != .x86 && (apis.isEmpty || !apis.isDisjoint(with: ["d3d11", "d3d12"]))
    case .dxmt: return apis.isEmpty || !apis.isDisjoint(with: ["d3d10", "d3d11"])
    }
  }

  /// The renderer of this launch. The player's choice wins while this Wine and GPU have it; otherwise, and in
  /// Automatic, the best one that serves the game and has not failed with it. Nil: nothing here can draw it.
  /// In the Linux Wine the renderers have a prefix each, and going over to the other one unasked could show the player
  /// older saves: a failure changes nothing, and Automatic stays with the one this game used last (`current`).
  public func resolved(on machine: Machine, apis: [String] = [], architecture: BinaryArchitecture = .unknown,
                       failed: Set<EngineRenderer> = [], current: EngineRenderer? = nil) -> EngineRenderer? {
    let present = machine.renderers
    if present.contains(self) { return self }
    if machine.wine == .linux, let current, present.contains(current) { return current }
    let able = present.filter { $0.serves(Set(apis), architecture) }
    // When every one of them has failed, the best again: the cause may be gone (an update, free memory).
    return able.first { !failed.contains($0) || machine.wine == .linux } ?? able.first
  }
}

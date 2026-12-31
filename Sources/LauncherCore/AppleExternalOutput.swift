// SPDX-License-Identifier: GPL-3.0-only
import Foundation

/// Identity of the connection that will carry the Apple-to-Linux frame bridge.
/// All four fields are required so a selection cannot survive a reconnect or
/// server restart by matching only a session UUID.
public struct AppleExternalOutputSessionLineage: Codable, Equatable {
  public let sessionID: UUID
  public let connectionGeneration: UInt64
  public let controlSessionID: UInt64
  public let serverGeneration: UInt64

  public init(
    sessionID: UUID, connectionGeneration: UInt64, controlSessionID: UInt64,
    serverGeneration: UInt64
  ) throws {
    guard connectionGeneration > 0, controlSessionID > 0, serverGeneration > 0 else {
      throw LauncherError.invalid(loc("External output requires a complete live session lineage."))
    }
    self.sessionID = sessionID
    self.connectionGeneration = connectionGeneration
    self.controlSessionID = controlSessionID
    self.serverGeneration = serverGeneration
  }

  private enum CodingKeys: String, CodingKey {
    case sessionID, connectionGeneration, controlSessionID, serverGeneration
  }

  public init(from decoder: Decoder) throws {
    let c = try decoder.container(keyedBy: CodingKeys.self)
    do {
      try self.init(
        sessionID: c.decode(UUID.self, forKey: .sessionID),
        connectionGeneration: c.decode(UInt64.self, forKey: .connectionGeneration),
        controlSessionID: c.decode(UInt64.self, forKey: .controlSessionID),
        serverGeneration: c.decode(UInt64.self, forKey: .serverGeneration))
    } catch {
      throw AppleExternalOutputValidation.decodingError(decoder, error)
    }
  }
}

/// Pinned local output-provider identity. The provider must resolve these
/// hashes against its current installed files during preflight; saved identity
/// fields alone never establish provider availability.
public struct AppleExternalOutputProviderIdentity: Codable, Equatable {
  public let identifier: String
  public let version: String
  public let manifestSHA256: String
  public let binarySHA256: String

  public init(
    identifier: String, version: String, manifestSHA256: String, binarySHA256: String
  ) throws {
    self.identifier = try AppleExternalOutputValidation.safeToken(identifier, field: "provider")
    self.version = try AppleExternalOutputValidation.safeToken(version, field: "provider version")
    self.manifestSHA256 = try AppleExternalOutputValidation.sha256(manifestSHA256)
    self.binarySHA256 = try AppleExternalOutputValidation.sha256(binarySHA256)
  }

  private enum CodingKeys: String, CodingKey { case identifier, version, manifestSHA256, binarySHA256 }
  public init(from decoder: Decoder) throws {
    let c = try decoder.container(keyedBy: CodingKeys.self)
    do {
      try self.init(
        identifier: c.decode(String.self, forKey: .identifier),
        version: c.decode(String.self, forKey: .version),
        manifestSHA256: c.decode(String.self, forKey: .manifestSHA256),
        binarySHA256: c.decode(String.self, forKey: .binarySHA256))
    } catch {
      throw AppleExternalOutputValidation.decodingError(decoder, error)
    }
  }
}

/// Pinned identity for the frame producer/consumer bridge. It does not claim a
/// producer is attached; attachment is awaited after the game process spawns.
public struct AppleExternalFrameBridgeIdentity: Codable, Equatable {
  public let identifier: String
  public let version: String
  public let schemaSHA256: String
  public let producerBinarySHA256: String
  public let consumerBinarySHA256: String

  public init(
    identifier: String, version: String, schemaSHA256: String,
    producerBinarySHA256: String, consumerBinarySHA256: String
  ) throws {
    self.identifier = try AppleExternalOutputValidation.safeToken(identifier, field: "frame bridge")
    self.version = try AppleExternalOutputValidation.safeToken(version, field: "frame bridge version")
    self.schemaSHA256 = try AppleExternalOutputValidation.sha256(schemaSHA256)
    self.producerBinarySHA256 = try AppleExternalOutputValidation.sha256(producerBinarySHA256)
    self.consumerBinarySHA256 = try AppleExternalOutputValidation.sha256(consumerBinarySHA256)
  }

  private enum CodingKeys: String, CodingKey {
    case identifier, version, schemaSHA256, producerBinarySHA256, consumerBinarySHA256
  }
  public init(from decoder: Decoder) throws {
    let c = try decoder.container(keyedBy: CodingKeys.self)
    do {
      try self.init(
        identifier: c.decode(String.self, forKey: .identifier),
        version: c.decode(String.self, forKey: .version),
        schemaSHA256: c.decode(String.self, forKey: .schemaSHA256),
        producerBinarySHA256: c.decode(String.self, forKey: .producerBinarySHA256),
        consumerBinarySHA256: c.decode(String.self, forKey: .consumerBinarySHA256))
    } catch {
      throw AppleExternalOutputValidation.decodingError(decoder, error)
    }
  }
}

/// Canonical hash of the installed D3DMetal or DXMT renderer payload selected
/// for this launch. It is distinct from both Wine and the external display
/// provider identities.
public struct AppleLocalRendererProviderIdentity: Codable, Equatable {
  public let engine: GraphicsEngine
  public let payloadSHA256: String

  public init(engine: GraphicsEngine, payloadSHA256: String) throws {
    guard engine == .d3dMetal || engine == .dxmtMetal else {
      throw LauncherError.unavailable(loc("Only D3DMetal and DXMT have a local Apple renderer identity here."))
    }
    self.engine = engine
    self.payloadSHA256 = try AppleExternalOutputValidation.sha256(payloadSHA256)
  }

  private enum CodingKeys: String, CodingKey { case engine, payloadSHA256 }
  public init(from decoder: Decoder) throws {
    let c = try decoder.container(keyedBy: CodingKeys.self)
    do {
      try self.init(
        engine: c.decode(GraphicsEngine.self, forKey: .engine),
        payloadSHA256: c.decode(String.self, forKey: .payloadSHA256))
    } catch {
      throw AppleExternalOutputValidation.decodingError(decoder, error)
    }
  }
}

/// One explicit per-launch choice. `localMetalRegistryID` identifies only the
/// Apple renderer device. The external target is selected independently by its
/// Vulkan UUID and live connector generation.
public struct AppleExternalOutputSelection: Codable, Equatable {
  public let profileID: UUID
  public let gameID: String
  public let expectedLocalEngine: GraphicsEngine
  public let localRendererProvider: AppleLocalRendererProviderIdentity
  public let localMetalRegistryID: UInt64
  public let externalAdapterVulkanUUID: String
  public let connectorID: String
  public let outputGeneration: UInt64
  public let wineRuntimeIdentitySHA256: String
  public let sessionLineage: AppleExternalOutputSessionLineage
  public let provider: AppleExternalOutputProviderIdentity
  public let frameBridge: AppleExternalFrameBridgeIdentity

  public init(
    profileID: UUID, gameID: String, expectedLocalEngine: GraphicsEngine,
    localRendererProvider: AppleLocalRendererProviderIdentity,
    localMetalRegistryID: UInt64, externalAdapterVulkanUUID: String,
    connectorID: String, outputGeneration: UInt64, wineRuntimeIdentitySHA256: String,
    sessionLineage: AppleExternalOutputSessionLineage,
    provider: AppleExternalOutputProviderIdentity,
    frameBridge: AppleExternalFrameBridgeIdentity
  ) throws {
    guard expectedLocalEngine == .d3dMetal || expectedLocalEngine == .dxmtMetal else {
      throw LauncherError.unavailable(loc("External monitor output requires a local D3DMetal or DXMT engine."))
    }
    guard localRendererProvider.engine == expectedLocalEngine else {
      throw LauncherError.invalid(loc("The local renderer payload identity does not match the selected engine."))
    }
    guard localMetalRegistryID > 0, outputGeneration > 0 else {
      throw LauncherError.invalid(loc("The local renderer and external connector generations must be nonzero."))
    }
    self.profileID = profileID
    self.gameID = try AppleExternalOutputValidation.safeToken(gameID, field: "game ID")
    self.expectedLocalEngine = expectedLocalEngine
    self.localRendererProvider = localRendererProvider
    self.localMetalRegistryID = localMetalRegistryID
    self.externalAdapterVulkanUUID = try AppleExternalOutputValidation.vulkanUUID(externalAdapterVulkanUUID)
    self.connectorID = try AppleExternalOutputValidation.safeToken(connectorID, field: "connector ID")
    self.outputGeneration = outputGeneration
    self.wineRuntimeIdentitySHA256 = try AppleExternalOutputValidation.sha256(wineRuntimeIdentitySHA256)
    self.sessionLineage = sessionLineage
    self.provider = provider
    self.frameBridge = frameBridge
  }

  public func validateRequest(profile: UUID, gameID: String, platform: GamePlatform) throws {
    guard profileID == profile, self.gameID == gameID else {
      throw LauncherError.invalid(loc("External output selection belongs to a different profile or game."))
    }
    guard platform == .windows else {
      throw LauncherError.unavailable(loc("Apple external monitor output is available only for Windows/Wine games."))
    }
  }

  public func validateResolvedEngine(_ engine: GraphicsEngine) throws {
    guard engine == expectedLocalEngine, engine == .d3dMetal || engine == .dxmtMetal else {
      throw LauncherError.unavailable(loc("The resolved local renderer does not match the explicit external output selection."))
    }
  }

  private enum CodingKeys: String, CodingKey {
    case profileID, gameID, expectedLocalEngine, localMetalRegistryID
    case externalAdapterVulkanUUID, connectorID, outputGeneration, wineRuntimeIdentitySHA256
    case localRendererProvider, sessionLineage, provider, frameBridge
  }
  public init(from decoder: Decoder) throws {
    let c = try decoder.container(keyedBy: CodingKeys.self)
    do {
      try self.init(
        profileID: c.decode(UUID.self, forKey: .profileID),
        gameID: c.decode(String.self, forKey: .gameID),
        expectedLocalEngine: c.decode(GraphicsEngine.self, forKey: .expectedLocalEngine),
        localRendererProvider: c.decode(AppleLocalRendererProviderIdentity.self, forKey: .localRendererProvider),
        localMetalRegistryID: c.decode(UInt64.self, forKey: .localMetalRegistryID),
        externalAdapterVulkanUUID: c.decode(String.self, forKey: .externalAdapterVulkanUUID),
        connectorID: c.decode(String.self, forKey: .connectorID),
        outputGeneration: c.decode(UInt64.self, forKey: .outputGeneration),
        wineRuntimeIdentitySHA256: c.decode(String.self, forKey: .wineRuntimeIdentitySHA256),
        sessionLineage: c.decode(AppleExternalOutputSessionLineage.self, forKey: .sessionLineage),
        provider: c.decode(AppleExternalOutputProviderIdentity.self, forKey: .provider),
        frameBridge: c.decode(AppleExternalFrameBridgeIdentity.self, forKey: .frameBridge))
    } catch {
      throw AppleExternalOutputValidation.decodingError(decoder, error)
    }
  }
}

/// A request is only a preference. A trusted live validator must resolve the
/// current Metal renderer, Wine/provider files, session lineage, Vulkan adapter
/// and connector before it can create an admission.
public struct AppleExternalOutputRequest: Equatable {
  public let selection: AppleExternalOutputSelection
  public init(selection: AppleExternalOutputSelection) { self.selection = selection }
  public func validateBinding(profile: UUID, gameID: String, platform: GamePlatform) throws {
    try selection.validateRequest(profile: profile, gameID: gameID, platform: platform)
  }
}

/// The per-launch local-output request overrides only the stored remote route
/// lookup for that launch. It never mutates the saved remote selection.
public enum AppleExternalOutputLaunchPolicy {
  public static func validateNoConflictingRequests(
    localAppleExternalOutputRequest: AppleExternalOutputRequest?,
    hasExplicitExternalGPURequest: Bool
  ) throws {
    guard localAppleExternalOutputRequest == nil || !hasExplicitExternalGPURequest else {
      throw LauncherError.invalid(loc("Remote Vulkan rendering and local Apple external output cannot be requested together."))
    }
  }

  public static func resolveStoredExternalGPURequest(
    localAppleExternalOutputRequest: AppleExternalOutputRequest?,
    resolve: () throws -> ExternalGPUExecutionRequest?
  ) throws -> ExternalGPUExecutionRequest? {
    guard localAppleExternalOutputRequest == nil else { return nil }
    return try resolve()
  }
}

/// Resolved live facts returned by the trusted pre-prefix validator. The
/// selection alone is never accepted as proof. `frameProducerAttached` is
/// deliberately absent: the producer is awaited asynchronously after spawn.
public struct AppleExternalOutputAdmission: Equatable {
  public let selection: AppleExternalOutputSelection
  public let resolvedLocalMetalRegistryID: UInt64
  public let resolvedExternalAdapterVulkanUUID: String
  public let resolvedConnectorID: String
  public let resolvedOutputGeneration: UInt64
  public let resolvedWineRuntimeIdentitySHA256: String
  public let resolvedLocalRendererProvider: AppleLocalRendererProviderIdentity
  public let resolvedSessionLineage: AppleExternalOutputSessionLineage
  public let resolvedProvider: AppleExternalOutputProviderIdentity
  public let resolvedFrameBridge: AppleExternalFrameBridgeIdentity
  public let physicalOutputPresent: Bool
  public let providerFilesVerified: Bool
  public let frameBridgeFilesVerified: Bool
  /// The pinned provider can suppress the local Wine window and route frames
  /// only to the selected external display once a producer attaches.
  public let externalOnlyPresentationCapabilityVerified: Bool
  public let observedAt: Date
  public let readRoots: [URL]

  public init(
    selection: AppleExternalOutputSelection, resolvedLocalMetalRegistryID: UInt64,
    resolvedExternalAdapterVulkanUUID: String, resolvedConnectorID: String,
    resolvedOutputGeneration: UInt64, resolvedWineRuntimeIdentitySHA256: String,
    resolvedLocalRendererProvider: AppleLocalRendererProviderIdentity,
    resolvedSessionLineage: AppleExternalOutputSessionLineage,
    resolvedProvider: AppleExternalOutputProviderIdentity,
    resolvedFrameBridge: AppleExternalFrameBridgeIdentity,
    physicalOutputPresent: Bool, providerFilesVerified: Bool,
    frameBridgeFilesVerified: Bool, externalOnlyPresentationCapabilityVerified: Bool,
    observedAt: Date = Date(), readRoots: [URL]
  ) throws {
    self.selection = selection
    self.resolvedLocalMetalRegistryID = resolvedLocalMetalRegistryID
    self.resolvedExternalAdapterVulkanUUID = try AppleExternalOutputValidation.vulkanUUID(resolvedExternalAdapterVulkanUUID)
    self.resolvedConnectorID = try AppleExternalOutputValidation.safeToken(resolvedConnectorID, field: "resolved connector ID")
    self.resolvedOutputGeneration = resolvedOutputGeneration
    self.resolvedWineRuntimeIdentitySHA256 = try AppleExternalOutputValidation.sha256(resolvedWineRuntimeIdentitySHA256)
    self.resolvedLocalRendererProvider = resolvedLocalRendererProvider
    self.resolvedSessionLineage = resolvedSessionLineage
    self.resolvedProvider = resolvedProvider
    self.resolvedFrameBridge = resolvedFrameBridge
    self.physicalOutputPresent = physicalOutputPresent
    self.providerFilesVerified = providerFilesVerified
    self.frameBridgeFilesVerified = frameBridgeFilesVerified
    self.externalOnlyPresentationCapabilityVerified = externalOnlyPresentationCapabilityVerified
    self.observedAt = observedAt
    self.readRoots = readRoots
  }

  public func validate(
    request: AppleExternalOutputRequest, profile: UUID, gameID: String,
    platform: GamePlatform, engine: GraphicsEngine
  ) throws {
    try request.validateBinding(profile: profile, gameID: gameID, platform: platform)
    try selection.validateResolvedEngine(engine)
    let now = Date()
    guard request.selection == selection,
      resolvedLocalMetalRegistryID == selection.localMetalRegistryID,
      resolvedExternalAdapterVulkanUUID == selection.externalAdapterVulkanUUID,
      resolvedConnectorID == selection.connectorID,
      resolvedOutputGeneration == selection.outputGeneration,
      resolvedWineRuntimeIdentitySHA256 == selection.wineRuntimeIdentitySHA256,
      resolvedLocalRendererProvider == selection.localRendererProvider,
      resolvedSessionLineage == selection.sessionLineage,
      resolvedProvider == selection.provider,
      resolvedFrameBridge == selection.frameBridge,
      physicalOutputPresent, providerFilesVerified, frameBridgeFilesVerified,
      externalOnlyPresentationCapabilityVerified,
      observedAt <= now, now.timeIntervalSince(observedAt) <= 10
    else {
      throw LauncherError.unavailable(loc("No current verified Apple-to-external-display output binding is available."))
    }
  }
}

private enum AppleExternalOutputValidation {
  static func safeToken(_ value: String, field: String) throws -> String {
    let cleaned = value.trimmingCharacters(in: .whitespacesAndNewlines)
    guard !cleaned.isEmpty, cleaned.utf8.count <= 256,
      !cleaned.unicodeScalars.contains(where: { CharacterSet.controlCharacters.contains($0) })
    else { throw LauncherError.invalid(loc("Invalid external output %1$@.", field)) }
    return cleaned
  }

  static func sha256(_ value: String) throws -> String {
    let cleaned = value.lowercased()
    guard cleaned.utf8.count == 64,
      cleaned.utf8.allSatisfy({ (48...57).contains($0) || (97...102).contains($0) })
    else { throw LauncherError.invalid(loc("External output identity has an invalid SHA-256 digest.")) }
    return cleaned
  }

  static func vulkanUUID(_ value: String) throws -> String {
    let normalized = value.replacingOccurrences(of: "-", with: "").lowercased()
    guard normalized.utf8.count == 32,
      normalized.utf8.allSatisfy({ (48...57).contains($0) || (97...102).contains($0) }),
      normalized.contains(where: { $0 != "0" })
    else { throw LauncherError.invalid(loc("External adapter Vulkan UUID is invalid.")) }
    return normalized
  }

  static func decodingError(_ decoder: Decoder, _ error: Error) -> DecodingError {
    DecodingError.dataCorrupted(.init(
      codingPath: decoder.codingPath,
      debugDescription: "Invalid Apple external output binding: \(error.localizedDescription)",
      underlyingError: error))
  }
}

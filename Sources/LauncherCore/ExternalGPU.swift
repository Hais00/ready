// SPDX-License-Identifier: GPL-3.0-only
import CryptoKit
import Foundation

/// The vendor identity reported by the remote Linux guest. Local Apple GPUs are
/// deliberately not represented by this type.
public enum ExternalGPUVendor: String, Codable, CaseIterable {
  case amd
  case nvidia

  public var pciVendorID: UInt16 {
    switch self {
    case .amd: return 0x1002
    case .nvidia: return 0x10de
    }
  }
}

public struct ExternalGPUAdapterIdentity: Codable, Equatable, Identifiable {
  public let vendor: ExternalGPUVendor
  public let model: String
  /// Vulkan deviceUUID in normalized, lowercase, 32-character hexadecimal form.
  public let deviceUUID: String
  public let pciDeviceID: UInt16?

  public var id: String { deviceUUID }

  public init(
    vendor: ExternalGPUVendor, model: String, deviceUUID: String, pciDeviceID: UInt16? = nil
  ) throws {
    let cleanedModel = model.trimmingCharacters(in: .whitespacesAndNewlines)
    guard !cleanedModel.isEmpty, !cleanedModel.unicodeScalars.contains(where: { CharacterSet.controlCharacters.contains($0) }) else {
      throw LauncherError.invalid(loc("External GPU model is empty or contains control characters."))
    }
    self.vendor = vendor
    self.model = cleanedModel
    self.deviceUUID = try ExternalGPUValidation.normalizedDeviceUUID(deviceUUID)
    self.pciDeviceID = pciDeviceID
  }

  private enum CodingKeys: String, CodingKey { case vendor, model, deviceUUID, pciDeviceID }

  public init(from decoder: Decoder) throws {
    let container = try decoder.container(keyedBy: CodingKeys.self)
    do {
      try self.init(
        vendor: container.decode(ExternalGPUVendor.self, forKey: .vendor),
        model: container.decode(String.self, forKey: .model),
        deviceUUID: container.decode(String.self, forKey: .deviceUUID),
        pciDeviceID: container.decodeIfPresent(UInt16.self, forKey: .pciDeviceID))
    } catch {
      throw ExternalGPUValidation.decodingError(decoder, error)
    }
  }
}

public enum ExternalGPUTransportKind: String, Codable {
  case remoteLinuxVulkan
}

public enum ExternalGPUControlEndpointKind: String, Codable {
  case unixDomainSocket
  case virtualMachineChannel
}

/// A local IPC address. It cannot encode an arbitrary Internet URL. VM channels
/// are represented by an implementation-owned identifier, not a guest pointer.
public struct ExternalGPUControlEndpoint: Codable, Equatable {
  public let kind: ExternalGPUControlEndpointKind
  public let identifier: String

  public init(unixSocketPath: String) throws {
    try ExternalGPUValidation.validateUnixSocketPath(unixSocketPath)
    kind = .unixDomainSocket
    identifier = unixSocketPath
  }

  public init(virtualMachineChannel identifier: String) throws {
    try ExternalGPUValidation.validateOpaqueIdentifier(identifier, field: loc("VM channel"))
    kind = .virtualMachineChannel
    self.identifier = identifier
  }

  public var launchIdentifier: String {
    switch kind {
    case .unixDomainSocket: return "unix:\(identifier)"
    case .virtualMachineChannel: return "vm:\(identifier)"
    }
  }

  private enum CodingKeys: String, CodingKey { case kind, identifier }

  public init(from decoder: Decoder) throws {
    let container = try decoder.container(keyedBy: CodingKeys.self)
    do {
      switch try container.decode(ExternalGPUControlEndpointKind.self, forKey: .kind) {
      case .unixDomainSocket:
        try self.init(unixSocketPath: container.decode(String.self, forKey: .identifier))
      case .virtualMachineChannel:
        try self.init(virtualMachineChannel: container.decode(String.self, forKey: .identifier))
      }
    } catch {
      throw ExternalGPUValidation.decodingError(decoder, error)
    }
  }
}

public enum ExternalGPUVulkanStreamImplementation: String, Codable, CaseIterable {
  case mesaVenus
}

/// Identity of the generated Vulkan command stream above control IPC. A
/// control-protocol fixture is never a Vulkan transport implementation.
public struct ExternalGPUVulkanStreamIdentity: Codable, Equatable {
  public let implementation: ExternalGPUVulkanStreamImplementation
  /// Encoder and decoder provenance can have different release formats, such
  /// as a git commit on one side and an archive digest on the other.
  public let hostClientSourceIdentity: String
  public let guestServerSourceIdentity: String
  public let protocolSchemaSHA256: String
  public let hostClientSHA256: String
  public let guestServerSHA256: String

  public var identitySHA256: String {
    (try? ExternalGPUExecutionBindingValidation.canonicalSHA256(self)) ?? ""
  }

  public init(
    implementation: ExternalGPUVulkanStreamImplementation,
    hostClientSourceIdentity: String, guestServerSourceIdentity: String,
    protocolSchemaSHA256: String, hostClientSHA256: String, guestServerSHA256: String
  ) throws {
    try ExternalGPUValidation.validateOpaqueIdentifier(hostClientSourceIdentity, field: loc("host stream source"))
    try ExternalGPUValidation.validateOpaqueIdentifier(guestServerSourceIdentity, field: loc("guest stream source"))
    try ExternalGPUValidation.validateSHA256(protocolSchemaSHA256, field: loc("Vulkan stream schema digest"))
    try ExternalGPUValidation.validateSHA256(hostClientSHA256, field: loc("Vulkan host client digest"))
    try ExternalGPUValidation.validateSHA256(guestServerSHA256, field: loc("Vulkan guest server digest"))
    self.implementation = implementation
    self.hostClientSourceIdentity = hostClientSourceIdentity
    self.guestServerSourceIdentity = guestServerSourceIdentity
    self.protocolSchemaSHA256 = protocolSchemaSHA256.lowercased()
    self.hostClientSHA256 = hostClientSHA256.lowercased()
    self.guestServerSHA256 = guestServerSHA256.lowercased()
  }

  private enum CodingKeys: String, CodingKey {
    case implementation, hostClientSourceIdentity, guestServerSourceIdentity, protocolSchemaSHA256
    case hostClientSHA256, guestServerSHA256
  }

  public init(from decoder: Decoder) throws {
    let container = try decoder.container(keyedBy: CodingKeys.self)
    do {
      try self.init(
        implementation: container.decode(ExternalGPUVulkanStreamImplementation.self, forKey: .implementation),
        hostClientSourceIdentity: container.decode(String.self, forKey: .hostClientSourceIdentity),
        guestServerSourceIdentity: container.decode(String.self, forKey: .guestServerSourceIdentity),
        protocolSchemaSHA256: container.decode(String.self, forKey: .protocolSchemaSHA256),
        hostClientSHA256: container.decode(String.self, forKey: .hostClientSHA256),
        guestServerSHA256: container.decode(String.self, forKey: .guestServerSHA256))
    } catch {
      throw ExternalGPUValidation.decodingError(decoder, error)
    }
  }
}

/// Names control IPC and the generated Vulkan stream independently. The
/// current control baseline is RGPU1.0; a Vulkan stream is not yet selected by
/// default and is mandatory before any rendering-ready launch plan is possible.
public struct ExternalGPUTransport: Codable, Equatable {
  public let kind: ExternalGPUTransportKind
  public let endpoint: ExternalGPUControlEndpoint
  /// Separate generated-stream data plane. This address never names RGPU control IPC.
  public let vulkanDataEndpoint: ExternalGPUVulkanDataEndpoint?
  public let controlProtocolIdentifier: String
  public let vulkanStream: ExternalGPUVulkanStreamIdentity?

  public init(
    kind: ExternalGPUTransportKind = .remoteLinuxVulkan,
    endpoint: ExternalGPUControlEndpoint,
    vulkanDataEndpoint: ExternalGPUVulkanDataEndpoint? = nil,
    controlProtocolIdentifier: String = "RGPU1.0",
    vulkanStream: ExternalGPUVulkanStreamIdentity? = nil
  ) throws {
    guard !controlProtocolIdentifier.isEmpty,
      !controlProtocolIdentifier.unicodeScalars.contains(where: { CharacterSet.controlCharacters.contains($0) })
    else {
      throw LauncherError.invalid(loc("External GPU control protocol identifier is invalid."))
    }
    if let vulkanDataEndpoint, endpoint.launchIdentifier == "unix:\(vulkanDataEndpoint.identifier)" {
      throw LauncherError.invalid(loc("RGPU control and Vulkan stream data endpoints must be distinct."))
    }
    self.kind = kind
    self.endpoint = endpoint
    self.vulkanDataEndpoint = vulkanDataEndpoint
    self.controlProtocolIdentifier = controlProtocolIdentifier
    self.vulkanStream = vulkanStream
  }

  private enum CodingKeys: String, CodingKey {
    case kind, endpoint, vulkanDataEndpoint, controlProtocolIdentifier, vulkanStream
  }

  public init(from decoder: Decoder) throws {
    let container = try decoder.container(keyedBy: CodingKeys.self)
    do {
      try self.init(
        kind: container.decode(ExternalGPUTransportKind.self, forKey: .kind),
        endpoint: container.decode(ExternalGPUControlEndpoint.self, forKey: .endpoint),
        vulkanDataEndpoint: container.decodeIfPresent(ExternalGPUVulkanDataEndpoint.self, forKey: .vulkanDataEndpoint),
        controlProtocolIdentifier: container.decode(String.self, forKey: .controlProtocolIdentifier),
        vulkanStream: container.decodeIfPresent(ExternalGPUVulkanStreamIdentity.self, forKey: .vulkanStream))
    } catch {
      throw ExternalGPUValidation.decodingError(decoder, error)
    }
  }
}

public enum ExternalGPUGuestDriver: String, Codable, CaseIterable {
  case amdRADV
  case nvidiaProprietary
  case nvidiaNVK
}

/// Immutable provider identity for the macOS-side x86_64 ICD and the ARM64
/// Linux guest renderer. The guest driver path is descriptive and never put in
/// the macOS Vulkan loader environment.
public struct ExternalGPUProviderDescriptor: Codable, Equatable {
  public let hostICDRootPath: String
  public let hostICDManifestPath: String
  public let hostICDBinaryPath: String
  public let hostICDBinarySHA256: String
  public let hostICDArchitecture: BinaryArchitecture
  public let guestArchitecture: BinaryArchitecture
  public let guestDriver: ExternalGPUGuestDriver
  public let guestICDPath: String
  public let guestRendererSHA256: String

  public init(
    hostICDRootPath: String, hostICDManifestPath: String, hostICDBinaryPath: String,
    hostICDBinarySHA256: String, hostICDArchitecture: BinaryArchitecture = .x86_64,
    guestArchitecture: BinaryArchitecture = .arm64, guestDriver: ExternalGPUGuestDriver,
    guestICDPath: String, guestRendererSHA256: String
  ) throws {
    try ExternalGPUValidation.validateAbsolutePath(hostICDRootPath, field: loc("host ICD root"))
    try ExternalGPUValidation.validateAbsolutePath(hostICDManifestPath, field: loc("host ICD manifest"))
    try ExternalGPUValidation.validateAbsolutePath(hostICDBinaryPath, field: loc("host ICD binary"))
    try ExternalGPUValidation.validateAbsolutePath(guestICDPath, field: loc("guest ICD"))
    try ExternalGPUValidation.validateSHA256(hostICDBinarySHA256, field: loc("host ICD binary digest"))
    try ExternalGPUValidation.validateSHA256(guestRendererSHA256, field: loc("guest renderer digest"))
    self.hostICDRootPath = hostICDRootPath
    self.hostICDManifestPath = hostICDManifestPath
    self.hostICDBinaryPath = hostICDBinaryPath
    self.hostICDBinarySHA256 = hostICDBinarySHA256.lowercased()
    self.hostICDArchitecture = hostICDArchitecture
    self.guestArchitecture = guestArchitecture
    self.guestDriver = guestDriver
    self.guestICDPath = guestICDPath
    self.guestRendererSHA256 = guestRendererSHA256.lowercased()
  }

  private enum CodingKeys: String, CodingKey {
    case hostICDRootPath, hostICDManifestPath, hostICDBinaryPath, hostICDBinarySHA256
    case hostICDArchitecture, guestArchitecture, guestDriver, guestICDPath, guestRendererSHA256
  }

  public init(from decoder: Decoder) throws {
    let container = try decoder.container(keyedBy: CodingKeys.self)
    do {
      try self.init(
        hostICDRootPath: container.decode(String.self, forKey: .hostICDRootPath),
        hostICDManifestPath: container.decode(String.self, forKey: .hostICDManifestPath),
        hostICDBinaryPath: container.decode(String.self, forKey: .hostICDBinaryPath),
        hostICDBinarySHA256: container.decode(String.self, forKey: .hostICDBinarySHA256),
        hostICDArchitecture: container.decode(BinaryArchitecture.self, forKey: .hostICDArchitecture),
        guestArchitecture: container.decode(BinaryArchitecture.self, forKey: .guestArchitecture),
        guestDriver: container.decode(ExternalGPUGuestDriver.self, forKey: .guestDriver),
        guestICDPath: container.decode(String.self, forKey: .guestICDPath),
        guestRendererSHA256: container.decode(String.self, forKey: .guestRendererSHA256))
    } catch {
      throw ExternalGPUValidation.decodingError(decoder, error)
    }
  }
}

/// These are claims established by probes at different evidence strengths.
/// Fixture and software evidence remain useful for engineering, but cannot
/// authorize a physical adapter launch.
public enum ExternalGPUEvidenceScope: String, Codable, CaseIterable {
  case offlineFixture
  case softwareGPU
  case realHardware
}

public enum ExternalGPUCapability: String, Codable, CaseIterable, Hashable {
  case vulkan
}

public enum ExternalGPUExecutionRoute: String, Codable, CaseIterable, Hashable {
  case nativeVulkan
  case dxvk
  case vkd3dProton
}

/// Route-specific PE payload, independent of the selected Vulkan adapter. Each
/// architecture receipt names the exact DLLs and SHA-256 values to project.
public struct ExternalGPUExecutionPayload: Codable, Equatable {
  public let route: ExternalGPUExecutionRoute
  public let providerRootPath: String
  public let x86_64Directory: String?
  public let x86_64Files: [String: String]?
  public let x86Directory: String?
  public let x86Files: [String: String]?

  public init(
    route: ExternalGPUExecutionRoute, providerRootPath: String,
    x86_64Directory: String? = nil, x86_64Files: [String: String]? = nil,
    x86Directory: String? = nil, x86Files: [String: String]? = nil
  ) throws {
    guard route != .nativeVulkan else {
      throw LauncherError.invalid(loc("Native Vulkan does not accept a Direct3D translation payload."))
    }
    try ExternalGPUValidation.validateAbsolutePath(providerRootPath, field: loc("route payload root"))
    try Self.validatePair(directory: x86_64Directory, files: x86_64Files, route: route, architecture: .x86_64)
    try Self.validatePair(directory: x86Directory, files: x86Files, route: route, architecture: .x86)
    guard x86_64Directory != nil || x86Directory != nil else {
      throw LauncherError.invalid(loc("External GPU translation payload has no PE architecture files."))
    }
    self.route = route
    self.providerRootPath = providerRootPath
    self.x86_64Directory = x86_64Directory
    self.x86_64Files = x86_64Files?.mapValues { $0.lowercased() }
    self.x86Directory = x86Directory
    self.x86Files = x86Files?.mapValues { $0.lowercased() }
  }

  private static func validatePair(
    directory: String?, files: [String: String]?, route: ExternalGPUExecutionRoute,
    architecture: BinaryArchitecture
  ) throws {
    guard (directory == nil) == (files == nil) else {
      throw LauncherError.invalid(loc("External GPU PE payload path and file manifest must appear together."))
    }
    guard let directory, let files else { return }
    try ExternalGPUValidation.validateAbsolutePath(directory, field: loc("PE payload directory"))
    let expected = Set(requiredDLLs(for: route))
    guard Set(files.keys) == expected else {
      throw LauncherError.invalid(loc("External GPU PE payload does not contain the exact DLL set for this route."))
    }
    for (name, digest) in files {
      guard name == name.lowercased(), !name.contains("/"), !name.contains("\\"),
        name.hasSuffix(".dll")
      else { throw LauncherError.invalid(loc("External GPU PE payload contains an invalid DLL name.")) }
      try ExternalGPUValidation.validateSHA256(digest, field: loc("%1$@ %2$@ digest", "\(architecture.rawValue)", "\(name)"))
    }
  }

  public static func requiredDLLs(for route: ExternalGPUExecutionRoute) -> [String] {
    switch route {
    case .nativeVulkan: return []
    case .dxvk: return ["d3d11.dll", "dxgi.dll"]
    case .vkd3dProton: return ["d3d12.dll", "d3d12core.dll", "dxgi.dll"]
    }
  }

  /// Recheck file identity immediately before the existing PE transaction copies it.
  func verifiedDirectory(for architecture: BinaryArchitecture) throws -> String {
    let directory: String?
    let files: [String: String]?
    switch architecture {
    case .x86_64: directory = x86_64Directory; files = x86_64Files
    case .x86: directory = x86Directory; files = x86Files
    default: throw LauncherError.invalid(loc("External GPU payload architecture must be PE x86 or x86_64."))
    }
    guard let directory, let files else {
      throw LauncherError.unavailable(loc("No external GPU payload is installed for %1$@.", "\(architecture.rawValue)"))
    }
    try ExternalGPUValidation.verifyRoutePayload(
      rootPath: providerRootPath, directoryPath: directory, files: files,
      route: route, architecture: architecture)
    return directory
  }

  /// Hash the exact route/PE payload descriptor after rechecking each PE DLL's
  /// bytes and architecture. The evidence proof binds this digest to the host
  /// Wine/Vulkan runtime identity.
  func verifiedBindingSHA256(for architecture: BinaryArchitecture) throws -> String {
    let directory = try verifiedDirectory(for: architecture)
    let files: [String: String]
    switch architecture {
    case .x86_64: files = x86_64Files ?? [:]
    case .x86: files = x86Files ?? [:]
    default: throw LauncherError.invalid(loc("External GPU payload architecture must be PE x86 or x86_64."))
    }
    struct Binding: Encodable {
      let schemaVersion: Int
      let route: ExternalGPUExecutionRoute
      let architecture: BinaryArchitecture
      let providerRootPath: String
      let directoryPath: String
      let files: [String: String]
    }
    return try ExternalGPUExecutionBindingValidation.canonicalSHA256(Binding(
      schemaVersion: 1, route: route, architecture: architecture,
      providerRootPath: providerRootPath, directoryPath: directory,
      files: files.mapValues { $0.lowercased() }))
  }

  private enum CodingKeys: String, CodingKey {
    case route, providerRootPath, x86_64Directory, x86_64Files, x86Directory, x86Files
  }

  public init(from decoder: Decoder) throws {
    let container = try decoder.container(keyedBy: CodingKeys.self)
    do {
      try self.init(
        route: container.decode(ExternalGPUExecutionRoute.self, forKey: .route),
        providerRootPath: container.decode(String.self, forKey: .providerRootPath),
        x86_64Directory: container.decodeIfPresent(String.self, forKey: .x86_64Directory),
        x86_64Files: container.decodeIfPresent([String: String].self, forKey: .x86_64Files),
        x86Directory: container.decodeIfPresent(String.self, forKey: .x86Directory),
        x86Files: container.decodeIfPresent([String: String].self, forKey: .x86Files))
    } catch {
      throw ExternalGPUValidation.decodingError(decoder, error)
    }
  }
}

public struct ExternalGPUExecutionProof: Codable, Equatable, Hashable {
  public let route: ExternalGPUExecutionRoute
  public let peArchitecture: BinaryArchitecture
  public let runtimeBindingSHA256: String
  public let translationPayloadSHA256: String?

  public init(
    route: ExternalGPUExecutionRoute, peArchitecture: BinaryArchitecture,
    runtimeBindingSHA256: String, translationPayloadSHA256: String? = nil
  ) throws {
    guard peArchitecture == .x86_64 || peArchitecture == .x86 else {
      throw LauncherError.invalid(loc("External GPU execution proof must name a PE x86 or x86_64 architecture."))
    }
    try ExternalGPUExecutionBindingValidation.validateSHA256(
      runtimeBindingSHA256, field: loc("Wine/Vulkan runtime binding"))
    switch route {
    case .nativeVulkan:
      guard translationPayloadSHA256 == nil else {
        throw LauncherError.invalid(loc("Native Vulkan execution proof must not include a Direct3D payload."))
      }
    case .dxvk, .vkd3dProton:
      guard let translationPayloadSHA256 else {
        throw LauncherError.invalid(loc("Direct3D route proof must bind its exact PE translation payload."))
      }
      try ExternalGPUExecutionBindingValidation.validateSHA256(
        translationPayloadSHA256, field: loc("route translation payload"))
    }
    self.route = route
    self.peArchitecture = peArchitecture
    self.runtimeBindingSHA256 = runtimeBindingSHA256.lowercased()
    self.translationPayloadSHA256 = translationPayloadSHA256?.lowercased()
  }

  private enum CodingKeys: String, CodingKey {
    case route, peArchitecture, runtimeBindingSHA256, translationPayloadSHA256
  }

  public init(from decoder: Decoder) throws {
    let container = try decoder.container(keyedBy: CodingKeys.self)
    do {
      try self.init(
        route: container.decode(ExternalGPUExecutionRoute.self, forKey: .route),
        peArchitecture: container.decode(BinaryArchitecture.self, forKey: .peArchitecture),
        runtimeBindingSHA256: container.decode(String.self, forKey: .runtimeBindingSHA256),
        translationPayloadSHA256: container.decodeIfPresent(String.self, forKey: .translationPayloadSHA256))
    } catch {
      throw ExternalGPUValidation.decodingError(decoder, error)
    }
  }

  public func hash(into hasher: inout Hasher) {
    hasher.combine(route)
    hasher.combine(peArchitecture.rawValue)
    hasher.combine(runtimeBindingSHA256)
    hasher.combine(translationPayloadSHA256)
  }
}

public enum ExternalGPUPresentationMode: String, Codable, CaseIterable, Hashable {
  case offscreenReadback
  case macOSWindow
  case externalMonitor
}

/// An explicit per-launch choice. It is intentionally separate from the
/// profile's legacy local `GraphicsEngine` value and is bound to one game.
public struct ExternalGPUExecutionSelection: Equatable {
  public let profileID: UUID
  public let gameID: String
  public let adapterUUID: String
  public let route: ExternalGPUExecutionRoute
  public let presentationMode: ExternalGPUPresentationMode

  public init(
    profileID: UUID, gameID: String, adapterUUID: String,
    route: ExternalGPUExecutionRoute,
    presentationMode: ExternalGPUPresentationMode = .externalMonitor
  ) throws {
    guard !gameID.isEmpty, !gameID.unicodeScalars.contains(where: { CharacterSet.controlCharacters.contains($0) }) else {
      throw LauncherError.invalid(loc("External GPU selection game identity is invalid."))
    }
    self.profileID = profileID
    self.gameID = gameID
    self.adapterUUID = try ExternalGPUValidation.normalizedDeviceUUID(adapterUUID)
    self.route = route
    self.presentationMode = presentationMode
  }
}

public struct ExternalGPUCapabilityEvidence: Codable, Equatable {
  public let scope: ExternalGPUEvidenceScope
  public let probeID: UUID
  public let sessionID: UUID
  public let connectionGeneration: UInt64
  /// The wire-level uint64 ID and server startup generation are separate from
  /// this process's UUID and local connection generation.
  public let controlSessionID: UInt64
  public let serverGeneration: UInt64
  public let deviceUUID: String
  public let pciVendorID: UInt16
  public let pciDeviceID: UInt16?
  public let controlProtocolIdentifier: String
  public let hostICDManifestSHA256: String
  public let hostICDBinarySHA256: String
  public let guestRendererSHA256: String
  public let vulkanStreamProtocolSchemaSHA256: String
  public let vulkanStreamHostClientSHA256: String
  public let vulkanStreamGuestServerSHA256: String
  public let wineRuntimeBinding: ExternalGPUWineRuntimeBinding
  public let vulkanDataSession: ExternalGPUVulkanDataSessionIdentity
  public let capabilities: Set<ExternalGPUCapability>
  public let executionProofs: Set<ExternalGPUExecutionProof>
  public let presentationModes: Set<ExternalGPUPresentationMode>
  public let observedAt: Date

  public init(
    scope: ExternalGPUEvidenceScope, probeID: UUID, sessionID: UUID,
    connectionGeneration: UInt64, controlSessionID: UInt64, serverGeneration: UInt64,
    deviceUUID: String, pciVendorID: UInt16, pciDeviceID: UInt16?,
    controlProtocolIdentifier: String,
    hostICDManifestSHA256: String, hostICDBinarySHA256: String,
    guestRendererSHA256: String, vulkanStreamProtocolSchemaSHA256: String,
    vulkanStreamHostClientSHA256: String,
    vulkanStreamGuestServerSHA256: String,
    wineRuntimeBinding: ExternalGPUWineRuntimeBinding,
    vulkanDataSession: ExternalGPUVulkanDataSessionIdentity,
    capabilities: Set<ExternalGPUCapability>,
    executionProofs: Set<ExternalGPUExecutionProof>,
    presentationModes: Set<ExternalGPUPresentationMode>, observedAt: Date
  ) throws {
    guard controlSessionID > 0, serverGeneration > 0, !controlProtocolIdentifier.isEmpty,
      !controlProtocolIdentifier.unicodeScalars.contains(where: { CharacterSet.controlCharacters.contains($0) })
    else {
      throw LauncherError.invalid(loc("External GPU evidence has invalid control-session identity."))
    }
    self.scope = scope
    self.probeID = probeID
    self.sessionID = sessionID
    self.connectionGeneration = connectionGeneration
    self.controlSessionID = controlSessionID
    self.serverGeneration = serverGeneration
    self.deviceUUID = try ExternalGPUValidation.normalizedDeviceUUID(deviceUUID)
    self.pciVendorID = pciVendorID
    self.pciDeviceID = pciDeviceID
    self.controlProtocolIdentifier = controlProtocolIdentifier
    try ExternalGPUValidation.validateSHA256(hostICDManifestSHA256, field: loc("evidence manifest digest"))
    try ExternalGPUValidation.validateSHA256(hostICDBinarySHA256, field: loc("evidence ICD digest"))
    try ExternalGPUValidation.validateSHA256(guestRendererSHA256, field: loc("evidence renderer digest"))
    try ExternalGPUValidation.validateSHA256(vulkanStreamProtocolSchemaSHA256, field: loc("evidence Vulkan schema digest"))
    try ExternalGPUValidation.validateSHA256(vulkanStreamHostClientSHA256, field: loc("evidence Vulkan client digest"))
    try ExternalGPUValidation.validateSHA256(vulkanStreamGuestServerSHA256, field: loc("evidence Vulkan server digest"))
    try ExternalGPUExecutionBindingValidation.validateSHA256(
      wineRuntimeBinding.identitySHA256, field: loc("Wine/Vulkan runtime binding"))
    guard vulkanDataSession.controlSessionID == controlSessionID,
      vulkanDataSession.controlServerGeneration == serverGeneration
    else {
      throw LauncherError.invalid(loc("The Vulkan data handshake does not bind this control session and stream build."))
    }
    guard executionProofs.allSatisfy({
      $0.runtimeBindingSHA256 == wineRuntimeBinding.identitySHA256
    }) else {
      throw LauncherError.invalid(loc("Execution proofs were measured with a different Wine/Vulkan runtime."))
    }
    self.hostICDManifestSHA256 = hostICDManifestSHA256.lowercased()
    self.hostICDBinarySHA256 = hostICDBinarySHA256.lowercased()
    self.guestRendererSHA256 = guestRendererSHA256.lowercased()
    self.vulkanStreamProtocolSchemaSHA256 = vulkanStreamProtocolSchemaSHA256.lowercased()
    self.vulkanStreamHostClientSHA256 = vulkanStreamHostClientSHA256.lowercased()
    self.vulkanStreamGuestServerSHA256 = vulkanStreamGuestServerSHA256.lowercased()
    self.wineRuntimeBinding = wineRuntimeBinding
    self.vulkanDataSession = vulkanDataSession
    self.capabilities = capabilities
    self.executionProofs = executionProofs
    self.presentationModes = presentationModes
    self.observedAt = observedAt
  }

  private enum CodingKeys: String, CodingKey {
    case scope, probeID, sessionID, connectionGeneration, controlSessionID, serverGeneration
    case deviceUUID, pciVendorID, pciDeviceID, controlProtocolIdentifier
    case hostICDManifestSHA256, hostICDBinarySHA256
    case guestRendererSHA256, vulkanStreamProtocolSchemaSHA256
    case vulkanStreamHostClientSHA256, vulkanStreamGuestServerSHA256
    case wineRuntimeBinding, vulkanDataSession
    case capabilities, executionProofs, presentationModes, observedAt
  }

  public init(from decoder: Decoder) throws {
    let container = try decoder.container(keyedBy: CodingKeys.self)
    do {
      try self.init(
        scope: container.decode(ExternalGPUEvidenceScope.self, forKey: .scope),
        probeID: container.decode(UUID.self, forKey: .probeID),
        sessionID: container.decode(UUID.self, forKey: .sessionID),
        connectionGeneration: container.decode(UInt64.self, forKey: .connectionGeneration),
        controlSessionID: container.decode(UInt64.self, forKey: .controlSessionID),
        serverGeneration: container.decode(UInt64.self, forKey: .serverGeneration),
        deviceUUID: container.decode(String.self, forKey: .deviceUUID),
        pciVendorID: container.decode(UInt16.self, forKey: .pciVendorID),
        pciDeviceID: container.decodeIfPresent(UInt16.self, forKey: .pciDeviceID),
        controlProtocolIdentifier: container.decode(String.self, forKey: .controlProtocolIdentifier),
        hostICDManifestSHA256: container.decode(String.self, forKey: .hostICDManifestSHA256),
        hostICDBinarySHA256: container.decode(String.self, forKey: .hostICDBinarySHA256),
        guestRendererSHA256: container.decode(String.self, forKey: .guestRendererSHA256),
        vulkanStreamProtocolSchemaSHA256: container.decode(String.self, forKey: .vulkanStreamProtocolSchemaSHA256),
        vulkanStreamHostClientSHA256: container.decode(String.self, forKey: .vulkanStreamHostClientSHA256),
        vulkanStreamGuestServerSHA256: container.decode(String.self, forKey: .vulkanStreamGuestServerSHA256),
        wineRuntimeBinding: container.decode(ExternalGPUWineRuntimeBinding.self, forKey: .wineRuntimeBinding),
        vulkanDataSession: container.decode(ExternalGPUVulkanDataSessionIdentity.self, forKey: .vulkanDataSession),
        capabilities: container.decode(Set<ExternalGPUCapability>.self, forKey: .capabilities),
        executionProofs: container.decode(Set<ExternalGPUExecutionProof>.self, forKey: .executionProofs),
        presentationModes: container.decode(Set<ExternalGPUPresentationMode>.self, forKey: .presentationModes),
        observedAt: container.decode(Date.self, forKey: .observedAt))
    } catch {
      throw ExternalGPUValidation.decodingError(decoder, error)
    }
  }
}

public enum ExternalGPUReadiness: String, Codable, CaseIterable {
  case absent
  case starting
  case transportReady
  case deviceReady
  case renderingReady
  case lost
  case stopping
  case stopped
}

/// Persistent probe/diagnostic data. This value alone is never sufficient to
/// launch: ExternalGPULaunchPlan also requires a current in-memory session.
public struct ExternalGPUProbeSnapshot: Codable, Equatable {
  public let identity: ExternalGPUAdapterIdentity
  public let transport: ExternalGPUTransport?
  public let provider: ExternalGPUProviderDescriptor?
  public let readiness: ExternalGPUReadiness
  public let evidence: ExternalGPUCapabilityEvidence?
  public let diagnostic: String?

  public var hasRealHardwareRenderingEvidence: Bool {
    readiness == .renderingReady && evidence?.scope == .realHardware
  }

  public init(
    identity: ExternalGPUAdapterIdentity, transport: ExternalGPUTransport?,
    provider: ExternalGPUProviderDescriptor?, readiness: ExternalGPUReadiness,
    evidence: ExternalGPUCapabilityEvidence? = nil, diagnostic: String? = nil
  ) throws {
    try Self.validate(
      identity: identity, transport: transport, provider: provider, readiness: readiness,
      evidence: evidence, diagnostic: diagnostic)
    self.identity = identity
    self.transport = transport
    self.provider = provider
    self.readiness = readiness
    self.evidence = evidence
    self.diagnostic = diagnostic
  }

  private static func validate(
    identity: ExternalGPUAdapterIdentity, transport: ExternalGPUTransport?,
    provider: ExternalGPUProviderDescriptor?, readiness: ExternalGPUReadiness,
    evidence: ExternalGPUCapabilityEvidence?, diagnostic: String?
  ) throws {
    if let diagnostic, diagnostic.unicodeScalars.contains(where: { CharacterSet.controlCharacters.contains($0) }) {
      throw LauncherError.invalid(loc("External GPU diagnostic contains control characters."))
    }
    switch readiness {
    case .absent, .starting, .transportReady, .lost, .stopping, .stopped:
      guard evidence == nil else {
        throw LauncherError.invalid(loc("External GPU evidence must be cleared when the session is not rendering-ready."))
      }
    case .deviceReady:
      if let evidence {
        try Self.validateEvidenceBinding(
          evidence, identity: identity, transport: transport, provider: provider)
      }
    case .renderingReady:
      guard let evidence else {
        throw LauncherError.invalid(loc("Rendering-ready state requires scoped capability evidence."))
      }
      try Self.validateEvidenceBinding(
        evidence, identity: identity, transport: transport, provider: provider)
      guard evidence.capabilities.contains(.vulkan),
        evidence.executionProofs.contains(where: { $0.route == .nativeVulkan && $0.peArchitecture == .x86_64 }),
        evidence.presentationModes.contains(.offscreenReadback),
        transport?.vulkanDataEndpoint != nil
      else {
        throw LauncherError.invalid(loc("Rendering-ready state requires Vulkan offscreen-readback evidence."))
      }
      guard evidence.pciVendorID == identity.vendor.pciVendorID,
        evidence.pciDeviceID == identity.pciDeviceID,
        evidence.scope != .realHardware || evidence.pciDeviceID != nil
      else {
        throw LauncherError.invalid(loc("External GPU PCI identity does not match its vendor-bound device record."))
      }
    }
  }

  private static func validateEvidenceBinding(
    _ evidence: ExternalGPUCapabilityEvidence, identity: ExternalGPUAdapterIdentity,
    transport: ExternalGPUTransport?, provider: ExternalGPUProviderDescriptor?
  ) throws {
    guard evidence.deviceUUID == identity.deviceUUID,
      evidence.pciVendorID == identity.vendor.pciVendorID,
      evidence.pciDeviceID == identity.pciDeviceID,
      let transport,
      evidence.controlProtocolIdentifier == transport.controlProtocolIdentifier,
      let stream = transport.vulkanStream,
      let dataEndpoint = transport.vulkanDataEndpoint,
      evidence.vulkanDataSession.endpoint == dataEndpoint,
      evidence.vulkanDataSession.streamIdentitySHA256 == stream.identitySHA256,
      let provider,
      evidence.hostICDBinarySHA256 == provider.hostICDBinarySHA256,
      evidence.guestRendererSHA256 == provider.guestRendererSHA256,
      evidence.vulkanStreamProtocolSchemaSHA256 == stream.protocolSchemaSHA256,
      evidence.vulkanStreamHostClientSHA256 == stream.hostClientSHA256,
      evidence.vulkanStreamGuestServerSHA256 == stream.guestServerSHA256
    else {
      throw LauncherError.invalid(loc("External GPU evidence does not match the selected device and provider."))
    }
  }

  private enum CodingKeys: String, CodingKey {
    case identity, transport, provider, readiness, evidence, diagnostic
  }

  public init(from decoder: Decoder) throws {
    let container = try decoder.container(keyedBy: CodingKeys.self)
    do {
      try self.init(
        identity: container.decode(ExternalGPUAdapterIdentity.self, forKey: .identity),
        transport: container.decodeIfPresent(ExternalGPUTransport.self, forKey: .transport),
        provider: container.decodeIfPresent(ExternalGPUProviderDescriptor.self, forKey: .provider),
        readiness: container.decode(ExternalGPUReadiness.self, forKey: .readiness),
        evidence: container.decodeIfPresent(ExternalGPUCapabilityEvidence.self, forKey: .evidence),
        diagnostic: container.decodeIfPresent(String.self, forKey: .diagnostic))
    } catch {
      throw ExternalGPUValidation.decodingError(decoder, error)
    }
  }
}

/// In-memory lease established by the transport/session manager. It is
/// intentionally not Codable, and its only externally callable mutation loses
/// the session. A persisted receipt cannot make this lease live again.
public final class ExternalGPUActiveSession {
  public let id: UUID
  public let connectionGeneration: UInt64
  public let controlSessionID: UInt64
  public let serverGeneration: UInt64
  public let deviceUUID: String
  public let endpoint: ExternalGPUControlEndpoint
  public let controlProtocolIdentifier: String
  public let vulkanDataChannel: ExternalGPUVulkanDataChannelLease
  private let lock = NSLock()
  private var currentReadiness: ExternalGPUReadiness
  private var currentInvalidationReason: String?
  private var invalidationObservers: [UUID: (String) -> Void] = [:]
  private var dataChannelObservation: ExternalGPUDataInvalidationObservation?

  public var readiness: ExternalGPUReadiness {
    lock.lock(); defer { lock.unlock() }
    return currentReadiness
  }

  public var invalidationReason: String? {
    lock.lock(); defer { lock.unlock() }
    return currentInvalidationReason
  }

  /// Internal lifecycle evidence for Ready's manager probes, not a public
  /// readiness or hardware-availability signal.
  var registeredInvalidationObserverCount: Int {
    lock.lock(); defer { lock.unlock() }
    return invalidationObservers.count
  }

  init(
    id: UUID, connectionGeneration: UInt64, controlSessionID: UInt64,
    serverGeneration: UInt64, deviceUUID: String, endpoint: ExternalGPUControlEndpoint,
    controlProtocolIdentifier: String, vulkanDataChannel: ExternalGPUVulkanDataChannelLease,
    readiness: ExternalGPUReadiness
  ) throws {
    guard connectionGeneration > 0, controlSessionID > 0, serverGeneration > 0,
      !controlProtocolIdentifier.isEmpty,
      !controlProtocolIdentifier.unicodeScalars.contains(where: { CharacterSet.controlCharacters.contains($0) })
    else {
      throw LauncherError.invalid(loc("Active external GPU session has invalid generation or protocol identity."))
    }
    let dataIdentity = vulkanDataChannel.identity
    guard dataIdentity.controlSessionID == controlSessionID,
      dataIdentity.controlServerGeneration == serverGeneration,
      endpoint.launchIdentifier != "unix:\(dataIdentity.endpoint.identifier)"
    else {
      throw LauncherError.invalid(loc("Vulkan data lease is not separately bound to this RGPU control session."))
    }
    self.id = id
    self.connectionGeneration = connectionGeneration
    self.controlSessionID = controlSessionID
    self.serverGeneration = serverGeneration
    self.deviceUUID = try ExternalGPUValidation.normalizedDeviceUUID(deviceUUID)
    self.endpoint = endpoint
    self.controlProtocolIdentifier = controlProtocolIdentifier
    self.vulkanDataChannel = vulkanDataChannel
    guard ![.lost, .stopping, .stopped].contains(readiness) else {
      throw LauncherError.invalid(loc("A terminal external GPU state cannot create a live session lease."))
    }
    currentReadiness = readiness
    dataChannelObservation = vulkanDataChannel.observeInvalidation { [weak self] reason in
      self?.invalidate(reason: loc("Vulkan data session lost: %1$@", "\(reason)"))
    }
  }

  public func requireCurrentRenderingSession() throws {
    lock.lock()
    let current = currentReadiness == .renderingReady && currentInvalidationReason == nil
    let reason = currentInvalidationReason
    lock.unlock()
    guard current else {
      throw LauncherError.unavailable(reason ?? loc("The external GPU session is not rendering-ready."))
    }
    try vulkanDataChannel.requireCurrentDataSession()
  }

  /// Transport loss is terminal for this generation; a reconnect must create a
  /// new lease with a new connection generation and fresh scoped evidence.
  public func invalidate(reason: String) {
    let safeReason = String(reason.unicodeScalars.filter {
      !CharacterSet.controlCharacters.contains($0)
    }.prefix(256)).trimmingCharacters(in: .whitespacesAndNewlines)
    let callbacks: [(String) -> Void]
    let dataObservation: ExternalGPUDataInvalidationObservation?
    lock.lock()
    guard currentInvalidationReason == nil else { lock.unlock(); return }
    currentReadiness = .lost
    currentInvalidationReason = safeReason.isEmpty ? loc("External GPU session lost.") : safeReason
    callbacks = Array(invalidationObservers.values)
    invalidationObservers.removeAll()
    dataObservation = dataChannelObservation
    dataChannelObservation = nil
    let message = currentInvalidationReason!
    lock.unlock()
    dataObservation?.cancel()
    vulkanDataChannel.invalidate(reason: message)
    callbacks.forEach { $0(message) }
  }

  public func observeInvalidation(_ callback: @escaping (String) -> Void) -> ExternalGPUSessionObservation {
    let token = UUID()
    let reason: String?
    lock.lock()
    reason = currentInvalidationReason
    if reason == nil { invalidationObservers[token] = callback }
    lock.unlock()
    if let reason { callback(reason) }
    return ExternalGPUSessionObservation(session: self, token: token)
  }

  fileprivate func removeInvalidationObserver(_ token: UUID) {
    lock.lock(); defer { lock.unlock() }
    invalidationObservers.removeValue(forKey: token)
  }
}

/// Cancels one callback registration without stopping a shared adapter session.
public final class ExternalGPUSessionObservation {
  private weak var session: ExternalGPUActiveSession?
  private let token: UUID
  private let lock = NSLock()
  private var cancelled = false

  fileprivate init(session: ExternalGPUActiveSession, token: UUID) {
    self.session = session
    self.token = token
  }

  public func cancel() {
    lock.lock()
    guard !cancelled else { lock.unlock(); return }
    cancelled = true
    let target = session
    session = nil
    lock.unlock()
    target?.removeInvalidationObserver(token)
  }

  deinit { cancel() }
}

/// A required request may intentionally omit its live data while a connection
/// is being established. LaunchPlan treats either missing value as unavailable.
public struct ExternalGPUExecutionRequest {
  public let selection: ExternalGPUExecutionSelection
  public let snapshot: ExternalGPUProbeSnapshot?
  public let session: ExternalGPUActiveSession?
  public let payload: ExternalGPUExecutionPayload?

  public init(
    selection: ExternalGPUExecutionSelection, snapshot: ExternalGPUProbeSnapshot?,
    session: ExternalGPUActiveSession?, payload: ExternalGPUExecutionPayload? = nil
  ) {
    self.selection = selection
    self.snapshot = snapshot
    self.session = session
    self.payload = payload
  }

  public func validateBinding(profile: UUID, gameID: String) throws {
    guard selection.profileID == profile, selection.gameID == gameID else {
      throw LauncherError.invalid(loc("External GPU selection belongs to a different profile or game."))
    }
    guard let snapshot, let session else {
      throw LauncherError.unavailable(loc("The selected external GPU has no live rendering session."))
    }
    try session.requireCurrentRenderingSession()
    guard snapshot.readiness == .renderingReady,
      snapshot.identity.deviceUUID == selection.adapterUUID,
      let transport = snapshot.transport, let evidence = snapshot.evidence,
      let stream = transport.vulkanStream,
      let dataEndpoint = transport.vulkanDataEndpoint,
      evidence.scope == .realHardware,
      evidence.sessionID == session.id,
      evidence.connectionGeneration == session.connectionGeneration,
      evidence.controlSessionID == session.controlSessionID,
      evidence.serverGeneration == session.serverGeneration,
      session.endpoint == transport.endpoint,
      session.controlProtocolIdentifier == transport.controlProtocolIdentifier,
      session.vulkanDataChannel.identity == evidence.vulkanDataSession,
      session.vulkanDataChannel.identity.endpoint == dataEndpoint,
      session.vulkanDataChannel.identity.streamIdentitySHA256 == stream.identitySHA256
    else {
      throw LauncherError.invalid(loc("External GPU request does not match the current control/data stream evidence."))
    }
    guard selection.presentationMode == .externalMonitor,
      evidence.presentationModes.contains(.externalMonitor)
    else {
      throw LauncherError.unavailable(
        loc("External GPU game requests require live evidence for a monitor physically attached to the adapter."))
    }
    guard payload.map({ $0.route == selection.route }) ?? (selection.route == .nativeVulkan) else {
      throw LauncherError.invalid(loc("External GPU translation payload route does not match the explicit selection."))
    }
  }
}

public enum ExternalGPUEngineCompatibility {
  /// Rejects known local/Metal providers only when the caller explicitly binds
  /// a remote Vulkan adapter. Ordinary local route selection stays unchanged.
  public static func validateAdapterBinding(
    engine: GraphicsEngine, usesRemoteVulkanAdapter: Bool
  ) throws {
    guard usesRemoteVulkanAdapter else { return }
    switch engine {
    case .d3dMetal, .dxmtMetal:
      throw LauncherError.unavailable(loc("Apple Metal engines cannot use a remote Vulkan adapter."))
    case .automatic: return // The separate ExternalGPUExecutionSelection is explicit.
    default:
      throw LauncherError.unavailable(loc("A local graphics provider cannot be bound to the remote Vulkan adapter."))
    }
  }

  public static func validateRemoteRoute(
    _ route: ExternalGPUExecutionRoute, peArchitecture: BinaryArchitecture,
    evidence: ExternalGPUCapabilityEvidence,
    runtimeBinding: ExternalGPUWineRuntimeBinding,
    translationPayloadSHA256: String?
  ) throws {
    guard runtimeBinding.windowsPEArchitecture == peArchitecture else {
      throw LauncherError.unavailable(
        loc("This Wine/Vulkan runtime binding has no PE payload identity for %1$@.", "\(peArchitecture.rawValue)"))
    }
    guard evidence.capabilities.contains(.vulkan) else {
      throw LauncherError.unavailable(loc("The remote adapter has no verified Vulkan capability."))
    }
    guard evidence.executionProofs.contains(where: {
      $0.route == route && $0.peArchitecture == peArchitecture
        && $0.runtimeBindingSHA256 == runtimeBinding.identitySHA256
        && $0.translationPayloadSHA256 == translationPayloadSHA256
    }) else {
      throw LauncherError.unavailable(
        loc("The selected remote route has no proof for this PE architecture, Wine runtime, and translation payload."))
    }
  }
}

public struct ExternalGPULaunchPlan: Codable, Equatable {
  public let adapter: ExternalGPUAdapterIdentity
  public let sessionID: UUID
  public let connectionGeneration: UInt64
  public let controlSessionID: UInt64
  public let serverGeneration: UInt64
  public let route: ExternalGPUExecutionRoute
  public let peArchitecture: BinaryArchitecture
  public let presentationMode: ExternalGPUPresentationMode
  public let translationPayload: ExternalGPUExecutionPayload?
  public let translationPayloadSHA256: String?
  public let wineRuntimeBinding: ExternalGPUWineRuntimeBinding
  public let vulkanDataSession: ExternalGPUVulkanDataSessionIdentity
  public let hostICDProvider: ExternalGPUProviderDescriptor
  public let hostICDManifestSHA256: String
  public let hostICDBinarySHA256: String
  public let environment: [String: String]

  private static let ownedEnvironmentKeys = [
    "VK_DRIVER_FILES", "VK_ICD_FILENAMES", "READY_EXTERNAL_GPU_ENDPOINT",
    "READY_EXTERNAL_GPU_CONTROL_PROTOCOL", "READY_EXTERNAL_GPU_VULKAN_STREAM",
    "READY_EXTERNAL_GPU_DEVICE_UUID", "READY_EXTERNAL_GPU_CONTROL_SESSION_ID",
    "READY_EXTERNAL_GPU_SERVER_GENERATION",
    "READY_EXTERNAL_GPU_SESSION_ID", "READY_EXTERNAL_GPU_CONNECTION_GENERATION",
    "READY_EXTERNAL_GPU_REQUIRED", "READY_EXTERNAL_GPU_PRESENTATION_MODE",
    "READY_EXTERNAL_GPU_VULKAN_DATA_ENDPOINT",
    "WINEDLLOVERRIDES", "READY_WINE_GRAPHICS_API",
  ]

  /// Recheck the host Wine/Vulkan stack and route DLL bytes at the manager's
  /// pre-mutation and pre-spawn gates. A previously built plan cannot survive
  /// an in-place runtime or translation-payload replacement.
  public func validateCurrentBindings(
    runtime: RuntimeConfiguration, session: ExternalGPUActiveSession
  ) throws {
    try validateCurrentBindings(
      runtime: runtime, session: session, afterBindingVerification: {})
  }

  /// Internal fault-injection seam for a loss at the boundary between provider
  /// revalidation and the final live-session check. Not part of Ready's public API.
  func validateCurrentBindings(
    runtime: RuntimeConfiguration, session: ExternalGPUActiveSession,
    afterBindingVerification: () -> Void
  ) throws {
    guard session.id == sessionID,
      session.connectionGeneration == connectionGeneration,
      session.controlSessionID == controlSessionID,
      session.serverGeneration == serverGeneration,
      session.vulkanDataChannel.identity == vulkanDataSession
    else {
      throw LauncherError.unavailable(loc("The external Vulkan control/data session changed after plan construction."))
    }
    let currentRuntime = try ExternalGPUWineRuntimeBinding.capture(from: runtime)
    guard currentRuntime == wineRuntimeBinding else {
      throw LauncherError.unavailable(loc("Wine or its Vulkan loader changed after the external GPU probe."))
    }
    switch route {
    case .nativeVulkan:
      guard translationPayload == nil, translationPayloadSHA256 == nil else {
        throw LauncherError.invalid(loc("Native Vulkan plan contains an unexpected Direct3D payload identity."))
      }
    case .dxvk, .vkd3dProton:
      guard let translationPayload, translationPayload.route == route,
        let expectedDigest = translationPayloadSHA256,
        try translationPayload.verifiedBindingSHA256(for: peArchitecture) == expectedDigest
      else {
        throw LauncherError.unavailable(loc("The route-specific PE translation payload changed after the external GPU probe."))
      }
    }
    let currentICD = try ExternalGPUValidation.validateHostICD(hostICDProvider)
    guard currentICD.manifestSHA256 == hostICDManifestSHA256,
      currentICD.binarySHA256 == hostICDBinarySHA256,
      environment["VK_DRIVER_FILES"] == currentICD.manifestPath,
      environment["VK_ICD_FILENAMES"] == currentICD.manifestPath
    else {
      throw LauncherError.unavailable(loc("The selected host Vulkan ICD changed after the external GPU probe."))
    }
    afterBindingVerification()
    try session.requireCurrentRenderingSession()
  }

  public static func build(
    snapshot: ExternalGPUProbeSnapshot, session: ExternalGPUActiveSession,
    route: ExternalGPUExecutionRoute, peArchitecture: BinaryArchitecture,
    runtime: RuntimeConfiguration,
    presentationMode: ExternalGPUPresentationMode = .externalMonitor,
    payload: ExternalGPUExecutionPayload? = nil,
    environment baseEnvironment: [String: String] = ProcessInfo.processInfo.environment
  ) throws -> ExternalGPULaunchPlan {
    let runtimeBinding = try ExternalGPUWineRuntimeBinding.capture(from: runtime)
    return try assemble(
      snapshot: snapshot, session: session, route: route, peArchitecture: peArchitecture,
      runtimeBinding: runtimeBinding,
      presentationMode: presentationMode, payload: payload, environment: baseEnvironment)
  }

  internal static func assemble(
    snapshot: ExternalGPUProbeSnapshot, session: ExternalGPUActiveSession,
    route: ExternalGPUExecutionRoute, peArchitecture: BinaryArchitecture,
    runtimeBinding: ExternalGPUWineRuntimeBinding,
    presentationMode: ExternalGPUPresentationMode,
    payload: ExternalGPUExecutionPayload?,
    environment baseEnvironment: [String: String]
  ) throws -> ExternalGPULaunchPlan {
    try session.requireCurrentRenderingSession()
    guard snapshot.readiness == .renderingReady,
      session.readiness == .renderingReady,
      let transport = snapshot.transport, let provider = snapshot.provider,
      let evidence = snapshot.evidence
    else {
      throw LauncherError.unavailable(loc("The external GPU session has not completed a rendering probe."))
    }
    guard transport.kind == .remoteLinuxVulkan,
      transport.controlProtocolIdentifier == "RGPU1.0",
      let stream = transport.vulkanStream,
      provider.hostICDArchitecture == .x86_64 || provider.hostICDArchitecture == .universal,
      provider.guestArchitecture == .arm64,
      session.endpoint == transport.endpoint,
      session.controlProtocolIdentifier == transport.controlProtocolIdentifier,
      session.deviceUUID == snapshot.identity.deviceUUID,
      evidence.sessionID == session.id,
      evidence.connectionGeneration == session.connectionGeneration,
      evidence.controlSessionID == session.controlSessionID,
      evidence.serverGeneration == session.serverGeneration,
      evidence.deviceUUID == snapshot.identity.deviceUUID,
      evidence.controlProtocolIdentifier == transport.controlProtocolIdentifier,
      evidence.vulkanStreamProtocolSchemaSHA256 == stream.protocolSchemaSHA256,
      evidence.vulkanStreamHostClientSHA256 == stream.hostClientSHA256,
      evidence.vulkanStreamGuestServerSHA256 == stream.guestServerSHA256
    else {
      throw LauncherError.unavailable(loc("The external GPU evidence does not match the live device session."))
    }
    guard evidence.scope == .realHardware else {
      throw LauncherError.unavailable(loc("Fixture and software-GPU evidence cannot authorize a hardware adapter."))
    }
    guard evidence.hostICDBinarySHA256 == provider.hostICDBinarySHA256,
      evidence.guestRendererSHA256 == provider.guestRendererSHA256,
      evidence.wineRuntimeBinding == runtimeBinding
    else {
      throw LauncherError.unavailable(loc("The external GPU probe used different provider or Wine runtime binaries."))
    }
    guard provider.guestDriverMatchesVendor(snapshot.identity.vendor) else {
      throw LauncherError.invalid(loc("The selected Linux guest driver does not match the adapter vendor."))
    }

    guard let dataEndpoint = transport.vulkanDataEndpoint else {
      throw LauncherError.unavailable(loc("The generated Vulkan data endpoint is not provisioned."))
    }
    let dataChannel = session.vulkanDataChannel
    try dataChannel.requireCurrentDataSession()
    let dataSession = dataChannel.identity
    guard evidence.vulkanDataSession == dataSession,
      dataSession.endpoint == dataEndpoint,
      dataSession.controlSessionID == session.controlSessionID,
      dataSession.controlServerGeneration == session.serverGeneration,
      dataSession.streamIdentitySHA256 == stream.identitySHA256,
      "unix:\(dataEndpoint.identifier)" != transport.endpoint.launchIdentifier
    else {
      throw LauncherError.unavailable(loc("The Vulkan data session does not match the live control and stream session."))
    }

    let payloadSHA256: String?
    switch route {
    case .nativeVulkan:
      guard payload == nil else {
        throw LauncherError.invalid(loc("Native Vulkan must not project a Direct3D translation payload."))
      }
      payloadSHA256 = nil
    case .dxvk, .vkd3dProton:
      guard let payload, payload.route == route else {
        throw LauncherError.unavailable(loc("The selected external route has no matching verified PE DLL payload."))
      }
      _ = try payload.verifiedDirectory(for: peArchitecture)
      payloadSHA256 = try payload.verifiedBindingSHA256(for: peArchitecture)
    }
    try ExternalGPUEngineCompatibility.validateRemoteRoute(
      route, peArchitecture: peArchitecture, evidence: evidence,
      runtimeBinding: runtimeBinding, translationPayloadSHA256: payloadSHA256)
    guard presentationMode == .externalMonitor,
      evidence.presentationModes.contains(.externalMonitor)
    else {
      throw LauncherError.unavailable(
        loc("External GPU games require verified output on a monitor physically attached to the adapter."))
    }
    let validatedICD = try ExternalGPUValidation.validateHostICD(provider)
    guard evidence.hostICDManifestSHA256 == validatedICD.manifestSHA256,
      evidence.hostICDBinarySHA256 == validatedICD.binarySHA256
    else {
      throw LauncherError.unavailable(loc("The host Vulkan ICD changed after the rendering probe."))
    }

    try session.requireCurrentRenderingSession()

    var routeEnvironment: [String: String] = [:]
    switch route {
    case .nativeVulkan:
      routeEnvironment["READY_WINE_GRAPHICS_API"] = "vulkan"
    case .dxvk:
      routeEnvironment["WINEDLLOVERRIDES"] = "d3d11,dxgi=n"
      routeEnvironment["READY_WINE_GRAPHICS_API"] = "vulkan"
    case .vkd3dProton:
      routeEnvironment["WINEDLLOVERRIDES"] = "d3d12,d3d12core,dxgi=n"
      routeEnvironment["READY_WINE_GRAPHICS_API"] = "vulkan"
    }

    var requiredEnvironment = [
      "VK_DRIVER_FILES": validatedICD.manifestPath,
      "VK_ICD_FILENAMES": validatedICD.manifestPath,
      "READY_EXTERNAL_GPU_ENDPOINT": transport.endpoint.launchIdentifier,
      "READY_EXTERNAL_GPU_CONTROL_PROTOCOL": transport.controlProtocolIdentifier,
      "READY_EXTERNAL_GPU_VULKAN_STREAM": [
        stream.implementation.rawValue, stream.protocolSchemaSHA256,
        stream.hostClientSHA256, stream.guestServerSHA256,
      ].joined(separator: ":"),
      "READY_EXTERNAL_GPU_DEVICE_UUID": snapshot.identity.deviceUUID,
      "READY_EXTERNAL_GPU_CONTROL_SESSION_ID": String(session.controlSessionID),
      "READY_EXTERNAL_GPU_SERVER_GENERATION": String(session.serverGeneration),
      "READY_EXTERNAL_GPU_SESSION_ID": session.id.uuidString.lowercased(),
      "READY_EXTERNAL_GPU_CONNECTION_GENERATION": String(session.connectionGeneration),
      "READY_EXTERNAL_GPU_REQUIRED": "1",
      "READY_EXTERNAL_GPU_PRESENTATION_MODE": presentationMode.rawValue,
      "READY_EXTERNAL_GPU_VULKAN_DATA_ENDPOINT": dataEndpoint.launchPath,
    ]
    requiredEnvironment.merge(routeEnvironment) { _, new in new }
    for key in Self.ownedEnvironmentKeys {
      if let existing = baseEnvironment[key], existing != requiredEnvironment[key] {
        throw LauncherError.invalid(loc("Environment variable %1$@ conflicts with the selected external GPU session.", "\(key)"))
      }
    }
    var resolvedEnvironment = baseEnvironment
    for (key, value) in requiredEnvironment { resolvedEnvironment[key] = value }
    return .init(
      adapter: snapshot.identity, sessionID: session.id,
      connectionGeneration: session.connectionGeneration,
      controlSessionID: session.controlSessionID, serverGeneration: session.serverGeneration,
      route: route, peArchitecture: peArchitecture, presentationMode: presentationMode,
      translationPayload: payload, translationPayloadSHA256: payloadSHA256,
      wineRuntimeBinding: runtimeBinding, vulkanDataSession: dataSession,
      hostICDProvider: provider, hostICDManifestSHA256: validatedICD.manifestSHA256,
      hostICDBinarySHA256: validatedICD.binarySHA256,
      environment: resolvedEnvironment)
  }
}

private extension ExternalGPUProviderDescriptor {
  func guestDriverMatchesVendor(_ vendor: ExternalGPUVendor) -> Bool {
    switch (vendor, guestDriver) {
    case (.amd, .amdRADV), (.nvidia, .nvidiaProprietary), (.nvidia, .nvidiaNVK): return true
    default: return false
    }
  }
}

private enum ExternalGPUValidation {
  struct ValidatedICD {
    let manifestPath: String
    let manifestSHA256: String
    let binarySHA256: String
  }

  static func normalizedDeviceUUID(_ input: String) throws -> String {
    let compact = input.replacingOccurrences(of: "-", with: "").lowercased()
    guard compact.utf8.count == 32,
      compact.utf8.allSatisfy({ (48...57).contains($0) || (97...102).contains($0) })
    else {
      throw LauncherError.invalid(loc("Vulkan device UUID must contain 32 hexadecimal digits."))
    }
    return compact
  }

  static func validateUnixSocketPath(_ path: String) throws {
    // Keep Unix socket identity lexical. Foundation's standardizedFileURL can
    // rewrite /private/tmp to /tmp after bind because /tmp is a symlink, which
    // makes a valid live socket path appear to change between validation calls.
    let components = path.split(separator: "/", omittingEmptySubsequences: false)
    guard path.hasPrefix("/"), path != "/",
      !path.unicodeScalars.contains(where: { CharacterSet.controlCharacters.contains($0) }),
      components.dropFirst().allSatisfy({ !$0.isEmpty && $0 != "." && $0 != ".." })
    else {
      throw LauncherError.invalid(loc("External GPU Unix control socket path must be a normalized absolute path."))
    }
    guard path.utf8.count <= 103 else {
      throw LauncherError.invalid(loc("External GPU Unix socket path exceeds the platform limit."))
    }
  }

  static func validateOpaqueIdentifier(_ identifier: String, field: String) throws {
    guard !identifier.isEmpty, identifier.utf8.count <= 256,
      !identifier.unicodeScalars.contains(where: { CharacterSet.controlCharacters.contains($0) })
    else {
      throw LauncherError.invalid(loc("External GPU %1$@ identifier is invalid.", "\(field)"))
    }
  }

  static func validateAbsolutePath(_ path: String, field: String) throws {
    let scalars = path.unicodeScalars
    guard path.hasPrefix("/"), path != "/",
      !scalars.contains(where: { CharacterSet.controlCharacters.contains($0) }),
      !path.split(separator: "/", omittingEmptySubsequences: false).contains(where: { $0 == ".." || $0 == "." }),
      URL(fileURLWithPath: path).standardizedFileURL.path == path
    else {
      throw LauncherError.invalid(loc("External GPU %1$@ path must be a normalized absolute path.", "\(field)"))
    }
  }

  static func validateSHA256(_ digest: String, field: String) throws {
    let value = digest.lowercased()
    guard value.utf8.count == 64,
      value.utf8.allSatisfy({ (48...57).contains($0) || (97...102).contains($0) })
    else {
      throw LauncherError.invalid(loc("External GPU %1$@ must be a SHA-256 digest.", "\(field)"))
    }
  }

  static func decodingError(_ decoder: Decoder, _ error: Error) -> DecodingError {
    .dataCorrupted(.init(codingPath: decoder.codingPath, debugDescription: error.localizedDescription))
  }

  static func verifyRoutePayload(
    rootPath: String, directoryPath: String, files: [String: String],
    route: ExternalGPUExecutionRoute, architecture: BinaryArchitecture
  ) throws {
    try validateAbsolutePath(rootPath, field: loc("route payload root"))
    try validateAbsolutePath(directoryPath, field: loc("route payload directory"))
    let root = URL(fileURLWithPath: rootPath).resolvingSymlinksInPath().standardizedFileURL
    let directory = URL(fileURLWithPath: directoryPath).resolvingSymlinksInPath().standardizedFileURL
    guard root.path == rootPath, directory.path == directoryPath, isDirectory(root),
      isDirectory(directory), isWithin(directory, root: root)
    else {
      throw LauncherError.invalid(loc("External GPU PE payload directory must be a real directory inside its provider root."))
    }
    let expected = Set(ExternalGPUExecutionPayload.requiredDLLs(for: route))
    guard !expected.isEmpty, Set(files.keys) == expected else {
      throw LauncherError.invalid(loc("External GPU PE payload has an incomplete or unsupported DLL set."))
    }
    for name in expected {
      let file = directory.appendingPathComponent(name)
      let resolved = file.resolvingSymlinksInPath().standardizedFileURL
      guard resolved.path == file.path, isWithin(resolved, root: directory), isRegularReadableFile(resolved) else {
        throw LauncherError.invalid(loc("External GPU PE DLL is missing, redirected, or not a regular file: %1$@.", "\(name)"))
      }
      let data = try Data(contentsOf: resolved, options: .mappedIfSafe)
      let digest = SHA256.hash(data: data).map { String(format: "%02x", $0) }.joined()
      let detectedArchitecture = try ArchitectureProbe.inspect(data)
      guard digest == files[name]?.lowercased(), detectedArchitecture == architecture else {
        throw LauncherError.invalid(loc("External GPU PE DLL digest or architecture mismatch: %1$@.", "\(name)"))
      }
    }
  }

  static func validateHostICD(_ provider: ExternalGPUProviderDescriptor) throws -> ValidatedICD {
    let root = URL(fileURLWithPath: provider.hostICDRootPath).resolvingSymlinksInPath().standardizedFileURL
    let manifestURL = URL(fileURLWithPath: provider.hostICDManifestPath).resolvingSymlinksInPath().standardizedFileURL
    let binaryURL = URL(fileURLWithPath: provider.hostICDBinaryPath).resolvingSymlinksInPath().standardizedFileURL
    guard manifestURL.pathExtension == "json",
      manifestURL.lastPathComponent.hasSuffix(".json"),
      manifestURL.lastPathComponent != ".json"
    else {
      throw LauncherError.invalid(loc("Host Vulkan ICD manifest must have a loader-discoverable .json filename."))
    }
    guard provider.hostICDRootPath == root.path, isDirectory(root),
      isWithin(manifestURL, root: root), isWithin(binaryURL, root: root),
      isRegularReadableFile(manifestURL), isRegularReadableFile(binaryURL),
      provider.hostICDBinaryPath == binaryURL.path,
      provider.hostICDManifestPath == manifestURL.path
    else {
      throw LauncherError.invalid(loc("Host Vulkan ICD manifest and binary must be readable regular files inside the provider root."))
    }

    let manifestData = try Data(contentsOf: manifestURL, options: .mappedIfSafe)
    guard manifestData.count <= 256 * 1024 else {
      throw LauncherError.invalid(loc("Host Vulkan ICD manifest is too large."))
    }
    var duplicateKeyScanner = JSONDuplicateKeyScanner(data: manifestData)
    try duplicateKeyScanner.validate()
    guard let json = try JSONSerialization.jsonObject(with: manifestData) as? [String: Any],
      let formatVersion = json["file_format_version"] as? String,
      isVulkanVersion(formatVersion),
      let icd = json["ICD"] as? [String: Any],
      let apiVersion = icd["api_version"] as? String,
      isVulkanVersion(apiVersion),
      let libraryPath = icd["library_path"] as? String
    else {
      throw LauncherError.invalid(loc("Host Vulkan ICD manifest has no ICD library_path."))
    }
    guard !libraryPath.isEmpty,
      !libraryPath.unicodeScalars.contains(where: { CharacterSet.controlCharacters.contains($0) }),
      !libraryPath.hasPrefix("~"), !libraryPath.contains("$")
    else {
      throw LauncherError.invalid(loc("Host Vulkan ICD manifest has an invalid library_path."))
    }
    let unresolvedLibrary = libraryPath.hasPrefix("/")
      ? URL(fileURLWithPath: libraryPath)
      : URL(fileURLWithPath: libraryPath, relativeTo: manifestURL.deletingLastPathComponent())
    let libraryURL = unresolvedLibrary.standardizedFileURL.resolvingSymlinksInPath().standardizedFileURL
    guard isWithin(libraryURL, root: root), libraryURL.path == binaryURL.path,
      isRegularReadableFile(libraryURL)
    else {
      throw LauncherError.invalid(loc("Host Vulkan ICD manifest points outside its provider binary identity."))
    }
    let binaryArchitecture = try NativeBinaryProbe.inspectLibrary(binaryURL)
    guard binaryArchitecture == .x86_64 || binaryArchitecture == .universal else {
      throw LauncherError.invalid(loc("Host Vulkan ICD binary has no verified x86_64 macOS slice."))
    }
    let manifestDigest = SHA256.hash(data: manifestData).map { String(format: "%02x", $0) }.joined()
    let binaryData = try Data(contentsOf: binaryURL, options: .mappedIfSafe)
    let binaryDigest = SHA256.hash(data: binaryData).map { String(format: "%02x", $0) }.joined()
    guard binaryDigest == provider.hostICDBinarySHA256 else {
      throw LauncherError.invalid(loc("Host Vulkan ICD binary digest does not match the provider descriptor."))
    }
    return .init(manifestPath: manifestURL.path, manifestSHA256: manifestDigest, binarySHA256: binaryDigest)
  }

  private static func isWithin(_ candidate: URL, root: URL) -> Bool {
    candidate.path == root.path || candidate.path.hasPrefix(root.path + "/")
  }

  private static func isVulkanVersion(_ value: String) -> Bool {
    let components = value.split(separator: ".", omittingEmptySubsequences: false)
    return components.count == 3 && components.allSatisfy { component in
      !component.isEmpty && component.utf8.allSatisfy { (48...57).contains($0) }
    }
  }

  private static func isDirectory(_ url: URL) -> Bool {
    guard let attributes = try? FileManager.default.attributesOfItem(atPath: url.path) else { return false }
    return attributes[.type] as? FileAttributeType == .typeDirectory
  }

  private static func isRegularReadableFile(_ url: URL) -> Bool {
    guard let attributes = try? FileManager.default.attributesOfItem(atPath: url.path),
      attributes[.type] as? FileAttributeType == .typeRegular
    else { return false }
    return FileManager.default.isReadableFile(atPath: url.path)
  }
}

/// JSONSerialization accepts duplicate object members and keeps only one of
/// them. ICD manifests are provider code-selection input, so reject duplicate
/// keys before using the parsed library_path.
private struct JSONDuplicateKeyScanner {
  private let bytes: [UInt8]
  private var cursor = 0

  init(data: Data) { bytes = Array(data) }

  mutating func validate() throws {
    try skipWhitespace()
    try scanValue(depth: 0)
    try skipWhitespace()
    guard cursor == bytes.count else { throw LauncherError.invalid(loc("Trailing data in host Vulkan ICD manifest.")) }
  }

  private mutating func scanValue(depth: Int) throws {
    guard depth <= 32 else {
      throw LauncherError.invalid(loc("Host Vulkan ICD manifest nesting exceeds the supported depth."))
    }
    try skipWhitespace()
    guard cursor < bytes.count else { throw LauncherError.invalid(loc("Truncated host Vulkan ICD manifest.")) }
    switch bytes[cursor] {
    case 0x7b: try scanObject(depth: depth + 1)
    case 0x5b: try scanArray(depth: depth + 1)
    case 0x22: _ = try scanString()
    default:
      while cursor < bytes.count, ![0x20, 0x09, 0x0a, 0x0d, 0x2c, 0x5d, 0x7d].contains(bytes[cursor]) {
        cursor += 1
      }
      guard cursor > 0 else { throw LauncherError.invalid(loc("Invalid host Vulkan ICD manifest token.")) }
    }
  }

  private mutating func scanObject(depth: Int) throws {
    cursor += 1
    try skipWhitespace()
    if take(0x7d) { return }
    var keys = Set<String>()
    while true {
      try skipWhitespace()
      guard cursor < bytes.count, bytes[cursor] == 0x22 else {
        throw LauncherError.invalid(loc("Invalid object key in host Vulkan ICD manifest."))
      }
      let key = try scanString()
      guard keys.insert(key).inserted else {
        throw LauncherError.invalid(loc("Duplicate object key in host Vulkan ICD manifest."))
      }
      try skipWhitespace()
      guard take(0x3a) else { throw LauncherError.invalid(loc("Missing colon in host Vulkan ICD manifest.")) }
      try scanValue(depth: depth)
      try skipWhitespace()
      if take(0x7d) { return }
      guard take(0x2c) else { throw LauncherError.invalid(loc("Invalid object separator in host Vulkan ICD manifest.")) }
    }
  }

  private mutating func scanArray(depth: Int) throws {
    cursor += 1
    try skipWhitespace()
    if take(0x5d) { return }
    while true {
      try scanValue(depth: depth)
      try skipWhitespace()
      if take(0x5d) { return }
      guard take(0x2c) else { throw LauncherError.invalid(loc("Invalid array separator in host Vulkan ICD manifest.")) }
    }
  }

  private mutating func scanString() throws -> String {
    let start = cursor
    cursor += 1
    var escaped = false
    while cursor < bytes.count {
      let byte = bytes[cursor]
      cursor += 1
      if escaped { escaped = false; continue }
      if byte == 0x5c { escaped = true; continue }
      if byte == 0x22 {
        let data = Data(bytes[start..<cursor])
        guard let value = try JSONSerialization.jsonObject(with: data, options: [.fragmentsAllowed]) as? String else {
          throw LauncherError.invalid(loc("Invalid string in host Vulkan ICD manifest."))
        }
        return value
      }
    }
    throw LauncherError.invalid(loc("Unterminated string in host Vulkan ICD manifest."))
  }

  private mutating func skipWhitespace() throws {
    while cursor < bytes.count, [0x20, 0x09, 0x0a, 0x0d].contains(bytes[cursor]) { cursor += 1 }
  }

  private mutating func take(_ byte: UInt8) -> Bool {
    guard cursor < bytes.count, bytes[cursor] == byte else { return false }
    cursor += 1
    return true
  }
}

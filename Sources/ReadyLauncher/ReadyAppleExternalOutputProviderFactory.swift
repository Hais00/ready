// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import CoreFoundation
import CryptoKit
import Darwin
import LauncherCore
import ReadyHostedView

/// File/path resolution is owned by the trusted runtime inventory. The frame
/// factory independently checks that the returned client configuration has
/// the same admitted lineage/device/output and that both pinned identities
/// match the live admission before creating the separate x86_64 child.
struct ReadyAppleExternalOutputClientBundle {
  let providerIdentity: AppleExternalOutputProviderIdentity
  let frameBridgeIdentity: AppleExternalFrameBridgeIdentity
  let providerManifestPath: URL
  let serviceBinaryPath: URL
  let clientConfiguration: [String: Any]
}

/// Concrete adapter from the real attempt09 RHG Wine frame callback to the
/// IOSurface Mach client and the already-existing SessionManager lease.
/// `sameDevicePresenterReady` must attest the native presenter that uses the
/// receiver's exact VkDevice/queue/image. Upload acceptance alone is rejected.
struct ReadyAppleExternalOutputProviderFactory {
  typealias AdmissionResolver = (
    AppleExternalOutputRequest, Game, GameVariant, RuntimeConfiguration, GraphicsEngine
  ) throws -> AppleExternalOutputAdmission
  typealias AdmissionRevalidator = (AppleExternalOutputAdmission) throws -> Void
  typealias ObservationRegistrar = (
    AppleExternalOutputAdmission, @escaping (Error) -> Void
  ) throws -> SessionLocalAppleExternalOutputObservation
  typealias ClientBundleResolver = (
    AppleExternalOutputAdmission, LaunchPlan
  ) throws -> ReadyAppleExternalOutputClientBundle
  typealias SameDevicePresenterGate = (
    AppleExternalOutputAdmission, LaunchPlan
  ) throws -> Void
  private let resolveAdmission: AdmissionResolver
  private let revalidateAdmission: AdmissionRevalidator
  private let observeInvalidation: ObservationRegistrar
  private let resolveClientBundle: ClientBundleResolver
  private let requireSameDevicePresenter: SameDevicePresenterGate

  init(
    resolveAdmission: @escaping AdmissionResolver,
    revalidateAdmission: @escaping AdmissionRevalidator,
    observeInvalidation: @escaping ObservationRegistrar,
    resolveClientBundle: @escaping ClientBundleResolver,
    requireSameDevicePresenter: @escaping SameDevicePresenterGate
  ) {
    self.resolveAdmission = resolveAdmission
    self.revalidateAdmission = revalidateAdmission
    self.observeInvalidation = observeInvalidation
    self.resolveClientBundle = resolveClientBundle
    self.requireSameDevicePresenter = requireSameDevicePresenter
  }

  /// AppDelegate installs this adapter into the lifecycle seam already present
  /// in SessionManager. A disabled resolver is intentional until a trusted
  /// provider inventory and a same-device native WSI presenter are available.
  func install(into manager: SessionManager) {
    manager.validateLocalAppleExternalOutput = { [self] request, game, variant, runtime, engine in
      let admission = try resolveAdmission(request, game, variant, runtime, engine)
      try admission.validate(
        request: request, profile: request.selection.profileID, gameID: game.id,
        platform: variant.platform, engine: engine)
      return admission
    }
    manager.revalidateLocalAppleExternalOutput = { [self] admission in
      try revalidateAdmission(admission)
    }
    manager.observeLocalAppleExternalOutput = { [self] admission, invalidated in
      try observeInvalidation(admission, invalidated)
    }
    manager.prepareLocalAppleExternalOutput = { [self] admission, plan in
      try makeSessionLease(admission: admission, plan: plan)
    }
  }

  private func makeSessionLease(
    admission: AppleExternalOutputAdmission, plan: LaunchPlan
  ) throws -> SessionLocalAppleExternalOutputLease {
    guard case .local(let engine) = plan.graphicsExecution,
      engine == admission.selection.expectedLocalEngine,
      plan.localAppleExternalOutputSelection == admission.selection
    else {
      throw LauncherError.invalid(loc("The frame uploader admission differs from the local Apple launch plan."))
    }
    guard admission.physicalOutputPresent, admission.providerFilesVerified,
      admission.frameBridgeFilesVerified, admission.externalOnlyPresentationCapabilityVerified,
      admission.resolvedSessionLineage == admission.selection.sessionLineage,
      admission.resolvedOutputGeneration == admission.selection.outputGeneration
    else {
      throw LauncherError.unavailable(loc("The external output admission is incomplete or stale."))
    }

    // This gate is intentionally separate from AppleExternalOutputAdmission:
    // the existing admission proves a physical connector and external-only
    // producer capability, but does not prove that the receiver image is
    // connected to a native same-device WSI presenter.
    try requireSameDevicePresenter(admission, plan)

    let bundle = try resolveClientBundle(admission, plan)
    guard bundle.providerIdentity == admission.resolvedProvider,
      bundle.frameBridgeIdentity == admission.resolvedFrameBridge
    else {
      throw LauncherError.invalid(loc("The IOSurface service/client bundle does not match the immutable provider admission."))
    }
    guard Self.isPinnedFile(
        bundle.providerManifestPath.path, digest: admission.resolvedProvider.manifestSHA256,
        roots: admission.readRoots),
      Self.isPinnedFile(
        bundle.serviceBinaryPath.path, digest: admission.resolvedProvider.binarySHA256,
        roots: admission.readRoots),
      bundle.clientConfiguration["serviceBinaryPath"] as? String == bundle.serviceBinaryPath.path
    else {
      throw LauncherError.invalid(loc("The local uploader manifest or service binary differs from the admitted provider files."))
    }
    try Self.validatePhysicalClientConfiguration(
      bundle.clientConfiguration, admission: admission)

    let client: ReadyIOSurfaceUploadClient
    do {
      client = try ReadyIOSurfaceUploadClient(
        configuration: bundle.clientConfiguration)
    } catch {
      throw LauncherError.unavailable(
        loc("The private IOSurface uploader could not authenticate its child service: %1$@", locError(error)))
    }
    guard client.readyForFrameHandoff else {
      // Failed-start C clients remain retained by their quarantine owner until
      // the exact child is reaped and its bootstrap right is closed.
      throw LauncherError.unavailable(loc("The uploader service is still being safely reaped after startup failure."))
    }
    // The wrapper never equates a successful upload with monitor presentation.
    guard !client.physicalOutputProven else {
      _ = client.stopAndDestroyAfterHostCallbacksStopped(timeoutMilliseconds: 1000)
      throw LauncherError.invalid(loc("The uploader may not attest physical output."))
    }

    return Self.makeClientLease(
      admission: admission, readRoots: admission.readRoots, client: client)
  }

  private static func makeClientLease(
    admission: AppleExternalOutputAdmission?, readRoots: [URL],
    client: ReadyIOSurfaceUploadClient
  ) -> SessionLocalAppleExternalOutputLease {
    let attach: (Int32, @escaping (Result<Void, Error>) -> Void) -> Void = {
      supervisorPID, completion in
      // ReadySessionHost PID is only a lifecycle trigger; actual producer
      // identity comes from RHG_WINE_FRAME_HANDOFF metadata authenticated by
      // ReadyHostedView. Attachment means bounded owned-copy ACK only.
      guard supervisorPID > 0 else {
        completion(.failure(LauncherError.invalid(loc("Invalid ReadySessionHost attachment PID."))))
        return
      }
      DispatchQueue.global(qos: .userInitiated).async {
        if client.waitForFirstOwnedCopy(timeoutMilliseconds: 14_000) {
          completion(.success(()))
        } else {
          completion(.failure(LauncherError.unavailable(
            loc("Wine did not deliver a frame that the remote receiver copied into an owned slot."))))
        }
      }
    }
    let stop: (@escaping () -> Void) -> Void = { completion in
      // A failed/uncertain host or Vulkan drain retains both callback context
      // and lease. Never return completion and release the prefix early.
      func retryUntilDrained() {
        DispatchQueue.global(qos: .utility).async {
          if client.stopAndDestroyAfterHostCallbacksStopped(timeoutMilliseconds: 30_000) {
            completion()
            return
          }
          DispatchQueue.global(qos: .utility).asyncAfter(deadline: .now() + 0.5) {
            retryUntilDrained()
          }
        }
      }
      retryUntilDrained()
    }
    if let admission {
      return SessionLocalAppleExternalOutputLease(
        admission: admission, readRoots: readRoots, frameUploadClient: client,
        attachAfterSpawn: attach, stop: stop)
    }
    return SessionLocalAppleExternalOutputLease(
      componentDiagnosticClient: client, attachAfterSpawn: attach, stop: stop)
  }

  /// Component diagnostic shares the exact post-spawn first-copy and stop
  /// lifecycle but carries no AppleExternalOutputAdmission and no physical
  /// capability claim. The config itself must be explicit CPU mode.
  static func makeComponentDiagnosticLease(
    configurationFile: URL, expectedSourceMetalRegistryID: UInt64
  ) throws -> SessionLocalAppleExternalOutputLease {
    let client = try makeComponentDiagnosticClient(
      configurationFile: configurationFile,
      expectedSourceMetalRegistryID: expectedSourceMetalRegistryID)
    return makeClientLease(admission: nil, readRoots: [], client: client)
  }

  private static func validatePhysicalClientConfiguration(
    _ configuration: [String: Any], admission: AppleExternalOutputAdmission
  ) throws {
    func text(_ key: String) -> String? { configuration[key] as? String }
    func integer(_ key: String) -> UInt64? {
      guard let value = configuration[key] as? NSNumber,
        CFGetTypeID(value) != CFBooleanGetTypeID(),
        !["f", "d"].contains(String(cString: value.objCType))
      else { return nil }
      return value.uint64Value
    }
    let selection = admission.selection
    let lineage = admission.resolvedSessionLineage
    let normalizedSession = lineage.sessionID.uuidString
      .replacingOccurrences(of: "-", with: "").lowercased()
    let normalizedAdapter = admission.resolvedExternalAdapterVulkanUUID
      .replacingOccurrences(of: "-", with: "").lowercased()
    let requiredPhysicalFlags: UInt64 = 0x7
    guard text("mode") == "physicalExternalGPU",
      text("sessionID")?.lowercased() == normalizedSession,
      text("expectedDeviceUUID")?.replacingOccurrences(of: "-", with: "").lowercased()
        == normalizedAdapter,
      text("serviceBinarySHA256")?.lowercased() == admission.resolvedProvider.binarySHA256,
      integer("capabilityFlags") == requiredPhysicalFlags,
      integer("contextGeneration") == lineage.connectionGeneration,
      integer("connectionGeneration") == lineage.connectionGeneration,
      integer("controlSessionID") == lineage.controlSessionID,
      integer("serverGeneration") == lineage.serverGeneration,
      integer("outputGeneration") == admission.resolvedOutputGeneration,
      integer("sourceMetalRegistryID") == admission.resolvedLocalMetalRegistryID,
      integer("expectedVendorID") != nil && integer("expectedVendorID")! > 0,
      integer("expectedDeviceType") != nil &&
        integer("expectedDeviceType")! > 0 && integer("expectedDeviceType")! != 4,
      integer("presentationExport") == 1,
      integer("maximumInflight") == 2
    else {
      throw LauncherError.invalid(loc("Uploader config does not match the current session, output generation, adapter UUID, or provider identity."))
    }
    for (pathKey, digestKey) in [
      ("serviceBinaryPath", "serviceBinarySHA256"),
      ("privateLoaderPath", "privateLoaderSHA256"),
      ("privateICDPath", "privateICDSHA256"),
      ("privateICDManifestPath", "privateICDManifestSHA256"),
    ] {
      guard let path = text(pathKey), let digest = text(digestKey)?.lowercased(),
        Self.isPinnedFile(path, digest: digest, roots: admission.readRoots)
      else {
        throw LauncherError.invalid(loc("Uploader asset %1$@ is outside the admitted roots or has changed.", "\(pathKey)"))
      }
    }
  }

  private static func isPinnedFile(_ path: String, digest: String, roots: [URL]) -> Bool {
    let url = URL(fileURLWithPath: path).standardizedFileURL
    guard url.path == path, url.resolvingSymlinksInPath().path == path,
      let attributes = try? FileManager.default.attributesOfItem(atPath: path),
      attributes[.type] as? FileAttributeType == .typeRegular,
      let owner = attributes[.ownerAccountID] as? NSNumber, owner.uint32Value == getuid(),
      let data = try? Data(contentsOf: url, options: [.mappedIfSafe]),
      !data.isEmpty, data.count <= 512 * 1024 * 1024,
      SHA256.hash(data: data).map({ String(format: "%02x", $0) }).joined() == digest
    else { return false }
    return roots.contains { root in
      url.path.hasPrefix(root.path.hasSuffix("/") ? root.path : root.path + "/")
    }
  }

  /// Component diagnostic constructor only. This produces a CPU-Vulkan client
  /// with physical capability bits clear; it does not create an admission,
  /// SessionLocal lease, local Wine window override, or production eGPU choice.
  static func makeComponentDiagnosticClient(
    configuration: [String: Any]
  ) throws -> ReadyIOSurfaceUploadClient {
    guard configuration["mode"] as? String == "explicitCpuDiagnostic",
      (configuration["capabilityFlags"] as? NSNumber)?.uint32Value == 0,
      (configuration["expectedDeviceType"] as? NSNumber)?.uint32Value ==
        4,
      (configuration["presentationExport"] as? NSNumber)?.uint32Value == 0
    else {
      throw LauncherError.invalid(loc("Component diagnostics must use explicit CPU mode with all physical-output flags clear."))
    }
    let client = try ReadyIOSurfaceUploadClient(configuration: configuration)
    guard client.readyForFrameHandoff else {
      throw LauncherError.unavailable(loc("The diagnostic uploader service is still being safely reaped."))
    }
    guard !client.physicalOutputProven else {
      _ = client.stopAndDestroyAfterHostCallbacksStopped(timeoutMilliseconds: 1000)
      throw LauncherError.invalid(loc("The component diagnostic may not attest physical output."))
    }
    return client
  }

  static func makeComponentDiagnosticClient(
    configurationFile: URL, expectedSourceMetalRegistryID: UInt64
  ) throws -> ReadyIOSurfaceUploadClient {
    var info = stat()
    let path = configurationFile.standardizedFileURL.path
    guard configurationFile.isFileURL, path.hasPrefix("/"),
      configurationFile.resolvingSymlinksInPath().path == path,
      lstat(path, &info) == 0, info.st_mode & mode_t(S_IFMT) == mode_t(S_IFREG),
      info.st_uid == getuid(), info.st_mode & 0o077 == 0,
      info.st_size > 0, info.st_size <= 65_536,
      let data = try? Data(contentsOf: configurationFile),
      let dictionary = (try? JSONSerialization.jsonObject(with: data)) as? [String: Any],
      let registryID = (dictionary["sourceMetalRegistryID"] as? NSNumber)?.uint64Value,
      registryID == expectedSourceMetalRegistryID
    else {
      throw LauncherError.invalid(loc("The explicit CPU frame-upload config is unsafe or belongs to a different local Metal device."))
    }
    return try makeComponentDiagnosticClient(configuration: dictionary)
  }
}

extension ReadyAppleExternalOutputProviderFactory {
  static var unavailable: Self {
    return Self(
      resolveAdmission: { _, _, _, _, _ in
        throw LauncherError.unavailable(loc("No trusted Apple external-output inventory is installed."))
      },
      revalidateAdmission: { _ in
        throw LauncherError.unavailable(loc("No trusted Apple external-output inventory is installed."))
      },
      observeInvalidation: { _, _ in
        throw LauncherError.unavailable(loc("No Apple external-output invalidation observer is installed."))
      },
      resolveClientBundle: { _, _ in
        throw LauncherError.unavailable(loc("No pinned IOSurface uploader bundle is installed."))
      },
      requireSameDevicePresenter: { _, _ in
        throw LauncherError.unavailable(loc("Native presentation on the receiver's same Vulkan device is not connected."))
      })
  }
}

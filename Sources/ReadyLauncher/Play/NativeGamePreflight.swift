// SPDX-License-Identifier: GPL-3.0-only
import Darwin
import Foundation
import IOKit
import Metal
import LauncherCore
import Security

/// Read-only admission shared by the Steam adapters and both native hosts.
/// No launch, signing change, network request or game library load here.
struct NativeGamePreflight {
  let architecture: BinaryArchitecture
  let graphics: NativeWindowBridgeMode.Graphics
  /// From the executable's build version. Only a launch that draws in the title's own
  /// process needs it, to know whether the driver has to be translated (NativeInProcess).
  let nativeMetalABI: NativeMetalExecutionABI

  init(architecture: BinaryArchitecture, graphics: NativeWindowBridgeMode.Graphics,
       nativeMetalABI: NativeMetalExecutionABI = .unknown) {
    self.architecture = architecture
    self.graphics = graphics
    self.nativeMetalABI = nativeMetalABI
  }

  enum Failure: LocalizedError {
    case signature, protectedGame, unsupportedGraphics

    var errorDescription: String? {
      switch self {
      case .signature: return loc("La firma o i permessi del gioco non consentono di ospitarlo in Ready.")
      case .protectedGame: return loc("Ready non può ospitare questa versione con protezione anti-cheat.")
      case .unsupportedGraphics: return loc("Questo gioco non può usare il percorso Metal sulla GPU esterna.")
      }
    }
  }

  static func inspect(executable: URL, variant: GameVariant) throws -> Self {
    var info = stat()
    guard executable.isFileURL, executable.standardizedFileURL == executable,
          executable.resolvingSymlinksInPath() == executable,
          lstat(executable.path, &info) == 0, info.st_mode & S_IFMT == S_IFREG,
          info.st_mode & (S_ISUID | S_ISGID) == 0, FileManager.default.isExecutableFile(atPath: executable.path)
    else { throw Failure.signature }
    let bytes = try Data(contentsOf: executable, options: .mappedIfSafe)
    let image = try NativeBinaryProbe.inspectExecutable(bytes)
    guard let linkage = NativeWindowBridgeMode.linkage(bytes) else { throw Failure.signature }
    try checkProtection(variant.antiCheat, linkage: linkage, executable: executable)
    try validateSignature(executable)
    return Self(architecture: image.architecture, graphics: linkage.graphics, nativeMetalABI: image.nativeMetalABI)
  }

  static func checkProtection(_ scan: InstallationAntiCheat?, linkage: NativeWindowBridgeMode.Linkage,
                              executable: URL) throws {
    if let scan, !scan.scanComplete || scan.protectedBootstrap || !scan.providers.isEmpty ||
       scan.linuxX64Launcher != nil || scan.linuxX64LauncherSHA256 != nil { throw Failure.protectedGame }
    if linkage.protectedImage || NativeWindowBridgeMode.Linkage.protectedComponent(executable.lastPathComponent) {
      throw Failure.protectedGame
    }
    // Older native imports have no scan metadata. Check adjacent startup
    // components too. Do not recurse into assets or follow arbitrary symlinks.
    let folder = executable.deletingLastPathComponent()
    var roots = [folder]
    if folder.lastPathComponent == "MacOS", folder.deletingLastPathComponent().lastPathComponent == "Contents" {
      let contents = folder.deletingLastPathComponent()
      roots += [contents, contents.appendingPathComponent("Frameworks"), contents.appendingPathComponent("PlugIns")]
    }
    for root in roots {
      var info = stat()
      if lstat(root.path, &info) != 0 {
        if errno == ENOENT { continue }
        throw Failure.protectedGame
      }
      guard info.st_mode & S_IFMT == S_IFDIR,
            let files = try? FileManager.default.contentsOfDirectory(atPath: root.path),
            !files.contains(where: NativeWindowBridgeMode.Linkage.protectedComponent)
      else { throw Failure.protectedGame }
    }
  }

  func mode(choice: NativeGPUChoice, devices: [ExternalGPUDeviceInfo], removable: [NativeMetalDevice] = [],
            forceWindows: Bool = false,
            forceSurface: Bool = false) throws -> NativeWindowBridgeMode {
    let metal = !forceWindows && architecture != .x86_64 && graphics.contains(.metal)
    // A Vulkan loader may render without ever calling Metal directly. A
    // mixed import table alone cannot justify routing the game to Ready Metal.
    if !metal {
      if case .external = choice { throw Failure.unsupportedGraphics }
      return .windows
    }
    let cards = EngineGPUChoice.supported(devices).filter { $0.pciRegistryID != 0 }
    func native(_ card: ExternalGPUDeviceInfo) -> NativeWindowBridgeMode? {
      guard let match = removable.first(where: { $0.pciRegistryID == card.pciRegistryID && $0.registryID != 0 })
      else { return nil }
      return .removableMetal(registryID: match.registryID)
    }
    switch choice {
    case let .external(vendor, registry):
      if let card = cards.first(where: { $0.vendorID == vendor && $0.pciRegistryID == registry }),
         let selected = native(card) { return selected }
      // Explicit Metal opt-in, including a binary that also imports Vulkan.
      // The service and the first Ready surface must still be admitted.
      return .externalMetal
    case .automatic:
      if let selected = cards.compactMap(native).first { return selected }
      if !graphics.contains(.vulkan), !cards.isEmpty { return .externalMetal }
    case .apple: break
    }
    return forceSurface ? .metalSurface : .metalLayer
  }

  private static func validateSignature(_ file: URL) throws {
    var code: SecStaticCode?
    let created = SecStaticCodeCreateWithPath(file as CFURL, SecCSFlags(rawValue: 0), &code)
    if created == errSecCSUnsigned { return }
    guard created == errSecSuccess, let code else { throw Failure.signature }
    var information: CFDictionary?
    let copied = SecCodeCopySigningInformation(code, SecCSFlags(rawValue: kSecCSSigningInformation), &information)
    if copied == errSecCSUnsigned { return }
    guard copied == errSecSuccess, let info = information as? [String: Any] else { throw Failure.signature }
    // Validate the code and its signed entitlements. Avoid network lookups
    // and scanning the game's resource archive. CSCommon.h: kSecCSNoNetworkAccess.
    let noNetwork: UInt32 = 1 << 29
    let flags = SecCSFlags(rawValue: noNetwork | kSecCSDoNotValidateResources)
    guard SecStaticCodeCheckValidity(code, flags, nil) == errSecSuccess,
          let bits = info[kSecCodeInfoFlags as String] as? NSNumber else { throw Failure.signature }
    let entitlements = info[kSecCodeInfoEntitlementsDict as String] ?? [String: Any]()
    guard let values = entitlements as? [String: Any] else { throw Failure.signature }
    try validate(flags: bits.uint32Value, entitlements: values)
  }

  static func validate(flags: UInt32, entitlements: [String: Any]) throws {
    func flag(_ name: String) throws -> Bool {
      guard let value = entitlements[name] else { return false }
      guard let number = value as? NSNumber, CFGetTypeID(number) == CFBooleanGetTypeID() else { throw Failure.signature }
      return number.boolValue
    }
    let sandboxed = try flag("com.apple.security.app-sandbox")
    let allowDYLD = try flag("com.apple.security.cs.allow-dyld-environment-variables")
    let disableLV = try flag("com.apple.security.cs.disable-library-validation")
    // Security.framework CSCommon.h: restrict, library validation, runtime.
    if sandboxed || flags & 0x0800 != 0 || (flags & 0x2000 != 0 && !disableLV) ||
        (flags & 0x10000 != 0 && (!allowDYLD || !disableLV)) { throw Failure.signature }
  }
}


/// A removable macOS Metal accelerator and its backing PCI display controller
/// have separate registry identities. Neither its name nor a vendor match
/// establishes the parent relationship.
struct NativeMetalDevice: Equatable {
  let pciRegistryID: UInt64
  let registryID: UInt64

  static func available(in devices: [ExternalGPUDeviceInfo]) -> [Self] {
    guard !devices.isEmpty else { return [] }
    let ids = Set(devices.filter(\.isTunnelled).map(\.pciRegistryID))
    return MTLCopyAllDevices().compactMap { device in
      guard device.isRemovable, device.registryID != 0,
            let match = pciParent(of: device.registryID), ids.contains(match) else { return nil }
      return Self(pciRegistryID: match, registryID: device.registryID)
    }
  }

  private static func pciParent(of registryID: UInt64) -> UInt64? {
    var entry = IOServiceGetMatchingService(kIOMainPortDefault, IORegistryEntryIDMatching(registryID))
    while entry != IO_OBJECT_NULL {
      if IOObjectConformsTo(entry, "IOPCIDevice") != 0 {
        defer { IOObjectRelease(entry) }
        var id: UInt64 = 0
        guard IORegistryEntryGetRegistryEntryID(entry, &id) == KERN_SUCCESS, id != 0 else { return nil }
        return id
      }
      var parent: io_registry_entry_t = 0
      let status = IORegistryEntryGetParentEntry(entry, kIOServicePlane, &parent)
      IOObjectRelease(entry)
      guard status == KERN_SUCCESS else { return nil }
      entry = parent
    }
    return nil
  }
}

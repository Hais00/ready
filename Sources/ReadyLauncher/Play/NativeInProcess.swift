// SPDX-License-Identifier: GPL-3.0-only
import Darwin
import Foundation
import LauncherCore
import Security

/// Metal on the external card inside the title's own process. Ready's session host starts the
/// title as always. The card's owner lets that one process in through a door
/// (Engine/Backend/SharedLKL/Service.c) and Ready's injected library opens the renderer there
/// (ReadyNativeLocal.dylib). Everything here runs on the session's worker, before the start.
enum NativeInProcess {
  /// Where a title's renderer runs.
  enum Route: Equatable {
    /// In the title's process, or in one of its own where that cannot be prepared.
    case standard
    /// In the title's process, or the launch fails: asked for by name, for tests and measurements.
    case required
    /// In a process of its own, asked for by name.
    case separate

    init(environment: [String: String] = ProcessInfo.processInfo.environment, arguments: [String] = CommandLine.arguments) {
      if environment["READY_NATIVE_IN_PROCESS"] == "1" || arguments.contains("--native-in-process") { self = .required }
      else if environment["READY_NATIVE_IN_PROCESS"] == "0" || arguments.contains("--native-separate") { self = .separate }
      else { self = .standard }
    }

    /// Opens the renderer where the route wants it. Nothing of the title runs yet, so on the standard
    /// route a `Failure` of this one gives way to a separate renderer, unless `check` ends the launch.
    /// Any other error is the card's or its owner's: a second attempt would only start them again.
    func open<Renderer>(inTitle: () throws -> Renderer, separate: () throws -> Renderer,
                        check: () throws -> Void) throws -> Renderer {
      guard self != .separate else { return try separate() }
      do { return try inTitle() }
      catch let error as Failure where self == .standard {
        try check()
        NativeInProcess.log("separate=\(error)")
        return try separate()
      }
    }
  }

  /// How a title ended, as far as its renderer is concerned.
  struct End {
    /// The session host said the title's number, and the owner let it in.
    var started = true, admitted = true
    var status: Int32
    /// Nil without a telemetry map to tell.
    var drewNothing: Bool?
    /// The renderer opened in the title's process.
    var opened = false

    /// Whether the title did not get what it needed from this route. A program that ends by an
    /// error with the renderer open and nothing drawn may do so by itself, but the standard route
    /// has another renderer to try. 73, 75 and 76 are the session host's own.
    func failed(on route: Route) -> Bool {
      guard started, ![73, 75, 76].contains(status) else { return false }
      guard admitted else { return true }
      guard status != 0 else { return false }
      return route == .standard ? drewNothing ?? !opened : drewNothing ?? true && !opened
    }
  }

  /// What did not work on the standard route: titles that started and did not get their renderer, and
  /// drivers that could not be translated. A program that has started cannot change over, so the next
  /// launch does, for as long as this Ready runs.
  final class Setbacks {
    private let lock = NSLock()
    private var keys = Set<String>()
    func record(_ key: String) { lock.lock(); defer { lock.unlock() }; keys.insert(key) }
    func contains(_ key: String) -> Bool { lock.lock(); defer { lock.unlock() }; return keys.contains(key) }
  }

  /// Every name this route can give a title. The injected library takes them out of the
  /// environment before the title's own code runs, so nothing the title starts sees one.
  static let names = Set([
    "READY_NATIVE_LOCAL", "READY_NATIVE_LOCAL_LIBRARY", "READY_SHARED_DOOR", "READY_SHARED_OWNER", "READY_SHARED_GPU",
    "READY_SHARED_ROLE", "READY_SHARED_QUIET", "READY_AMD_ICD", "READY_NVIDIA_ICD", "READY_ELF_AOT_MANIFEST",
    "READY_LINUX_GPU_PCI_ID", "READY_NATIVE_GPU_CACHE", "READY_NATIVE_GPU_DISPLAY", "READY_NATIVE_GPU_PYROWAVE",
    "READY_NATIVE_GPU_RATE", "READY_NATIVE_GPU_CHROMA", "READY_NATIVE_GPU_HZ", "READY_TELEMETRY_FILE", "READY_ELF_CACHE_HOME",
    "READY_ELF_HOST_DIRS", "MESA_SHADER_CACHE_DISABLE", "READY_NATIVE_PROFILE_DIR",
  ]).union(ReadyNativeGPUChannel.policyNames)

  enum Failure: LocalizedError, Equatable {
    /// A part of this route is not in this copy of Ready, or is not as it was installed.
    case component(String)
    case signature
    case translation(String)
    /// The owner turned the title away (RKJoinReason of Join.h).
    case refused(Int32)
    /// The owner did not open the door.
    case door(String)
    /// The owner let in another process than the one the session host started.
    case otherProcess(admitted: Int32, started: Int32)
    case timeout

    /// For the player. What happened exactly is in the log.
    var errorDescription: String? {
      switch self {
      case .component, .translation: return loc("Il servizio GPU esterna non è disponibile.")
      case .signature: return loc("La firma o i permessi del gioco non consentono di ospitarlo in Ready.")
      case .refused, .door, .otherProcess, .timeout: return loc("Questo gioco non può usare il percorso Metal sulla GPU esterna.")
      }
    }
  }

  /// Whether an error after the title's start says something about this route. The end of the
  /// card's service does not.
  static func concernsTitle(_ error: Error) -> Bool {
    guard let failure = error as? Failure else { return false }
    return failure != .refused(5) // RK_JOIN_CLOSING
  }

  static func log(_ text: String) { FileHandle.standardError.write(Data(("READY_NATIVE_TITLE " + text + "\n").utf8)) }

  /// The path as the kernel says it. Foundation leaves out a leading /private.
  static func canonical(_ url: URL) -> URL? {
    guard let path = realpath(url.path, nil) else { return nil }
    defer { free(path) }
    return URL(fileURLWithPath: String(cString: path))
  }

  // MARK: The title's code

  /// What the owner holds the running process against: the canonical path of the executable and
  /// the code directory hash of the slice that runs.
  struct Code: Equatable {
    let executable: String
    let cdhash: String

    /// Call it after the store has allowed the launch and NativeGamePreflight has passed. A file
    /// that changes afterwards does not get in: the owner reads the hash of what runs.
    init(executable url: URL) throws {
      guard url.isFileURL, let file = canonical(url) else { throw Failure.signature }
      executable = file.path
      let attributes = [kSecCodeAttributeArchitecture as String: NSNumber(value: CPU_TYPE_ARM64)] as CFDictionary
      let noNetwork: UInt32 = 1 << 29 // kSecCSNoNetworkAccess
      let flags = SecCSFlags(rawValue: noNetwork | kSecCSDoNotValidateResources)
      var code: SecStaticCode?
      var information: CFDictionary?
      guard SecStaticCodeCreateWithPathAndAttributes(file as CFURL, [], attributes, &code) == errSecSuccess,
            let code, SecStaticCodeCheckValidity(code, flags, nil) == errSecSuccess,
            SecCodeCopySigningInformation(code, SecCSFlags(rawValue: kSecCSSigningInformation), &information) == errSecSuccess,
            let info = information as? [String: Any],
            let main = info[kSecCodeInfoMainExecutable as String] as? URL, canonical(main)?.path == executable,
            let hash = info[kSecCodeInfoUnique as String] as? Data, hash.count == 20, hash.contains(where: { $0 != 0 })
      else { throw Failure.signature }
      cdhash = hash.map { String(format: "%02x", $0) }.joined()
    }
  }

  // MARK: The parts of this app

  /// A regular file of this app that nobody else can write, at the path it is asked for.
  static func component(_ url: URL, executable: Bool = false) throws -> URL {
    var info = stat()
    guard canonical(url)?.path == url.path, lstat(url.path, &info) == 0, info.st_mode & S_IFMT == S_IFREG,
          info.st_uid == geteuid() || info.st_uid == 0, info.st_mode & 0o022 == 0,
          access(url.path, executable ? X_OK : R_OK) == 0 else { throw Failure.component(url.lastPathComponent) }
    return url
  }

  /// The user-space driver of the card's vendor: its ICD, and the libraries that the client's ELF
  /// loader opens with it for Vulkan (Engine/Backend/src/nvml_elf_probe.c). One that is not
  /// named here counts as not installed for this title: CUDA, the video codecs, NVML, VA-API.
  struct Driver {
    let vendor: UInt32
    let icd: URL
    let modules: [URL]

    init(vendor: UInt32, contents: URL) throws {
      self.vendor = vendor
      let engine = contents.appendingPathComponent("Resources/Engine")
      let key = vendor == 0x1002 ? "amd.icd=" : "nvidia.icd="
      guard let text = try? String(contentsOf: component(engine.appendingPathComponent("linux-gpu-profile.conf")), encoding: .utf8),
            let line = text.split(separator: "\n").first(where: { $0.hasPrefix(key) })
      else { throw Failure.component("linux-gpu-profile.conf") }
      let value = String(line.dropFirst(key.count))
      let path = value.hasPrefix("@/") ? engine.appendingPathComponent(String(value.dropFirst(2))) : URL(fileURLWithPath: value)
      icd = try component(path)
      guard vendor != 0x1002 else { modules = [icd]; return }
      guard let suffix = icd.lastPathComponent.range(of: ".so.") else { throw Failure.component(icd.lastPathComponent) }
      let version = icd.lastPathComponent[suffix.lowerBound...]
      let folder = icd.deletingLastPathComponent()
      let needed = ["rmapi-tegra", "glsi", "gpucomp", "eglcore", "glvkspirv"].map { "libnvidia-" + $0 + version }
      let optional = ["libnvidia-rtcore" + version, "libdrm.so.2"]
      modules = try needed.map { try component(folder.appendingPathComponent($0)) } +
        optional.compactMap { try? component(folder.appendingPathComponent($0)) } + [icd]
    }

    var environment: [String: String] { [vendor == 0x1002 ? "READY_AMD_ICD" : "READY_NVIDIA_ICD": icd.path] }
  }

  // MARK: The driver's translation

  /// A macOS title of today cannot run the Linux driver as it is: its processes lose x18 at any
  /// interrupt, and no code can be made in them. `ready-elf-aot` writes signed libraries beforehand.
  /// What is there already costs a few milliseconds. Returns the manifest for the title.
  static func translate(_ driver: Driver, tool: URL, cache: URL, limit: TimeInterval = 900,
                        check: () throws -> Void) throws -> URL {
    try check()
    let process = Process(), output = Pipe()
    process.executableURL = tool
    process.arguments = ["prepare", "--cache", cache.path] + driver.modules.map(\.path)
    process.environment = ["PATH": "/usr/bin:/bin", "TMPDIR": NSTemporaryDirectory()]
    process.standardInput = FileHandle.nullDevice
    process.standardOutput = output
    process.standardError = FileHandle.standardError
    process.qualityOfService = .userInitiated
    let began = DispatchTime.now()
    do { try process.run() } catch { throw Failure.component(tool.lastPathComponent) }
    // A half-written library has another name until it is whole, so the tool can end at any point.
    defer {
      if process.isRunning { process.terminate(); process.waitUntilExit() }
    }
    var text = Data()
    var event = pollfd(fd: output.fileHandleForReading.fileDescriptor, events: Int16(POLLIN), revents: 0)
    while true {
      try check()
      guard DispatchTime.now() < began + limit else { throw Failure.timeout }
      let ready = poll(&event, 1, 100)
      if ready == 0 || (ready < 0 && errno == EINTR) { continue }
      let more = output.fileHandleForReading.availableData
      if more.isEmpty { break }
      text.append(more)
      guard text.count <= 1 << 20 else { throw Failure.translation("output") }
    }
    process.waitUntilExit()
    guard process.terminationReason == .exit, process.terminationStatus == 0 else {
      throw Failure.translation("status \(process.terminationStatus)")
    }
    guard let line = String(data: text, encoding: .utf8)?.split(separator: "\n").last.map(String.init)
    else { throw Failure.translation("no manifest") }
    let manifest = URL(fileURLWithPath: line)
    let libraries = try translated(manifest, for: driver, cache: cache)
    prune(cache, keeping: libraries + [manifest])
    log("driver=\(String(format: "%04x", driver.vendor)) modules=\(driver.modules.count) " +
        "ms=\((DispatchTime.now().uptimeNanoseconds - began.uptimeNanoseconds) / 1_000_000)")
    return manifest
  }

  /// The tool's answer names a library of this cache for every module that was asked for.
  private static func translated(_ manifest: URL, for driver: Driver, cache: URL) throws -> [URL] {
    func ours(_ url: URL) -> Bool {
      var info = stat()
      return url.deletingLastPathComponent().path == cache.path && lstat(url.path, &info) == 0 && info.st_mode & S_IFMT == S_IFREG &&
        info.st_uid == geteuid() && info.st_mode & 0o022 == 0
    }
    guard ours(manifest), let text = try? String(contentsOf: manifest, encoding: .utf8) else { throw Failure.translation("manifest") }
    let lines = text.split(separator: "\n", omittingEmptySubsequences: true)
    guard lines.first == "ready-elf-aot 1" else { throw Failure.translation("manifest version") }
    var made = [String: URL]()
    for line in lines.dropFirst() {
      let part = line.split(separator: "\t", omittingEmptySubsequences: false).map(String.init)
      guard part.count == 3 else { throw Failure.translation("manifest line") }
      made[part[1]] = URL(fileURLWithPath: part[2])
    }
    return try driver.modules.map { module in
      guard let library = made[module.path], ours(library) else { throw Failure.translation(module.lastPathComponent) }
      return library
    }
  }

  /// The libraries of an earlier driver or of an earlier translator are as large as the driver. The hidden
  /// ones are the tool's own: another Ready may be writing them.
  private static func prune(_ cache: URL, keeping: [URL]) {
    let kept = Set(keeping.map(\.lastPathComponent)), files = FileManager.default
    for name in (try? files.contentsOfDirectory(atPath: cache.path)) ?? [] where !kept.contains(name) && !name.hasPrefix(".") &&
      (name.hasSuffix(".dylib") || (name.hasPrefix("manifest-") && name.hasSuffix(".txt"))) {
      try? files.removeItem(at: cache.appendingPathComponent(name))
    }
  }

  // MARK: A launch

  /// All the owner and the title need to know of each other, except the door itself.
  struct Title {
    let code: Code
    let library: URL
    let driver: Driver
    let manifest: URL?

    static func translationRuns(on system: OperatingSystemVersion) -> Bool {
      (system.majorVersion, system.minorVersion) >= (14, 4)
    }

    /// `roots`: where the translated driver may be kept, the first that is private and local. It
    /// is one for all titles, because it depends on the driver alone.
    init(executable: URL, abi: NativeMetalExecutionABI, vendor: UInt32, contents app: URL, roots: [URL],
         check: () throws -> Void) throws {
      guard let contents = canonical(app) else { throw Failure.component("Contents") }
      code = try Code(executable: executable)
      driver = try Driver(vendor: vendor, contents: contents)
      let frameworks = contents.appendingPathComponent("Frameworks")
      library = try component(frameworks.appendingPathComponent("ReadyNativeLocal.dylib"))
      guard abi.needsTranslation else {
        // The engine's own client library, which an app build keeps as it is: one from before the door
        // would look for its admission in descriptors that this title does not have.
        let client = try component(frameworks.appendingPathComponent("ReadyGPUClient.dylib"))
        guard (try? Data(contentsOf: client, options: .mappedIfSafe))?.range(of: Data("READY_SHARED_DOOR".utf8)) != nil
        else { throw Failure.component(client.lastPathComponent) }
        manifest = nil
        return
      }
      // The client library for these titles, and the pthread key it needs, are of macOS 14.4.
      guard Self.translationRuns(on: ProcessInfo.processInfo.operatingSystemVersion) else { throw Failure.component("macOS") }
      _ = try component(frameworks.appendingPathComponent("ReadyModernGPUClient.dylib"))
      let tool = try component(contents.appendingPathComponent("Helpers/ready-elf-aot"), executable: true)
      let place = ["Caches", "DriverTranslation", String(format: "%04x", vendor)]
      guard let folder = roots.lazy.compactMap({ ReadyNativeGPUChannel.RendererFiles.privateDirectory($0, place) }).first,
            var cache = canonical(URL(fileURLWithPath: folder)) else { throw Failure.translation("cache") }
      // Changed copies of a vendor's libraries stay on this Mac: they are made again where they are missing.
      var values = URLResourceValues()
      values.isExcludedFromBackup = true
      try? cache.setResourceValues(values)
      manifest = try translate(driver, tool: tool, cache: cache, check: check)
    }
  }
}

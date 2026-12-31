// SPDX-License-Identifier: GPL-3.0-only
import Foundation

struct DisplayLibraryLaunch {
  let executable: String
  let mirror: Bool
  let automatic: Bool
  let environment: [String: String]
  let resident: Bool

  init(executable: String, mirror: Bool, automatic: Bool, environment: [String: String], resident: Bool = false) {
    self.executable = executable
    self.mirror = mirror
    self.automatic = automatic
    self.environment = environment
    self.resident = resident
  }

  func choosingGPU(_ id: UInt64, hasAlternatives: Bool) -> Self {
    var overrides = environment
    overrides["READY_LINUX_GPU_PCI_ID"] = String(id)
    if hasAlternatives { overrides["READY_DISPLAY_LIBRARY_SKIP_EMPTY_CARD"] = "1" }
    else { overrides.removeValue(forKey: "READY_DISPLAY_LIBRARY_SKIP_EMPTY_CARD") }
    return Self(executable: executable, mirror: mirror, automatic: automatic, environment: overrides, resident: resident)
  }

  @MainActor static func discover(arguments: [String], bundle: Bundle = .main,
    environment: [String: String] = ProcessInfo.processInfo.environment) -> Self? {
    // An Apple-only launch must also skip the external library at startup.
    guard environment["READY_WINE_GPU"] != "0" else { return nil }
    #if DEBUG
    if arguments.contains("--exercise-linux-apple-requests") { return nil }
    #endif
    let explicitMirror = arguments.contains("--display-library")
    let helperProbe = arguments.contains("--display-library-probe")
    let files = FileManager.default
    if (explicitMirror || helperProbe), let executable = environment["READY_DISPLAY_LIBRARY_EXECUTABLE"] {
      let owner = URL(fileURLWithPath: executable).resolvingSymlinksInPath()
      let client = owner.deletingLastPathComponent().appendingPathComponent("ReadyLibraryClient")
      guard files.isExecutableFile(atPath: owner.path), files.isExecutableFile(atPath: client.path) else { return nil }
      return Self(executable: executable, mirror: arguments.contains("--display-library"), automatic: false, environment: environment)
    }
    if helperProbe { return nil }

    let contents = bundle.bundleURL.appendingPathComponent("Contents", isDirectory: true)
    let renderer = contents.appendingPathComponent("Helpers/ReadyDisplayRenderer.app/Contents", isDirectory: true)
    let helper = renderer.appendingPathComponent("MacOS/ReadyEngine")
    let helperClient = renderer.appendingPathComponent("MacOS/ReadyLibraryClient")
    let helperOffscreen = renderer.appendingPathComponent("PlugIns/platforms/libqoffscreen.dylib")
    let resources = contents.appendingPathComponent("Resources", isDirectory: true)
    let assets = resources.appendingPathComponent("ReadyExternalDisplay", isDirectory: true)
    let runtime = resources.appendingPathComponent("ReadySupport/WineRuntime/ReadyEngine.app/Contents", isDirectory: true)
    let loader = runtime.appendingPathComponent("Frameworks/libvulkan.1.dylib")
    let backend = assets.appendingPathComponent("ReadyGPU.dylib")
    let scene = assets.appendingPathComponent("ReadyLibrary.qml")
    let engine = runtime.appendingPathComponent("Resources/Engine", isDirectory: true)
    let frameworks = contents.appendingPathComponent("Frameworks", isDirectory: true)
    let residentModule = frameworks.appendingPathComponent("libReadyResidentDisplay.dylib")
    let residentGPU = frameworks.appendingPathComponent("ReadyGPU.dylib")
    let residentVulkan = frameworks.appendingPathComponent("libvulkan.1.dylib")
    let residentClient = contents.appendingPathComponent("MacOS/ReadyLibraryClient")
    let residentOffscreen = contents.appendingPathComponent("PlugIns/platforms/libqoffscreen.dylib")
    if let executable = bundle.executablePath, DisplayLibraryProbe.hasResidentHost,
      files.isExecutableFile(atPath: residentClient.path),
      [residentModule, residentGPU, residentVulkan, residentOffscreen, scene].allSatisfy({ files.isReadableFile(atPath: $0.path) }) {
      return Self(executable: executable, mirror: true, automatic: !explicitMirror, environment: environment, resident: true)
    }
    if explicitMirror { return nil }
    guard files.isExecutableFile(atPath: helper.path), files.isExecutableFile(atPath: helperClient.path),
      [loader, backend, helperOffscreen, scene].allSatisfy({ files.isReadableFile(atPath: $0.path) }) else { return nil }

    var variables = environment
    variables["QT_QPA_PLATFORM"] = "cocoa"
    variables["QT_VULKAN_LIB"] = loader.path
    variables["READY_ENGINE_ROOT"] = engine.path
    variables["READY_DISPLAY_LIBRARY_BACKEND"] = backend.path
    variables["READY_DISPLAY_LIBRARY_SCENE"] = scene.path
    return Self(executable: helper.path, mirror: true, automatic: true, environment: variables)
  }
}

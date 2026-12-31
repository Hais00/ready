// swift-tools-version: 5.10
import Foundation
import PackageDescription

let packageRoot = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
let defaultReadySteamFrameworkDir = packageRoot
  .appendingPathComponent("Build/ReadySteam/darwin-arm64")
  .path
let readySteamFrameworkDir = ProcessInfo.processInfo.environment["READY_STEAM_FRAMEWORK_DIR"]
  .flatMap { $0.isEmpty ? nil : $0 } ?? defaultReadySteamFrameworkDir
let readySteamFrameworkBinary = URL(fileURLWithPath: readySteamFrameworkDir)
  .appendingPathComponent("ReadySteam.framework/ReadySteam")
  .path
let readySteamAvailable = FileManager.default.fileExists(atPath: readySteamFrameworkBinary)

let readyEpicFrameworkURL = ProcessInfo.processInfo.environment["READY_EPIC_FRAMEWORK_DIR"]
  .flatMap { $0.isEmpty ? nil : URL(fileURLWithPath: $0) }
  ?? packageRoot.appendingPathComponent("Build/ReadyEpic/darwin-arm64")
let readyEpicFrameworkDir = readyEpicFrameworkURL.resolvingSymlinksInPath().path
let readyEpicAvailable = FileManager.default.fileExists(
  atPath: URL(fileURLWithPath: readyEpicFrameworkDir).appendingPathComponent("ReadyEpic.framework/ReadyEpic").path)

// Engine/ReadyXbox/build.py puts the pinned sources and their framework here.
let readyXboxFrameworkURL = ProcessInfo.processInfo.environment["READY_XBOX_FRAMEWORK_DIR"]
  .flatMap { $0.isEmpty ? nil : URL(fileURLWithPath: $0) }
  ?? packageRoot.appendingPathComponent("Build/ReadyXbox/darwin-arm64")
let readyXboxFrameworkDir = readyXboxFrameworkURL.resolvingSymlinksInPath().path
let readyXboxKit = "Build/ReadyXbox/source/Bindings/Swift/Sources/ReadyXboxKit"
let readyXboxAvailable = [
  URL(fileURLWithPath: readyXboxFrameworkDir).appendingPathComponent("ReadyXbox.framework/ReadyXbox"),
  packageRoot.appendingPathComponent(readyXboxKit),
].allSatisfy { FileManager.default.fileExists(atPath: $0.path) }

var readyLauncherDependencies: [Target.Dependency] = [
  "LauncherCore", "ReadyHostedView", "ReadyTelemetry", "ReadySystemSensors", "ReadyInput",
]
var readyLauncherSwiftSettings: [SwiftSetting] = []
var readyLauncherLinkerSettings: [LinkerSetting] = [
  .linkedFramework("AppKit"), .linkedFramework("Metal"), .linkedFramework("QuartzCore"),
  .linkedFramework("GameController"), .linkedFramework("Security"),
  .linkedFramework("ScreenCaptureKit"), .linkedFramework("WebKit"),
  .linkedFramework("AVFoundation"), .linkedFramework("Network"),
  .linkedFramework("ApplicationServices"), .linkedFramework("AuthenticationServices"),
]
var bootstrapSwiftSettings: [SwiftSetting] = []
var bootstrapLinkerSettings: [LinkerSetting] = [
  .unsafeFlags(["-Xlinker", "-dyld_env", "-Xlinker", "DYLD_FRAMEWORK_PATH=@executable_path/../Frameworks"]),
]

var packageTargets: [Target] = [
  .target(
    name: "LauncherCore",
    linkerSettings: [
      .linkedFramework("IOKit"),
    ]),
  .target(
    name: "VulkanUI",
    dependencies: ["LauncherCore"],
    linkerSettings: [
      .linkedFramework("AppKit"),
      .linkedFramework("Metal"),
      .linkedFramework("QuartzCore"),
      .linkedFramework("CoreText"),
      .linkedFramework("CoreGraphics"),
    ]),
  .target(name: "ReadyTelemetry", publicHeadersPath: "include"),
  .target(name: "ReadyPadRing", publicHeadersPath: "include"),
  // Part of ReadyEngine, which holds the interface before it loads it. Here only for its tests.
  .target(name: "ReadyHeldCode", publicHeadersPath: "include"),
  .target(
    name: "ReadyInput", dependencies: ["ReadyPadRing"], publicHeadersPath: "include",
    cSettings: [.unsafeFlags(["-O2"])],
    linkerSettings: [.linkedFramework("IOKit"), .linkedFramework("CoreFoundation")]),
  .target(
    name: "ReadySystemSensors",
    linkerSettings: [.linkedFramework("IOKit"), .linkedFramework("Security")]),
  .executableTarget(name: "ReadySensorsHelper", dependencies: ["ReadySystemSensors", "ReadyPadRing"]),
  .target(
    name: "ReadyHostedView", publicHeadersPath: "include",
    cSettings: [.unsafeFlags(["-fobjc-arc", "-fblocks"])],
    cxxSettings: [.unsafeFlags(["-fobjc-arc", "-fblocks", "-fno-modules"])],
    linkerSettings: [
      .linkedFramework("AppKit"), .linkedFramework("Metal"), .linkedFramework("QuartzCore"),
      .linkedFramework("IOSurface"), .linkedFramework("Security"), .linkedLibrary("bsm"),
      .linkedFramework("AudioToolbox"), .linkedFramework("AVFoundation"),
    ]),
]

if readySteamAvailable {
  packageTargets.append(
    .target(
      name: "ReadySteamKit",
      path: "Engine/ReadySteam/Bindings/Swift/Sources/ReadySteamKit",
      swiftSettings: [
        .unsafeFlags(["-F", readySteamFrameworkDir]),
      ],
      linkerSettings: [
        .unsafeFlags(["-F", readySteamFrameworkDir, "-framework", "ReadySteam"]),
      ]
    )
  )
  readyLauncherDependencies.append("ReadySteamKit")
  readyLauncherSwiftSettings.append(contentsOf: [
    .define("READY_STEAM_NATIVE_AVAILABLE"),
    .unsafeFlags(["-F", readySteamFrameworkDir]),
  ])
  readyLauncherLinkerSettings.append(
    .unsafeFlags([
      "-F", readySteamFrameworkDir,
      "-framework", "ReadySteam",
      "-Xlinker", "-rpath", "-Xlinker", "@loader_path/../Frameworks",
      "-Xlinker", "-rpath", "-Xlinker", readySteamFrameworkDir,
    ])
  )
  bootstrapSwiftSettings.append(
    .unsafeFlags(["-F", readySteamFrameworkDir])
  )
  bootstrapLinkerSettings.append(
    .unsafeFlags([
      "-Xlinker", "-rpath", "-Xlinker", "@executable_path/../Frameworks",
    ])
  )
}

if readyEpicAvailable {
  packageTargets.append(
    .target(
      name: "ReadyEpicKit",
      path: "Engine/ReadyEpic/Bindings/Swift/Sources/ReadyEpicKit",
      swiftSettings: [.unsafeFlags(["-F", readyEpicFrameworkDir])],
      linkerSettings: [.unsafeFlags(["-F", readyEpicFrameworkDir, "-framework", "ReadyEpic"])]
    )
  )
  readyLauncherDependencies.append("ReadyEpicKit")
  readyLauncherSwiftSettings.append(contentsOf: [
    .define("READY_EPIC_NATIVE_AVAILABLE"),
    .unsafeFlags(["-F", readyEpicFrameworkDir]),
  ])
  readyLauncherLinkerSettings.append(.linkedFramework("LocalAuthentication"))
  readyLauncherLinkerSettings.append(.unsafeFlags([
    "-F", readyEpicFrameworkDir, "-framework", "ReadyEpic",
    "-Xlinker", "-rpath", "-Xlinker", readyEpicFrameworkDir,
  ]))
  bootstrapSwiftSettings.append(.unsafeFlags(["-F", readyEpicFrameworkDir]))
  if !readySteamAvailable {
    readyLauncherLinkerSettings.append(
      .unsafeFlags(["-Xlinker", "-rpath", "-Xlinker", "@loader_path/../Frameworks"]))
    bootstrapLinkerSettings.append(
      .unsafeFlags(["-Xlinker", "-rpath", "-Xlinker", "@executable_path/../Frameworks"]))
  }
}

if readyXboxAvailable {
  packageTargets.append(
    .target(
      name: "ReadyXboxKit",
      path: readyXboxKit,
      swiftSettings: [.unsafeFlags(["-F", readyXboxFrameworkDir])],
      linkerSettings: [.unsafeFlags(["-F", readyXboxFrameworkDir, "-framework", "ReadyXbox"])]
    )
  )
  readyLauncherDependencies.append("ReadyXboxKit")
  readyLauncherSwiftSettings.append(contentsOf: [
    .define("READY_XBOX_NATIVE_AVAILABLE"),
    .unsafeFlags(["-F", readyXboxFrameworkDir]),
  ])
  readyLauncherLinkerSettings.append(.unsafeFlags([
    "-F", readyXboxFrameworkDir, "-framework", "ReadyXbox",
    "-Xlinker", "-rpath", "-Xlinker", readyXboxFrameworkDir,
  ]))
  bootstrapSwiftSettings.append(.unsafeFlags(["-F", readyXboxFrameworkDir]))
  if !readySteamAvailable && !readyEpicAvailable {
    readyLauncherLinkerSettings.append(
      .unsafeFlags(["-Xlinker", "-rpath", "-Xlinker", "@loader_path/../Frameworks"]))
    bootstrapLinkerSettings.append(
      .unsafeFlags(["-Xlinker", "-rpath", "-Xlinker", "@executable_path/../Frameworks"]))
  }
}

packageTargets.append(contentsOf: [
  .executableTarget(
    name: "ReadyLauncherBootstrap",
    dependencies: ["ReadyLauncher"],
    swiftSettings: bootstrapSwiftSettings,
    linkerSettings: bootstrapLinkerSettings
  ),
  .target(
    name: "ReadyLauncher",
    dependencies: readyLauncherDependencies,
    swiftSettings: readyLauncherSwiftSettings,
    linkerSettings: readyLauncherLinkerSettings
  ),
  .testTarget(
    name: "ReadyControlsTests",
    dependencies: ["ReadyLauncher", "ReadySystemSensors", "ReadyHeldCode"],
    exclude: ["check_header.py"],
    swiftSettings: readyLauncherSwiftSettings
  ),
])

let package = Package(
  name: "ReadyLauncher", platforms: [.macOS(.v14)],
  products: [
    .executable(name: "ReadyLauncher", targets: ["ReadyLauncherBootstrap"]),
    .library(name: "ReadyLauncherUI", type: .dynamic, targets: ["ReadyLauncher"]),
    .executable(name: "ReadySensorsHelper", targets: ["ReadySensorsHelper"]),
    .library(name: "LauncherCore", type: .static, targets: ["LauncherCore"]),
  ],
  targets: packageTargets,
  cLanguageStandard: .gnu11,
  cxxLanguageStandard: .cxx17
)

// swift-tools-version: 5.10
// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import PackageDescription

let bindings = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
let defaultFrameworks = URL(fileURLWithPath: "../../../../Build/ReadyEpic/darwin-arm64", relativeTo: bindings)
let frameworks = ProcessInfo.processInfo.environment["READY_EPIC_FRAMEWORK_DIR"]
  .flatMap { $0.isEmpty ? nil : $0 } ?? defaultFrameworks.standardizedFileURL.path
let swiftSettings: [SwiftSetting] = [.unsafeFlags(["-F", frameworks])]
let linkerSettings: [LinkerSetting] = [
  .unsafeFlags(["-F", frameworks, "-framework", "ReadyEpic",
                "-Xlinker", "-rpath", "-Xlinker", frameworks]),
]

let package = Package(
  name: "ReadyEpicKit", platforms: [.macOS(.v14)],
  products: [.library(name: "ReadyEpicKit", targets: ["ReadyEpicKit"])],
  targets: [
    .target(name: "ReadyEpicKit", swiftSettings: swiftSettings, linkerSettings: linkerSettings),
    .testTarget(name: "ReadyEpicKitTests", dependencies: ["ReadyEpicKit"], swiftSettings: swiftSettings),
  ])

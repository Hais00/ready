// swift-tools-version: 5.10
// SPDX-License-Identifier: GPL-3.0-only

import Foundation
import PackageDescription

let packageDir = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
let defaultFrameworkDir = packageDir
    .deletingLastPathComponent() // Bindings
    .deletingLastPathComponent() // ReadySteam
    .deletingLastPathComponent() // Engine
    .deletingLastPathComponent() // repo root
    .appendingPathComponent("Build/ReadySteam/darwin-arm64")
    .path

let frameworkDir = ProcessInfo.processInfo.environment["READY_STEAM_FRAMEWORK_DIR"]
    .flatMap { $0.isEmpty ? nil : $0 } ?? defaultFrameworkDir

let package = Package(
    name: "ReadySteamKit",
    platforms: [
        .macOS(.v14),
    ],
    products: [
        .library(
            name: "ReadySteamKit",
            targets: ["ReadySteamKit"]
        ),
        .executable(
            name: "ReadySteamDemoCLI",
            targets: ["ReadySteamDemoCLI"]
        ),
    ],
    targets: [
        .target(
            name: "ReadySteamKit",
            path: "Sources/ReadySteamKit",
            swiftSettings: [
                .unsafeFlags(["-F", frameworkDir]),
            ],
            linkerSettings: [
                .unsafeFlags([
                    "-F", frameworkDir,
                    "-framework", "ReadySteam",
                    "-Xlinker", "-rpath", "-Xlinker", frameworkDir,
                ]),
            ]
        ),
        .executableTarget(
            name: "ReadySteamDemoCLI",
            dependencies: ["ReadySteamKit"],
            path: "Sources/ReadySteamDemoCLI",
            swiftSettings: [
                .unsafeFlags(["-F", frameworkDir]),
            ]
        ),
        .testTarget(
            name: "ReadySteamKitTests",
            dependencies: ["ReadySteamKit"],
            path: "Tests/ReadySteamKitTests",
            swiftSettings: [
                .unsafeFlags(["-F", frameworkDir]),
            ]
        ),
    ]
)

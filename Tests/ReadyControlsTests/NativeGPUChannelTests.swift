// SPDX-License-Identifier: GPL-3.0-only
import CryptoKit
import Darwin
import Foundation
import ReadyTelemetry
import ReadyHostedView
import XCTest
@testable import ReadyLauncher

/// No real owner, OpenPCI, store or graphics device. All executables used by
/// the tests live in a temporary Contents directory.
final class NativeGPUChannelTests: XCTestCase {
  private typealias Channel = ReadyNativeGPUChannel
  private let card = Channel.Card(registry: 4_295_006_001, vendor: 0x1002, device: 0x687f)

  private func hello(_ words: [UInt32]) -> Data {
    words.map { $0.littleEndian }.withUnsafeBytes { Data($0) }
  }

  func testAdmissionBindsVersionStatusGPUAndMetalSupport() throws {
    let words: [UInt32] = [0x31474e52, 1, 0, card.vendor, card.device, 5]
    XCTAssertEqual(try Channel.validate(hello(words), card: card), 5)
    XCTAssertThrowsError(try Channel.validate(hello(words).dropLast(), card: card))
    for (index, bad) in [0, 2, 1, 0x10de, 0x687e, 6].enumerated() {
      var wrong = words
      wrong[index] = UInt32(bad)
      XCTAssertThrowsError(try Channel.validate(hello(wrong), card: card))
    }
  }

  func testRendererCacheIsPrivateLocalAndBoundToGameAndDevice() throws {
    let fm = FileManager.default
    let base = fm.temporaryDirectory.appendingPathComponent(UUID().uuidString)
    defer { try? fm.removeItem(at: base) }
    for part in ["profile", "session", "other"] {
      try fm.createDirectory(at: base.appendingPathComponent(part), withIntermediateDirectories: true,
                             attributes: [.posixPermissions: 0o700])
    }
    let root = base.appendingPathComponent("profile").resolvingSymlinksInPath()
    let session = base.appendingPathComponent("session").resolvingSymlinksInPath()
    func files(_ card: Channel.Card, _ game: String) -> Channel.RendererFiles {
      .prepare(card: card, gameKey: game, root: root, session: session, telemetry: nil)
    }
    let amd = files(card, "first")
    let pipeline = try XCTUnwrap(amd.pipeline)
    XCTAssertTrue(pipeline.hasPrefix(root.path + "/Caches/NativeGPU/first/"))
    XCTAssertTrue(pipeline.hasSuffix("/1002-687f-b708b83f"))
    var info = stat()
    XCTAssertEqual(lstat(pipeline, &info), 0)
    XCTAssertEqual(info.st_mode & 0o777, 0o700)
    XCTAssertEqual(amd.environment(for: card)["MESA_SHADER_CACHE_DISABLE"], "true")
    XCTAssertNil(amd.linux)
    XCTAssertNil(amd.environment(for: card)["READY_ELF_HOST_DIRS"])
    XCTAssertNotEqual(files(card, "second").pipeline, pipeline)
    XCTAssertNil(files(card, "../outside").pipeline)
    let other = Channel.Card(registry: card.registry + 1, vendor: card.vendor, device: card.device + 1)
    XCTAssertNotEqual(files(other, "first").pipeline, pipeline)
    let reconnected = Channel.Card(registry: card.registry + 1, vendor: card.vendor, device: card.device)
    XCTAssertEqual(files(reconnected, "first").pipeline, pipeline)
    let nvidia = Channel.Card(registry: card.registry + 1, vendor: 0x10de, device: 0x1e07)
    let config = files(nvidia, "first").environment(for: nvidia)
    XCTAssertNil(config["MESA_SHADER_CACHE_DISABLE"])
    let linux = try XCTUnwrap(config["READY_ELF_CACHE_HOME"])
    XCTAssertEqual(config["READY_ELF_HOST_DIRS"], linux)
    XCTAssertTrue(linux.hasPrefix(root.path + "/Caches/Linux/first/"))
    XCTAssertFalse(linux.contains(":"))

    // An entry swapped after creation must not be forwarded to the helper.
    try fm.removeItem(atPath: pipeline)
    let otherFolder = base.appendingPathComponent("other")
    try fm.createSymbolicLink(at: URL(fileURLWithPath: pipeline), withDestinationURL: otherFolder)
    XCTAssertNil(amd.environment(for: card)["READY_NATIVE_GPU_CACHE"])
    XCTAssertTrue(try XCTUnwrap(files(card, "first").pipeline).hasPrefix(session.path + "/Caches/"))
    XCTAssertEqual(try fm.contentsOfDirectory(atPath: otherFolder.path), [])
  }

  func testOwnerSensorsFileMustBeAPrivateRegularFile() throws {
    let fm = FileManager.default
    let base = fm.temporaryDirectory.resolvingSymlinksInPath().appendingPathComponent(UUID().uuidString)
    try fm.createDirectory(at: base, withIntermediateDirectories: true, attributes: [.posixPermissions: 0o700])
    defer { try? fm.removeItem(at: base) }
    let map = base.appendingPathComponent("owner.bin").path
    XCTAssertTrue(fm.createFile(atPath: map, contents: Data(), attributes: [.posixPermissions: 0o600]))
    func values(_ path: String) -> [String: String] {
      Channel.ownerDiagnostics(["READY_NATIVE_SENSORS_FILE": path])
    }
    XCTAssertEqual(values(map), ["READY_TELEMETRY_FILE": map])
    XCTAssertEqual(Channel.ownerDiagnostics([:]), [:])
    XCTAssertEqual(Channel.ownerDiagnostics(["READY_TELEMETRY_FILE": map]), [:])
    let link = base.appendingPathComponent("link").path
    try fm.createSymbolicLink(atPath: link, withDestinationPath: map)
    for bad in ["", "owner.bin", link, base.path, base.appendingPathComponent("absent").path, "/etc/hosts"] {
      XCTAssertEqual(values(bad), [:], bad)
    }
    for mode in [0o640, 0o604, 0o660] {
      try fm.setAttributes([.posixPermissions: mode], ofItemAtPath: map)
      XCTAssertEqual(values(map), [:], String(mode, radix: 8))
    }
  }

  func testNativeTelemetryTakesLiveSettingsWithoutFabricatingFrames() throws {
    let id = UUID()
    let telemetry = try XCTUnwrap(GameTelemetrySession(sessionID: id, gameID: "synthetic"))
    let writer = try XCTUnwrap(ready_telemetry_writer_open(telemetry.path))
    defer { ready_telemetry_writer_close(writer) }
    let monitor = PerformanceMonitor()
    monitor.begin(telemetry)
    defer { monitor.end(telemetry) }
    XCTAssertEqual(monitor.currentGame?.id, "synthetic") // wait for its serial queue
    let current = StreamSettings.load()
    var custom = current
    custom.preset = .custom
    custom.megabitsPerSecond = current.requestedRate == 1500 ? 2700 : 1500
    custom.chroma = current.chroma == 420 ? 444 : 420
    telemetry.setStreamPolicy(custom)
    XCTAssertEqual(ready_telemetry_requested_mbps(writer), custom.requestedRate)
    // Re-load the normal policy via the same notification as Settings.
    // No persistent user preference is changed.
    NotificationCenter.default.post(name: StreamSettings.changed, object: nil)
    XCTAssertEqual(monitor.currentGame?.id, "synthetic")
    XCTAssertEqual(ready_telemetry_requested_mbps(writer), current.requestedRate)
    XCTAssertEqual(writer.pointee.stream_policy & 0x40000000 != 0, current.chroma == 420)
    XCTAssertEqual(telemetry.drawnFrameCount(), 0)
    XCTAssertEqual(telemetry.streamFrameCount(), 0)
  }

  private func request(_ id: UInt64, bytes: UInt32 = 0) -> RHGNativeWindowFrame {
    var event = RHGNativeWindowFrame()
    event.ticket = id
    event.requestNS = id * 1_000_000_000
    event.width = 1920
    event.height = 1080
    event.refreshHz = 120
    event.packetBytes = bytes
    event.gpuUS = 321
    event.decodeUS = bytes > 0 ? 123 : 0
    return event
  }

  private func result(_ id: UInt64, _ shown: Double) -> RHGNativeWindowFrame {
    var event = RHGNativeWindowFrame()
    event.ticket = id
    event.completed = true
    event.presentedTime = shown
    return event
  }

  func testMacWindowCountsOnlyConfirmedDrawablesAndForgetsLateCallbacks() throws {
    let game = try XCTUnwrap(GameTelemetrySession(sessionID: UUID(), nativeWindow: true))
    let reader = try XCTUnwrap(ready_telemetry_reader_open(game.path))
    defer { ready_telemetry_reader_close(reader) }
    game.nativeWindowFrame(request(1))
    game.nativeWindowFrame(request(1))
    game.nativeWindowFrame(result(1, 0))
    game.nativeWindowFrame(result(1, 1.125))
    XCTAssertEqual(ready_telemetry_frame_count(reader), 1)
    XCTAssertEqual(ready_telemetry_metal_status(reader), 2)
    XCTAssertEqual(game.streamFrameCount(), 0)
    game.nativeWindowFrame(request(2))
    game.nativeWindowFrame(result(2, 2.125))
    game.nativeWindowFrame(result(2, 2.125))
    XCTAssertEqual(ready_telemetry_frame_count(reader), 2)
    XCTAssertEqual(game.streamFrameCount(), 1)
    var info = ReadyTelemetryStreamInfo()
    XCTAssertTrue(ready_telemetry_read_stream_info(reader, &info))
    XCTAssertEqual(info.transport, StreamInfo.Transport.framebuffer.rawValue)
    XCTAssertEqual(info.source_width, 1920)
    XCTAssertEqual(info.output_height, 1080)
    XCTAssertEqual(info.refresh_hz, 120)
    XCTAssertEqual(info.target_mbps, 0)
    var first: UInt64 = 0
    var sample = ReadyTelemetryStreamFrame()
    XCTAssertEqual(ready_telemetry_read_stream(reader, &first, &sample, 1), 1)
    XCTAssertEqual(sample.shown_ns, 2_125_000_000)
    XCTAssertEqual(sample.display_us, 125_000)
    XCTAssertEqual(sample.bytes, 0)
    XCTAssertEqual(sample.decode_us, 0)
    XCTAssertEqual(sample.gpu_us, 321)
    XCTAssertEqual(sample.encode_us, 0)
    XCTAssertEqual(sample.latency_us, 0)
    game.nativeWindowFrame(request(3))
    game.nativeWindowFrame(result(3, .nan))
    game.nativeWindowFrame(request(4))
    game.nativeWindowFrame(result(4, .infinity))
    game.nativeWindowFrame(request(5))
    game.close()
    game.nativeWindowFrame(result(5, 5.125))
    game.nativeWindowFrame(request(6))
    XCTAssertEqual(ready_telemetry_stream_count(reader), 1)
    XCTAssertEqual(ready_telemetry_frame_count(reader), 5)
    XCTAssertEqual(ready_telemetry_metal_status(reader), 4)
  }

  func testMacWindowPairsOutOfOrderPyrowavePacketsWithoutReplacingEncoderInfo() throws {
    let game = try XCTUnwrap(GameTelemetrySession(sessionID: UUID(), nativeWindow: true))
    defer { game.close() }
    let writer = try XCTUnwrap(ready_telemetry_writer_open(game.path))
    let reader = try XCTUnwrap(ready_telemetry_reader_open(game.path))
    defer { ready_telemetry_reader_close(reader); ready_telemetry_writer_close(writer) }
    var info = ReadyTelemetryStreamInfo()
    info.transport = StreamInfo.Transport.pyrowave.rawValue
    info.chroma = 420
    info.target_mbps = 1500
    ready_telemetry_publish_stream_info(writer, &info)
    game.nativeWindowFrame(request(1, bytes: 131072))
    game.nativeWindowFrame(request(2, bytes: 262144))
    game.nativeWindowFrame(result(2, 2.125))
    game.nativeWindowFrame(result(1, 1.25))
    XCTAssertEqual(game.streamFrameCount(), 2)
    XCTAssertTrue(ready_telemetry_read_stream_info(reader, &info))
    XCTAssertEqual(info.transport, StreamInfo.Transport.pyrowave.rawValue)
    XCTAssertEqual(info.chroma, 420)
    XCTAssertEqual(info.target_mbps, 1500)
    var first: UInt64 = 0
    var sample = ReadyTelemetryStreamFrame()
    XCTAssertEqual(ready_telemetry_read_stream(reader, &first, &sample, 1), 1)
    XCTAssertEqual(sample.bytes, 262144)
    XCTAssertEqual(sample.display_us, 125000)
    XCTAssertEqual(sample.decode_us, 123)
    XCTAssertEqual(ready_telemetry_read_stream(reader, &first, &sample, 1), 1)
    XCTAssertEqual(sample.bytes, 131072)
    XCTAssertEqual(sample.display_us, 250000)
    let other = try XCTUnwrap(GameTelemetrySession(sessionID: UUID()))
    defer { other.close() }
    other.nativeWindowFrame(request(1))
    other.nativeWindowFrame(result(1, 1.25))
    XCTAssertEqual(other.streamFrameCount(), 0)
  }

  func testKeeperPassesTheChannelOnlyToAnAdmittedNativeGuest() throws {
    let fm = FileManager.default
    let base = fm.temporaryDirectory.resolvingSymlinksInPath().appendingPathComponent(UUID().uuidString)
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    defer { try? fm.removeItem(at: base) }
    func file(_ path: String) -> URL { base.appendingPathComponent(path) }
    for path in ["Game", "Contents/MacOS", "Contents/Helpers"] {
      try fm.createDirectory(at: file(path), withIntermediateDirectories: true, attributes: [.posixPermissions: 0o700])
    }
    func compile(_ product: String, _ arguments: [String]) throws {
      let compiler = Process()
      compiler.executableURL = URL(fileURLWithPath: "/usr/bin/xcrun")
      compiler.currentDirectoryURL = root
      compiler.arguments = ["clang", "-O2", "-Wall", "-Wextra", "-Werror", "-o", file(product).path] + arguments
      try compiler.run()
      compiler.waitUntilExit()
      XCTAssertEqual(compiler.terminationStatus, 0)
    }
    let fixture = "Tests/NativeGPUChannel/Fixture.c"
    try compile("Game/guest", [fixture])
    try compile("test.dylib", ["-dynamiclib", "-DTEST_SHIM", fixture])
    try compile("keeper", ["SessionHost/ReadySessionHost.c", "SessionHost/InstallationLease.c"])
    for component in ["Helpers/ReadyGPUOwner", "MacOS/ReadyEngine", "MacOS/ReadyNativeGPU"] {
      try fm.copyItem(at: file("Game/guest"), to: file("Contents/" + component))
    }
    let binaries = try Channel.Binaries(contents: file("Contents"))
    let dylib = file("test.dylib")
    try fm.setAttributes([.posixPermissions: 0o700], ofItemAtPath: dylib.path)
    let name = try XCTUnwrap(realpath(dylib.path, nil))
    defer { free(name) }
    let canonical = String(cString: name)
    let digest = SHA256.hash(data: try Data(contentsOf: dylib)).map { String(format: "%02x", $0) }.joined()
    XCTAssertTrue(fm.createFile(atPath: file("lease").path, contents: nil))
    enum Mode { case normal, changedShim, remoteLayer, missingProgram, plain }

    func run(_ mode: Mode, resident: Bool, card: Channel.Card, expected: Int32, output: Channel.Output = .framebuffer) throws {
      let telemetry = try XCTUnwrap(GameTelemetrySession(sessionID: UUID()))
      defer { telemetry.close() }
      let files = Channel.RendererFiles.prepare(card: card, gameKey: "test", root: base.resolvingSymlinksInPath(),
                                                session: base.resolvingSymlinksInPath(), telemetry: telemetry.path)
      XCTAssertNotNil(files.environment(for: card)[GameTelemetrySession.environmentKey])
      let gpu = mode == .plain ? nil : try Channel.connect(
        card: card, resident: resident ? "resident" : nil, binaries: binaries, output: output,
        policy: ["READY_PRESENT_MODE": "fifo", "READY_NATIVE_GPU_DISPLAY": "1"], files: files, check: {})
      if let gpu { XCTAssertEqual(gpu.capabilities, output.capability) }
      var stopped = false
      defer { if !stopped { _ = gpu?.stop() } }
      let guestArgument: String
      switch output {
      case .display: guestArgument = "--mock-display"
      case .pyrowave: guestArgument = "--pyrowave"
      case .framebuffer: guestArgument = "--external"
      }
      let keeper = Process()
      keeper.executableURL = file("keeper")
      keeper.arguments = mode == .plain ? ["--", file("Game/guest").path, "plain"] : [
        "--native-gpu", "--installation", file("Game").path, "--installation-lock-root", file("locks").path,
        "--presentation-shim", canonical, "--presentation-shim-sha256",
        mode == .changedShim ? String(repeating: "0", count: 64) : digest,
        "--", file(mode == .missingProgram ? "Game/missing" : "Game/guest").path, "two words", guestArgument
      ]
      var env = ["READY_NATIVE_GPU_FD": "9", "READY_HOSTED_GAME_SERVICE": "test", "READY_HOSTED_GAME_NONCE": "test"]
      if mode == .remoteLayer { env["READY_HOSTED_GAME_TRANSPORT"] = "remote-layer" }
      keeper.environment = env
      let input = try FileHandle(forUpdating: file("lease"))
      defer { try? input.close() }
      keeper.standardInput = input
      if let gpu {
        let endpoint = try XCTUnwrap(gpu.endpoint)
        XCTAssertEqual(fcntl(endpoint.fileDescriptor, F_GETFD) & FD_CLOEXEC, FD_CLOEXEC)
        keeper.standardOutput = endpoint
      }
      let log = Pipe()
      keeper.standardError = log
      try keeper.run()
      keeper.waitUntilExit()
      let text = String(decoding: log.fileHandleForReading.readDataToEndOfFile(), as: UTF8.self)
      XCTAssertEqual(keeper.terminationStatus, expected)
      if mode == .normal { XCTAssertTrue(text.contains("guest stdout") && text.contains("guest stderr")) }
      if let gpu {
        let result = gpu.stop()
        stopped = true
        XCTAssertEqual(result["clientExit"] as? Int32, 0)
        XCTAssertEqual(result["ownerExit"] as? Int32, resident ? nil : 0)
        XCTAssertNil(gpu.endpoint)
      }
    }

    let nvidia = Channel.Card(registry: card.registry, vendor: 0x10de, device: 0x1e07)
    try run(.normal, resident: true, card: nvidia, expected: 0)
    try run(.normal, resident: false, card: card, expected: 0)
    try run(.normal, resident: true, card: card, expected: 0, output: .display)
    try run(.normal, resident: false, card: nvidia, expected: 0, output: .pyrowave(rate: 1500, chroma: 420, hz: 144))
    XCTAssertThrowsError(try Channel.connect(card: card, resident: nil, binaries: binaries, output: .display, check: {}))
    try run(.changedShim, resident: true, card: card, expected: 76)
    try run(.remoteLayer, resident: true, card: nvidia, expected: 64)
    try run(.missingProgram, resident: true, card: nvidia, expected: 127)
    try run(.plain, resident: true, card: card, expected: 0)
    let wrong = Channel.Card(registry: card.registry, vendor: card.vendor, device: 1)
    XCTAssertThrowsError(try Channel.connect(card: wrong, resident: nil, binaries: binaries, check: {}))
    XCTAssertThrowsError(try Channel.connect(card: card, resident: nil, binaries: binaries) { throw CancellationError() })
  }
}

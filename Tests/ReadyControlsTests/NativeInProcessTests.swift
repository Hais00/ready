// SPDX-License-Identifier: GPL-3.0-only
import CryptoKit
import Darwin
import Foundation
import LauncherCore
import XCTest
@testable import ReadyLauncher

/// No owner, card, driver or store. The owner's proxy, the translator and the titles are small
/// scripts in a temporary app; the session host is the real one.
/// Scripts/test_title_door.py has the owner's side with the real service.
final class NativeInProcessTests: XCTestCase {
  private typealias Channel = ReadyNativeGPUChannel
  private typealias Failure = NativeInProcess.Failure
  private let amd = Channel.Card(registry: 4_295_006_001, vendor: 0x1002, device: 0x687f)
  private let nvidia = Channel.Card(registry: 4_295_006_001, vendor: 0x10de, device: 0x1e07)
  private var root: URL!
  private let repository = URL(fileURLWithPath: #filePath).deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()

  override func setUpWithError() throws {
    let base = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
    try FileManager.default.createDirectory(at: base, withIntermediateDirectories: true, attributes: [.posixPermissions: 0o700])
    root = try XCTUnwrap(NativeInProcess.canonical(base))
  }
  override func tearDown() { try? FileManager.default.removeItem(at: root) }

  private func at(_ path: String) -> URL { root.appendingPathComponent(path) }
  /// Ready's data folder, by Foundation's name for it.
  private var data: URL { at("data").resolvingSymlinksInPath() }
  private func write(_ path: String, _ text: String, _ mode: Int = 0o600) throws {
    try FileManager.default.createDirectory(at: at(path).deletingLastPathComponent(), withIntermediateDirectories: true,
                                            attributes: [.posixPermissions: 0o700])
    try Data(text.utf8).write(to: at(path))
    try FileManager.default.setAttributes([.posixPermissions: mode], ofItemAtPath: at(path).path)
  }
  @discardableResult private func run(_ tool: String, _ arguments: [String], expected: Int32 = 0) throws -> String {
    let process = Process(), output = Pipe()
    process.executableURL = URL(fileURLWithPath: tool)
    process.arguments = arguments
    process.currentDirectoryURL = repository
    process.standardOutput = output
    process.standardError = output
    try process.run()
    let text = String(decoding: output.fileHandleForReading.readDataToEndOfFile(), as: UTF8.self)
    process.waitUntilExit()
    XCTAssertEqual(process.terminationStatus, expected, text)
    return text
  }
  private func assertFails(_ expected: Failure, _ body: () throws -> Void, line: UInt = #line) {
    XCTAssertThrowsError(try body(), line: line) { XCTAssertEqual($0 as? Failure, expected, "\($0)", line: line) }
  }
  private func environment(_ path: String) throws -> [String: String] {
    try String(contentsOf: at(path), encoding: .utf8).split(separator: "\n").reduce(into: [:]) { result, line in
      let part = line.split(separator: "=", maxSplits: 1, omittingEmptySubsequences: false).map(String.init)
      if part.count == 2 { result[part[0]] = part[1] }
    }
  }

  func testTheTitlesProcessIsTheStandardRoute() {
    func route(_ environment: [String: String], _ arguments: [String] = ["ReadyEngine"]) -> NativeInProcess.Route {
      NativeInProcess.Route(environment: environment, arguments: arguments)
    }
    XCTAssertEqual(route([:]), .standard)
    XCTAssertEqual(route(["READY_NATIVE_IN_PROCESS": ""], ["--native"]), .standard)
    XCTAssertEqual(route(["READY_NATIVE_IN_PROCESS": "1"]), .required)
    XCTAssertEqual(route([:], ["ReadyEngine", "--launch-installed-game", "steam:1", "--native-in-process"]), .required)
    XCTAssertEqual(route(["READY_NATIVE_IN_PROCESS": "0"]), .separate)
    XCTAssertEqual(route([:], ["ReadyEngine", "--native-separate"]), .separate)
  }

  func testOnlyTheStandardRouteGivesWayToTheSeparateRenderer() throws {
    struct Cancelled: Error {}
    var opened = [String]()
    func open(_ route: NativeInProcess.Route, failing: Failure? = nil, separateFails: Failure? = nil, cancelled: Bool = false) throws -> String {
      opened = []
      return try route.open(inTitle: { opened.append("title"); if let failing { throw failing }; return "title" },
                            separate: { opened.append("separate"); if let separateFails { throw separateFails }; return "separate" },
                            check: { if cancelled { throw Cancelled() } })
    }
    XCTAssertEqual(try open(.standard), "title")
    XCTAssertEqual(opened, ["title"])
    XCTAssertEqual(try open(.required), "title")
    XCTAssertEqual(try open(.separate), "separate")
    XCTAssertEqual(opened, ["separate"])
    XCTAssertEqual(try open(.standard, failing: .translation("status 1")), "separate")
    XCTAssertEqual(opened, ["title", "separate"])
    // Asked for by name: no other renderer. Neither after a launch that was cancelled meanwhile.
    assertFails(.refused(3)) { _ = try open(.required, failing: .refused(3)) }
    XCTAssertEqual(opened, ["title"])
    XCTAssertThrowsError(try open(.standard, failing: .timeout, cancelled: true)) { XCTAssertTrue($0 is Cancelled) }
    XCTAssertEqual(opened, ["title"])
    // Both fail: the error is the separate renderer's.
    assertFails(.component("x")) { _ = try open(.standard, failing: .timeout, separateFails: .component("x")) }
    // The card or its owner failed: they are not started a second time.
    opened = []
    XCTAssertThrowsError(try NativeInProcess.Route.standard.open(inTitle: { throw Channel.Failure.owner },
                                                                 separate: { opened.append("separate") }, check: {}))
    XCTAssertEqual(opened, [])
  }

  func testWhichEndsMoveATitleToTheSeparateRenderer() {
    typealias End = NativeInProcess.End
    func failed(_ end: End) -> [Bool] { [.standard, .required].map { end.failed(on: $0) } }
    // Never started, or the session host's own reasons: not this route's fault.
    XCTAssertEqual(failed(End(started: false, admitted: false, status: 126)), [false, false])
    for status: Int32 in [73, 75, 76] { XCTAssertEqual(failed(End(admitted: false, status: status, drewNothing: true)), [false, false]) }
    // Started and not let in, however it ended.
    XCTAssertEqual(failed(End(admitted: false, status: 0)), [true, true])
    // The renderer did not open.
    XCTAssertEqual(failed(End(status: 1, drewNothing: true)), [true, true])
    XCTAssertEqual(failed(End(status: 1)), [true, true])
    // It opened and the title crashed before its first picture: the standard route tries the other one.
    XCTAssertEqual(failed(End(status: 139, drewNothing: true, opened: true)), [true, false])
    XCTAssertEqual(failed(End(status: 139, opened: true)), [false, false])
    // It drew, or it ended in order.
    XCTAssertEqual(failed(End(status: 134, drewNothing: false, opened: true)), [false, false])
    XCTAssertEqual(failed(End(status: 0, drewNothing: true, opened: true)), [false, false])
  }

  func testTheEndOfTheCardsServiceIsNotTheTitles() {
    XCTAssertTrue(NativeInProcess.concernsTitle(Failure.refused(2)))
    XCTAssertTrue(NativeInProcess.concernsTitle(Failure.otherProcess(admitted: 1, started: 2)))
    XCTAssertFalse(NativeInProcess.concernsTitle(Failure.refused(5)))
    XCTAssertFalse(NativeInProcess.concernsTitle(Channel.Failure.lost))
  }

  func testATitleThatDidNotGetItsRendererIsRememberedAlone() {
    let setbacks = NativeInProcess.Setbacks()
    XCTAssertFalse(setbacks.contains("profile\nsteam:1"))
    setbacks.record("profile\nsteam:1")
    XCTAssertTrue(setbacks.contains("profile\nsteam:1"))
    XCTAssertFalse(setbacks.contains("profile\nsteam:2"))
  }

  func testTheTranslatedDriverNeedsMacOS14Point4() {
    func runs(_ major: Int, _ minor: Int) -> Bool {
      NativeInProcess.Title.translationRuns(on: OperatingSystemVersion(majorVersion: major, minorVersion: minor, patchVersion: 0))
    }
    XCTAssertFalse(runs(14, 3))
    XCTAssertTrue(runs(14, 4))
    XCTAssertTrue(runs(15, 0))
    XCTAssertTrue(runs(27, 0))
  }

  /// SessionManager asks for a title only where the presentation carries a preflight, which is where the
  /// chosen card is external and the program is an ARM64 one that draws with Metal.
  func testOnlyAnARM64MetalTitleOnAnExternalCardCanHaveTheRoute() throws {
    let card = ExternalGPUDeviceInfo(vendorID: 0x1002, deviceID: 0x687f, pciRegistryID: 7, pciBus: 5, pciSlot: "Slot-1", isTunnelled: true)
    func mode(_ architecture: BinaryArchitecture, _ graphics: NativeWindowBridgeMode.Graphics, _ choice: NativeGPUChoice,
              _ devices: [ExternalGPUDeviceInfo]) throws -> NativeWindowBridgeMode {
      try NativeGamePreflight(architecture: architecture, graphics: graphics, nativeMetalABI: .standard).mode(choice: choice, devices: devices)
    }
    let chosen = NativeGPUChoice.external(vendorID: 0x1002, registryID: 7)
    XCTAssertEqual(try mode(.arm64, [.metal], chosen, [card]), .externalMetal)
    XCTAssertEqual(try mode(.universal, [.metal], .automatic, [card]), .externalMetal)
    XCTAssertNotEqual(try mode(.arm64, [.metal], .apple, [card]), .externalMetal)
    XCTAssertNotEqual(try mode(.arm64, [.metal], .automatic, []), .externalMetal)
    XCTAssertThrowsError(try mode(.x86_64, [.metal], chosen, [card]))
    XCTAssertThrowsError(try mode(.arm64, [.vulkan], chosen, [card]))
  }

  // MARK: The code directory hash

  func testHashIsOfTheSliceThatRunsAndOfAnIntactFile() throws {
    try write("main.c", "int main(void) { return 0; }\n")
    let title = at("Title.app/Contents/MacOS/Title")
    try FileManager.default.createDirectory(at: title.deletingLastPathComponent(), withIntermediateDirectories: true)
    try run("/usr/bin/xcrun", ["clang", "-arch", "arm64", "-arch", "x86_64", at("main.c").path, "-o", title.path])
    try write("Title.app/Contents/Info.plist", """
      <?xml version="1.0" encoding="UTF-8"?><plist version="1.0"><dict><key>CFBundleExecutable</key><string>Title</string>
      <key>CFBundleIdentifier</key><string>test.title</string></dict></plist>
      """)
    try write("rights.plist", """
      <?xml version="1.0" encoding="UTF-8"?><plist version="1.0"><dict>
      <key>com.apple.security.cs.allow-dyld-environment-variables</key><true/>
      <key>com.apple.security.cs.disable-library-validation</key><true/></dict></plist>
      """)
    try run("/usr/bin/codesign", ["--force", "--sign", "-", "--options", "runtime", "--entitlements", at("rights.plist").path, at("Title.app").path])
    func reported(_ arch: String) throws -> String {
      let text = try run("/usr/bin/codesign", ["-dvvv", "--arch", arch, title.path])
      return String(try XCTUnwrap(text.split(separator: "\n").first { $0.hasPrefix("CDHash=") }).dropFirst(7))
    }
    let code = try NativeInProcess.Code(executable: title)
    XCTAssertEqual(code.cdhash, try reported("arm64"))
    XCTAssertNotEqual(code.cdhash, try reported("x86_64"))
    XCTAssertEqual(code.executable, title.path)
    // Another way to the same file is the same file, by the name that the kernel will say.
    try FileManager.default.createSymbolicLink(at: at("link"), withDestinationURL: title)
    XCTAssertEqual(try NativeInProcess.Code(executable: at("link")), code)
    XCTAssertEqual(try NativeInProcess.Code(executable: at("Title.app/Contents/../Contents/MacOS/Title")), code)
    // What a store installed and somebody changed has no hash to give.
    var bytes = try Data(contentsOf: title)
    let slice = Int(bytes[16..<20].reduce(0) { $0 << 8 | UInt32($1) }) // the first of the fat header
    for offset in [slice, bytes.count / 2 + slice / 2] where offset + 4200 < bytes.count { bytes[offset + 4200] ^= 0xff }
    try bytes.write(to: at("changed"))
    try FileManager.default.setAttributes([.posixPermissions: 0o755], ofItemAtPath: at("changed").path)
    assertFails(.signature) { _ = try NativeInProcess.Code(executable: at("changed")) }
    assertFails(.signature) { _ = try NativeInProcess.Code(executable: at("absent")) }
    assertFails(.signature) { _ = try NativeInProcess.Code(executable: at("main.c")) }
  }

  func testOnlyAProgramOfTheOldSDKKeepsTheDriverAsItIs() {
    XCTAssertFalse(NativeMetalExecutionABI.legacy.needsTranslation)
    XCTAssertTrue(NativeMetalExecutionABI.standard.needsTranslation)
    XCTAssertTrue(NativeMetalExecutionABI.unknown.needsTranslation)
  }

  // MARK: The driver and its translation

  /// `translator`: what ready-elf-aot does after it has made its libraries.
  private func app(translator: String = "") throws -> URL {
    let engine = "Ready.app/Contents/Resources/Engine/"
    try write(engine + "linux-gpu-profile.conf", """
      # comment
      nvidia.module=@/linux/nvidia/modules/nvidia.ko
      nvidia.icd=@/linux/nvidia/lib/libEGL_nvidia.so.7.8.9
      amd.icd=@/linux/amd/libvulkan_radeon.so
      """)
    for name in ["amd/libvulkan_radeon.so"] + ["libEGL_nvidia", "libnvidia-rmapi-tegra", "libnvidia-glsi", "libnvidia-gpucomp",
      "libnvidia-eglcore", "libnvidia-glvkspirv", "libnvidia-rtcore", "libcuda", "libnvidia-ml"].map({ "nvidia/lib/" + $0 + ".so.7.8.9" }) {
      try write(engine + "linux/" + name, name)
    }
    for name in ["ReadyNativeLocal", "ReadyModernGPUClient", "ReadyGPUClient"] {
      try write("Ready.app/Contents/Frameworks/" + name + ".dylib", "library with READY_SHARED_DOOR")
    }
    // As the real one: a library for each file, a manifest that names them, its path on standard output.
    try write("Ready.app/Contents/Helpers/ready-elf-aot", """
      #!/bin/sh
      [ "$1 $2" = "prepare --cache" ] || exit 64
      cache=$3; shift 3
      env > "\(at("translator.env").path)"
      echo $$ > "\(at("translator.pid").path)"
      text="ready-elf-aot 1"
      for file; do
        sum=$(/usr/bin/shasum -a 256 "$file" | cut -c1-64)
        [ -f "$cache/$sum-1.dylib" ] || { cp "$file" "$cache/$sum-1.dylib"; echo made >> "\(at("made").path)"; }
        text="$text\n$sum\\t$file\\t$cache/$sum-1.dylib"
      done
      printf "$text\\n" > "$cache/manifest-1.txt"
      echo "$cache/manifest-1.txt"
      \(translator)
      """, 0o755)
    return at("Ready.app/Contents")
  }

  func testDriverIsWhatTheVendorsLoaderOpensForVulkan() throws {
    let contents = try app()
    let radeon = try NativeInProcess.Driver(vendor: 0x1002, contents: contents)
    XCTAssertEqual(radeon.modules.map(\.lastPathComponent), ["libvulkan_radeon.so"])
    XCTAssertEqual(radeon.environment, ["READY_AMD_ICD": contents.path + "/Resources/Engine/linux/amd/libvulkan_radeon.so"])
    let geforce = try NativeInProcess.Driver(vendor: 0x10de, contents: contents)
    // libdrm is optional and not there; CUDA and NVML are there and not for this.
    XCTAssertEqual(geforce.modules.map(\.lastPathComponent), ["rmapi-tegra", "glsi", "gpucomp", "eglcore", "glvkspirv", "rtcore"]
      .map { "libnvidia-" + $0 + ".so.7.8.9" } + ["libEGL_nvidia.so.7.8.9"])
    XCTAssertEqual(Set(geforce.environment.keys), ["READY_NVIDIA_ICD"])
    let needed = "Ready.app/Contents/Resources/Engine/linux/nvidia/lib/libnvidia-glsi.so.7.8.9"
    try FileManager.default.setAttributes([.posixPermissions: 0o666], ofItemAtPath: at(needed).path)
    assertFails(.component("libnvidia-glsi.so.7.8.9")) { _ = try NativeInProcess.Driver(vendor: 0x10de, contents: contents) }
    try FileManager.default.removeItem(at: at(needed))
    assertFails(.component("libnvidia-glsi.so.7.8.9")) { _ = try NativeInProcess.Driver(vendor: 0x10de, contents: contents) }
  }

  private func title(_ contents: URL, card: Channel.Card, abi: NativeMetalExecutionABI = .standard, executable: URL? = nil,
                     check: () throws -> Void = {}) throws -> NativeInProcess.Title {
    let program = try executable ?? signedProgram()
    return try NativeInProcess.Title(executable: program, abi: abi, vendor: card.vendor, contents: contents, roots: [data], check: check)
  }
  private func signedProgram() throws -> URL {
    let file = at("program")
    if !FileManager.default.fileExists(atPath: file.path) {
      try write("program.c", "int main(void) { return 0; }\n")
      try run("/usr/bin/xcrun", ["clang", "-arch", "arm64", at("program.c").path, "-o", file.path])
    }
    return file
  }

  func testTranslationIsKeptCheckedAndPruned() throws {
    let contents = try app()
    try FileManager.default.createDirectory(at: at("data"), withIntermediateDirectories: true, attributes: [.posixPermissions: 0o700])
    let first = try title(contents, card: nvidia)
    let cache = at("data/Caches/DriverTranslation/10de")
    let manifest = try XCTUnwrap(first.manifest)
    XCTAssertEqual(manifest.path, cache.path + "/manifest-1.txt")
    XCTAssertEqual(try cache.resourceValues(forKeys: [.isExcludedFromBackupKey]).isExcludedFromBackup, true)
    XCTAssertEqual(try String(contentsOf: at("made"), encoding: .utf8).split(separator: "\n").count, 7)
    let got = try environment("translator.env")
    XCTAssertNil(got.keys.first { $0.hasPrefix("READY_") })
    // An older driver's library and manifest go. The tool's own notes stay.
    for name in ["0-1.dylib", "manifest-0.txt", "index", ".new-7-0-1.dylib"] { try write("data/Caches/DriverTranslation/10de/" + name, "old") }
    XCTAssertEqual(try title(contents, card: nvidia).manifest, manifest)
    XCTAssertEqual(try String(contentsOf: at("made"), encoding: .utf8).split(separator: "\n").count, 7)
    let left = try FileManager.default.contentsOfDirectory(atPath: cache.path)
    XCTAssertTrue(left.contains("index") && left.contains(".new-7-0-1.dylib") && !left.contains("0-1.dylib") && !left.contains("manifest-0.txt"))
    XCTAssertEqual(left.filter { $0.hasSuffix(".dylib") }.count, 8)
    // Each vendor has a place of its own, and a program that keeps x18 needs none.
    XCTAssertEqual(try title(contents, card: amd).manifest?.path, at("data/Caches/DriverTranslation/1002/manifest-1.txt").path)
    XCTAssertEqual(try FileManager.default.contentsOfDirectory(atPath: cache.path).count, left.count)
    try FileManager.default.removeItem(at: at("Ready.app/Contents/Helpers/ready-elf-aot"))
    XCTAssertNil(try title(contents, card: amd, abi: .legacy).manifest)
    assertFails(.component("ready-elf-aot")) { _ = try title(contents, card: amd) }
    // The engine of an older build has a client library that knows no door.
    try write("Ready.app/Contents/Frameworks/ReadyGPUClient.dylib", "library")
    assertFails(.component("ReadyGPUClient.dylib")) { _ = try title(contents, card: amd, abi: .legacy) }
    try FileManager.default.removeItem(at: at("Ready.app/Contents/Frameworks/ReadyNativeLocal.dylib"))
    assertFails(.component("ReadyNativeLocal.dylib")) { _ = try title(contents, card: amd, abi: .legacy) }
  }

  func testTranslatorsAnswerIsNotTaken() throws {
    try FileManager.default.createDirectory(at: at("data"), withIntermediateDirectories: true, attributes: [.posixPermissions: 0o700])
    let cache = at("data/Caches/DriverTranslation/1002").path
    let cases: [(String, Failure)] = [
      ("exit 3", .translation("status 3")),
      ("cp \"$cache/manifest-1.txt\" \"\(at("elsewhere").path)\"; echo \"\(at("elsewhere").path)\"", .translation("manifest")),
      ("echo \"$cache/none.txt\"", .translation("manifest")),
      ("printf 'ready-elf-aot 2\\n' > \"$cache/manifest-1.txt\"", .translation("manifest version")),
      ("printf 'ready-elf-aot 1\\n' > \"$cache/manifest-1.txt\"", .translation("libvulkan_radeon.so")),
      ("rm \"$cache\"/*.dylib", .translation("libvulkan_radeon.so")),
      ("chmod 666 \"$cache\"/*.dylib", .translation("libvulkan_radeon.so")),
    ]
    for (answer, failure) in cases {
      let contents = try app(translator: answer)
      try? FileManager.default.removeItem(atPath: cache)
      assertFails(failure) { _ = try title(contents, card: amd) }
    }
  }

  func testCancelledTranslationLeavesNoTranslator() throws {
    try FileManager.default.createDirectory(at: at("data"), withIntermediateDirectories: true, attributes: [.posixPermissions: 0o700])
    let contents = try app(translator: "exec sleep 60")
    let began = Date()
    XCTAssertThrowsError(try title(contents, card: amd) {
      if FileManager.default.fileExists(atPath: at("translator.pid").path), Date().timeIntervalSince(began) > 0.5 { throw CancellationError() }
    }) { XCTAssertTrue($0 is CancellationError, "\($0)") }
    XCTAssertLessThan(Date().timeIntervalSince(began), 5)
    let pid = try XCTUnwrap(pid_t(String(contentsOf: at("translator.pid"), encoding: .utf8).trimmingCharacters(in: .newlines)))
    XCTAssertEqual(kill(pid, 0), -1)
  }

  // MARK: The door and the session host

  /// `proxy`: what the owner's proxy does when its door is open. `$game` waits for the title's number.
  private func fixture(proxy: String) throws -> (Channel.Binaries, NativeInProcess.Title, URL, URL) {
    let contents = try app()
    for directory in ["data", "Game"] {
      try FileManager.default.createDirectory(at: at(directory), withIntermediateDirectories: true, attributes: [.posixPermissions: 0o700])
    }
    try write("Ready.app/Contents/Helpers/ReadyGPUOwner", """
      #!/bin/sh
      [ $# = 5 ] && [ "$1 $3" = "--join title" ] || exit 64
      env > "\(at("proxy.env").path)"
      printf '%s\\n' "$@" > "\(at("proxy.arguments").path)"
      game() { while [ ! -s "\(at("title.pid").path)" ]; do sleep 0.02; done; cat "\(at("title.pid").path)"; }
      \(proxy)
      """, 0o755)
    try write("Ready.app/Contents/MacOS/ReadyNativeGPU", "#!/bin/sh\n", 0o755)
    try write("Ready.app/Contents/MacOS/ReadyEngine", """
      #!/bin/sh
      echo "$2" > "\(at("service").path)"
      echo "RK_SERVICE ready"
      cat > /dev/null
      """, 0o755)
    // The title writes down what it got, says its number and stays for a while: SECONDS STATUS.
    try write("title.c", """
      #include <fcntl.h>
      #include <stdio.h>
      #include <stdlib.h>
      #include <unistd.h>
      extern char **environ;
      int main(int argc, char **argv) {
        FILE *file = fopen("\(at("title.env").path)", "w");
        for (char **at = environ; *at; ++at) fprintf(file, "%s\\n", *at);
        for (int fd = 3; fd < 256; ++fd) if (fcntl(fd, F_GETFD) >= 0 && fd != fileno(file)) fprintf(file, "FD_%d=open\\n", fd);
        fclose(file);
        file = fopen("\(at("title.tmp").path)", "w");
        fprintf(file, "%d\\n", getpid());
        fclose(file);
        rename("\(at("title.tmp").path)", "\(at("title.pid").path)");
        puts("the title's own output");
        fflush(stdout);
        if (argc != 3) return 99;
        usleep((useconds_t)(atof(argv[1]) * 1e6));
        return atoi(argv[2]);
      }
      """)
    let shim = at("shim.dylib"), keeper = at("keeper")
    let builds = [["-o", at("Game/title").path, at("title.c").path],
                  ["-dynamiclib", "-DTEST_SHIM", "-o", shim.path, "Tests/NativeGPUChannel/Fixture.c"],
                  ["-o", keeper.path, "SessionHost/ReadySessionHost.c", "SessionHost/InstallationLease.c"]]
    for arguments in builds { try run("/usr/bin/xcrun", ["clang", "-O2", "-Wall", "-Wextra", "-Werror"] + arguments) }
    return (try Channel.Binaries(contents: contents), try title(contents, card: nvidia), keeper, shim)
  }

  /// As SessionManager.configureHost(): the same options, the title's variables, the pipe for its number.
  private func start(_ channel: Channel, keeper: URL, shim: URL, program: URL? = nil, title: [String]) throws -> Process {
    let host = Process()
    let digest = SHA256.hash(data: try Data(contentsOf: shim)).map { String(format: "%02x", $0) }.joined()
    XCTAssertTrue(FileManager.default.createFile(atPath: at("lease").path, contents: nil))
    host.executableURL = keeper
    host.arguments = ["--native-title", "--installation", at("Game").path, "--installation-lock-root", at("locks").path,
                      "--presentation-shim", shim.path, "--presentation-shim-sha256", digest, "--", (program ?? at("Game/title")).path] + title
    host.environment = ["PATH": "/usr/bin:/bin", "READY_HOSTED_GAME_SERVICE": "test", "READY_HOSTED_GAME_NONCE": "test",
                        "READY_NATIVE_GPU_FD": "9"].merging(channel.titleEnvironment) { _, value in value }
    host.standardInput = try FileHandle(forUpdating: at("lease"))
    host.standardOutput = try XCTUnwrap(channel.hostOutput)
    host.standardError = FileHandle.nullDevice
    try host.run()
    return host
  }

  func testTitleGetsTheRouteAndTheSessionBeginsWithTheSameProcess() throws {
    let (binaries, title, keeper, shim) = try fixture(proxy: """
      echo noise; echo "RK_TITLE door=/private/tmp/door"
      pid=$(game); echo "RK_TITLE admitted=$pid"
      while kill -0 $pid 2>/dev/null; do sleep 0.02; done
      echo "RK_TITLE ended=$pid"
      """)
    let telemetry = try XCTUnwrap(GameTelemetrySession(sessionID: UUID()))
    defer { telemetry.close() }
    let files = Channel.RendererFiles.prepare(card: nvidia, gameKey: "test", root: data, session: data, telemetry: telemetry.path)
    for resident in [true, false] {
      try? FileManager.default.removeItem(at: at("title.pid")) // of the one before
      let channel = try Channel.connect(
        card: nvidia, resident: resident ? "resident" : nil, binaries: binaries, output: .pyrowave(rate: 1500, chroma: 420, hz: 144),
        policy: ["READY_PRESENT_MODE": "fifo", "READY_OTHER": "1"], files: files, title: title, check: {})
      var lost = 0
      channel.onLoss = { lost += 1 }
      XCTAssertNil(channel.endpoint)
      let host = try start(channel, keeper: keeper, shim: shim, title: ["0.5", "0"])
      let pid = try XCTUnwrap(channel.confirmTitle(supervisor: { host.isRunning }, check: {}))
      XCTAssertEqual(pid, try pid_t(String(contentsOf: at("title.pid"), encoding: .utf8).trimmingCharacters(in: .newlines)))
      XCTAssertNotEqual(pid, host.processIdentifier)
      XCTAssertEqual(channel.titlePID, pid)
      host.waitUntilExit()
      XCTAssertEqual(host.terminationStatus, 0)
      let result = channel.stop()
      XCTAssertEqual(result["titlePID"] as? pid_t, pid)
      XCTAssertEqual(result["vendor"] as? UInt32, 0x10de)
      XCTAssertEqual(result["clientExit"] as? Int32, 0)
      XCTAssertEqual(result["ownerExit"] as? Int32, resident ? nil : 0)
      // The proxy ends with its title. That is not the loss of the card.
      XCTAssertTrue(channel.running || !resident)
      RunLoop.main.run(until: Date(timeIntervalSinceNow: 0.2))
      XCTAssertEqual(lost, resident ? 0 : lost)
      XCTAssertEqual(try String(contentsOf: at("proxy.arguments"), encoding: .utf8), """
        --join
        \(resident ? "resident" : try String(contentsOf: at("service"), encoding: .utf8).trimmingCharacters(in: .newlines))
        title
        \(title.code.executable)
        \(title.code.cdhash)

        """)
      let contents = at("Ready.app/Contents").path
      let expected = [
        "READY_NATIVE_LOCAL": "1", "READY_NATIVE_LOCAL_LIBRARY": contents + "/Frameworks/ReadyNativeLocal.dylib",
        "READY_SHARED_DOOR": "/private/tmp/door", "READY_SHARED_OWNER": contents + "/Helpers/ReadyGPUOwner",
        "READY_SHARED_GPU": "10de:1e07", "READY_SHARED_ROLE": "game", "READY_SHARED_QUIET": "1",
        "READY_NVIDIA_ICD": contents + "/Resources/Engine/linux/nvidia/lib/libEGL_nvidia.so.7.8.9",
        "READY_ELF_AOT_MANIFEST": at("data/Caches/DriverTranslation/10de/manifest-1.txt").path,
        "READY_LINUX_GPU_PCI_ID": "4295006001", "READY_TELEMETRY_FILE": telemetry.path,
        "READY_NATIVE_GPU_PYROWAVE": "1", "READY_NATIVE_GPU_RATE": "1500", "READY_NATIVE_GPU_CHROMA": "420", "READY_NATIVE_GPU_HZ": "144",
        "READY_PRESENT_MODE": "fifo",
      ]
      let guest = try environment("title.env")
      for (key, value) in expected { XCTAssertEqual(guest[key], value, key) }
      for key in ["READY_NATIVE_GPU_CACHE", "READY_ELF_CACHE_HOME", "READY_ELF_HOST_DIRS"] {
        XCTAssertTrue(guest[key]?.hasPrefix(data.path + "/Caches/") == true, key)
      }
      // The two routes never at once, and nothing here that the injected library does not take away.
      XCTAssertNil(guest["READY_NATIVE_GPU_FD"])
      XCTAssertEqual(Set(guest.keys.filter { $0.hasPrefix("READY_") || $0.hasPrefix("MESA_") }).subtracting(NativeInProcess.names),
                     ["READY_HOSTED_GAME_SERVICE", "READY_HOSTED_GAME_NONCE"])
      // The proxy knows the program, not what the program gets.
      XCTAssertEqual(Set(try environment("proxy.env").keys.filter(NativeInProcess.names.contains)), ["READY_SHARED_QUIET", "READY_LINUX_GPU_PCI_ID"])
    }
  }

  func testAnAMDTitleGetsItsVendorsNamesOnly() throws {
    let (binaries, _, _, _) = try fixture(proxy: "echo 'RK_TITLE door=/private/tmp/door'; exec sleep 30")
    let radeon = try title(at("Ready.app/Contents"), card: amd)
    let files = Channel.RendererFiles.prepare(card: amd, gameKey: "test", root: data, session: data, telemetry: nil)
    let channel = try Channel.connect(card: amd, resident: "resident", binaries: binaries, output: .display, files: files, title: radeon, check: {})
    XCTAssertEqual(channel.titleEnvironment["READY_AMD_ICD"], radeon.driver.icd.path)
    XCTAssertEqual(channel.titleEnvironment["MESA_SHADER_CACHE_DISABLE"], "true")
    XCTAssertEqual(channel.titleEnvironment["READY_NATIVE_GPU_DISPLAY"], "1")
    for key in ["READY_NVIDIA_ICD", "READY_ELF_CACHE_HOME", "READY_NATIVE_GPU_PYROWAVE", "READY_PRESENT_MODE"] {
      XCTAssertNil(channel.titleEnvironment[key], key)
    }
    XCTAssertTrue(Set(channel.titleEnvironment.keys).isSubset(of: NativeInProcess.names))
    let began = Date()
    _ = channel.stop() // nobody came: the door is not kept open
    XCTAssertLessThan(Date().timeIntervalSince(began), 2)
    XCTAssertFalse(channel.running)
  }

  /// Every way in which the title is not in: the session does not begin, and nothing waits for long.
  func testTheSessionDoesNotBeginWithoutItsTitle() throws {
    func attempt(_ proxy: String, title arguments: [String] = ["20", "0"], check: @escaping () throws -> Void = {},
                 _ judge: (Result<pid_t?, Error>, Channel) throws -> Void) throws {
      let (binaries, title, keeper, shim) = try fixture(proxy: "echo 'RK_TITLE door=/private/tmp/door'\n" + proxy)
      try? FileManager.default.removeItem(at: at("title.pid"))
      let channel = try Channel.connect(card: nvidia, resident: "resident", binaries: binaries, title: title, check: {})
      let host = try start(channel, keeper: keeper, shim: shim, title: arguments)
      let began = Date()
      let result = Result { try channel.confirmTitle(supervisor: { host.isRunning }, limit: 3, check: check) }
      XCTAssertLessThan(Date().timeIntervalSince(began), 5)
      XCTAssertNil(channel.titlePID)
      try judge(result, channel)
      if host.isRunning { host.terminate() }
      host.waitUntilExit()
      _ = channel.stop()
      XCTAssertFalse(channel.running)
    }
    func failure(_ result: Result<pid_t?, Error>) -> Error? { if case .failure(let error) = result { return error } else { return nil } }

    // Another process came first: Ready knows which one it started, and takes the door's proxy away.
    try attempt("game > /dev/null; echo 'RK_TITLE admitted=77'; exec sleep 30") { result, channel in
      guard case .otherProcess(admitted: 77, let started)? = failure(result) as? Failure else { return XCTFail("\(result)") }
      XCTAssertEqual(started, try pid_t(String(contentsOf: at("title.pid"), encoding: .utf8).trimmingCharacters(in: .newlines)))
      usleep(200_000)
      XCTAssertFalse(channel.running)
    }
    try attempt("game > /dev/null; echo 'RK_TITLE refused=2'; exit 69") { result, _ in XCTAssertEqual(failure(result) as? Failure, .refused(2)) }
    try attempt("game > /dev/null; exit 70") { result, _ in XCTAssertTrue(failure(result) is Channel.Failure, "\(result)") }
    try attempt("exec sleep 30") { result, _ in
      if case .timeout? = failure(result) as? Channel.Failure { return }
      XCTFail("\(result)")
    }
    // A title that ends before it comes to the door has an exit of its own to report.
    try attempt("exec sleep 30", title: ["0", "5"]) { result, _ in XCTAssertEqual(try result.get(), nil) }
    var asked = 0
    try attempt("exec sleep 30", check: { asked += 1; if asked > 3 { throw CancellationError() } }) { result, _ in
      XCTAssertTrue(failure(result) is CancellationError)
    }
  }

  private final class Flag: @unchecked Sendable { nonisolated(unsafe) var on = true }

  /// The proxy's last words and its end come together, and Ready asks for the card's state at that very
  /// moment, when the session host ends too: a title that ended has not lost the card, and a refusal keeps its reason.
  func testLastWordsOfAProxyThatIsGone() throws {
    let (binaries, title, _, _) = try fixture(proxy: "")
    try write("proxy.c", """
      #include <fcntl.h>
      #include <unistd.h>
      int main(void) {
        char text[64];
        ssize_t length = 0;
        write(1, "RK_TITLE door=/private/tmp/door\\n", 32);
        for (int fd = -1; length <= 0; usleep(500)) if (fd >= 0 || (fd = open("\(at("say").path)", O_RDONLY)) >= 0) length = read(fd, text, 64);
        write(1, text, (size_t)length);
        _exit(0);
      }
      """)
    try run("/usr/bin/xcrun", ["clang", "-o", binaries.proxy.path, at("proxy.c").path])
    func proxy(_ says: String) throws -> Channel {
      try? FileManager.default.removeItem(at: at("say"))
      let channel = try Channel.connect(card: nvidia, resident: "resident", binaries: binaries, title: title, check: {})
      try Data((says + "\n").utf8).write(to: at("say"), options: .atomic)
      return channel
    }
    func ends(_ channel: Channel) { for _ in 0..<200 where channel.running { usleep(10_000) }; XCTAssertFalse(channel.running) }
    // With every processor busy the pipe is read late, while the end of the process is known already.
    let busy = Flag()
    for _ in 0..<ProcessInfo.processInfo.activeProcessorCount { Thread.detachNewThread { Thread.current.qualityOfService = .userInteractive; while busy.on {} } }
    defer { busy.on = false }
    for round in 0..<150 {
      let channel = try proxy("RK_TITLE ended=77")
      let until = Date(timeIntervalSinceNow: 0.02)
      while Date() < until { guard channel.running else { return XCTFail("round \(round): a title that ended is not a lost card") } }
      XCTAssertEqual(channel.stop()["clientExit"] as? Int32, 0)
      XCTAssertTrue(channel.running)
    }
    busy.on = false
    for _ in 0..<100 {
      let channel = try proxy("RK_TITLE refused=2")
      assertFails(.refused(2)) { _ = try channel.confirmTitle(supervisor: { true }, limit: 3, check: {}) }
      ends(channel)
    }
    // Without a last word it is a loss, and says so soon.
    let channel = try proxy("noise")
    let began = Date()
    XCTAssertThrowsError(try channel.confirmTitle(supervisor: { true }, limit: 3, check: {})) { XCTAssertTrue($0 is Channel.Failure) }
    XCTAssertLessThan(Date().timeIntervalSince(began), 2)
    ends(channel)
  }

  func testNoDoorIsNoLaunch() throws {
    let (binaries, title, _, _) = try fixture(proxy: "exit 69")
    XCTAssertThrowsError(try Channel.connect(card: nvidia, resident: "resident", binaries: binaries, title: title, check: {}))
    for (answer, reason) in [("echo 'RK_TITLE refused=4'; exit 69", Int32(4)), ("echo 'RK_TITLE refused=1'; exit 69", 1)] {
      let (binaries, title, _, _) = try fixture(proxy: answer)
      assertFails(.refused(reason)) { _ = try Channel.connect(card: nvidia, resident: "resident", binaries: binaries, title: title, check: {}) }
    }
    let (slow, same, _, _) = try fixture(proxy: "exec sleep 30")
    var asked = 0
    XCTAssertThrowsError(try Channel.connect(card: nvidia, resident: nil, binaries: slow, title: same) {
      asked += 1
      if asked > 6 { throw CancellationError() }
    }) { XCTAssertTrue($0 is CancellationError) }
  }

  /// The owner's real service and proxy, the real session host and a title signed like one of a store. The
  /// programs come from Scripts/test_title_door.py --parts DIR; READY_TEST_TITLE_PARTS=DIR runs this.
  func testWithTheRealServiceAndASignedTitle() throws {
    guard let parts = ProcessInfo.processInfo.environment["READY_TEST_TITLE_PARTS"] else { throw XCTSkip("no READY_TEST_TITLE_PARTS") }
    let (binaries, _, keeper, shim) = try fixture(proxy: "")
    // A store writes this folder's name with a letter of its own for the accent. Foundation would not.
    let owner = at("Ready.app/Contents/Helpers/ReadyGPUOwner"), folder = at("Game").path + "/Br\u{fc}tal"
    XCTAssertEqual(mkdir(folder, 0o700), 0)
    let program = URL(fileURLWithPath: folder + "/title")
    XCTAssertFalse(program.path.utf8.elementsEqual((folder + "/title").utf8))
    for (name, file) in [("owner", owner), ("title", program)] {
      try? FileManager.default.removeItem(at: file)
      try FileManager.default.copyItem(at: URL(fileURLWithPath: parts).appendingPathComponent(name), to: file)
    }
    try write("engine.c", """
      #include <unistd.h>
      int main(int argc, char **argv) { execl("\(owner.path)", "\(owner.path)", "--service", argv[2], (char *)0); return argc; }
      """)
    try run("/usr/bin/xcrun", ["clang", "-o", at("Ready.app/Contents/MacOS/ReadyEngine").path, at("engine.c").path])
    let route = try title(at("Ready.app/Contents"), card: nvidia, executable: program)
    for (arguments, status) in [(["work", "40"], Int32(0)), (["crash", "0"], 137)] {
      let channel = try Channel.connect(card: nvidia, resident: nil, binaries: binaries, title: route, check: {})
      let host = try start(channel, keeper: keeper, shim: shim, program: program, title: arguments)
      let pid = try XCTUnwrap(channel.confirmTitle(supervisor: { host.isRunning }, check: {}))
      if status == 137 {
        usleep(300_000) // with the card's memory in its hands
        XCTAssertEqual(kill(pid, SIGKILL), 0)
      }
      host.waitUntilExit()
      XCTAssertEqual(host.terminationStatus, status)
      let result = channel.stop()
      XCTAssertEqual(result["clientExit"] as? Int32, 0)
      XCTAssertEqual(result["ownerExit"] as? Int32, 0) // it counts what is left on its card
      XCTAssertEqual(result["titlePID"] as? pid_t, pid)
    }
    // Somebody else runs the very title at the door: this process did not start it, not even through one other.
    let channel = try Channel.connect(card: nvidia, resident: nil, binaries: binaries, title: route, check: {})
    let other = Process()
    other.executableURL = URL(fileURLWithPath: "/bin/sh")
    other.arguments = ["-c", "/bin/sh -c '\"$0\" refused 0; true' \"$0\"; true", program.path]
    other.environment = channel.titleEnvironment
    other.standardOutput = FileHandle.nullDevice
    try other.run()
    assertFails(.refused(2)) { _ = try channel.confirmTitle(supervisor: { true }, check: {}) }
    other.waitUntilExit()
    XCTAssertEqual(channel.stop()["ownerExit"] as? Int32, 0)
  }

  func testSessionHostSaysTheNumberOnAPipeOfItsOwn() throws {
    let (_, _, keeper, shim) = try fixture(proxy: "exit 1")
    let digest = SHA256.hash(data: try Data(contentsOf: shim)).map { String(format: "%02x", $0) }.joined()
    let hosted = ["READY_HOSTED_GAME_SERVICE": "test", "READY_HOSTED_GAME_NONCE": "test"]
    func host(_ arguments: [String], output: Any, _ environment: [String: String]) throws -> Int32 {
      XCTAssertTrue(FileManager.default.createFile(atPath: at("lease").path, contents: nil))
      let process = Process()
      process.executableURL = keeper
      process.arguments = arguments + ["--installation", at("Game").path, "--installation-lock-root", at("locks").path,
        "--presentation-shim", shim.path, "--presentation-shim-sha256", digest, "--", at("Game/title").path, "0", "0"]
      process.environment = environment
      process.standardInput = try FileHandle(forUpdating: at("lease"))
      process.standardOutput = output
      process.standardError = FileHandle.nullDevice
      try process.run()
      process.waitUntilExit()
      return process.terminationStatus
    }
    // Not a file, not a socket, and only for a hosted native title.
    XCTAssertEqual(try host(["--native-title"], output: FileHandle.nullDevice, hosted), 64)
    XCTAssertEqual(try host(["--native-title"], output: Pipe(), [:]), 64)
    XCTAssertEqual(try host(["--native-title"], output: Pipe(), hosted.merging(["READY_HOSTED_GAME_TRANSPORT": "remote-layer"]) { $1 }), 64)
    XCTAssertEqual(try host(["--native-title", "--native-gpu"], output: Pipe(), hosted), 64)
    let pipe = Pipe()
    XCTAssertEqual(try host(["--native-title"], output: pipe, hosted), 0)
    try pipe.fileHandleForWriting.close()
    let pid = try String(contentsOf: at("title.pid"), encoding: .utf8).trimmingCharacters(in: .newlines)
    // One line, nothing of the title's own output, and no descriptor of it in the title.
    XCTAssertEqual(String(decoding: pipe.fileHandleForReading.readDataToEndOfFile(), as: UTF8.self), "READY_TITLE pid=\(pid)\n")
    XCTAssertNil(try environment("title.env").keys.first { $0.hasPrefix("FD_") })
    // Whoever asked may be gone: the title starts and ends all the same.
    let gone = Pipe()
    try gone.fileHandleForReading.close()
    XCTAssertEqual(try host(["--native-title"], output: gone, hosted), 0)
  }
}

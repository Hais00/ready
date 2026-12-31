// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import Darwin
import LauncherCore
import Metal
import ReadyHeldCode
import XCTest

@testable import ReadyLauncher

/// What Ready does while the disk it runs from, or the game's, does not answer.
final class BusyDiskTests: XCTestCase {
  private static let page = Int(getpagesize())
  private var root: URL!

  override func setUpWithError() throws {
    root = FileManager.default.temporaryDirectory.resolvingSymlinksInPath()
      .appendingPathComponent("busy-disk-" + UUID().uuidString, isDirectory: true)
    try FileManager.default.createDirectory(at: root, withIntermediateDirectories: false, attributes: [.posixPermissions: 0o700])
  }
  override func tearDown() { try? FileManager.default.removeItem(at: root) }

  // MARK: The interface's code

  /// A library as the linker writes it: `code` pages of code, two of symbols, and the libraries it asks for.
  @discardableResult private func program(_ path: String, code: Int = 1, asks: [String] = []) throws -> URL {
    func name(_ text: String) -> Data { Data(text.utf8) + Data(count: 16 - text.utf8.count) }
    func segment(_ title: String, _ first: Int, _ pages: Int) -> Data {
      var one = segment_command_64()
      one.cmd = UInt32(LC_SEGMENT_64)
      one.cmdsize = UInt32(MemoryLayout<segment_command_64>.size)
      one.fileoff = UInt64(first * Self.page)
      one.filesize = UInt64(pages * Self.page)
      withUnsafeMutableBytes(of: &one.segname) { $0.copyBytes(from: name(title)) }
      return withUnsafeBytes(of: one) { Data($0) }
    }
    var commands = segment("__TEXT", 0, code) + segment("__LINKEDIT", code, 2)
    for one in asks {
      let text = Data(one.utf8), size = (MemoryLayout<dylib_command>.size + text.count + 8) / 8 * 8
      var command = dylib_command()
      command.cmd = UInt32(LC_LOAD_DYLIB)
      command.cmdsize = UInt32(size)
      command.dylib.name.offset = UInt32(MemoryLayout<dylib_command>.size)
      commands += withUnsafeBytes(of: command) { Data($0) } + text + Data(count: size - MemoryLayout<dylib_command>.size - text.count)
    }
    var header = mach_header_64()
    header.magic = MH_MAGIC_64
    header.cputype = CPU_TYPE_ARM64
    header.ncmds = UInt32(2 + asks.count)
    header.sizeofcmds = UInt32(commands.count)
    var file = withUnsafeBytes(of: header) { Data($0) } + commands
    file += Data(repeating: 7, count: (code + 2) * Self.page - file.count)
    let url = root.appendingPathComponent(path)
    try FileManager.default.createDirectory(at: url.deletingLastPathComponent(), withIntermediateDirectories: true)
    try file.write(to: url)
    return url
  }

  /// Takes the file out of memory, as macOS does for a game, and says which pages are still there.
  private func pagesLeft(_ file: URL) throws -> [Bool] {
    let map = try XCTUnwrap(FileMap(file))
    _ = msync(map.start, map.length, MS_INVALIDATE | MS_SYNC)
    return try state(file)
  }

  private func list() -> [String] {
    final class Names { var all = [String]() }
    let names = Names()
    let count = ready_code_files(root.path, { context, path in
      Unmanaged<Names>.fromOpaque(context!).takeUnretainedValue().all.append(String(cString: path!))
    }, Unmanaged.passUnretained(names).toOpaque())
    XCTAssertEqual(Int(count), names.all.count)
    return names.all.map { ($0 as NSString).lastPathComponent }
  }

  func testTheListHasWhatTheInterfaceRunsAndNothingElse() throws {
    try program("MacOS/ReadyEngine", asks: ["/usr/lib/libSystem.B.dylib"]) // It runs already.
    try program("MacOS/ReadyLibraryClient", asks: ["@loader_path/../Frameworks/QtQuick.framework/Versions/A/QtQuick"])
    try program("Frameworks/libReadyLauncherUI.dylib", asks: ["@rpath/libReadyLauncherUI.dylib", "@rpath/ReadySteam.framework/Versions/A/ReadySteam",
                                                             "@rpath/../../outside.dylib"])
    try program("Frameworks/ReadySteam.framework/Versions/A/ReadySteam")
    try program("Frameworks/QtQuick.framework/Versions/A/QtQuick", asks: ["@executable_path/../Frameworks/QtCore.framework/Versions/A/QtCore"])
    try program("Frameworks/QtCore.framework/Versions/A/QtCore", asks: ["@loader_path/../../../libicudata.76.dylib", "@loader_path/../../../libicuuc.76.dylib"])
    try program("Frameworks/libicudata.76.dylib") // Tables, not code.
    try program("Frameworks/libicuuc.76.dylib")
    try program("Frameworks/libReadyLinuxResident.dylib") // What runs a Linux game.
    try program("Frameworks/libassimp.5.dylib")
    try Data("not a program".utf8).write(to: root.appendingPathComponent("Frameworks/libvulkan.1.dylib"))
    let names = list()
    XCTAssertEqual(Set(names), ["ReadyLibraryClient", "libReadyLauncherUI.dylib", "ReadySteam", "QtQuick", "QtCore", "libicuuc.76.dylib",
                                "libReadyLinuxResident.dylib"])
    XCTAssertEqual(names.count, 7)
  }

  func testTheCodeStaysInMemoryWhenMacOSWantsItBack() throws {
    let client = try program("MacOS/ReadyLibraryClient", code: 5, asks: ["@rpath/large.dylib"])
    let large = try program("Frameworks/large.dylib", code: 700), left = try program("Frameworks/left.dylib", code: 5)
    for file in [client, large, left] { XCTAssertFalse(try pagesLeft(file).contains(true)) }
    let held = ready_hold_code(root.path)
    XCTAssertEqual(held.files, 2)
    XCTAssertEqual(held.refused, 0)
    XCTAssertEqual(held.wanted, 705 * Self.page)
    XCTAssertEqual(held.bytes, held.wanted)
    XCTAssertEqual(try pagesLeft(client), [true, true, true, true, true, false, false])
    XCTAssertEqual(try pagesLeft(large), [Bool](repeating: true, count: 700) + [false, false])
    XCTAssertFalse(try pagesLeft(left).contains(true))
  }

  /// With real libraries, as Ready loads them. macOS refuses to hold what already runs: with the hold after the
  /// load, a whole Ready kept 4 MB of its 66 (2026-12-26). Then the log must say so.
  func testRunningCodeStaysOnlyWhenItWasHeldBeforeItsStart() throws {
    func library(_ path: String) throws -> URL {
      let url = root.appendingPathComponent(path), source = root.appendingPathComponent("code.c")
      try FileManager.default.createDirectory(at: url.deletingLastPathComponent(), withIntermediateDirectories: true)
      try "const char table[900000] = {1}; int ready_answer(void) { return 7 * table[0]; }".write(to: source, atomically: true, encoding: .utf8)
      let clang = Process()
      clang.executableURL = URL(fileURLWithPath: "/usr/bin/xcrun")
      clang.arguments = ["clang", "-arch", "arm64", "-dynamiclib", "-o", url.path, source.path]
      try clang.run()
      clang.waitUntilExit()
      XCTAssertEqual(clang.terminationStatus, 0)
      return url
    }
    func answer(_ file: URL) throws -> Int32 {
      func why() -> String { dlerror().map { String(cString: $0) } ?? "no reason" }
      let handle = try XCTUnwrap(dlopen(file.path, RTLD_NOW | RTLD_LOCAL), why())
      let entry = try XCTUnwrap(dlsym(handle, "ready_answer"), why())
      return unsafeBitCast(entry, to: (@convention(c) () -> Int32).self)()
    }
    // Not libReadyLauncherUI.dylib: `swift test` makes dlopen find its own by that name.
    let first = try library("Frameworks/libReadyResidentDisplay.dylib")
    let good = ready_hold_code(root.path)
    XCTAssertEqual(good.files, 1)
    XCTAssertEqual(good.refused, 0)
    XCTAssertEqual(good.bytes, good.wanted)
    XCTAssertGreaterThan(good.bytes, 900_000)
    XCTAssertEqual(try answer(first), 7)
    let stays = try pagesLeft(first).prefix { $0 }.count
    XCTAssertGreaterThanOrEqual(stays * Self.page, good.bytes, "Every page of its code")
    XCTAssertEqual(try answer(first), 7)

    let late = try library("MacOS/ReadyLibraryClient")
    XCTAssertEqual(try answer(late), 7)
    let refused = ready_hold_code(root.path)
    XCTAssertEqual(refused.files, 2)
    XCTAssertGreaterThanOrEqual(refused.refused, 1)
    XCTAssertLessThan(refused.bytes, refused.wanted)
  }

  func testAFileThatIsNotAProgramIsReadWithoutSurprises() throws {
    let file = root.appendingPathComponent("Frameworks/libReadyLauncherUI.dylib")
    let real = try Data(contentsOf: program("Frameworks/libReadyLauncherUI.dylib", asks: ["@rpath/a.dylib"]))
    XCTAssertEqual(list().count, 1)
    for bytes in [Data(), Data([1]), Data(count: 31)] {
      try bytes.write(to: file)
      XCTAssertEqual(list(), [])
      XCTAssertEqual(ready_hold_code(root.path).files, 0)
    }
    for offset in 16..<200 { // Every count, size and place that a damaged header can hold.
      var broken = real
      broken[offset] = 0xff
      try broken.write(to: file)
      XCTAssertLessThanOrEqual(ready_hold_code(root.path).bytes, real.count)
    }
    XCTAssertEqual(ready_hold_code(root.path + "/none").files, 0)
  }

  func testTheLogSaysWhyAnAnswerWasLate() {
    var before = rusage_info_v4(), after = rusage_info_v4()
    before.ri_pageins = 10
    after.ri_pageins = 70
    after.ri_diskio_bytesread = 2048
    XCTAssertNil(AnswerWatch.line(took: 149_000_000, before, after))
    XCTAssertEqual(AnswerWatch.line(took: 812_000_000, before, after), "READY_MAIN late ms=812 pages=60 read_kb=2 written_kb=0")
    XCTAssertGreaterThan(AnswerWatch.usage().ri_resident_size, 0)
  }

  // MARK: The files of the library on the monitor

  func testAPictureIsThereBeforeTheModelThatNamesIt() throws {
    let files = DisplayFiles(), picture = root.appendingPathComponent("a.png"), model = root.appendingPathComponent("library.json")
    let hold = DispatchSemaphore(value: 0), told = expectation(description: "The newest model is on disk")
    files.add(picture) { hold.wait(); return Data([1]) } // The disk does not answer.
    for number in 1...5 {
      files.publish(Data([UInt8(number)]), to: model) { error in
        XCTAssertNil(error)
        XCTAssertTrue(Thread.isMainThread)
        XCTAssertEqual(number, 5, "A model that a newer one follows is not written")
        XCTAssertEqual(try? Data(contentsOf: picture), Data([1]))
        XCTAssertEqual(try? Data(contentsOf: model), Data([5]))
        told.fulfill()
      }
    }
    XCTAssertFalse(FileManager.default.fileExists(atPath: model.path))
    hold.signal()
    wait(for: [told], timeout: 5)
    files.remove(picture)
    files.settle()
    XCTAssertFalse(FileManager.default.fileExists(atPath: picture.path))
    let refused = expectation(description: "A folder that has gone")
    files.publish(Data([1]), to: root.appendingPathComponent("no/library.json")) { XCTAssertNotNil($0); refused.fulfill() }
    wait(for: [refused], timeout: 5)
  }

  @MainActor func testAStateReachesTheLibraryWithoutTheMainThreadWaiting() throws {
    try withLibrary { app in
      let state = try DisplayLibraryState(canvas: app.canvas)
      defer { state.close() }
      app.canvas.externalLibraryActive = true
      try state.write(page: "library", activeGame: "") // Nobody to tell yet: it is there on return.
      let first = try Data(contentsOf: state.model)
      let told = expectation(description: "The library knows")
      state.onChange = { told.fulfill() }
      app.canvas.showHome(gameID: "b")
      try state.write(page: "library", activeGame: "")
      wait(for: [told], timeout: 5)
      XCTAssertNotEqual(try Data(contentsOf: state.model), first)
    }
  }

  // MARK: What a game's start reads

  private func pages(_ path: String, _ count: Int) throws -> URL {
    let url = root.appendingPathComponent(path)
    try FileManager.default.createDirectory(at: url.deletingLastPathComponent(), withIntermediateDirectories: true)
    try Data(repeating: 5, count: count * Self.page - 9).write(to: url)
    return url
  }
  /// As a program that runs from the file does.
  private func use(_ file: URL, _ pages: [Int]) throws {
    let map = try XCTUnwrap(FileMap(file))
    madvise(map.start, map.length, MADV_RANDOM)
    for page in pages { XCTAssertNotEqual(map.start.load(fromByteOffset: page * Self.page, as: UInt8.self), 0) }
  }

  func testAStartFindsInMemoryWhatTheLastOneUsed() throws {
    let wine = try pages("app/Resources/Engine/wine/ntdll.dll", 60), unused = try pages("app/Resources/Engine/wine/big.dll", 60)
    let game = try pages("game/Game.exe", 4), data = try pages("game/data.pak", 4), inner = try pages("game/tools/other.exe", 4)
    let registry = try pages("prefix/system.reg", 2), system = try pages("prefix/drive_c/windows/system32/a b.dll", 3)
    let saved = try pages("prefix/drive_c/users/me/save.dll", 3)
    let all = [wine, unused, game, data, inner, registry, system, saved]
    let memory = LaunchMemory(root.appendingPathComponent("notes", isDirectory: true))
    func request(_ game: String, _ version: String = "1") -> LaunchMemory.Request {
      .init(game: game, wine: .mac, trees: LaunchMemory.trees(.mac, contents: root.appendingPathComponent("app"),
        prefix: root.appendingPathComponent("prefix"), program: root.appendingPathComponent("game/Game.exe")), version: version)
    }
    for file in all { XCTAssertFalse(try pagesLeft(file).contains(true)) }
    try use(wine, [0, 3, 40])
    for file in [game, data, inner, registry, system, saved] { try use(file, [0]) }
    let note = try XCTUnwrap(memory.learn(request("local:one")))
    XCTAssertEqual(Set(note.pieces.map(\.path)), ["wine/ntdll.dll", "system.reg", "system32/a b.dll", "Game.exe"])
    XCTAssertEqual(memory.note("local:one", .mac), note, "The file says the same")
    XCTAssertEqual(memory.note(nil, .mac), note, "A game that never started uses the last note")
    XCTAssertNil(memory.note(nil, .linux))
    XCTAssertNil(memory.note("local:two", .mac))
    let parts = note.pieces.filter { $0.path == "wine/ntdll.dll" }
    XCTAssertTrue(parts.contains { $0.at == 0 && $0.count >= 4 * Self.page }, "Neighbours are one request")
    XCTAssertTrue(parts.contains { $0.at <= 40 * Self.page && $0.at + $0.count > 40 * Self.page })

    for file in all { XCTAssertFalse(try pagesLeft(file).contains(true)) }
    XCTAssertGreaterThan(memory.read(note.pieces, request("local:one").trees), 0)
    let back = try state(wine)
    for page in [0, 3, 40] { XCTAssertTrue(back[page]) }
    for file in [game, registry, system] { XCTAssertTrue(try state(file)[0]) }
    for file in [unused, data, inner, saved] { XCTAssertFalse(try state(file).contains(true)) }

    // The next starts add what they used; another version of Ready begins again.
    try use(unused, [59])
    let second = try XCTUnwrap(memory.learn(request("local:one")))
    XCTAssertEqual(second.starts, 2)
    XCTAssertTrue(second.pieces.contains { $0.path == "wine/big.dll" })
    XCTAssertEqual(second.pieces.filter { $0.path == "wine/ntdll.dll" }.first?.at, 0)
    XCTAssertEqual(memory.learn(request("local:one"))?.starts, 3)
    XCTAssertNil(memory.learn(request("local:one")), "Known by now")
    for file in all { _ = try pagesLeft(file) }
    try use(unused, [0])
    let updated = try XCTUnwrap(memory.learn(request("local:one", "2")))
    XCTAssertEqual(updated.starts, 1)
    XCTAssertEqual(Set(updated.pieces.map(\.path)), ["wine/big.dll"])
  }

  private func state(_ file: URL) throws -> [Bool] {
    let map = try XCTUnwrap(FileMap(file))
    var state = [CChar](repeating: 0, count: (map.length + Self.page - 1) / Self.page)
    XCTAssertEqual(mincore(map.start, map.length, &state), 0)
    return state.map { $0 & CChar(MINCORE_INCORE) != 0 }
  }

  func testANoteThatNoLongerFitsDoesNoHarm() throws {
    let file = try pages("app/MacOS/a", 2), folder = root.appendingPathComponent("notes", isDirectory: true)
    let memory = LaunchMemory(folder), trees = [LaunchMemory.Tree(name: "MacOS", url: file.deletingLastPathComponent())]
    XCTAssertEqual(memory.read([.init(tree: "MacOS", path: "gone", at: 0, count: 10), .init(tree: "other", path: "a", at: 0, count: 10),
      .init(tree: "MacOS", path: "a", at: 1 << 40, count: 10), .init(tree: "MacOS", path: "a", at: -5, count: 10),
      .init(tree: "MacOS", path: "a", at: 0, count: LaunchMemory.limit + 1)], trees), 0)
    XCTAssertEqual(memory.read([.init(tree: "MacOS", path: "a", at: 0, count: 100 * Self.page)], trees), 2 * Self.page - 9)
    XCTAssertEqual(memory.read([.init(tree: "MacOS", path: "a", at: 0, count: 10)], trees) { false }, 0, "Another game was chosen")
    XCTAssertEqual(memory.read([], trees), 0)
    try FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
    for text in ["", "1", "2 a 1\n", "1 a x\n", "1 a 1\nnothing\n5\tx\tMacOS\ta\n"] {
      try Data(text.utf8).write(to: folder.appendingPathComponent("mac.txt"))
      XCTAssertEqual(memory.note(nil, .mac)?.pieces ?? [], [])
    }
  }

  // MARK: Play

  @MainActor private func withLibrary(_ check: (AppDelegate) throws -> Void) throws {
    _ = NSApplication.shared
    guard let device = MTLCreateSystemDefaultDevice() else { throw XCTSkip("No Metal device") }
    let app = AppDelegate(project: root, paths: LauncherPaths(root: root))
    let frame = CGRect(x: 0, y: 0, width: 1440, height: 810)
    let window = ReadyWindow(contentRect: frame, styleMask: .borderless, backing: .buffered, defer: false)
    window.isReleasedWhenClosed = false
    app.window = window
    app.session = SessionManager(paths: app.paths, project: root, runtimeRoot: root)
    app.canvas = MetalCanvas(frame: frame, device: device, artworkCache: ArtworkCache(directory: nil, networkEnabled: false))
    window.contentView = app.canvas
    app.connectLibraryNavigation()
    app.canvas.state.games = [game("a"), game("b")]
    defer {
      _ = app.pages.detachForSession()
      app.canvas.releaseGraphics()
      window.contentView = nil
      window.close()
    }
    try check(app)
  }

  private func game(_ id: String) -> Game {
    var variant = GameVariant(id: "win", platform: .windows, installed: true)
    variant.executable = root.appendingPathComponent("\(id)/game.exe").path // Not there.
    return Game(id: id, store: .local, storeID: id, title: id, variants: [variant])
  }

  @MainActor private func until(_ done: () -> Bool) -> Bool {
    let end = Date(timeIntervalSinceNow: 5)
    while !done(), Date() < end { RunLoop.main.run(until: Date(timeIntervalSinceNow: 0.01)) }
    return done()
  }

  @MainActor func testPlayAnswersBeforeTheDiskDoes() throws {
    try withLibrary { app in
      app.canvas.showHome(gameID: "a")
      // The first check asks for this lock. While the test has it, the disk does not answer.
      _ = try app.storageLibraries.load()
      let lock = open(root.appendingPathComponent("Storage/registry.lock").path, O_RDWR | O_CLOEXEC)
      XCTAssertGreaterThanOrEqual(lock, 0)
      defer { close(lock) }
      XCTAssertEqual(flock(lock, LOCK_EX), 0)

      let pressed = Date()
      app.launchGame(game("a"), variant: game("a").variants[0])
      XCTAssertLessThan(Date().timeIntervalSince(pressed), 2)
      let first = try XCTUnwrap(app.pendingLaunch)
      XCTAssertEqual(app.launchSplashID, first)
      XCTAssertEqual(app.canvas.loadingGameID, "a")
      RunLoop.main.run(until: Date(timeIntervalSinceNow: 0.2))
      XCTAssertEqual(app.pendingLaunch, first, "Still waiting")

      // Stopped meanwhile: the late answer starts nothing and says nothing.
      app.launchSplash?.onCancel?()
      XCTAssertNil(app.pendingLaunch)
      app.launchGame(game("b"), variant: game("b").variants[0])
      let second = try XCTUnwrap(app.pendingLaunch)
      XCTAssertNotEqual(first, second)
      XCTAssertEqual(flock(lock, LOCK_UN), 0)
      XCTAssertTrue(until { app.pendingLaunch == nil })
      XCTAssertNil(app.canvas.launchFailures["a"])
      XCTAssertNotNil(app.canvas.launchFailures["b"], "The program is not there, and the button says so")
      XCTAssertNil(app.launchSplash)
      XCTAssertNil(app.canvas.loadingGameID)
      XCTAssertFalse(app.session.running)
    }
  }
}

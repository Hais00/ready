// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import CryptoKit
import Network
import XCTest

@testable import LauncherCore
@testable import ReadyLauncher

/// The installation of Apple's toolkit, from archives with its layout and none of its files.
final class D3DMetalToolkitTests: XCTestCase {
  private let fm = FileManager.default
  private var base: URL!
  private var target: URL { base.appendingPathComponent("support/D3DMetal") }
  private var notices: URL { base.appendingPathComponent("notices") }

  override func setUpWithError() throws {
    base = fm.temporaryDirectory.appendingPathComponent("d3dmetal-" + UUID().uuidString)
    try fm.createDirectory(at: notices, withIntermediateDirectories: true)
    try Data("terms".utf8).write(to: notices.appendingPathComponent("License.rtf"))
  }

  override func tearDownWithError() throws { try? fm.removeItem(at: base) }

  /// An archive as the servers have it: the whole redist folder, below `root`.
  private func archive(_ name: String, root: String = "redist/lib", d3d12: String = "d3d12", spoil: (URL) throws -> Void = { _ in }) throws -> D3DMetalToolkit.Archive {
    let image = base.appendingPathComponent(name), lib = image.appendingPathComponent(root)
    let windows = lib.appendingPathComponent("wine/aarch64-windows"), unix = lib.appendingPathComponent("wine/aarch64-unix")
    let framework = lib.appendingPathComponent("external/D3DMetal.framework/Versions/A")
    for folder in [windows, unix, framework, lib.appendingPathComponent("wine/x86_64-unix")] { try fm.createDirectory(at: folder, withIntermediateDirectories: true) }
    try Data("metal".utf8).write(to: framework.appendingPathComponent("D3DMetal"))
    try fm.createSymbolicLink(atPath: lib.appendingPathComponent("external/D3DMetal.framework/D3DMetal").path, withDestinationPath: "Versions/A/D3DMetal")
    try Data("shared".utf8).write(to: lib.appendingPathComponent("external/libd3dshared.dylib"))
    for name in ["d3d11", "d3d12", "dxgi", "nvngx-on-metalfx"] {
      try Data((name == "d3d12" ? d3d12 : name).utf8).write(to: windows.appendingPathComponent(name + ".dll"))
      try fm.createSymbolicLink(atPath: unix.appendingPathComponent(name + ".so").path, withDestinationPath: "../../external/libd3dshared.dylib")
    }
    // Apple's x86 translator, which is in the same folders and is not part of D3DMetal.
    try Data("translator".utf8).write(to: unix.appendingPathComponent("libcrossarchitecture.so"))
    try Data("translator".utf8).write(to: windows.appendingPathComponent("libcrossarchitecture.dll"))
    try spoil(lib)
    let file = base.appendingPathComponent(name + ".tar.xz")
    let tar = Process()
    tar.executableURL = URL(fileURLWithPath: "/usr/bin/tar")
    tar.arguments = ["-cJf", file.path, "-C", image.path, "."]
    try tar.run()
    tar.waitUntilExit()
    let data = try Data(contentsOf: file)
    return .init(url: file, sha256: SHA256.hash(data: data).map { String(format: "%02x", $0) }.joined(), size: Int64(data.count))
  }

  private func install(_ archives: [D3DMetalToolkit.Archive], contents: String? = nil, limit: TimeInterval = 30) throws {
    try D3DMetalToolkit.install(at: target, contents: contents ?? expected, from: archives, notices: notices, limit: limit)
  }

  /// Of the files above, by hand: the format is the one of Scripts/package_d3dmetal.py.
  private var expected: String {
    func hash(_ text: String) -> String { SHA256.hash(data: Data(text.utf8)).map { String(format: "%02x", $0) }.joined() }
    let link = "-> ../../external/libd3dshared.dylib"
    let lines = [
      ("external/D3DMetal.framework/D3DMetal", "-> Versions/A/D3DMetal"), ("external/D3DMetal.framework/Versions/A/D3DMetal", hash("metal")),
      ("external/libd3dshared.dylib", hash("shared")),
      ("wine/aarch64-unix/d3d11.so", link), ("wine/aarch64-unix/d3d12.so", link), ("wine/aarch64-unix/dxgi.so", link),
      ("wine/aarch64-unix/nvngx-on-metalfx.so", link), ("wine/aarch64-unix/nvngx.so", link),
      ("wine/aarch64-windows/d3d11.dll", hash("d3d11")), ("wine/aarch64-windows/d3d12.dll", hash("d3d12")), ("wine/aarch64-windows/dxgi.dll", hash("dxgi")),
      ("wine/aarch64-windows/nvngx-on-metalfx.dll", hash("nvngx-on-metalfx")), ("wine/aarch64-windows/nvngx.dll", hash("nvngx-on-metalfx")),
    ]
    return hash(lines.map { "\($0.0)\t\($0.1)\n" }.joined())
  }

  func testItInstallsD3DMetalAloneWithApplesTerms() throws {
    for (number, root) in ["redist/lib", "gptk/redist/lib"].enumerated() {
      try install([archive("image\(number)", root: root)])
      XCTAssertTrue(D3DMetalToolkit.isInstalled(at: target, contents: expected))
      XCTAssertFalse(D3DMetalToolkit.isInstalled(at: target), "another version than Ready's counts as missing")
      XCTAssertEqual(D3DMetalToolkit.digest(of: target), expected)
      XCTAssertEqual(try fm.contentsOfDirectory(atPath: target.path).sorted(), ["License.rtf", "contents.sha256", "external", "wine"])
      XCTAssertEqual(try fm.contentsOfDirectory(atPath: target.deletingLastPathComponent().path), ["D3DMetal"], "nothing half made stays behind")
      try D3DMetalToolkit.remove(target)
      XCTAssertFalse(D3DMetalToolkit.isInstalled(at: target, contents: expected))
    }
  }

  func testAGoodCopyNeedsNoServerAndABadOneIsRepaired() throws {
    let good = try archive("image")
    try install([good])
    try install([], limit: 0)
    try Data().write(to: target.appendingPathComponent(".DS_Store"))
    try install([], limit: 0)
    let library = target.appendingPathComponent("wine/aarch64-windows/d3d12.dll"), entry = target.appendingPathComponent("wine/aarch64-unix/d3d12.so")
    XCTAssertTrue(D3DMetalToolkit.verify(at: target, contents: expected))
    try Data("other".utf8).write(to: library)
    XCTAssertTrue(D3DMetalToolkit.isInstalled(at: target, contents: expected), "nobody has looked yet")
    XCTAssertFalse(D3DMetalToolkit.verify(at: target, contents: expected), "a launch does")
    XCTAssertFalse(D3DMetalToolkit.isInstalled(at: target, contents: expected), "and the next start installs it again")
    XCTAssertThrowsError(try install([], limit: 0), "a changed library")
    try install([good])
    XCTAssertEqual(try String(contentsOf: library, encoding: .utf8), "d3d12")
    XCTAssertTrue(D3DMetalToolkit.verify(at: target, contents: expected))
    // A copy in place of the link would have a state of its own.
    try fm.removeItem(at: entry)
    try fm.copyItem(at: target.appendingPathComponent("external/libd3dshared.dylib"), to: entry)
    XCTAssertThrowsError(try install([], limit: 0), "a copy in place of the link")
    try install([good])
    XCTAssertEqual(try fm.destinationOfSymbolicLink(atPath: entry.path), "../../external/libd3dshared.dylib")
  }

  func testOnlyApplesFilesAreAcceptedWhoeverServesThem() throws {
    let good = try archive("good"), changed = try archive("changed", d3d12: "someone else's")
    let missing = D3DMetalToolkit.Archive(url: base.appendingPathComponent("none.tar.xz"), sha256: good.sha256, size: good.size)
    let page = base.appendingPathComponent("page.html")
    try Data("<html>".utf8).write(to: page)
    let portal = D3DMetalToolkit.Archive(url: page, sha256: good.sha256, size: good.size)
    try install([good])
    let before = try fm.attributesOfItem(atPath: target.path)[.systemFileNumber] as? Int
    XCTAssertThrowsError(try install([changed], contents: "another version"))
    XCTAssertThrowsError(try install([portal], contents: "another version"))
    XCTAssertEqual(try fm.attributesOfItem(atPath: target.path)[.systemFileNumber] as? Int, before, "the copy in place stays")
    XCTAssertEqual(D3DMetalToolkit.digest(of: target), expected)
    // The next server is for what the first ones cannot give.
    try D3DMetalToolkit.remove(target)
    try install([missing, portal, changed, good])
    XCTAssertEqual(D3DMetalToolkit.digest(of: target), expected)
    XCTAssertEqual(try fm.contentsOfDirectory(atPath: target.deletingLastPathComponent().path), ["D3DMetal"])
  }

  func testBadServersGiveWayToTheNext() throws {
    let good = try archive("good"), data = try Data(contentsOf: good.url)
    let server = try Server { path in
      switch path {
      case "/good": ("200 OK", data.count, data)
      case "/error": ("503 Service Unavailable", data.count, data)
      case "/short": ("200 OK", data.count, data.prefix(data.count / 2))
      case "/long": ("200 OK", 64 << 20, Data(count: 64 << 20))
      default: ("200 OK", data.count, nil) // answers and then says nothing
      }
    }
    defer { server.stop() }
    func at(_ path: String) -> D3DMetalToolkit.Archive {
      .init(url: URL(string: "http://127.0.0.1:\(server.port)/\(path)")!, sha256: good.sha256, size: good.size)
    }
    for path in ["error", "short", "long"] {
      let start = Date()
      XCTAssertThrowsError(try install([at(path)]), path) { XCTAssertNotEqual(($0 as? URLError)?.code, .cancelled, "nobody cancelled it") }
      XCTAssertLessThan(Date().timeIntervalSince(start), 5, path)
    }
    let start = Date()
    XCTAssertThrowsError(try install([at("silent")], limit: 1))
    XCTAssertLessThan(Date().timeIntervalSince(start), 8)
    XCTAssertEqual(try fm.contentsOfDirectory(atPath: target.deletingLastPathComponent().path), [])
    try install([at("error"), at("short"), at("long"), at("good")])
    XCTAssertEqual(D3DMetalToolkit.digest(of: target), expected)
  }

  func testAnArchiveCannotWriteOutsideItsFolder() throws {
    let bad = try archive("bad") { lib in
      try self.fm.removeItem(at: lib.appendingPathComponent("external/D3DMetal.framework"))
      try self.fm.createSymbolicLink(atPath: lib.appendingPathComponent("external/D3DMetal.framework").path, withDestinationPath: self.notices.path)
    }
    XCTAssertThrowsError(try install([bad]))
    XCTAssertEqual(try fm.contentsOfDirectory(atPath: notices.path), ["License.rtf"])
    XCTAssertFalse(fm.fileExists(atPath: target.path))
  }

  func testTheArchivesArePinned() {
    XCTAssertGreaterThan(D3DMetalToolkit.archives.count, 1)
    for archive in D3DMetalToolkit.archives {
      XCTAssertEqual(archive.url.scheme, "https")
      XCTAssertEqual(archive.sha256.count, 64)
    }
    let terms = D3DMetalToolkit.notices(in: URL(fileURLWithPath: #filePath).deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent())
    XCTAssertEqual(try fm.contentsOfDirectory(atPath: terms.path).sorted(), ["Acknowledgements.rtf", "License.rtf"])
  }

  @MainActor func testInstallationTellsHowFarItIs() async throws {
    let gate = Gate(), here = Box(false)
    let one = D3DMetalInstallation(usable: true, installed: { here.value }, install: { _, progress in
      for part in [0.2, 0.204, 0.5, 0.1] { progress(part) } // a second server starts again
      if gate.wait() { here.value = true } else { throw URLError(.notConnectedToInternet) }
    })
    D3DMetalToolkit.declined = true
    defer { D3DMetalToolkit.declined = false }
    XCTAssertEqual(one.state, .declined)
    var seen = [D3DMetalInstallation.State]()
    one.onChange = { seen.append(one.state) }
    for succeeds in [false, true] {
      seen = []
      one.start(notices: notices)
      one.start(notices: notices) // one at a time
      for _ in 0..<100 where seen.count < 4 { try await Task.sleep(for: .milliseconds(10)) }
      XCTAssertEqual(seen, [.installing(0), .installing(0.2), .installing(0.5), .installing(0.1)])
      gate.open(succeeds)
      for _ in 0..<100 where seen.count < 5 { try await Task.sleep(for: .milliseconds(10)) }
      XCTAssertEqual(seen.last, succeeds ? .installed : .absent)
      XCTAssertEqual(one.failure == nil, succeeds)
    }
    XCTAssertEqual(D3DMetalInstallation(usable: false, installed: { true }).state, .unavailable)
  }

  @MainActor func testSettingsPageFitsInEveryState() {
    for state in [D3DMetalSettingsView.State.unavailable, .absent, .installing(0.45), .installed, .declined] {
      let view = D3DMetalSettingsView(state: .absent)
      view.state = state
      view.setFrameSize(NSSize(width: 620, height: 300))
      view.layoutSubtreeIfNeeded()
      for field in view.subviews.flatMap(\.subviews).compactMap({ $0 as? NSTextField }) {
        XCTAssertGreaterThan(field.frame.height, 10)
        XCTAssertLessThanOrEqual(field.frame.maxY, field.superview!.bounds.maxY)
      }
      XCTAssertEqual(view.frame.height, view.subviews.map(\.frame.maxY).max()! + 8, accuracy: 1)
    }
  }
}

final class Box<Value>: @unchecked Sendable {
  private let lock = NSLock()
  private var stored: Value
  init(_ value: Value) { stored = value }
  var value: Value {
    get { lock.withLock { stored } }
    set { lock.withLock { stored = newValue } }
  }
}

/// Holds an installation until the test says how it ends.
final class Gate: @unchecked Sendable {
  private let signal = DispatchSemaphore(value: 0), answer = Box(false)
  func wait() -> Bool { signal.wait(); return answer.value }
  func open(_ value: Bool) { answer.value = value; signal.signal() }
}

/// Answers on 127.0.0.1 with a status, the length it announces and what it really sends.
private final class Server: @unchecked Sendable {
  private let listener: NWListener
  private let queue = DispatchQueue(label: "ready.test.d3dmetal")
  private var open = [NWConnection]()
  var port: UInt16 { listener.port?.rawValue ?? 0 }

  init(_ answer: @escaping @Sendable (String) -> (String, Int, Data?)) throws {
    let parameters = NWParameters.tcp
    parameters.requiredLocalEndpoint = .hostPort(host: "127.0.0.1", port: .any)
    listener = try NWListener(using: parameters)
    let ready = DispatchSemaphore(value: 0)
    listener.stateUpdateHandler = { if case .ready = $0 { ready.signal() } }
    listener.newConnectionHandler = { [weak self] connection in
      guard let self else { return }
      self.open.append(connection)
      connection.start(queue: self.queue)
      connection.receive(minimumIncompleteLength: 1, maximumLength: 65536) { data, _, _, _ in
        let line = String(decoding: data ?? Data(), as: UTF8.self).split(separator: "\r\n").first ?? ""
        let (status, length, body) = answer(String(line.split(separator: " ").dropFirst().first ?? "/"))
        let head = Data("HTTP/1.1 \(status)\r\nContent-Length: \(length)\r\nConnection: close\r\n\r\n".utf8)
        connection.send(content: head + (body ?? Data()), completion: .contentProcessed { _ in if body != nil { connection.cancel() } })
      }
    }
    listener.start(queue: queue)
    _ = ready.wait(timeout: .now() + 5)
  }

  func stop() {
    listener.cancel()
    queue.sync { open.forEach { $0.cancel() } }
  }
}

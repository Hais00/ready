// SPDX-License-Identifier: GPL-3.0-only
import Darwin
import Foundation
import LauncherCore

/// Reads what a game's start needs as soon as Play is pressed.
///
/// Wine starts by touching some hundred files of the app, a few pages each, one after the other. Every page is a
/// request of its own to the disk, and a disk that is writing for somebody else answers one in about 100 ms: a small
/// program took 182 s to start in the Linux Wine, 8 s with the disk idle (2026-12-26). The same pages asked for all
/// together, in large pieces, arrive in 3 to 12 s, and the start finds them in memory.
///
/// Which pages: those in memory when the game's first picture has just appeared. They are noted at the first starts
/// with each version of Ready. A game without a note uses the one of the last game with the same Wine.
final class LaunchMemory: @unchecked Sendable {
  enum Wine: String { case mac, linux }

  struct Tree {
    let name: String
    let url: URL
    /// Of a game's folder only the programs beside the one that starts: never its data, never the folders inside.
    var programsOnly = false
  }

  struct Piece: Equatable {
    let tree: String
    let path: String
    var at: Int
    var count: Int
  }

  struct Request {
    let game: String
    let wine: Wine
    let trees: [Tree]
    let version: String
  }

  struct Note: Equatable {
    var version: String
    var starts: Int
    var pieces: [Piece]
  }

  static let shared = LaunchMemory(FileManager.default.urls(for: .cachesDirectory, in: .userDomainMask)[0]
    .appendingPathComponent("Ready/launch", isDirectory: true))
  /// A start needs 50 to 200 MB. More than this would take the memory that the game itself needs.
  static let limit = 384 << 20
  /// The first start after an update can find part of its pages gone again: later ones complete the note.
  static let starts = 3
  private static let step = 4 << 20
  private static let gap = 8 * Int(getpagesize())

  private let folder: URL
  private let readers = DispatchQueue(label: "app.ready.launch-memory.read", qos: .userInitiated, attributes: .concurrent)
  private let notes = DispatchQueue(label: "app.ready.launch-memory.note", qos: .utility)
  private let lock = NSLock()
  private var request: Request?
  private var turn = 0

  init(_ folder: URL) { self.folder = folder }

  /// The app's own files, the Windows folder of the prefix and the programs of the game.
  static func trees(_ wine: Wine, contents: URL, prefix: URL?, program: URL?) -> [Tree] {
    var trees = ["MacOS", "Helpers", "Frameworks", wine == .mac ? "Resources/Engine" : "Resources/ReadySupport/LinuxWine"]
      .map { Tree(name: $0, url: contents.appendingPathComponent($0, isDirectory: true)) }
    if let prefix {
      trees.append(Tree(name: "prefix", url: prefix, programsOnly: true)) // its registry
      trees.append(Tree(name: "windows", url: prefix.appendingPathComponent("drive_c/windows", isDirectory: true)))
    }
    if let program { trees.append(Tree(name: "game", url: program.deletingLastPathComponent(), programsOnly: true)) }
    return trees
  }

  /// Another Ready has other files, even with the same number.
  static func version(_ contents: URL) -> String {
    var status = stat()
    guard stat(contents.appendingPathComponent("MacOS/ReadyEngine").path, &status) == 0 else { return "-" }
    return "\(status.st_size)-\(status.st_mtimespec.tv_sec)"
  }

  // MARK: Play

  func ahead(_ next: Request) {
    let mine = lock.withLock { () -> Int in
      request = next
      turn += 1
      return turn
    }
    readers.async { [self] in
      guard let note = note(next.game, next.wine) ?? note(nil, next.wine) else { return }
      let began = clock_gettime_nsec_np(CLOCK_UPTIME_RAW)
      let read = self.read(note.pieces, next.trees) { [self] in lock.withLock { turn == mine } }
      let ms = (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - began) / 1_000_000
      Self.log("ahead game=\(next.game) pieces=\(note.pieces.count) mb=\(read >> 20) ms=\(ms)")
    }
  }

  /// Several at a time: with one, a busy disk serves everybody else in between. Returns the bytes read.
  func read(_ pieces: [Piece], _ trees: [Tree], while wanted: @escaping () -> Bool = { true }) -> Int {
    let places = Dictionary(trees.map { ($0.name, $0.url) }, uniquingKeysWith: { first, _ in first })
    var parts = [(file: URL, at: Int, count: Int)](), total = 0
    for piece in pieces {
      guard let place = places[piece.tree], piece.at >= 0, piece.count > 0, total + piece.count <= Self.limit else { continue }
      let file = place.appendingPathComponent(piece.path)
      total += piece.count
      for at in stride(from: piece.at, to: piece.at + piece.count, by: Self.step) {
        parts.append((file, at, min(Self.step, piece.at + piece.count - at)))
      }
    }
    let work = Work(parts.count), group = DispatchGroup()
    for _ in 0..<min(8, parts.count) {
      readers.async(group: group) {
        guard let buffer = malloc(Self.step) else { return }
        defer { free(buffer) }
        while let i = work.next(), wanted() {
          let fd = open(parts[i].file.path, O_RDONLY | O_NONBLOCK | O_CLOEXEC)
          guard fd >= 0 else { continue }
          let got = pread(fd, buffer, parts[i].count, off_t(parts[i].at))
          close(fd)
          if got > 0 { work.add(got) }
        }
      }
    }
    group.wait()
    return work.bytes
  }

  private final class Work: @unchecked Sendable {
    private let lock = NSLock(), count: Int
    private var index = 0
    private(set) var bytes = 0
    init(_ count: Int) { self.count = count }
    func next() -> Int? {
      lock.withLock {
        guard index < count else { return nil }
        defer { index += 1 }
        return index
      }
    }
    func add(_ more: Int) { lock.withLock { bytes += more } }
  }

  // MARK: The note

  /// The game's first picture is there.
  func started() {
    guard let request = lock.withLock({ () -> Request? in defer { self.request = nil }; return self.request }) else { return }
    notes.asyncAfter(deadline: .now() + 5) { [self] in learn(request) }
  }

  /// Asks macOS which pages are in memory, without reading any. Behind every other use of the disk.
  @discardableResult func learn(_ request: Request) -> Note? {
    let old = note(request.game, request.wine)
    if let old, old.version == request.version, old.starts >= Self.starts { return nil }
    let policy = getiopolicy_np(IOPOL_TYPE_DISK, IOPOL_SCOPE_THREAD)
    setiopolicy_np(IOPOL_TYPE_DISK, IOPOL_SCOPE_THREAD, IOPOL_THROTTLE)
    defer { setiopolicy_np(IOPOL_TYPE_DISK, IOPOL_SCOPE_THREAD, policy) }
    let began = clock_gettime_nsec_np(CLOCK_UPTIME_RAW)
    var note = Note(version: request.version, starts: 1, pieces: Self.inMemory(request.trees))
    if let old, old.version == request.version {
      note.starts += old.starts
      note.pieces = Self.join(note.pieces + old.pieces, trees: request.trees)
    }
    save(note, request.game, request.wine)
    save(note, nil, request.wine)
    let bytes = note.pieces.reduce(0) { $0 + $1.count }, ms = (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - began) / 1_000_000
    Self.log("noted game=\(request.game) start=\(note.starts) pieces=\(note.pieces.count) mb=\(bytes >> 20) ms=\(ms)")
    return note
  }

  static func inMemory(_ trees: [Tree]) -> [Piece] {
    trees.flatMap { tree -> [Piece] in
      files(tree).flatMap { path -> [Piece] in
        guard let map = FileMap(tree.url.appendingPathComponent(path)) else { return [] }
        return map.inMemory().map {
          Piece(tree: tree.name, path: path, at: $0.lowerBound, count: min($0.upperBound, map.length) - $0.lowerBound)
        }
      }
    }.reduce(into: [], append)
  }

  /// Pages with little between them are one request.
  private static func append(_ pieces: inout [Piece], _ next: Piece) {
    if let last = pieces.last, last.tree == next.tree, last.path == next.path, next.at <= last.at + last.count + gap {
      pieces[pieces.count - 1].count = max(last.at + last.count, next.at + next.count) - last.at
    } else {
      pieces.append(next)
    }
  }

  static func join(_ pieces: [Piece], trees: [Tree]) -> [Piece] {
    let order = Dictionary(trees.enumerated().map { ($1.name, $0) }, uniquingKeysWith: { first, _ in first })
    return pieces.filter { order[$0.tree] != nil }
      .sorted { (order[$0.tree]!, $0.path, $0.at) < (order[$1.tree]!, $1.path, $1.at) }
      .reduce(into: [], append)
  }

  private static let programs: Set<String> = ["exe", "dll", "reg"]

  /// Regular files, links not followed.
  private static func files(_ tree: Tree) -> [String] {
    guard let root = strdup(tree.url.path) else { return [] }
    defer { free(root) }
    var roots: [UnsafeMutablePointer<CChar>?] = [root, nil]
    guard let walk = fts_open(&roots, FTS_PHYSICAL | FTS_NOCHDIR | FTS_XDEV, nil) else { return [] }
    defer { fts_close(walk) }
    var found = [String]()
    while let entry = fts_read(walk) {
      let level = Int(entry.pointee.fts_level), kind = Int32(entry.pointee.fts_info)
      if kind == FTS_D, level > 0, tree.programsOnly { fts_set(walk, entry, FTS_SKIP) }
      guard kind == FTS_F, level > 0, entry.pointee.fts_statp.pointee.st_size > 0 else { continue }
      let path = String(cString: entry.pointee.fts_path + strlen(root) + 1)
      guard !tree.programsOnly || programs.contains((path as NSString).pathExtension.lowercased()),
            !path.contains("\n") else { continue }
      found.append(path)
    }
    return found.sorted()
  }

  // MARK: On disk

  private func file(_ game: String?, _ wine: Wine) -> URL {
    folder.appendingPathComponent(wine.rawValue + (game.map { "-" + SafePath.key($0) } ?? "") + ".txt")
  }

  func note(_ game: String?, _ wine: Wine) -> Note? {
    guard let text = try? String(contentsOf: file(game, wine), encoding: .utf8) else { return nil }
    let lines = text.split(separator: "\n"), head = (lines.first ?? "").split(separator: " ")
    guard head.count == 3, head[0] == "1", let starts = Int(head[2]) else { return nil }
    return Note(version: String(head[1]), starts: starts, pieces: lines.dropFirst().compactMap { line in
      let part = line.split(separator: "\t", maxSplits: 3)
      guard part.count == 4, let at = Int(part[0]), let count = Int(part[1]) else { return nil }
      return Piece(tree: String(part[2]), path: String(part[3]), at: at, count: count)
    })
  }

  private func save(_ note: Note, _ game: String?, _ wine: Wine) {
    try? FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
    let lines = ["1 \(note.version) \(note.starts)"] + note.pieces.map { "\($0.at)\t\($0.count)\t\($0.tree)\t\($0.path)" }
    try? Data((lines.joined(separator: "\n") + "\n").utf8).write(to: file(game, wine), options: .atomic)
  }

  private static func log(_ text: String) { FileHandle.standardError.write(Data(("READY_LAUNCH " + text + "\n").utf8)) }
}

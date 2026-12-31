// SPDX-License-Identifier: GPL-3.0-only
import CryptoKit
import Darwin
import Foundation
import LauncherCore

/// Shared disk format and state transitions for the two native store queues.
/// Store code validates account, plan and storage bindings before admission.
enum NativeDownloadQueueFiles {
  struct Failure: LocalizedError {
    let code: String
    let errorDescription: String?
    init(_ code: String, _ message: String) {
      self.code = code
      self.errorDescription = message
    }
  }

  static let terminal: Set<String> = ["completed", "cancelled"]
  private static let active: Set<String> = ["preparing", "downloading", "verifying", "pausing", "cancelling"]

  static func digest(_ value: String) -> String {
    SHA256.hash(data: Data(value.utf8)).map { String(format: "%02x", $0) }.joined()
  }

  static func physicalPath(_ path: String) -> String? {
    guard path.hasPrefix("/"), !path.utf8.contains(0), let resolved = realpath(path, nil) else { return nil }
    defer { free(resolved) }
    return String(cString: resolved)
  }

  static func folder(_ root: URL, _ components: [String]) throws -> URL {
    var path = root
    for component in components {
      guard !component.isEmpty, component != ".", component != "..",
        !component.contains("/"), !component.utf8.contains(0) else {
        throw Failure("unsafe_state_path", loc("Il percorso della coda non è valido."))
      }
      path.appendPathComponent(component)
      var info = stat()
      if mkdir(path.path, 0o700) != 0 && errno != EEXIST {
        throw Failure("local_io", loc("Impossibile creare la coda dei download."))
      }
      guard lstat(path.path, &info) == 0, (info.st_mode & S_IFMT) == S_IFDIR,
        info.st_uid == geteuid(), info.st_mode & 0o077 == 0 else {
        throw Failure("unsafe_state_path", loc("La coda dei download non si trova in una cartella privata."))
      }
    }
    return path
  }

  /// Keep ownership across an async transfer without sharing an open file handle
  /// with the worker or locking the queue while waiting on the network.
  final class Lease: Sendable {
    private let descriptor: Int32

    init(_ url: URL, wait: Bool = false) throws {
      let fd = open(url.path, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK, 0o600)
      guard fd >= 0 else { throw Failure("local_io", loc("Impossibile aprire il blocco della coda.")) }
      var acquired = false
      defer { if !acquired { close(fd) } }
      var info = stat()
      guard fstat(fd, &info) == 0, (info.st_mode & S_IFMT) == S_IFREG,
        info.st_uid == geteuid(), info.st_mode & 0o777 == 0o600, info.st_nlink == 1 else {
        throw Failure("unsafe_state_path", loc("Il blocco della coda dei download non è valido."))
      }
      while flock(fd, LOCK_EX | (wait ? 0 : LOCK_NB)) == -1 {
        if errno == EINTR { continue }
        throw Failure("download_busy", loc("Il download è già in corso."))
      }
      var pathInfo = stat()
      guard lstat(url.path, &pathInfo) == 0, info.st_dev == pathInfo.st_dev, info.st_ino == pathInfo.st_ino,
        pathInfo.st_nlink == 1 else {
        throw Failure("unsafe_state_path", loc("Il blocco della coda è cambiato."))
      }
      acquired = true
      descriptor = fd
    }

    deinit { close(descriptor) }
  }

  static func withLock<T>(_ url: URL, wait: Bool = true, _ body: () throws -> T) throws -> T {
    let lease = try Lease(url, wait: wait)
    return try withExtendedLifetime(lease) { try body() }
  }

  static func read(_ url: URL, privateMode: Bool = true) throws -> [String: Any] {
    let components = url.path.split(separator: "/")
    guard url.path.hasPrefix("/"), let filename = components.last,
      !components.contains(where: { $0 == "." || $0 == ".." || $0.utf8.contains(0) }) else {
      throw Failure("unsafe_state_path", loc("Il percorso dei metadati del download non è valido."))
    }
    var parent = open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC)
    guard parent >= 0 else { throw Failure("local_io", loc("Impossibile aprire i metadati del download.")) }
    defer { close(parent) }
    for component in components.dropLast() {
      let child = openat(parent, String(component), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)
      guard child >= 0 else {
        let missing = errno == ENOENT
        throw Failure(missing ? "download_not_found" : "unsafe_state_path",
          missing ? loc("Metadati del download non disponibili.") : loc("La cartella dei metadati del download non è valida."))
      }
      close(parent)
      parent = child
    }
    let fd = openat(parent, String(filename), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)
    guard fd >= 0 else { throw Failure("download_not_found", loc("Download non disponibile.")) }
    let handle = FileHandle(fileDescriptor: fd, closeOnDealloc: true)
    var info = stat()
    guard fstat(fd, &info) == 0, (info.st_mode & S_IFMT) == S_IFREG, info.st_uid == geteuid(),
      !privateMode || info.st_mode & 0o777 == 0o600, info.st_nlink == 1, info.st_size <= 1024 * 1024,
      let data = try handle.read(upToCount: 1024 * 1024 + 1), data.count == info.st_size,
      let value = try JSONSerialization.jsonObject(with: data) as? [String: Any] else {
      throw Failure("invalid_download_state", loc("I dati della coda dei download non sono validi."))
    }
    return value
  }

  static func jobFile(_ queue: URL, _ id: UUID) -> URL {
    queue.appendingPathComponent(id.uuidString.lowercased() + ".json")
  }

  static func save(_ job: [String: Any], to path: URL) throws {
    let bytes = try JSONSerialization.data(withJSONObject: job, options: [.sortedKeys])
    guard bytes.count <= 1024 * 1024 else { throw Failure("invalid_download_state", loc("La scheda del download è troppo grande.")) }
    try AtomicFile.writePrivate(bytes, to: path)
  }

  static func jobs(_ queue: URL) throws -> [[String: Any]] {
    try FileManager.default.contentsOfDirectory(at: queue, includingPropertiesForKeys: []).compactMap { path in
      guard path.pathExtension == "json", UUID(uuidString: path.deletingPathExtension().lastPathComponent) != nil
      else { return nil }
      return try read(path)
    }
  }

  static func snapshot(_ job: [String: Any]) -> [String: Any] {
    var result = job
    result.removeValue(forKey: "options")
    if let done = job["bytesCompleted"] as? NSNumber, let total = job["bytesTotal"] as? NSNumber, total.uint64Value > 0 {
      result["fraction"] = min(done.doubleValue / total.doubleValue,
                               job["state"] as? String == "completed" ? 1 : 0.999_999)
    }
    return result
  }

  static func mutate(_ file: URL, _ mutation: (inout [String: Any]) throws -> Void) throws -> [String: Any] {
    try withLock(file.deletingPathExtension().appendingPathExtension("lock")) {
      var job = try read(file)
      try mutation(&job)
      guard let sequence = job["sequence"] as? UInt64, sequence < UInt64.max else {
        throw Failure("invalid_download_state", loc("Numero di revisione del download non valido."))
      }
      job["sequence"] = sequence + 1
      job["updatedAt"] = Date().timeIntervalSince1970
      try save(job, to: file)
      return job
    }
  }

  static func status(_ file: URL) throws -> [String: Any] {
    let data = try read(file)
    guard active.contains(data["state"] as? String ?? "") else { return snapshot(data) }
    do {
      return try withLock(file.deletingPathExtension().appendingPathExtension("run.lock"), wait: false) {
        let job = try mutate(file) { current in
          guard active.contains(current["state"] as? String ?? "") else { return }
          let intent = current["desiredState"] as? String ?? "run"
          current["state"] = intent == "run" ? "interrupted" : intent
          current["phase"] = current["state"]
          current["errorCode"] = intent == "run" ? "worker_interrupted" : nil
        }
        return snapshot(job)
      }
    } catch let failure as Failure where failure.code == "download_busy" {
      return snapshot(data)
    }
  }

  static func control(_ file: URL, options: [String: Any]) throws -> [String: Any] {
    guard let action = options["action"] as? String, ["pause", "resume", "retry", "cancel"].contains(action) else {
      throw Failure("invalid_request", loc("Azione della coda dei download non valida."))
    }
    return snapshot(try mutate(file) { current in
      let state = current["state"] as? String ?? ""
      guard !terminal.contains(state) else { return }
      let reason = options["reason"] as? String ?? "manual"
      let desired = current["desiredState"] as? String ?? "run"
      if action == "resume" || action == "retry" {
        guard !active.contains(state), state != "cancelled" else { return }
        if reason == "automatic" && !((state == "authorization_required" || state == "interrupted") && desired == "run")
          && current["autoResume"] as? Bool != true { return }
        current["state"] = "queued"
        current["desiredState"] = "run"
        current["pauseReason"] = nil
        current["errorCode"] = nil
        current["autoResume"] = false
      } else {
        guard desired != "cancelled" else { return }
        if action == "pause", ["app_exit", "game", "policy"].contains(reason) {
          guard desired == "run",
            (options["expectedAttempt"] as? Int).map({ $0 == current["attempts"] as? Int }) != false else { return }
        }
        let intent = action == "pause" ? "paused" : "cancelled"
        current["desiredState"] = intent
        current["state"] = active.contains(state) ? (action == "pause" ? "pausing" : "cancelling") : intent
        current["pauseReason"] = action == "pause" ? reason : nil
        current["autoResume"] = action == "pause" && ["game", "app_exit", "policy"].contains(reason)
      }
      current["phase"] = current["state"]
      current["retryable"] = false
    })
  }
}

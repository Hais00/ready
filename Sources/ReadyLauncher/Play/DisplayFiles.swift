// SPDX-License-Identifier: GPL-3.0-only
import Foundation

/// The files that the library on the monitor reads, written one after the other away from the main thread.
///
/// A key press changes the model, and with it these files. On a disk with a queue of its own a small write and a
/// rename can take as long as the queue: the main thread would answer the next press only after it. The order is
/// kept, so a picture is on disk before the model that names it.
final class DisplayFiles: @unchecked Sendable {
  private let queue = DispatchQueue(label: "app.ready.display.files", qos: .userInteractive)
  private let lock = NSLock()
  private var newest = [URL: Int]()

  /// `content` runs there too. The picture is missing when it gives nothing or the disk is full.
  func add(_ file: URL, _ content: @escaping () -> Data?) {
    queue.async { autoreleasepool { try? content()?.write(to: file, options: .atomic) } }
  }

  func remove(_ file: URL) {
    queue.async { try? FileManager.default.removeItem(at: file) }
  }

  /// `done` runs on the main thread. A state that a newer one follows is not written.
  func publish(_ data: Data, to file: URL, done: @escaping (Error?) -> Void) {
    let number = lock.withLock { () -> Int in
      newest[file, default: 0] += 1
      return newest[file]!
    }
    queue.async { [self] in
      guard lock.withLock({ newest[file] == number }) else { return }
      let failure = Result { try data.write(to: file, options: .atomic) }
      DispatchQueue.main.async {
        if case .failure(let error) = failure { done(error) } else { done(nil) }
      }
    }
  }

  /// For a state that has to be there on return.
  func write(_ data: Data, to file: URL) throws { try queue.sync { try data.write(to: file, options: .atomic) } }
  func settle() { queue.sync {} }
  /// Everything asked for before it is over, and nothing is left.
  func close(_ directory: URL) { queue.sync { try? FileManager.default.removeItem(at: directory) } }
}

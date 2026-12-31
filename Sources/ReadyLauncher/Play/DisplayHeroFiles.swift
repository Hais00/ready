// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import ImageIO

/// The full-width pictures of Home as files for the monitor. The selected one
/// goes first, its neighbours follow, so the next step finds its file ready.
final class DisplayHeroFiles {
  typealias Artwork = DisplayLibraryState.Artwork
  private struct Entry {
    let key: String?
    /// Only for a live web page, which has no name.
    let image: CGImage?
    let artwork: Artwork
  }
  private final class Job {
    let backdrop: LibraryBackdrop
    let operation = BlockOperation()
    init(_ backdrop: LibraryBackdrop) { self.backdrop = backdrop }
  }
  static let kept = 8

  private let directory: URL
  private let queue: OperationQueue
  /// The oldest first.
  private var entries = [Entry]()
  private var jobs = [Job]()
  private var wanted = LibraryBackdrop()
  private var closed = false
  /// The selected picture is on disk now.
  var onReady: (() -> Void)?

  init(directory: URL, queue: OperationQueue) {
    self.directory = directory
    self.queue = queue
  }

  /// The file of the selected picture. Nil while it is being written.
  func file(for backdrop: LibraryBackdrop) -> Artwork? {
    wanted = backdrop
    for job in jobs where !backdrop.shows(job.backdrop.image, key: job.backdrop.key) { job.operation.queuePriority = .low }
    guard backdrop.image != nil else { return nil }
    if let i = entries.firstIndex(where: { backdrop.shows($0.image, key: $0.key) }) {
      let entry = entries.remove(at: i)
      entries.append(entry)
      return entry.artwork
    }
    write(backdrop, first: true)
    return nil
  }

  func prepare(_ next: [LibraryBackdrop]) {
    jobs.removeAll { job in
      let needed = ([wanted] + next).contains { $0.shows(job.backdrop.image, key: job.backdrop.key) }
      if !needed { job.operation.cancel() }
      return !needed
    }
    for backdrop in next where backdrop.key != nil && !entries.contains(where: { backdrop.shows($0.image, key: $0.key) }) {
      write(backdrop, first: false)
    }
  }

  private func write(_ backdrop: LibraryBackdrop, first: Bool) {
    guard !closed, let image = backdrop.image else { return }
    if let job = jobs.first(where: { backdrop.shows($0.backdrop.image, key: $0.backdrop.key) }) {
      if first { job.operation.queuePriority = .veryHigh }
      return
    }
    let job = Job(backdrop), file = directory.appendingPathComponent("wall-" + UUID().uuidString + ".png")
    job.operation.queuePriority = first ? .veryHigh : .low
    jobs.append(job)
    job.operation.addExecutionBlock { [weak self, weak job] in
      guard let job, !job.operation.isCancelled else { return }
      let wrote = autoreleasepool { () -> Bool in
        guard let output = CGImageDestinationCreateWithURL(file as CFURL, "public.png" as CFString, 1, nil) else { return false }
        CGImageDestinationAddImage(output, image, nil)
        return CGImageDestinationFinalize(output)
      }
      DispatchQueue.main.async { [weak self] in
        guard let self, !self.closed, wrote, let i = self.jobs.firstIndex(where: { $0 === job }) else {
          try? FileManager.default.removeItem(at: file)
          self?.jobs.removeAll { $0 === job }
          return
        }
        self.jobs.remove(at: i)
        let key = backdrop.key, selected = self.wanted.shows(image, key: key)
        let entry = Entry(key: key, image: key == nil ? image : nil,
                          artwork: Artwork(source: file.absoluteString, width: image.width, height: image.height))
        self.entries.insert(entry, at: selected ? self.entries.count : max(0, self.entries.count - 1))
        while self.entries.count > Self.kept { self.remove(self.entries.removeFirst()) }
        if selected { self.onReady?() }
      }
    }
    queue.addOperation(job.operation)
  }

  private func remove(_ entry: Entry) {
    if let file = URL(string: entry.artwork.source) { try? FileManager.default.removeItem(at: file) }
  }

  func clear() {
    for job in jobs { job.operation.cancel() }
    jobs.removeAll()
    entries.forEach(remove)
    entries.removeAll()
    wanted = LibraryBackdrop()
  }

  func close() {
    clear()
    closed = true
    onReady = nil
  }
}

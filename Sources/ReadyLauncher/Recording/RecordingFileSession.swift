// SPDX-License-Identifier: GPL-3.0-only
import CoreMedia
import Foundation
import LauncherCore

/// Puts pictures and sound of any source into files. One recording is one file; a picture of
/// another size or codec, which no player shows in one track, begins the next one.
final class RecordingFileSession: @unchecked Sendable {
  struct Options {
    var folder: URL
    var sound = true
    var reserve = RecordingFile.reserve
    var available: (URL) -> Int64? = RecordingFile.available
    /// How far behind the clock silence is written, when no sound arrived.
    var silenceDelay: UInt64 = 500_000_000
    /// Reading the clock is replaced in tests that do not run in real time.
    var clock: () -> UInt64 = { RecordingClock.now }
  }
  enum Event {
    /// The file and the time of its first picture.
    case began(URL, UInt64)
    /// The recording cannot go on. What was written until then is complete.
    case failed(String)
  }

  private let options: Options
  private let queue = DispatchQueue(label: "app.ready.recording.file", qos: .userInitiated)
  private let onEvent: (Event) -> Void
  private var writer: RecordingWriter?
  private var track: RecordingSoundTrack?
  /// Sound arrives before the picture that opens a file: the last second is kept for it.
  private var recent = [RecordingSound]()
  private var source = 0
  private var needsKey = true
  private var finished = false
  private var timer: DispatchSourceTimer?
  private var ticks = 0
  private let closing = DispatchGroup()
  private var files = [URL]()
  private var closeError: Error?
  /// Of the encoder that could not keep up. Read on the session's queue, as in `finish`.
  private(set) var droppedPictures = 0
  private(set) var writtenPictures = 0
  private var lastPicture: UInt64 = 0
  private let lock = NSLock()
  private var deliveredBy = 0

  init(_ options: Options, onEvent: @escaping (Event) -> Void) {
    self.options = options
    self.onEvent = onEvent
  }

  /// Checks the folder and the space before anything is captured.
  func prepare() throws {
    do { try FileManager.default.createDirectory(at: options.folder, withIntermediateDirectories: true) }
    catch { throw RecordingError(loc("La cartella delle registrazioni non è disponibile: %1$@", locError(error))) }
    guard access(options.folder.path, W_OK) == 0 else {
      throw RecordingError(loc("Ready non può scrivere nella cartella delle registrazioni: %1$@", options.folder.path))
    }
    if let free = options.available(options.folder), free < options.reserve {
      throw RecordingError(loc("Lo spazio libero nella cartella delle registrazioni è troppo poco."))
    }
    let timer = DispatchSource.makeTimerSource(queue: queue)
    timer.schedule(deadline: .now() + 0.25, repeating: 0.25, leeway: .milliseconds(50))
    timer.setEventHandler { [weak self] in self?.tick() }
    timer.resume()
    self.timer = timer
  }

  /// Whether SOURCE already gave a picture to the file.
  func hasPictures(from source: Int) -> Bool { lock.withLock { deliveredBy == source } }

  /// Pictures of an earlier source are ignored from here on; the new one begins with a key picture.
  func begin(source: Int) { queue.async { [self] in self.source = source; needsKey = true } }

  func append(_ picture: RecordingPicture, source: Int) {
    queue.async { [self] in
      guard !finished, source == self.source else { return }
      if needsKey {
        guard picture.isKey else { droppedPictures += 1; return }
        needsKey = false
      }
      if let writer, !Self.fits(picture.format, writer.format) {
        // Only a key picture may open a file; until it comes the old one waits.
        guard picture.isKey else { needsKey = true; droppedPictures += 1; return }
        close(at: picture.time)
      }
      lastPicture = max(lastPicture, picture.time)
      writtenPictures += 1
      lock.withLock { deliveredBy = source }
      if let writer { writer.append(picture); check(writer) } else { open(picture) }
    }
  }

  func append(_ sound: RecordingSound) {
    guard options.sound else { return }
    queue.async { [self] in
      guard !finished else { return }
      recent.append(sound)
      let old = sound.time > 1_000_000_000 ? sound.time - 1_000_000_000 : 0
      while let first = recent.first, first.time < old { recent.removeFirst() }
      track?.append(sound)
    }
  }

  func dropped(_ count: Int) { queue.async { [self] in droppedPictures += count } }

  private static func fits(_ a: CMVideoFormatDescription, _ b: CMVideoFormatDescription) -> Bool {
    let one = CMVideoFormatDescriptionGetDimensions(a), other = CMVideoFormatDescriptionGetDimensions(b)
    return a.mediaSubType == b.mediaSubType && one.width == other.width && one.height == other.height
  }

  private func open(_ picture: RecordingPicture) {
    do {
      let url = RecordingFile.url(in: options.folder)
      let writer = try RecordingWriter(url: url, first: picture, sound: options.sound)
      self.writer = writer
      files.append(url)
      if options.sound {
        let track = RecordingSoundTrack(origin: picture.time) { [weak writer] samples, frame in
          writer?.append(sound: samples, frame: frame)
        }
        self.track = track
        recent.forEach(track.append)
      }
      onEvent(.began(url, picture.time))
    } catch {
      fail(loc("Il file della registrazione non può essere creato: %1$@", locError(error)))
    }
  }

  private func close(at time: UInt64) {
    guard let writer else { return }
    track?.finish(at: time)
    self.writer = nil
    track = nil
    closing.enter()
    writer.finish(at: time, on: queue) { [self] error in
      queue.async { [self] in
        if let error, closeError == nil { closeError = error }
        writer.flush()
        closing.leave()
      }
    }
  }

  private func check(_ writer: RecordingWriter) {
    if let error = writer.error {
      fail(loc("La registrazione si è interrotta: %1$@", locError(error)))
    } else if writer.waiting > 1500 {
      fail(loc("Il disco è troppo lento per questa registrazione. Scegli un’altra cartella o una qualità più bassa."))
    }
  }

  private func tick() {
    guard !finished, let writer else { return }
    ticks += 1
    let now = options.clock()
    if now > options.silenceDelay { track?.fill(until: now - options.silenceDelay) }
    writer.drain()
    check(writer)
    guard !finished else { return }
    // A power cut costs the seconds since the last of these.
    if ticks % 20 == 0 { DispatchQueue.global(qos: .utility).async { writer.flush() } }
    if ticks % 8 == 0, let free = options.available(options.folder), free < options.reserve {
      fail(loc("Lo spazio sul disco sta finendo: la registrazione è stata chiusa e salvata."))
    }
  }

  private func fail(_ message: String) {
    guard !finished else { return }
    finished = true
    onEvent(.failed(message))
  }

  /// Ends the file and tells its parts. AT is the time of the last thing on screen.
  func finish(at time: UInt64? = nil, completion: @escaping ([URL], Error?) -> Void) {
    queue.async { [self] in
      finished = true
      timer?.cancel()
      timer = nil
      close(at: max(time ?? options.clock(), lastPicture))
      closing.notify(queue: queue) { [self] in completion(files, closeError) }
    }
  }
}

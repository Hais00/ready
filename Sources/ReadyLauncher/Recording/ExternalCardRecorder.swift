// SPDX-License-Identifier: GPL-3.0-only
import Darwin
import Foundation
import LauncherCore

/// Records what the external card shows on its monitor, with the encoder of that card
/// (Engine/Host/Recording). The recorder is one more program of the card's owner. It runs as
/// long as the socket it is given is open, so nothing here has to stop it.
enum ExternalCardRecorder {
  struct Launch {
    var executable: URL
    var arguments: [String]
    var environment: [String: String]

    /// `socket` is the one of the ReadyGPUService that shows the library.
    init?(service socket: String, app: URL = Bundle.main.bundleURL) {
      let contents = app.appendingPathComponent("Contents")
      executable = contents.appendingPathComponent("Helpers/ReadyGPUOwner")
      let recorder = contents.appendingPathComponent("MacOS/ReadyRecorder")
      guard [executable, recorder].allSatisfy({ FileManager.default.isExecutableFile(atPath: $0.path) }) else { return nil }
      arguments = ["--join", socket, "recorder", recorder.path]
      environment = ["READY_SHARED_QUIET": "1"]
      for (key, value) in ReadyWineProcess.inherited
      where ["PATH", "HOME", "TMPDIR"].contains(key) || key.hasPrefix("READY_RECORDER_") { environment[key] = value }
    }

    init(executable: URL, arguments: [String], environment: [String: String]) {
      (self.executable, self.arguments, self.environment) = (executable, arguments, environment)
    }
  }

  private static let queue = DispatchQueue(label: "app.ready.recording.card", qos: .userInitiated, attributes: .concurrent)

  /// The stream of a new recorder, nil when nothing of this card is on a monitor now. Opening
  /// the card's driver takes a moment. An error is the card's own reason, which ScreenRecorder
  /// puts into a sentence.
  static func open(_ launch: Launch, patience: TimeInterval = 20) async throws -> RecordingStreamEndpoint? {
    try await withCheckedThrowingContinuation { answer in
      queue.async { answer.resume(with: Result { try start(launch, patience: patience) }) }
    }
  }

  private static func start(_ launch: Launch, patience: TimeInterval) throws -> RecordingStreamEndpoint? {
    var sockets = [Int32](repeating: -1, count: 2)
    guard socketpair(AF_UNIX, SOCK_STREAM, 0, &sockets) == 0 else { throw RecordingError(locError(NSError(domain: NSPOSIXErrorDomain, code: Int(errno)))) }
    for socket in sockets { _ = fcntl(socket, F_SETFD, FD_CLOEXEC) }
    var kept = false
    defer { if !kept { close(sockets[0]) } } // a recorder that still starts ends by this
    let theirs = FileHandle(fileDescriptor: sockets[1], closeOnDealloc: true)
    let report = Pipe()
    let process = Process()
    process.executableURL = launch.executable
    process.arguments = launch.arguments
    process.environment = launch.environment
    process.standardInput = theirs
    process.standardOutput = report
    // Whoever asked for the recorder forgets it. Its process stays here until it has ended.
    process.terminationHandler = { ended in
      FileHandle.standardError.write(Data("READY_RECORDER ended status=\(ended.terminationStatus)\n".utf8))
      _ = process
      process.terminationHandler = nil
    }
    do { try process.run() } catch {
      process.terminationHandler = nil
      throw RecordingError(locError(error))
    }
    try? theirs.close()
    try? report.fileHandleForWriting.close()

    // One line says what the card can do. The Linux driver may have said something before it.
    let deadline = ProcessInfo.processInfo.systemUptime + patience
    let output = report.fileHandleForReading.fileDescriptor
    var text = Data()
    while true {
      while let end = text.firstIndex(of: 10) {
        let line = String(decoding: text[text.startIndex..<end], as: UTF8.self)
        text.removeSubrange(text.startIndex...end)
        let words = line.split(separator: " ", maxSplits: 4)
        switch words.first {
        case "ready":
          guard words.count >= 4, let width = Int(words[1]), let height = Int(words[2]), let millihertz = Int(words[3]),
                width > 0, height > 0 else { throw RecordingError(detail: line) }
          kept = true
          return RecordingStreamEndpoint(socket: sockets[0], width: width, height: height, refresh: Double(millihertz) / 1000)
        case "absent": return nil
        case "error": throw RecordingError(detail: String(line.dropFirst("error ".count)))
        default: continue
        }
      }
      let left = deadline - ProcessInfo.processInfo.systemUptime
      var event = pollfd(fd: output, events: Int16(POLLIN), revents: 0)
      guard left > 0, text.count < 1 << 16 else { throw RecordingError(loc("il suo registratore non risponde")) }
      let ready = poll(&event, 1, Int32((left * 1000).rounded(.up)))
      if ready < 0 && errno == EINTR { continue }
      guard ready > 0 else { throw RecordingError(loc("il suo registratore non risponde")) }
      var bytes = [UInt8](repeating: 0, count: 4096)
      let count = read(output, &bytes, bytes.count)
      if count < 0 && errno == EINTR { continue }
      guard count > 0 else { throw RecordingError(loc("il suo registratore non si è avviato")) }
      text.append(contentsOf: bytes[0..<count])
    }
  }
}

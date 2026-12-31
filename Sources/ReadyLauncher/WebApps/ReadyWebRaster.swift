// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import ReadyHostedView
import os

/// One helper per visible external viewport. WebKit supplies drawing
/// commands. Only the image identifier returns from the GPU owner.
final class ReadyWebRaster: @unchecked Sendable {
  struct Image: Equatable {
    let stream: UInt64
    let serial: UInt64

    static func decode(_ reply: Data) -> Self? {
      guard reply.count == 16 else { return nil }
      let image = reply.withUnsafeBytes { bytes in
        Image(stream: bytes.loadUnaligned(as: UInt64.self).littleEndian,
              serial: bytes.loadUnaligned(fromByteOffset: 8, as: UInt64.self).littleEndian)
      }
      return image.stream == 0 || image.serial == 0 ? nil : image
    }
  }

  private let queue = DispatchQueue(label: "app.ready.web.draw", qos: .userInitiated)
  private var last: Image? // On the worker queue only.
  private var previousCommands: Data?
  private var lastSubmission: TimeInterval = 0
  private var resident: ReadyResidentTransport?
  private let launch: () -> WebGPUChannel.Launch?
  private let state = OSAllocatedUnfairLock(initialState: (closed: false, channel: WebGPUChannel?.none))

  init(resident: ReadyResidentTransport) {
    self.resident = resident
    launch = { nil }
  }

  init(socket: String) {
    launch = { WebGPUChannel.Launch(socket: socket, kind: .raster) }
  }

  init(launch: WebGPUChannel.Launch) {
    self.launch = { launch }
  }

  func stop() {
    let old = state.withLock { state in
      defer { state.closed = true; state.channel = nil }
      return state.channel
    }
    old?.interrupt()
  }

  func render(_ commands: Data, width: Int, height: Int,
              completion: @escaping @MainActor (Image?) -> Void) {
    guard width > 0, width <= ReadyWebMaxWidth, height > 0, height <= ReadyWebMaxHeight,
          commands.count >= 64, commands.count.isMultiple(of: 4), commands.count <= 80 << 20,
          !state.withLock({ $0.closed }) else {
      DispatchQueue.main.async { completion(nil) }
      return
    }
    if let resident {
      resident.render(width: width, height: height, commands: commands) { [weak self] bytes in
        let image = bytes.flatMap(Image.decode)
        // The shared transport replies on the main queue.
        MainActor.assumeIsolated {
          completion(self?.state.withLock { $0.closed } == false ? image : nil)
        }
      }
      return
    }
    queue.async { [weak self] in
      let image = self?.exchange(commands, width: width, height: height)
      if image == nil { self?.stop() }
      DispatchQueue.main.async { completion(image) }
    }
  }

  private func exchange(_ commands: Data, width: Int, height: Int) -> Image? {
    let previous = state.withLock { $0 }
    guard !previous.closed else { return nil }
    // A stream belongs to one fixed viewport. Compare on the worker, not
    // the UI thread, and periodically check the peer even for idle pages.
    let now = ProcessInfo.processInfo.systemUptime
    if let last, now - lastSubmission < 1, previousCommands == commands { return last }
    let io: WebGPUChannel
    if let current = previous.channel {
      io = current
    } else {
      guard let request = launch(), let channel = WebGPUChannel(request) else { return nil }
      let accepted = state.withLock { state in
        guard !state.closed else { return false }
        state.channel = channel
        return true
      }
      guard accepted else { return nil }
      io = channel
    }
    let deadline = ProcessInfo.processInfo.systemUptime + (previous.channel == nil ? 2.5 : 0.3)
    let header = [UInt32(width), UInt32(height), UInt32(commands.count)].withUnsafeBytes { Data($0) }
    guard io.write(header, until: deadline), io.write(commands, until: deadline),
          let reply = io.readExact(16, until: deadline) else { return nil }
    guard let image = Image.decode(reply) else { return nil }
    if let last, last.stream == image.stream, last.serial >= image.serial { return nil }
    last = image
    previousCommands = commands
    lastSubmission = ProcessInfo.processInfo.systemUptime
    return image
  }
}

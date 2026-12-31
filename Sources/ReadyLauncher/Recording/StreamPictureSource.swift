// SPDX-License-Identifier: GPL-3.0-only
import CoreMedia
import Darwin
import Foundation
import LauncherCore
import ReadyHostedView

/// The encoder of an external card for one recording: its end of the stream socket, and the
/// monitor's mode, which is the size of a file that starts there.
struct RecordingStreamEndpoint {
  /// Owned by the recorder from here on.
  let socket: Int32
  let width: Int
  let height: Int
  let refresh: Double
}

/// The picture of the external card's monitor, encoded there (ReadyRecordingStream.h). The access
/// units go into the file as they are.
final class StreamPictureSource: RecordingPictureSource, @unchecked Sendable {
  private let socket: Int32
  private let queue = DispatchQueue(label: "app.ready.recording.stream", qos: .userInitiated)
  private let sending = NSLock()
  private let lock = NSLock()
  private var stopping = false
  private var finished = false
  private var completions = [() -> Void]()
  /// How long the card may take to finish the pictures it has.
  private let patience: TimeInterval

  init(_ endpoint: RecordingStreamEndpoint, patience: TimeInterval = 2) {
    socket = endpoint.socket
    self.patience = patience
    var yes: Int32 = 1
    setsockopt(socket, SOL_SOCKET, SO_NOSIGPIPE, &yes, socklen_t(MemoryLayout<Int32>.size))
    _ = fcntl(socket, F_SETFL, fcntl(socket, F_GETFL) & ~O_NONBLOCK)
    _ = fcntl(socket, F_SETFD, FD_CLOEXEC)
    // An encoder that does not take a command must not hold Ready.
    var limit = timeval(tv_sec: 1, tv_usec: 0)
    setsockopt(socket, SOL_SOCKET, SO_SNDTIMEO, &limit, socklen_t(MemoryLayout<timeval>.size))
  }

  deinit { close(socket) }

  func start(_ request: RecordingRequest, deliver: @escaping (RecordingSourceEvent) -> Void) {
    var packet = ReadyRecordingPacket()
    packet.kind = UInt16(READY_RECORDING_START)
    packet.width = UInt32(clamping: request.width)
    packet.height = UInt32(clamping: request.height)
    packet.codec = UInt32(request.codec == .hevc ? READY_RECORDING_HEVC : READY_RECORDING_H264)
    packet.duration_ns = request.interval
    let rate = UInt32(clamping: request.bitsPerSecond)
    let sent = withUnsafeBytes(of: rate) { send(packet, $0) }
    queue.async { [self] in
      let end = sent ? read(deliver) : .failed(RecordingError.text("the card's encoder did not accept the request (errno \(errno))"))
      lock.lock()
      finished = true
      let expected = stopping
      let waiting = completions
      completions = []
      lock.unlock()
      if !expected { deliver(.ended(end)) }
      waiting.forEach { $0() }
    }
  }

  func stop(completion: @escaping () -> Void) {
    lock.lock()
    if finished { lock.unlock(); completion(); return }
    completions.append(completion)
    let first = !stopping
    stopping = true
    lock.unlock()
    guard first else { return }
    var packet = ReadyRecordingPacket()
    packet.kind = UInt16(READY_RECORDING_STOP)
    _ = send(packet, UnsafeRawBufferPointer(start: nil, count: 0))
    // A card that hangs costs its last pictures, not the file.
    DispatchQueue.global(qos: .utility).asyncAfter(deadline: .now() + patience) { [weak self] in
      guard let self else { return }
      self.lock.lock()
      let done = self.finished
      self.lock.unlock()
      if !done { shutdown(self.socket, SHUT_RDWR) }
    }
  }

  private func send(_ packet: ReadyRecordingPacket, _ payload: UnsafeRawBufferPointer) -> Bool {
    var packet = packet
    packet.magic = READY_RECORDING_MAGIC
    packet.version = UInt16(READY_RECORDING_VERSION)
    packet.bytes = UInt32(payload.count)
    var data = withUnsafeBytes(of: packet) { Data($0) }
    data.append(contentsOf: payload)
    sending.lock()
    defer { sending.unlock() }
    return data.withUnsafeBytes { bytes in
      var offset = 0
      while offset < bytes.count {
        let count = write(socket, bytes.baseAddress! + offset, bytes.count - offset)
        if count < 0, errno == EINTR { continue }
        if count <= 0 { return false }
        offset += count
      }
      return true
    }
  }

  private func receive(_ target: UnsafeMutableRawPointer, _ size: Int) -> Bool {
    var offset = 0
    while offset < size {
      let count = recv(socket, target + offset, size - offset, MSG_WAITALL)
      if count < 0, errno == EINTR { continue }
      if count <= 0 { return false }
      offset += count
    }
    return true
  }

  private func read(_ deliver: (RecordingSourceEvent) -> Void) -> RecordingEnd {
    var format: CMVideoFormatDescription?
    var codec: RecordingSettings.Codec? // nil for AV1
    var buffer = UnsafeMutableRawBufferPointer.allocate(byteCount: 1 << 20, alignment: 16)
    defer { buffer.deallocate() }
    var lastTime: UInt64 = 0
    while true {
      var packet = ReadyRecordingPacket()
      guard receive(&packet, MemoryLayout<ReadyRecordingPacket>.size) else { return .failed(loc("la scheda ha chiuso la registrazione")) }
      guard packet.magic == READY_RECORDING_MAGIC, packet.version == UInt16(READY_RECORDING_VERSION),
            packet.bytes <= UInt32(READY_RECORDING_MAX_PACKET) else { return .failed(RecordingError.text("unknown data from the card's encoder")) }
      let size = Int(packet.bytes)
      if size > buffer.count {
        buffer.deallocate()
        buffer = .allocate(byteCount: max(size, 1 << 20), alignment: 16)
      }
      guard size == 0 || receive(buffer.baseAddress!, size) else { return .failed(loc("la scheda ha chiuso la registrazione")) }
      let payload = UnsafeRawBufferPointer(start: buffer.baseAddress, count: size)
      do {
        switch Int(packet.kind) {
        case READY_RECORDING_FORMAT:
          switch Int(packet.codec) {
          case READY_RECORDING_HEVC: codec = .hevc
          case READY_RECORDING_H264: codec = .h264
          case READY_RECORDING_AV1: codec = nil
          default: return .failed(RecordingError.text("the card encodes codec \(packet.codec), which Ready does not write"))
          }
          let described = try codec.map { try AnnexB.format(Data(payload), codec: $0) } ?? AV1Stream.format(Data(payload))
          let size = CMVideoFormatDescriptionGetDimensions(described)
          guard size.width == Int32(clamping: packet.width), size.height == Int32(clamping: packet.height) else {
            return .failed(RecordingError.text("the card announced \(packet.width)x\(packet.height) and encodes \(size.width)x\(size.height)"))
          }
          format = described
        case READY_RECORDING_PICTURE:
          guard let format else { return .failed(RecordingError.text("a picture arrived before its format")) }
          if packet.flags & UInt32(READY_RECORDING_DROPPED) != 0 { deliver(.dropped(1)) }
          // A repeated or older time would end the file, and leaving the picture out would break
          // those that refer to it.
          lastTime = max(packet.pts_ns, lastTime + 50_000)
          let (data, bytes) = try codec.map { try AnnexB.sample(payload, codec: $0) } ?? AV1Stream.sample(payload)
          deliver(.picture(RecordingPicture(data: data, format: format, time: lastTime,
            isKey: packet.flags & UInt32(READY_RECORDING_KEY) != 0, bytes: bytes)))
        case READY_RECORDING_END: return .closed
        case READY_RECORDING_ERROR: return .failed(RecordingError.text(String(decoding: payload, as: UTF8.self)))
        default: break // A later version may tell more.
        }
      } catch { return .failed(locError(error)) }
    }
  }
}

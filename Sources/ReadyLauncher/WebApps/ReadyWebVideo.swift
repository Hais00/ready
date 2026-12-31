// SPDX-License-Identifier: GPL-3.0-only
import Darwin
import Foundation
import WebKit
import ReadyHostedView
import os

private typealias VideoReply = @convention(block) (NSData) -> Void
private typealias VideoHandler = @convention(block) (UInt64, NSData, @escaping VideoReply) -> Void
struct ReadyWebDisplay: Equatable, Sendable {
  let depth: UInt32
  let space: UInt32
  let hdr: Bool
  static let native = ReadyWebDisplay(depth: 0, space: 0, hdr: false)
  static let hdr10 = ReadyWebDisplay(depth: 10, space: 3, hdr: true)
}

@objc private protocol ReadyVideoProvider {
  @objc(readySetDisplayDepth:space:hdr:)
  optional func setDisplayDepth(_ bits: UInt32, space: UInt32, hdr: Bool)
  @objc(readySetDisplayHDR:)
  optional func setDisplayHDR(_ active: Bool)
  @objc(readySetVideoRoute:handler:)
  optional func setVideoRoute(_ generation: UInt64, handler: VideoHandler?)
}

/// One route for every tab in the library. Replacing the GPU owner invalidates
/// all outstanding requests, including when a card reconnects at the same size.
@MainActor final class ReadyWebVideo {
  private var socket: String?
  private var display = ReadyWebDisplay.native
  private var generation: UInt64 = 0
  private var worker: ReadyWebGPUWorkers?
  var resident: ReadyResidentTransport? { worker?.resident }

  private let observers = NSHashTable<ReadyRemoteVideo>.weakObjects()

  func observe(_ remote: ReadyRemoteVideo) {
    observers.add(remote)
    remote.select(worker?.canPlayRemote == true)
  }

  func select(_ owner: ReadyGPUService?, display requested: ReadyWebDisplay = .native) {
    let next = owner?.socket
    let effective = next != nil ? requested : .native
    guard next != socket || effective != display,
          let install = (WKWebView.self as AnyObject).setVideoRoute else { return }
    display = effective
    if let update = (WKWebView.self as AnyObject).setDisplayDepth {
      update(effective.depth, effective.space, effective.hdr)
    } else if let update = (WKWebView.self as AnyObject).setDisplayHDR {
      update(effective.hdr)
    }
    guard next != socket else { return }
    socket = next
    generation &+= 1
    worker?.resident?.stop()
    worker = nil
    defer {
      for remote in observers.allObjects { remote.select(worker?.canPlayRemote == true) }
    }
    guard let next else {
      install(0, nil)
      return
    }
    let current = ReadyWebGPUWorkers(socket: next)
    worker = current
    let handler: VideoHandler = { [weak current] stream, packet, reply in
      guard let current else { reply(NSData()); return }
      current.submit(stream: stream, packet: packet as Data) { reply($0 as NSData) }
    }
    install(current.resident == nil ? generation : generation | (1 << 63), handler)
  }
}

/// Keep slow video frames independent of rendering, with one serial
/// channel per client. Empty packets revoke only the named stream.
final class ReadyWebGPUWorkers: @unchecked Sendable {
  var canPlayRemote: Bool { video != nil }
  let resident: ReadyResidentTransport?
  private let video: WebVideoWorker?
  private let gl: WebVideoWorker?
  private let gpu: WebVideoWorker?

  init(socket: String) {
    resident = ProcessInfo.processInfo.environment["READY_WEB_RESIDENT_VIDEO"] == "0" ? nil :
      WebGPUChannel.Launch(socket: socket, kind: .resident).map(ReadyResidentTransport.init)
    video = WebGPUChannel.Launch(socket: socket).map(WebVideoWorker.init)
    gl = WebGPUChannel.Launch(socket: socket, kind: .webGL).map(WebVideoWorker.init)
    gpu = WebGPUChannel.Launch(socket: socket, kind: .webGPU).map(WebVideoWorker.init)
  }

  func submit(stream: UInt64, packet: Data, reply: @escaping (Data) -> Void) {
    if packet.isEmpty {
      resident?.retire(stream)
      for worker in [video, gl, gpu] { worker?.retire(stream) }
      reply(Data())
      return
    }
    if let resident, packet.count >= 24 {
      let op = packet.withUnsafeBytes { $0.loadUnaligned(as: UInt32.self).littleEndian }
      if (8...14).contains(op) || (18...23).contains(op) {
        resident.submit(stream: stream, packet: packet, reply: reply)
        return
      }
    }
    guard let header = WebVideoWorker.Header(packet) else { reply(Data()); return }
    let worker = header.op == 16 ? gl : header.op == 17 ? gpu : video
    guard let worker else { reply(Data()); return }
    worker.submit(stream: stream, packet: packet, reply: reply)
  }
}

/// Nothing supplied by a page selects a program, socket or library. The
/// GPU process passes bounded work to an admitted Ready client.
final class WebVideoWorker: @unchecked Sendable {
  typealias Launch = WebGPUChannel.Launch

  struct Header: Equatable {
    let op, width, height, bitrate: Int
    let graphicsBytes: Int?
    var decoding: Bool { (2...7).contains(op) }
    var rawBytes: Int { width * height * 3 / ((5...7).contains(op) ? 1 : 2) }

    init?(_ data: Data) {
      guard data.count >= 24, data.count <= 24 + (32 << 20) else { return nil }
      let words = data.withUnsafeBytes { bytes in
        (0..<6).map { Int(bytes.loadUnaligned(fromByteOffset: $0 * 4, as: UInt32.self).littleEndian) }
      }
      op = words[0]
      width = words[1]
      height = words[2]
      bitrate = words[3]
      guard (1...4096).contains(width), (1...2560).contains(height),
            words[5] == data.count - 24, words[5] > 0 else { return nil }
      guard op == 16 || words[5] <= 16 << 20 else { return nil }
      if op == 16 || op == 17 {
        guard bitrate == 0, words[4] == 0, words[5] >= (op == 16 ? 32 : 12) else { return nil }
        func word(_ index: Int) -> UInt32 {
          data.withUnsafeBytes { $0.loadUnaligned(fromByteOffset: 24 + index * 4, as: UInt32.self).littleEndian }
        }
        let bytes: Int
        if op == 16 {
          let packed = word(7)
          guard word(0) == 0x314c4752, (packed & 255 == 0 || packed & 255 == 4), packed >> 8 <= 2 else { return nil }
          bytes = packed >> 8 == 2 ? 8 : 4
        } else {
          guard word(0) == 0x31574752 else { return nil }
          if word(1) == 2 { // A compute reply contains storage buffers, not pixels.
            guard width == 1, height == 1 else { return nil }
            graphicsBytes = nil
            return
          }
          guard word(1) == 1, word(2) <= 5 else { return nil }
          bytes = word(2) == 5 ? 8 : 4
        }
        guard width * height * bytes <= 32 << 20 else { return nil }
        graphicsBytes = width * height * bytes
        return
      }
      graphicsBytes = nil
      guard width.isMultiple(of: 2),
            height.isMultiple(of: 2), words[4] <= 1,
            bitrate <= 2 * (Int(UInt32.max) / 3),
            (op == 1 && words[5] == rawBytes) || (decoding && bitrate == 0) else { return nil }
    }
  }

  private let launch: Launch
  private let queue = DispatchQueue(label: "app.ready.web.video", qos: .userInitiated)
  private var streams: [UInt64: Client] = [:]
  init(launch: Launch) { self.launch = launch }

  func submit(stream: UInt64, packet: Data, reply: @escaping (Data) -> Void) {
    queue.async { [weak self] in
      let output = self?.exchange(stream: stream, packet: packet)
      DispatchQueue.main.async { reply(output ?? Data()) }
    }
  }

  func retire(_ stream: UInt64) {
    queue.async { [weak self] in self?.streams[stream] = nil }
  }

  private func exchange(stream: UInt64, packet: Data) -> Data? {
    guard let header = Header(packet) else { streams[stream] = nil; return nil }
    let first = header.op >= 16 ? streams[stream]?.header.op != header.op : streams[stream]?.header != header
    if first {
      streams[stream] = nil
      guard streams.count < 4 else { return nil }
      streams[stream] = Client(launch, header)
    }
    guard let result = streams[stream]?.frame(packet, request: header, first: first) else {
      streams[stream] = nil
      return nil
    }
    return result
  }

  // The socket carries compressed input and a completion count. The
  // decoder writes the two alternating outputs into private shared memory.
  // A Data view keeps its slot alive through WebKit's IOSurface import.
  private final class DecodedFrames: @unchecked Sendable {
    let name = "/rdv" + UUID().uuidString.replacingOccurrences(of: "-", with: "").prefix(24)
    let size: Int
    let address: UnsafeMutableRawPointer
    let busy = OSAllocatedUnfairLock(initialState: [false, false])
    private var linked = true

    init?(_ size: Int) {
      guard size > 0, size <= 32 << 20 else { return nil }
      let fd = ReadyWebDecodeOpen(name)
      guard fd >= 0 else { return nil }
      defer { Darwin.close(fd) }
      guard ftruncate(fd, off_t(size * 2)) == 0,
            let base = mmap(nil, size * 2, PROT_READ, MAP_SHARED, fd, 0), base != MAP_FAILED else {
        shm_unlink(name)
        return nil
      }
      address = base
      self.size = size
    }

    func unlink() {
      if linked && shm_unlink(name) == 0 { linked = false }
    }

    deinit {
      unlink()
      munmap(address, size * 2)
    }

    func view(_ index: Int) -> Data? {
      let acquired = busy.withLock { flags in
        if flags[index] { return false }
        flags[index] = true
        return true
      }
      guard acquired else { return nil }
      return Data(bytesNoCopy: address.advanced(by: size * index), count: size,
                  deallocator: .custom { [self] _, _ in busy.withLock { $0[index] = false } })
    }
  }

  private final class Client {
    let header: Header
    let channel: WebGPUChannel

    let frames: DecodedFrames?
    var slot = 0

    init?(_ launch: Launch, _ header: Header) {
      frames = header.decoding && launch.mappedDecode ? DecodedFrames(header.rawBytes) : nil
      guard let channel = WebGPUChannel(launch, mapping: frames?.name) else { return nil }
      self.header = header
      self.channel = channel
    }

    func frame(_ packet: Data, request: Header, first: Bool) -> Data? {
      let deadline = ProcessInfo.processInfo.systemUptime + (first ? 1.8 : header.op >= 16 ? 1.2 : 0.2)
      let view = frames?.view(slot)
      if frames != nil && view == nil { return nil }
      guard channel.write(packet, until: deadline), let prefix = channel.readExact(4, until: deadline) else { return nil }
      let count = prefix.withUnsafeBytes { Int($0.loadUnaligned(as: UInt32.self).littleEndian) }
      guard count > 0, count <= (request.op == 1 ? 16 : 32) << 20 else { return nil }
      if request.decoding, count != request.rawBytes { return nil }
      if let view {
        frames?.unlink()
        slot ^= 1
        return view
      }
      if let graphicsBytes = request.graphicsBytes, count != graphicsBytes { return nil }
      return channel.readExact(count, until: deadline)
    }
  }
}

/// A single owner client. All I/O runs on its worker queue. Interrupting
/// the socket also wakes a blocked poll when the display goes away.
final class WebGPUChannel {
  struct Launch {
    let executable: URL
    let arguments: [String]
    let mappedDecode: Bool
    enum Kind { case video, raster, resident, webGL, webGPU }

    init?(socket: String, kind: Kind = .video, app: URL = Bundle.main.bundleURL) {
      let contents = app.appendingPathComponent("Contents")
      executable = contents.appendingPathComponent("Helpers/ReadyGPUOwner")
      let name: String
      switch kind {
      case .video: name = "ReadyWebVideo"
      case .raster, .resident: name = "ReadyWebRaster"
      case .webGL: name = "ReadyWebGL"
      case .webGPU: name = "ReadyWebGPU"
      }
      let client = contents.appendingPathComponent("MacOS/" + name)
      let loader = contents.appendingPathComponent("Frameworks/libvulkan.1.dylib")
      let backend = contents.appendingPathComponent("Frameworks/ReadyGPUClient.dylib")
      guard [executable, client].allSatisfy({ FileManager.default.isExecutableFile(atPath: $0.path) }),
            [loader, backend].allSatisfy({ FileManager.default.isReadableFile(atPath: $0.path) }) else { return nil }
      mappedDecode = kind == .video
      arguments = ["--join", socket, kind == .video ? "recorder" : "game", client.path, loader.path, backend.path]
        + (kind == .resident ? ["--pipelined"] : [])
    }

    init(executable: URL, arguments: [String], mappedDecode: Bool = false) {
      self.mappedDecode = mappedDecode
      self.executable = executable
      self.arguments = arguments
    }
  }

  private let task = Process()
  private let fd: Int32

  init?(_ launch: Launch, mapping: String? = nil) {
    var pair = [Int32](repeating: -1, count: 2)
    guard socketpair(AF_UNIX, SOCK_STREAM, 0, &pair) == 0 else { return nil }
    for fd in pair { _ = fcntl(fd, F_SETFD, FD_CLOEXEC) }
    let child = FileHandle(fileDescriptor: pair[1], closeOnDealloc: true)
    defer { try? child.close() }
    var one: Int32 = 1
    guard setsockopt(pair[0], SOL_SOCKET, SO_NOSIGPIPE, &one, 4) == 0,
          fcntl(pair[0], F_SETFL, O_NONBLOCK) == 0 else { close(pair[0]); return nil }
    task.executableURL = launch.executable
    task.arguments = launch.arguments + (mapping.map { [$0] } ?? [])
    var environment = ProcessInfo.processInfo.environment.filter { ["HOME", "PATH", "TMPDIR"].contains($0.key) }
    environment["READY_SHARED_QUIET"] = "1"
    if launch.arguments.last == "--pipelined", ProcessInfo.processInfo.environment["READY_RASTER_TIMING"] == "1" {
      environment["READY_RASTER_TIMING"] = "1"
    }
    task.environment = environment
    task.standardInput = child
    task.standardOutput = child
    do { try task.run() } catch { close(pair[0]); return nil }
    fd = pair[0]
  }

  deinit {
    interrupt()
    close(fd)
  }

  private func ready(_ events: Int32, until deadline: TimeInterval) -> Bool {
    var entry = pollfd(fd: fd, events: Int16(events), revents: 0)
    while true {
      let left = deadline - ProcessInfo.processInfo.systemUptime
      guard left > 0 else { return false }
      let status = poll(&entry, 1, Int32(ceil(left * 1000)))
      if status < 0 && errno == EINTR { continue }
      return status > 0 && entry.revents & entry.events != 0
    }
  }

  func readExact(_ size: Int, until deadline: TimeInterval) -> Data? {
    var data = Data(count: size)
    let ok = data.withUnsafeMutableBytes { bytes -> Bool in
      var offset = 0
      while offset < size {
        guard ready(POLLIN, until: deadline) else { return false }
        let count = recv(fd, bytes.baseAddress! + offset, size - offset, 0)
        if count < 0 && (errno == EAGAIN || errno == EINTR) { continue }
        guard count > 0 else { return false }
        offset += count
      }
      return true
    }
    return ok ? data : nil
  }

  func interrupt() {
    shutdown(fd, SHUT_RDWR)
  }

  func write(_ packet: Data, until deadline: TimeInterval) -> Bool {
    packet.withUnsafeBytes { bytes -> Bool in
      var offset = 0
      while offset < bytes.count {
        guard ready(POLLOUT, until: deadline) else { return false }
        let count = send(fd, bytes.baseAddress! + offset, bytes.count - offset, 0)
        if count < 0 && (errno == EAGAIN || errno == EINTR) { continue }
        guard count > 0 else { return false }
        offset += count
      }
      return true
    }
  }
}

/// The controller owns write order and stream leases. The independent
/// reader can deliver a decode ticket while a page is still on the GPU.
/// Only one thread reads from a socket and only one writes to it.
final class ReadyResidentTransport: @unchecked Sendable {
  private typealias Reply = (Data) -> Void
  private struct State {
    var channel: WebGPUChannel?
    var closed = false
    var expected = [UInt64: Int]()
  }
  private let launch: WebGPUChannel.Launch
  private let queue = DispatchQueue(label: "app.ready.web.resident", qos: .userInitiated)
  private let reader = DispatchQueue(label: "app.ready.web.replies", qos: .userInitiated)
  private let state = OSAllocatedUnfairLock(initialState: State())
  // Everything below belongs to queue.
  private var sequence: UInt64 = 0
  private var pending = [UInt64: Reply]()
  private var streams = Set<UInt64>()
  private var frames = [Data: (stream: UInt64, header: WebVideoWorker.Header)]()
  private var decoding = 0
  private var painting = 0
  private var last: (width: Int, height: Int, commands: Data, reply: Data, time: TimeInterval)?
  private var now: TimeInterval { ProcessInfo.processInfo.systemUptime }

  init(launch: WebGPUChannel.Launch) { self.launch = launch }

  func stop() {
    let old = state.withLock { state in
      state.closed = true
      return state.channel
    }
    old?.interrupt()
    queue.async { self.disconnect() }
  }

  private func channel() -> WebGPUChannel? {
    let prior = state.withLock { ($0.closed, $0.channel) }
    guard !prior.0 else { return nil }
    if let io = prior.1 { return io }
    guard let io = WebGPUChannel(launch) else { return nil }
    return state.withLock { state in
      guard !state.closed else { return nil }
      state.channel = io
      return io
    }
  }

  private func disconnect() {
    let old = state.withLock { state in
      defer { state.channel = nil; state.expected.removeAll() }
      return state.channel
    }
    old?.interrupt()
    let orphaned = pending
    pending.removeAll()
    streams.removeAll()
    frames.removeAll()
    last = nil
    // Fail callbacks exactly once, in submission order, even during teardown.
    for id in orphaned.keys.sorted() { orphaned[id]?(Data()) }
  }

  private func send(_ width: UInt32, _ op: UInt32, _ payload: Data, expected: Int,
                    timeout: TimeInterval = 0.6, reply: @escaping Reply) {
    guard pending.count < 64, let io = channel() else { reply(Data()); return }
    sequence &+= 1
    let id = sequence
    let deadline = now + timeout
    var envelope = withUnsafeBytes(of: id.littleEndian) { Data($0) }
    [width, op, UInt32(payload.count)].withUnsafeBytes { envelope.append(contentsOf: $0) }
    pending[id] = reply
    state.withLock { $0.expected[id] = expected }
    // Reserve one receive per request. The identifier on the response,
    // not the order of these blocks, selects the completion.
    reader.async { [self] in
      guard state.withLock({ $0.channel === io && !$0.closed }) else { return }
      let result = read(io)
      queue.async { [self] in
        guard state.withLock({ $0.channel === io }) else { return }
        guard let (key, bytes) = result, let complete = pending.removeValue(forKey: key) else {
          disconnect()
          return
        }
        complete(bytes)
      }
    }
    guard io.write(envelope, until: deadline), io.write(payload, until: deadline) else {
      disconnect()
      return
    }
    // A stream of fast control replies must not mask a lost page reply.
    queue.asyncAfter(deadline: .now() + timeout) { [weak self] in
      if let self, self.pending[id] != nil { self.disconnect() }
    }
  }

  private func read(_ io: WebGPUChannel) -> (UInt64, Data)? {
    let deadline = now + 3
    guard let prefix = io.readExact(12, until: deadline) else { return nil }
    let (id, count) = prefix.withUnsafeBytes {
      ($0.loadUnaligned(as: UInt64.self).littleEndian,
       Int($0.loadUnaligned(fromByteOffset: 8, as: UInt32.self).littleEndian))
    }
    // Validate before allocating any video pixels. Replies from another
    // connection, duplicate completions and unexpected sizes are fatal.
    guard let expected = state.withLock({ state -> Int? in
      guard state.channel === io && !state.closed else { return nil }
      return state.expected.removeValue(forKey: id)
    }), count == 0 || count == expected else { return nil }
    if count == 0 { return (id, Data()) }
    guard let data = io.readExact(count, until: deadline) else { return nil }
    return (id, data)
  }

  func retire(_ stream: UInt64) {
    queue.async { [self] in
      guard streams.remove(stream) != nil else { return }
      send(0, 4, withUnsafeBytes(of: stream.littleEndian) { Data($0) }, expected: 1) { _ in }
    }
  }

  func submit(stream: UInt64, packet: Data, reply: @escaping (Data) -> Void) {
    queue.async { [self] in
      exchange(stream: stream, packet: packet) { bytes in
        DispatchQueue.main.async { reply(bytes) }
      }
    }
  }

  private func exchange(stream: UInt64, packet: Data, reply: @escaping Reply) {
    guard stream != 0, packet.count >= 24, packet.count <= 24 + (16 << 20) else { reply(Data()); return }
    let words = packet.withUnsafeBytes { bytes in
      (0..<6).map { bytes.loadUnaligned(fromByteOffset: $0 * 4, as: UInt32.self).littleEndian }
    }
    let op = words[0]
    if (8...13).contains(op) {
      var request = packet
      request.withUnsafeMutableBytes { $0.storeBytes(of: (op - 6).littleEndian, as: UInt32.self) }
      let opening = !streams.contains(stream)
      guard let header = WebVideoWorker.Header(request), header.decoding,
            frames.count + decoding < 32, !opening || streams.count < 4 else { reply(Data()); return }
      var payload = withUnsafeBytes(of: stream.littleEndian) { Data($0) }
      payload.append(request)
      streams.insert(stream)
      decoding += 1
      send(0, 1, payload, expected: 16, timeout: opening ? 1.8 : 0.6) { [self] token in
        decoding -= 1
        guard token.count == 16 else { reply(Data()); return }
        guard frames[token] == nil else { disconnect(); reply(Data()); return }
        // A close can already be in flight. Its decoded frames remain
        // valid until WebKit releases each lease, even after stream close.
        frames[token] = (stream, header)
        reply(token)
      }
      return
    }
    guard packet.count == 40, words[3] == 0, words[4] == 0, words[5] == 16 else { reply(Data()); return }
    let token = Data(packet.suffix(16))
    guard let frame = frames[token], frame.stream == stream else { reply(Data()); return }
    if op == 14, words[1] == 1, words[2] == 1 {
      frames[token] = nil
      send(0, 3, token, expected: 1, reply: reply)
      return
    }
    guard op == frame.header.op + 16, words[1] == frame.header.width,
          words[2] == frame.header.height else { reply(Data()); return }
    send(0, 2, token, expected: frame.header.rawBytes, reply: reply)
  }

  func render(width: Int, height: Int, commands: Data, reply: @escaping (Data?) -> Void) {
    queue.async { [self] in
      func finish(_ bytes: Data?) { DispatchQueue.main.async { reply(bytes) } }
      guard (1...Int(ReadyWebMaxWidth)).contains(width), (1...Int(ReadyWebMaxHeight)).contains(height),
            commands.count >= 64, commands.count.isMultiple(of: 4), commands.count <= 80 << 20,
            painting < 3, !state.withLock({ $0.closed }) else { finish(nil); return }
      if painting == 0, let last, last.width == width, last.height == height,
         now - last.time < 1, last.commands == commands { finish(last.reply); return }
      painting += 1
      send(UInt32(width), UInt32(height), commands, expected: 16, timeout: last == nil ? 2.5 : 0.6) { [self] data in
        painting -= 1
        guard data.count == 16, data.withUnsafeBytes({ $0.loadUnaligned(as: UInt64.self) != 0 &&
          $0.loadUnaligned(fromByteOffset: 8, as: UInt64.self) != 0 }) else { finish(nil); return }
        last = (width, height, commands, data, now)
        finish(data)
      }
    }
  }
}

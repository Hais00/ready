// SPDX-License-Identifier: GPL-3.0-only
import Darwin
import Foundation

/// What a macOS game has of an external card, for as long as it runs. With a `title`
/// (NativeInProcess), the standard route, the renderer is in the game, and the owner lets that one
/// process in. Without one the renderer is a process of its own, and the game's only connection to
/// it is an inherited, anonymous descriptor: it never sees the service address, joins an owner or
/// opens PCI.
final class ReadyNativeGPUChannel {
  struct Card: Equatable {
    let registry: UInt64
    let vendor: UInt32
    let device: UInt32
  }

  enum Output: Equatable {
    case framebuffer, display
    case pyrowave(rate: UInt32, chroma: UInt32, hz: UInt32)

    var capability: UInt32 {
      switch self {
      case .framebuffer: return 1
      case .display: return 3
      case .pyrowave: return 5
      }
    }

    var environment: [String: String] {
      switch self {
      case .framebuffer: return [:]
      case .display: return ["READY_NATIVE_GPU_DISPLAY": "1"]
      case .pyrowave(let rate, let chroma, let hz):
        return ["READY_NATIVE_GPU_PYROWAVE": "1", "READY_NATIVE_GPU_RATE": String(rate),
                "READY_NATIVE_GPU_CHROMA": String(chroma), "READY_NATIVE_GPU_HZ": String(hz)]
      }
    }
  }

  /// Only the renderer receives these paths, in its own process or in the game's. The owner
  /// uses neither its stream counters nor its shader cache directories.
  struct RendererFiles {
    let telemetry: String?
    let pipeline: String?
    let linux: String?
    static let empty = RendererFiles(telemetry: nil, pipeline: nil, linux: nil)

    private init(telemetry: String?, pipeline: String?, linux: String?) {
      self.telemetry = telemetry
      self.pipeline = pipeline
      self.linux = linux
    }

    static func prepare(card: Card, gameKey: String, root: URL, session: URL, telemetry: String?) -> Self {
      // The registry ID can change after a reconnect. A different GPU model
      // or translator revision must not reuse a compiled pipeline.
      let model = String(format: "%04x-%04x-b708b83f", card.vendor, card.device)
      func cache(_ kind: String) -> String? {
        for base in [root, session] {
          if let directory = privateDirectory(base, ["Caches", kind, gameKey, model]) { return directory }
        }
        return nil
      }
      return RendererFiles(telemetry: telemetry, pipeline: cache("NativeGPU"), linux: card.vendor == 0x10de ? cache("Linux") : nil)
    }

    // Create one component at a time, retaining the parent descriptor
    // through mkdirat/openat. No shared cache, symlink or colon-separated
    // path list supplied by a title can grant the Linux runtime a host tree.
    static func privateDirectory(_ base: URL, _ components: [String]) -> String? {
      guard base.isFileURL, base.path.hasPrefix("/"), !base.path.contains(":"),
            base.resolvingSymlinksInPath().path == base.path,
            (try? base.resourceValues(forKeys: [.volumeIsLocalKey]).volumeIsLocal) == true,
            components.allSatisfy({ !$0.isEmpty && $0 != "." && $0 != ".." &&
              !$0.contains("/") && !$0.contains(":") && !$0.utf8.contains(0) }) else { return nil }
      let flags = O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW
      var fd = open(base.path, flags)
      guard fd >= 0 else { return nil }
      defer { Darwin.close(fd) }
      var info = stat()
      guard fstat(fd, &info) == 0, info.st_uid == geteuid(), info.st_mode & 0o022 == 0 else { return nil }
      var path = base
      for part in components {
        guard mkdirat(fd, part, 0o700) == 0 || errno == EEXIST else { return nil }
        let next = openat(fd, part, flags)
        guard next >= 0 else { return nil }
        Darwin.close(fd)
        fd = next
        guard fstat(fd, &info) == 0, info.st_uid == geteuid(), info.st_mode & 0o022 == 0 else { return nil }
        path.appendPathComponent(part, isDirectory: true)
      }
      return info.st_mode & 0o077 == 0 ? path.path : nil
    }

    // An owner boot can take time. Revalidate each entry just before joining.
    fileprivate static func checked(_ path: String?, type: mode_t) -> String? {
      guard let path, path.hasPrefix("/") else { return nil }
      var info = stat()
      guard lstat(path, &info) == 0, info.st_mode & S_IFMT == type, info.st_uid == geteuid(),
            info.st_mode & 0o077 == 0, type != S_IFREG || info.st_nlink == 1 else { return nil }
      let canonical = URL(fileURLWithPath: path).resolvingSymlinksInPath().path
      guard type == S_IFREG || canonical == path else { return nil }
      return canonical
    }

    func environment(for card: Card) -> [String: String] {
      var values = [String: String]()
      values["READY_TELEMETRY_FILE"] = Self.checked(telemetry, type: S_IFREG)
      values["READY_NATIVE_GPU_CACHE"] = Self.checked(pipeline, type: S_IFDIR)
      if card.vendor == 0x10de, let cache = Self.checked(linux, type: S_IFDIR) {
        values["READY_ELF_CACHE_HOME"] = cache
        values["READY_ELF_HOST_DIRS"] = cache
      } else if card.vendor == 0x1002 {
        // RADV disk workers can fail during shutdown even with a managed cache.
        values["MESA_SHADER_CACHE_DISABLE"] = "true"
      }
      return values
    }
  }

  /// In a packaged Ready these paths are relative to the same Contents as
  /// ReadyEngine. Never take an executable or service address from the game.
  struct Binaries {
    let engine: URL
    let proxy: URL
    let helper: URL

    init(contents: URL) throws {
      let root = contents.resolvingSymlinksInPath()
      engine = root.appendingPathComponent("MacOS/ReadyEngine")
      proxy = root.appendingPathComponent("Helpers/ReadyGPUOwner")
      helper = root.appendingPathComponent("MacOS/ReadyNativeGPU")
      for file in [engine, proxy, helper] {
        var info = stat()
        guard file.resolvingSymlinksInPath().path == file.path, lstat(file.path, &info) == 0,
              info.st_mode & S_IFMT == S_IFREG, info.st_uid == geteuid() || info.st_uid == 0,
              info.st_mode & 0o022 == 0, access(file.path, X_OK) == 0 else { throw Failure.component }
      }
    }
  }

  enum Failure: Error { case component, owner, channel, timeout, invalidReply, unsupported, lost }

  /// Presentation settings of the renderer, wherever it runs (PresentationSettings).
  static let policyNames = ["READY_PRESENT_MODE", "READY_SWAPCHAIN_IMAGES", "READY_RENDER_QUEUE",
                            "READY_FRAMES_IN_FLIGHT", "READY_PRESENT_ASYNC"]

  let card: Card
  let output: Output
  let title: NativeInProcess.Title?
  private let files: RendererFiles
  var display: Bool { output == .display }
  private let proxy = Process()
  private var dedicated: Process?
  private var directory: URL?
  private let life = Pipe()
  private let report = Pipe()
  private(set) var endpoint: FileHandle?
  private(set) var capabilities: UInt32 = 0
  private let door = DoorReport()
  private let host = Pipe()
  private(set) var titleEnvironment = [String: String]()
  private(set) var titlePID: pid_t?
  /// The session host started the title, whether or not the owner let it in.
  private(set) var titleStarted = false
  /// A title that has ended takes its proxy with it. That is no loss of the card. The end of the
  /// proxy can be known before its last words are read, and only they say which of the two it was.
  var running: Bool { (proxy.isRunning || !door.lost) && (dedicated?.isRunning ?? true) }
  /// What the session host gets as standard output, and gives to nobody: the renderer's end of
  /// the pair, or the pipe on which it says the title's number.
  var hostOutput: FileHandle? { title == nil ? endpoint : host.fileHandleForWriting }

  /// Called on main. Keep the parent end of the pair idle while the game
  /// runs, so a normal game exit cannot look like premature service loss.
  var onLoss: (() -> Void)?

  private init(card: Card, output: Output, files: RendererFiles, title: NativeInProcess.Title?) {
    self.card = card
    self.output = output
    self.files = files
    self.title = title
  }

  /// The session preparation worker owns creation and teardown. A failed
  /// attempt also waits for its own owner to release the card before returning.
  static func connect(card: Card, resident: String?, binaries: Binaries, output: Output = .framebuffer,
                      policy: [String: String] = [:], files: RendererFiles = .empty, title: NativeInProcess.Title? = nil,
                      check: () throws -> Void) throws -> ReadyNativeGPUChannel {
    guard output != .display || resident != nil, card.registry != 0, card.device != 0, card.vendor == 0x1002 || card.vendor == 0x10de
    else { throw Failure.unsupported }
    let channel = ReadyNativeGPUChannel(card: card, output: output, files: files, title: title)
    do {
      try check()
      let address = try resident ?? channel.startOwner(binaries.engine, check: check)
      try check()
      if let title {
        do { try channel.openDoor(binaries, address: address, title: title, policy: policy, check: check) }
        catch let error as Failure { throw NativeInProcess.Failure.door("\(error)") }
      }
      else { try channel.join(binaries, address: address, policy: policy, check: check) }
      try check()
      guard channel.running else { throw Failure.lost }
      return channel
    } catch {
      // An owner that did not give the card back in order is what went wrong, whatever came first.
      if let status = channel.stop()["ownerExit"] as? Int32, status != 0, error is NativeInProcess.Failure { throw Failure.owner }
      throw error
    }
  }

  /// Opt-in diagnostic: a private telemetry map, made by whoever started Ready,
  /// where the dedicated owner publishes its card's sensors. The proxy keeps its own.
  static func ownerDiagnostics(_ source: [String: String]) -> [String: String] {
    var values = [String: String]()
    values["READY_TELEMETRY_FILE"] = RendererFiles.checked(source["READY_NATIVE_SENSORS_FILE"], type: S_IFREG)
    return values
  }

  private func launch(_ process: Process, executable: URL, arguments: [String], policy: [String: String] = [:]) throws {
    process.executableURL = executable
    process.arguments = arguments
    var environment = [
      "HOME": NSHomeDirectory(), "PATH": "/usr/bin:/bin", "TMPDIR": NSTemporaryDirectory(),
      "READY_SHARED_QUIET": "1", "READY_LINUX_GPU_VENDOR": card.vendor == 0x1002 ? "amd" : "nvidia",
      "READY_LINUX_GPU_PCI_ID": String(card.registry)
    ]
    if process === proxy {
      if title == nil { environment.merge(rendererEnvironment(policy)) { _, value in value } }
    } else {
      environment.merge(Self.ownerDiagnostics(ProcessInfo.processInfo.environment)) { _, value in value }
    }
    process.environment = environment
    let speaks = process === proxy
    process.terminationHandler = { [weak self] _ in
      if speaks { self?.door.settle() } // its last words may still be in the pipe
      DispatchQueue.main.async { [weak self] in
        guard let self, title == nil || !running else { return }
        onLoss?()
      }
    }
    try process.run()
  }

  /// What the renderer reads, in its own process or in the title's.
  private func rendererEnvironment(_ policy: [String: String]) -> [String: String] {
    var environment = files.environment(for: card)
    environment.merge(output.environment) { _, value in value }
    environment["READY_NATIVE_PROFILE_DIR"] = ProcessInfo.processInfo.environment["READY_NATIVE_PROFILE_DIR"]
    if !display { for key in Self.policyNames { environment[key] = policy[key] } }
    return environment
  }

  private func startOwner(_ engine: URL, check: () throws -> Void) throws -> String {
    // sockaddr_un has room for only 104 bytes, including names created by the owner.
    var pattern = Array("/private/tmp/ready-native.XXXXXX".utf8CString)
    guard let path = pattern.withUnsafeMutableBufferPointer({ mkdtemp($0.baseAddress!).map { String(cString: $0) } })
    else { throw Failure.owner }
    directory = URL(fileURLWithPath: path, isDirectory: true)
    let socket = path + "/gpu.sock"
    let owner = Process()
    owner.standardInput = life
    owner.standardOutput = report
    guard fcntl(life.fileHandleForWriting.fileDescriptor, F_SETFD, FD_CLOEXEC) == 0 else { throw Failure.owner }
    try launch(owner, executable: engine, arguments: ["--gpu-service", socket])
    dedicated = owner
    let input = report.fileHandleForReading
    var pending = Data()
    let deadline = DispatchTime.now() + 90
    while owner.isRunning {
      pending.append(try Self.read(input, upTo: 4096, deadline: deadline, check: check))
      while let end = pending.firstIndex(of: 10) {
        if pending[..<end].elementsEqual("RK_SERVICE ready".utf8) {
          input.readabilityHandler = { file in
            if file.availableData.isEmpty { file.readabilityHandler = nil }
          }
          return socket
        }
        pending.removeSubrange(...end)
      }
      guard pending.count <= 65536 else { throw Failure.owner }
    }
    throw Failure.owner
  }

  private func join(_ binaries: Binaries, address: String, policy: [String: String], check: () throws -> Void) throws {
    var pair = [Int32](repeating: -1, count: 2)
    guard socketpair(AF_UNIX, SOCK_STREAM, 0, &pair) == 0 else { throw Failure.channel }
    let local = FileHandle(fileDescriptor: pair[0], closeOnDealloc: true)
    let peer = FileHandle(fileDescriptor: pair[1], closeOnDealloc: true)
    endpoint = local
    defer { try? peer.close() }
    guard pair.allSatisfy({ fcntl($0, F_SETFD, FD_CLOEXEC) == 0 }) else { throw Failure.channel }
    proxy.standardInput = peer
    proxy.standardOutput = peer
    try launch(proxy, executable: binaries.proxy, arguments: ["--join", address, "game", binaries.helper.path], policy: policy)
    try peer.close()

    // RNG1 hello is the only data the launcher ever consumes. On success
    // the next byte belongs to the guest, even under fragmented delivery.
    let deadline = DispatchTime.now() + 45
    var reply = Data()
    while reply.count < 24 {
      guard running else { throw Failure.lost }
      reply.append(try Self.read(local, upTo: 24 - reply.count, deadline: deadline, check: check))
    }
    capabilities = try Self.validate(reply, card: card)
    guard capabilities & 7 == output.capability else { throw Failure.unsupported }
  }

  // MARK: A title that has the renderer in its own process

  /// What the proxy says, one line at a time (Engine/Backend/SharedLKL/Join.h).
  private final class DoorReport {
    private let changed = NSCondition()
    private var line = Data(), open = false
    private var said = [String: String]()

    func listen(_ file: FileHandle) {
      open = true
      file.readabilityHandler = { [weak self] file in
        let data = file.availableData
        if data.isEmpty { file.readabilityHandler = nil }
        self?.receive(data)
      }
    }

    private func receive(_ data: Data) {
      changed.lock()
      defer { changed.broadcast(); changed.unlock() }
      if data.isEmpty { open = false }
      line.append(data)
      while let end = line.firstIndex(of: 10) {
        let words = String(decoding: line[line.startIndex..<end], as: UTF8.self)
        line.removeSubrange(line.startIndex...end)
        guard words.hasPrefix("RK_TITLE "), let equal = words.firstIndex(of: "=") else { continue }
        NativeInProcess.log(String(words.dropFirst(9)))
        let key = String(words[words.index(words.startIndex, offsetBy: 9)..<equal])
        if said[key] == nil { said[key] = String(words[words.index(after: equal)...]) }
      }
      if line.count > 4096 { line.removeAll() }
    }

    subscript(key: String) -> String? { changed.lock(); defer { changed.unlock() }; return said[key] }
    /// The proxy has nothing more to say.
    var closed: Bool { changed.lock(); defer { changed.unlock() }; return !open }
    /// And did not say that the title had ended.
    var lost: Bool { changed.lock(); defer { changed.unlock() }; return !open && said["ended"] == nil }

    func pause() {
      changed.lock()
      _ = changed.wait(until: Date(timeIntervalSinceNow: 0.1))
      changed.unlock()
    }

    /// The proxy is gone. A pipe that somebody else kept open does not hide that for ever.
    func settle() {
      let limit = Date(timeIntervalSinceNow: 2)
      changed.lock()
      while open, changed.wait(until: limit) {}
      open = false
      changed.unlock()
    }
  }

  private func openDoor(_ binaries: Binaries, address: String, title: NativeInProcess.Title, policy: [String: String],
                        check: () throws -> Void) throws {
    guard let owner = NativeInProcess.canonical(binaries.proxy) else { throw Failure.component }
    let output = Pipe()
    proxy.standardInput = FileHandle.nullDevice
    proxy.standardOutput = output
    door.listen(output.fileHandleForReading)
    do {
      try launch(proxy, executable: owner, arguments: ["--join", address, "title", title.code.executable, title.code.cdhash])
    } catch {
      output.fileHandleForReading.readabilityHandler = nil
      throw error
    }
    let deadline = DispatchTime.now() + 45
    while door["door"] == nil {
      try check()
      let gone = !running || door.closed // asked first: then its last words are there
      if let reason = door["refused"] { throw NativeInProcess.Failure.refused(Int32(reason) ?? 0) }
      guard !gone else { throw Failure.lost }
      guard DispatchTime.now() < deadline else { throw Failure.timeout }
      door.pause()
    }
    capabilities = self.output.capability
    titleEnvironment = rendererEnvironment(policy).merging([
      "READY_NATIVE_LOCAL": "1", "READY_NATIVE_LOCAL_LIBRARY": title.library.path,
      "READY_SHARED_DOOR": door["door"] ?? "", "READY_SHARED_OWNER": owner.path,
      "READY_SHARED_GPU": String(format: "%04x:%04x", card.vendor, card.device),
      "READY_SHARED_ROLE": "game", "READY_SHARED_QUIET": "1", "READY_LINUX_GPU_PCI_ID": String(card.registry),
    ]) { _, value in value }
    titleEnvironment.merge(title.driver.environment) { _, value in value }
    titleEnvironment["READY_ELF_AOT_MANIFEST"] = title.manifest?.path
  }

  /// The owner knows the title's code, Ready knows its number: the process that was let in has to
  /// be the one that the session host started. Called on the session's worker right after the
  /// session host was started. The session has not begun before this returns. Nil: the title or the
  /// session host ended before it came to the door, and its exit says why.
  func confirmTitle(supervisor: () -> Bool, limit: TimeInterval = 190, check: () throws -> Void) throws -> pid_t? {
    try? host.fileHandleForWriting.close() // the session host has its own: the end of this pipe is its end
    var started: pid_t?
    var pending = Data(), listening = true
    let deadline = DispatchTime.now() + limit
    var over: DispatchTime?
    while true {
      try check()
      // Asked before the pipes are read: what was said before the end is there.
      let gone = !running
      if !supervisor(), over == nil { over = .now() }
      if listening, started == nil {
        var event = pollfd(fd: host.fileHandleForReading.fileDescriptor, events: Int16(POLLIN), revents: 0)
        if poll(&event, 1, 0) > 0 {
          let data = host.fileHandleForReading.availableData
          listening = !data.isEmpty
          pending.append(data)
          if let end = pending.firstIndex(of: 10) {
            let text = String(decoding: pending[..<end], as: UTF8.self)
            started = text.hasPrefix("READY_TITLE pid=") ? pid_t(text.dropFirst(16)) : nil
            titleStarted = started != nil
            listening = false
          }
        }
      }
      if let admitted = door["admitted"].flatMap({ pid_t($0) }), let started {
        guard admitted == started else {
          revoke()
          throw NativeInProcess.Failure.otherProcess(admitted: admitted, started: started)
        }
        titlePID = started
        return started
      }
      if let reason = door["refused"] { throw NativeInProcess.Failure.refused(Int32(reason) ?? 0) }
      // The owner may still be about to say that it had let the title in.
      if let over, started == nil || DispatchTime.now() > over + 1 { return nil }
      guard !gone else { throw Failure.lost }
      guard DispatchTime.now() < deadline else { throw Failure.timeout }
      door.pause()
    }
  }

  /// Without its proxy the owner ends whoever it let in and takes the card's memory back.
  private func revoke() {
    if proxy.isRunning { _ = kill(proxy.processIdentifier, SIGKILL) }
  }

  static func validate(_ reply: Data, card: Card) throws -> UInt32 {
    guard reply.count == 24 else { throw Failure.invalidReply }
    let words = reply.withUnsafeBytes { bytes in
      (0..<6).map { UInt32(littleEndian: bytes.loadUnaligned(fromByteOffset: $0 * 4, as: UInt32.self)) }
    }
    guard words[0] == 0x31474e52, words[1] == 1 else { throw Failure.invalidReply }
    guard words[2] == 0, words[3] == card.vendor, words[4] == card.device, words[5] & 1 != 0
    else { throw Failure.unsupported }
    return words[5]
  }

  private static func read(_ file: FileHandle, upTo: Int, deadline: DispatchTime,
                           check: () throws -> Void) throws -> Data {
    var event = pollfd(fd: file.fileDescriptor, events: Int16(POLLIN), revents: 0)
    while DispatchTime.now() < deadline {
      try check()
      let result = poll(&event, 1, 100)
      if result == 0 || (result < 0 && errno == EINTR) { continue }
      guard result > 0 else { throw Failure.channel }
      var data = Data(count: upTo)
      let count = data.withUnsafeMutableBytes { Darwin.read(event.fd, $0.baseAddress, upTo) }
      if count < 0 && (errno == EINTR || errno == EAGAIN) { continue }
      guard count > 0 else { throw Failure.lost }
      data.count = count
      return data
    }
    throw Failure.timeout
  }

  /// Called off main only after keeper exit or an aborted admission. Closing
  /// the proxy before the owner gives the latter a chance to prove release.
  /// Never signal or retire a resident service on behalf of a game.
  func stop() -> [String: Any] {
    var result: [String: Any] = [
      "vendor": card.vendor, "device": card.device, "registry": card.registry,
      "capabilities": capabilities, "dedicated": dedicated != nil, "display": display
    ]
    if let endpoint {
      _ = shutdown(endpoint.fileDescriptor, SHUT_RDWR)
      try? endpoint.close()
      self.endpoint = nil
    }
    if proxy.processIdentifier > 0 {
      let deadline = DispatchTime.now() + 3
      // Nobody can come to a door that is no longer wanted.
      if title != nil, titlePID == nil { revoke() }
      while proxy.isRunning && DispatchTime.now() < deadline { usleep(20_000) }
      // A signal for the proxy would go on to the title.
      if proxy.isRunning { if title == nil { proxy.terminate() } else { revoke() } }
      proxy.waitUntilExit()
      door.settle()
      result["clientExit"] = proxy.terminationStatus
    }
    if let dedicated {
      try? life.fileHandleForWriting.close()
      dedicated.waitUntilExit()
      report.fileHandleForReading.readabilityHandler = nil
      result["ownerExit"] = dedicated.terminationStatus
    }
    if let titlePID { result["titlePID"] = titlePID }
    if let directory { try? FileManager.default.removeItem(at: directory) }
    return result
  }
}

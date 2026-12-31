// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import LauncherCore
import ReadyInput
import ReadySystemSensors

/// Ready's side of the helper's pad capture (ready_input_usb.h): with exclusive access
/// a DualSense or DualShock 4 on USB is held whole by the root helper, which polls it
/// at 1000 Hz. The controller service calls these from its control thread and may
/// wait; every answer is bounded by a timeout, and what fails becomes the reason the
/// launcher shows for a pad seized through HID instead.
///
/// One connection for every pad: the helper lets go of a connection's pads when it
/// goes away, and keeps the order of its messages (a release before the next capture).
final class ControllerUSBCapture: @unchecked Sendable {
  static let shared = ControllerUSBCapture()

  private let lock = NSLock()
  private var connection: NSXPCConnection?
  private var verified = false

  /// The callbacks for ready_input_service_start_with. This object never goes away.
  var provider: ready_usb_provider {
    var provider = ready_usb_provider()
    provider.context = Unmanaged.passUnretained(self).toOpaque()
    provider.capture = { context, location, memory, wakeRead, wakeWrite, reason, reasonSize in
      guard let context, let memory, let wakeRead, let wakeWrite else { return false }
      switch Unmanaged<ControllerUSBCapture>.fromOpaque(context).takeUnretainedValue().capture(location) {
      case .success(let descriptors):
        (memory.pointee, wakeRead.pointee, wakeWrite.pointee) = descriptors
        return true
      case .failure(let failure):
        if let reason, reasonSize > 0 { _ = strlcpy(reason, failure.text, reasonSize) }
        return false
      }
    }
    provider.release = { context, location in
      guard let context else { return }
      Unmanaged<ControllerUSBCapture>.fromOpaque(context).takeUnretainedValue().release(location)
    }
    provider.control = { context, location, setup, data, size, input, inputSize in
      guard let context, let setup else { return -1 }
      var request = Data(UnsafeBufferPointer(start: setup, count: 8))
      if let data, size > 0 { request.append(data, count: size) }
      guard let reply = Unmanaged<ControllerUSBCapture>.fromOpaque(context).takeUnretainedValue().control(location, request)
      else { return -1 }
      let count = min(reply.count, inputSize)
      if count > 0, let input { reply.copyBytes(to: input, count: count) }
      return count
    }
    return provider
  }

  struct Failure: Error { let text: String }

  /// The shared memory and the two wake pipes, as descriptors the service now owns.
  func capture(_ location: UInt32) -> Result<(Int32, Int32, Int32), Failure> {
    switch SystemSensorsProvider.helperState {
    case .enabled: break
    case .requiresApproval:
      return .failure(Failure(text: loc("L’helper di Ready aspetta l’approvazione in Impostazioni di Sistema › Generali › Elementi di login.")))
    case .notInstalled:
      return .failure(Failure(text: loc("L’helper di Ready non è installato (Prestazioni › Installa helper).")))
    case .unavailable(let why):
      return .failure(Failure(text: loc("L’helper di Ready non è disponibile: %1$@.", "\(why)")))
    }
    if let problem = verify() { return .failure(Failure(text: problem)) }
    let answer = Once<Result<(Int32, Int32, Int32), Failure>>()
    let sent = send(answer, failure: .failure(Failure(text: loc("L’helper di Ready non risponde.")))) { proxy in
      proxy.capturePad(location) { memory, wakeRead, wakeWrite, error in
        guard let memory, let wakeRead, let wakeWrite, error == nil else {
          answer.put(.failure(Failure(text: loc("L’helper di Ready non ha preso il controller: %1$@.", error ?? loc("nessuna risposta"))))) { _ in }
          return
        }
        let descriptors = (dup(memory.fileDescriptor), dup(wakeRead.fileDescriptor), dup(wakeWrite.fileDescriptor))
        guard descriptors.0 >= 0, descriptors.1 >= 0, descriptors.2 >= 0 else {
          [descriptors.0, descriptors.1, descriptors.2].filter { $0 >= 0 }.forEach { close($0) }
          answer.put(.failure(Failure(text: loc("Ready non ha potuto tenere i descrittori dell’helper.")))) { _ in }
          self.release(location)
          return
        }
        // Too late: the service has gone on without it.
        answer.put(.success(descriptors)) { _ in
          [descriptors.0, descriptors.1, descriptors.2].forEach { close($0) }
          self.release(location)
        }
      }
    }
    guard sent else { return .failure(Failure(text: loc("L’helper di Ready non risponde."))) }
    return answer.wait(seconds: 6) ?? .failure(Failure(text: loc("L’helper di Ready non ha risposto in tempo.")))
  }

  /// Without a connection there is nothing to give back: the helper let go when it went away.
  func release(_ location: UInt32) {
    lock.lock()
    let current = connection
    lock.unlock()
    guard let current else { return }
    let proxy = current.remoteObjectProxyWithErrorHandler { _ in } as? ReadySensorsHelperProtocol
    proxy?.releasePad(location) { _ in }
  }

  /// One control transfer: IN data, or nil.
  func control(_ location: UInt32, _ request: Data) -> Data? {
    let answer = Once<Data?>()
    guard send(answer, failure: nil, { proxy in
      proxy.padControl(location, request: request) { data, error in answer.put(error == nil ? data : nil) { _ in } }
    }) else { return nil }
    return answer.wait(seconds: 2) ?? nil
  }

  // MARK: Connection

  private func current() -> NSXPCConnection {
    lock.lock()
    defer { lock.unlock() }
    if let connection { return connection }
    let service = ReadySensorsHelperService.self
    let made = NSXPCConnection(machServiceName: service.machServiceName, options: .privileged)
    made.remoteObjectInterface = NSXPCInterface(with: ReadySensorsHelperProtocol.self)
    if let team = service.ownTeamIdentifier() {
      made.setCodeSigningRequirement(service.requirement(identifier: service.helperIdentifier, team: team))
    }
    // The helper restarted or went away: it let go of the pads (the service sees it in
    // their shared memory), and the next capture starts afresh.
    made.invalidationHandler = { [weak self, weak made] in self?.forget(made) }
    made.interruptionHandler = { [weak self, weak made] in
      self?.forget(made)
      made?.invalidate()
    }
    made.resume()
    connection = made
    verified = false
    return made
  }

  private func forget(_ dead: NSXPCConnection?) {
    lock.lock()
    if connection === dead { connection = nil; verified = false }
    lock.unlock()
  }

  /// An older helper does not know these calls.
  private func verify() -> String? {
    let made = current()
    lock.lock()
    let known = verified
    lock.unlock()
    if known { return nil }
    let answer = Once<String?>()
    guard send(answer, failure: nil, { proxy in proxy.version { answer.put($0) { _ in } } }) else {
      return loc("L’helper di Ready non risponde.")
    }
    guard let version = answer.wait(seconds: 3) ?? nil else { return loc("L’helper di Ready non risponde.") }
    guard version == ReadySensorsHelperService.version else {
      return loc("L’helper di Ready è della versione %1$@, serve la %2$@: reinstallalo da Prestazioni.", "\(version)", "\(ReadySensorsHelperService.version)")
    }
    lock.lock()
    if connection === made { verified = true }
    lock.unlock()
    return nil
  }

  /// Sends one message; a failure to deliver it answers FAILURE.
  private func send<T>(_ answer: Once<T>, failure: T, _ body: (ReadySensorsHelperProtocol) -> Void) -> Bool {
    let made = current()
    guard let proxy = made.remoteObjectProxyWithErrorHandler({ [weak self, weak made] _ in
      answer.put(failure) { _ in }
      self?.forget(made)
    }) as? ReadySensorsHelperProtocol else { return false }
    body(proxy)
    return true
  }
}

/// One answer, waited for with a limit. An answer that comes after the waiter gave up
/// goes to its `late` handler instead.
private final class Once<T>: @unchecked Sendable {
  private let lock = NSLock()
  private let semaphore = DispatchSemaphore(value: 0)
  private var value: T?
  private var answered = false, expired = false

  func put(_ answer: T, late: (T) -> Void) {
    lock.lock()
    if answered || expired {
      let wasExpired = expired && !answered
      lock.unlock()
      if wasExpired { late(answer) }
      return
    }
    answered = true
    value = answer
    lock.unlock()
    semaphore.signal()
  }

  func wait(seconds: Double) -> T? {
    if semaphore.wait(timeout: .now() + seconds) == .timedOut {
      lock.lock()
      defer { lock.unlock() }
      if answered { return value }
      expired = true
      return nil
    }
    lock.lock()
    defer { lock.unlock() }
    return value
  }
}

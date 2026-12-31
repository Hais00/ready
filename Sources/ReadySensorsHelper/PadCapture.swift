// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import IOKit
import IOUSBHost
import ReadyPadRing

/// Exclusive USB capture of a Sony pad for Ready (as root, no entitlement): the whole
/// IOUSBHostDevice is taken with DeviceCapture, so macOS's HID and audio drivers let go;
/// the HID interface's interrupt IN endpoint is polled every 1 ms into the input ring of
/// a shared memory, output reports from Ready go out on the interrupt OUT endpoint.
/// Destroying the device resets the pad and gives it back to macOS.
///
/// Queues: `io` (user interactive) runs every IOUSBHostInterface completion, the output
/// drain and `end`; `control` runs setup, control transfers, clearStall and the teardown;
/// `notifications` is the IOUSBHostDevice's queue (termination). No IOUSBHost object is
/// destroyed or made to abort from its own queue.
@available(macOS 15, *)
final class PadCapture: @unchecked Sendable {
  enum End {
    case released, gone, failed(Int32)
  }

  let locationID: UInt32
  private let io: DispatchQueue
  private let control: DispatchQueue
  private let notifications: DispatchQueue
  private var device: IOUSBHostDevice?
  private var interface: IOUSBHostInterface?
  private var inPipe: IOUSBHostPipe?
  private var outPipe: IOUSBHostPipe?
  private var hid: PadHIDInterface?
  private var memory: PadSharedMemory?
  private var outputReader: PadOutputReader?
  private var wakeReady: Int32 = -1           // helper -> Ready, write end (nonblocking)
  private var wakeHelper: DispatchSourceRead?  // Ready -> helper, read end
  private var wakeHelperResumed = false
  private var idleOutputs: [PadOutputTransfer] = []
  private let outputScratch = NSMutableData(length: Int(READY_PAD_REPORT_MAX))!
  private var readErrors = 0
  private var receivedInput = false
  private var running = false                 // only on `io`: set up, I/O started
  private var goneEarly = false               // only on `io`: terminated during setup
  private var ended = false                   // only on `io`
  private var onEnd: ((PadCapture) -> Void)?   // runs on `control`

  private static let inputReads = 4
  private static let outputBuffers = 4

  private init(locationID: UInt32, onEnd: @escaping (PadCapture) -> Void) {
    self.locationID = locationID
    self.onEnd = onEnd
    io = DispatchQueue(label: "app.ready.sensors.pad.io", qos: .userInteractive)
    control = DispatchQueue(label: "app.ready.sensors.pad.control", qos: .userInitiated)
    notifications = DispatchQueue(label: "app.ready.sensors.pad.device", qos: .userInitiated)
  }

  /// The ends Ready gets: the shared memory, the pipe it reads to wake, the pipe it
  /// writes to wake the helper. The caller sends them and closes them.
  struct Handles {
    let memory: Int32
    let readyWakes: Int32
    let helperWakes: Int32
  }

  /// Captures the pad at this locationID. Blocks for up to about 3 s (interfaces come
  /// back after SET_CONFIGURATION). Once it returned, `onEnd` runs once, on another
  /// queue, after the device is given back; never when it throws.
  static func open(
    locationID: UInt32, onEnd: @escaping (PadCapture) -> Void
  ) throws -> (PadCapture, Handles) {
    let capture = PadCapture(locationID: locationID, onEnd: onEnd)
    let handles: Handles
    do {
      handles = try capture.control.sync { try capture.start() }
    } catch {
      capture.control.sync {
        capture.onEnd = nil
        capture.teardown()
      }
      throw error
    }
    let started = capture.io.sync { () -> Bool in
      if capture.goneEarly { return false }
      capture.running = true
      capture.startIO()
      return true
    }
    if !started {
      [handles.memory, handles.readyWakes, handles.helperWakes].forEach { close($0) }
      capture.control.sync {
        capture.onEnd = nil
        capture.teardown()
      }
      throw PadCaptureError("the pad went away")
    }
    return (capture, handles)
  }

  // MARK: Setup (on `control`)

  private func start() throws -> Handles {
    let service = try Self.findDevice(locationID: locationID)
    defer { IOObjectRelease(service) }
    guard let vendor = Self.number(service, "idVendor").flatMap(UInt16.init(exactly:)),
      let product = Self.number(service, "idProduct").flatMap(UInt16.init(exactly:)),
      PadCapturePolicy.capturable(vendor: vendor, product: product)
    else { throw PadCaptureError("not a capturable Sony pad") }
    guard let speed = PadCapturePolicy.speed(registry: Self.number(service, "USBSpeed"), product: product)
    else { throw PadCaptureError("unsupported USB speed") }

    let device: IOUSBHostDevice
    do {
      device = try IOUSBHostDevice(
        __ioService: service, options: [.deviceCapture], queue: notifications,
        interestHandler: { [weak self] _, message, _ in
          guard message == 0xe000_0010, let self else { return }  // kIOMessageServiceIsTerminated
          self.io.async {
            if self.running { self.end(.gone) } else { self.goneEarly = true }
          }
        })
    } catch { throw PadCaptureError.io("device capture", Self.status(error)) }
    self.device = device
    // The same check on the descriptor of the device now held.
    guard let descriptor = device.deviceDescriptor?.pointee,
      UInt16(littleEndian: descriptor.idVendor) == vendor, UInt16(littleEndian: descriptor.idProduct) == product
    else { throw PadCaptureError("device descriptor does not match") }

    let configuration = try device.configurationDescriptor(with: 0)
    let total = min(Int(UInt16(littleEndian: configuration.pointee.wTotalLength)), PadDescriptorParser.maxConfigurationLength)
    let bytes = Array(UnsafeRawBufferPointer(start: UnsafeRawPointer(configuration), count: total))
    guard let hid = PadDescriptorParser.hidInterface(configuration: bytes) else {
      throw PadCaptureError("no HID interface with an interrupt IN endpoint")
    }
    self.hid = hid
    do {
      try device.__configure(withValue: Int(configuration.pointee.bConfigurationValue), matchInterfaces: false)
    } catch { throw PadCaptureError.io("configure", Self.status(error)) }

    let interface = try openInterface(device: device, number: hid.interfaceNumber)
    self.interface = interface
    let inPipe: IOUSBHostPipe
    do { inPipe = try interface.copyPipe(withAddress: Int(hid.inEndpoint)) } catch {
      throw PadCaptureError.io("IN pipe", Self.status(error))
    }
    self.inPipe = inPipe
    // Before any read is queued: AdjustPipe aborts pending I/O.
    var descriptors = inPipe.originalDescriptors.pointee
    let original = descriptors.descriptor.bInterval
    let target = PadCapturePolicy.fastInterval(original: original, speed: speed)
    var interval = original
    if target != original {
      descriptors.descriptor.bInterval = target
      do {
        try inPipe.adjust(with: &descriptors)
        interval = target
      } catch {
        NSLog("ReadySensorsHelper: pad %08x AdjustPipe bInterval %u -> %u failed: %@", locationID, original, target, "\(error)")
      }
    }
    if hid.outEndpoint != 0 {
      do { outPipe = try interface.copyPipe(withAddress: Int(hid.outEndpoint)) } catch {
        throw PadCaptureError.io("OUT pipe", Self.status(error))
      }
      for _ in 0..<Self.outputBuffers {
        idleOutputs.append(PadOutputTransfer())
      }
    }

    // The shared memory and the two pipes.
    let memoryFD = try PadSharedMemory.create()
    var handed: [Int32] = [memoryFD]
    var ok = false
    defer { if !ok { handed.forEach { close($0) } } }
    let memory = try PadSharedMemory(fd: memoryFD)
    memory.fill(PadSharedHeader(
      vendor: vendor, product: product, interfaceNumber: hid.interfaceNumber,
      inEndpoint: hid.inEndpoint, outEndpoint: hid.outEndpoint,
      originalInterval: original, interval: interval, speed: speed))
    self.memory = memory
    outputReader = PadOutputReader(ring: memory.base + PadSharedLayout.output)

    var toReady: [Int32] = [-1, -1], toHelper: [Int32] = [-1, -1]
    guard pipe(&toReady) == 0 else { throw PadCaptureError("pipe: \(String(cString: strerror(errno)))") }
    handed.append(toReady[0])
    wakeReady = toReady[1]
    guard pipe(&toHelper) == 0 else { throw PadCaptureError("pipe: \(String(cString: strerror(errno)))") }
    handed.append(toHelper[1])
    for fd in [toReady[0], toReady[1], toHelper[0], toHelper[1]] { _ = fcntl(fd, F_SETFD, FD_CLOEXEC) }
    // Only the helper's own ends are nonblocking; Ready's ends are other open files.
    for fd in [toReady[1], toHelper[0]] { _ = fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK) }
    _ = fcntl(toReady[1], F_SETNOSIGPIPE, 1)
    let source = DispatchSource.makeReadSource(fileDescriptor: toHelper[0], queue: io)
    let readFD = toHelper[0]
    source.setEventHandler { [weak self] in self?.helperWoken() }
    source.setCancelHandler { close(readFD) }
    wakeHelper = source
    ok = true
    return Handles(memory: memoryFD, readyWakes: toReady[0], helperWakes: toHelper[1])
  }

  private static func findDevice(locationID: UInt32) throws -> io_service_t {
    var iterator: io_iterator_t = 0
    guard IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOUSBHostDevice"), &iterator) == KERN_SUCCESS
    else { throw PadCaptureError("no USB devices") }
    defer { IOObjectRelease(iterator) }
    var found: io_service_t = 0
    while case let service = IOIteratorNext(iterator), service != 0 {
      if IOObjectConformsTo(service, "IOUSBHostDevice") != 0, number(service, "locationID") == Int(locationID) {
        if found != 0 {
          IOObjectRelease(found); IOObjectRelease(service)
          throw PadCaptureError("two USB devices at location \(String(format: "%08x", locationID))")
        }
        found = service
      } else {
        IOObjectRelease(service)
      }
    }
    guard found != 0 else { throw PadCaptureError("no USB device at location \(String(format: "%08x", locationID))") }
    return found
  }

  /// The HID interface is a child of the device in the registry once configure has
  /// recreated it, not matchable (not registered); the first open can fail while that
  /// happens (0xe00002c9), so retry every 100 ms.
  private func openInterface(device: IOUSBHostDevice, number: UInt8) throws -> IOUSBHostInterface {
    var lastError: Int32 = 0
    for attempt in 0..<30 {
      if attempt > 0 { usleep(100_000) }
      var iterator: io_iterator_t = 0
      guard IORegistryEntryGetChildIterator(device.ioService, kIOServicePlane, &iterator) == KERN_SUCCESS else { continue }
      defer { IOObjectRelease(iterator) }
      while case let child = IOIteratorNext(iterator), child != 0 {
        defer { IOObjectRelease(child) }
        guard IOObjectConformsTo(child, "IOUSBHostInterface") != 0,
          Self.number(child, "bInterfaceNumber") == Int(number) else { continue }
        do {
          return try IOUSBHostInterface(__ioService: child, options: [], queue: io, interestHandler: nil)
        } catch {
          lastError = Self.status(error)
        }
      }
    }
    throw PadCaptureError.io("HID interface \(number) open", lastError)
  }

  private static func number(_ entry: io_registry_entry_t, _ key: String) -> Int? {
    guard let value = IORegistryEntryCreateCFProperty(entry, key as CFString, kCFAllocatorDefault, 0)?
      .takeRetainedValue() as? NSNumber else { return nil }
    return value.intValue
  }

  private static func status(_ error: Error) -> Int32 {
    Int32(truncatingIfNeeded: (error as NSError).code)
  }

  // MARK: Input and output (on `io`)

  private func startIO() {
    guard !ended, let interface else { return }
    if let wakeHelper, !wakeHelperResumed {
      wakeHelperResumed = true
      wakeHelper.resume()
    }
    for _ in 0..<Self.inputReads {
      do {
        queueRead(try interface.ioData(withCapacity: Int(hid?.inMaxPacket ?? UInt16(READY_PAD_REPORT_MAX))))
      } catch {
        end(.failed(Self.status(error)))
        return
      }
    }
  }

  private func queueRead(_ buffer: NSMutableData) {
    guard !ended, let inPipe, let hid else { return }
    // ioData(withCapacity:) already has its final transfer length.
    guard buffer.length == Int(hid.inMaxPacket) else {
      end(.failed(kIOReturnBadArgument))
      return
    }
    do {
      try inPipe.enqueueIORequest(with: buffer, completionTimeout: 0) { [self] status, count in
        readDone(buffer, status, count)
      }
    } catch {
      end(.failed(Self.status(error)))
    }
  }

  private func readDone(_ buffer: NSMutableData, _ status: IOReturn, _ count: Int) {
    if ended { return }
    switch status {
    case kIOReturnSuccess:
      readErrors = 0
      if count > 0, let memory {
        if !receivedInput {
          receivedInput = true
          NSLog("ReadySensorsHelper: USB controller input active (%ld bytes)", count)
        }
        if ready_pad_ring_put(memory.inputRing, buffer.bytes, UInt32(min(count, buffer.length, Int(READY_PAD_REPORT_MAX))), mach_absolute_time()) != 0 {
          wake()
        }
      }
      queueRead(buffer)
    case kIOReturnAborted:
      // Not ended: a clearStall aborted it.
      queueRead(buffer)
    case kIOReturnNoDevice, kIOReturnNotAttached, kIOReturnOffline, kIOReturnNotResponding:
      end(.gone)
    default:
      readErrors += 1
      if readErrors > 32 { end(.failed(status)); return }
      if UInt32(bitPattern: status) == 0xe000_5000, let inPipe {  // kUSBHostReturnPipeStalled
        // Aborts the other reads: they come back with kIOReturnAborted and requeue.
        control.async { try? inPipe.clearStall() }
      }
      io.asyncAfter(deadline: .now() + .milliseconds(2)) { [self] in queueRead(buffer) }
    }
  }

  /// Ready wrote to its pipe: drain the pipe, then the output ring. EOF: Ready is gone.
  private func helperWoken() {
    guard !ended, let source = wakeHelper else { return }
    var bytes = [UInt8](repeating: 0, count: 64)
    while true {
      let count = read(Int32(source.handle), &bytes, bytes.count)
      if count > 0 { continue }
      if count == 0 { end(.released); return }
      break
    }
    drainOutput()
  }

  private func drainOutput() {
    guard !ended, let interface, let outPipe, outputReader != nil else { return }
    while let slot = idleOutputs.last {
      guard let length = outputReader!.next(into: outputScratch.mutableBytes) else { return }
      guard length > 0 else { continue }
      idleOutputs.removeLast()
      do {
        let buffer = try slot.prepare(bytes: outputScratch.bytes, length: length) {
          try interface.ioData(withCapacity: $0)
        }
        try outPipe.enqueueIORequest(with: buffer, completionTimeout: 0) { [self] status, _ in
          if ended { return }
          idleOutputs.append(slot)
          if status != kIOReturnSuccess && status != kIOReturnAborted {
            NSLog("ReadySensorsHelper: pad %08x output report failed: 0x%08x", locationID, UInt32(bitPattern: status))
          }
          drainOutput()
        }
      } catch {
        idleOutputs.append(slot)
        NSLog("ReadySensorsHelper: pad %08x output report not queued: %@", locationID, "\(error)")
        return
      }
    }
  }

  private func wake() {
    var byte: UInt8 = 1
    _ = write(wakeReady, &byte, 1)
  }

  // MARK: End

  /// Lets go of the pad from any queue.
  func release() { io.async { self.end(.released) } }

  /// Synchronous release for helper exit.
  func releaseAndWait() {
    io.sync { end(.released) }
    control.sync {}
  }

  /// On `io`: tell Ready, stop the I/O, give the device back on `control`.
  private func end(_ reason: End) {
    if ended { return }
    ended = true
    if let memory {
      switch reason {
      case .released: memory.setState(READY_PAD_RING_RELEASED, error: 0)
      case .gone: memory.setState(READY_PAD_RING_GONE, error: 0)
      case .failed(let status): memory.setState(READY_PAD_RING_FAILED, error: status)
      }
      wake()
    }
    if case .failed(let status) = reason {
      NSLog("ReadySensorsHelper: pad %08x failed: 0x%08x", locationID, UInt32(bitPattern: status))
    }
    stopHelperSource()
    control.async { [self] in
      teardown()
      onEnd?(self)
      onEnd = nil
    }
  }

  /// On `control`. destroy on the device resets the pad: macOS's drivers match it again.
  private func teardown() {
    idleOutputs.removeAll()
    interface?.destroy()
    device?.destroy()
    interface = nil; device = nil; inPipe = nil; outPipe = nil
    if wakeReady >= 0 { close(wakeReady); wakeReady = -1 }
    stopHelperSource()
    memory = nil
  }

  /// A source never resumed must be, after cancel, for its cancel handler (which closes
  /// the fd) to run and for its release not to crash.
  private func stopHelperSource() {
    guard let source = wakeHelper else { return }
    wakeHelper = nil
    source.cancel()
    if !wakeHelperResumed {
      wakeHelperResumed = true
      source.resume()
    }
  }

  // MARK: Control transfers (on `control`)

  func controlTransfer(_ request: Data, reply: @escaping (Data?, String?) -> Void) {
    control.async { [self] in
      guard let device, let hid else { reply(nil, "pad released"); return }
      do {
        let parsed = try PadControlRequest.validate([UInt8](request), interfaceNumber: hid.interfaceNumber)
        let setup = IOUSBDeviceRequest(
          bmRequestType: parsed.bmRequestType, bRequest: parsed.bRequest, wValue: parsed.wValue,
          wIndex: parsed.wIndex, wLength: parsed.wLength)
        let data = parsed.isIn ? NSMutableData(length: Int(parsed.wLength))! : NSMutableData(bytes: parsed.data, length: parsed.data.count)
        var transferred = 0
        do {
          try device.__send(setup, data: data, bytesTransferred: &transferred, completionTimeout: 1)
        } catch {
          throw PadCaptureError.io("control transfer", Self.status(error))
        }
        reply(parsed.isIn ? Data(bytes: data.bytes, count: min(transferred, Int(parsed.wLength))) : Data(), nil)
      } catch {
        reply(nil, "\(error)")
      }
    }
  }
}

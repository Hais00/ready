// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import Synchronization
import ReadyPadRing

/// struct ready_pad_shared (Sources/ReadyPadRing/include/ready_pad_ring.h) as Swift sees
/// it: the header imports as opaque (C11 atomics), so the helper addresses fields by
/// offset. Tests/ReadyPadCaptureTests checks these offsets against the C layout
/// (_Static_assert in ring_test.c, C writer -> Swift reader in pad_policy_test.swift).
enum PadSharedLayout {
  static let size = 41152               // sizeof(struct ready_pad_shared)
  static let magic = 0, version = 4, sizeField = 8, vendor = 12, product = 14
  static let interfaceNumber = 16, inEndpoint = 17, outEndpoint = 18
  static let originalInterval = 19, interval = 20, usbSpeed = 21
  static let state = 24, error = 28
  static let input = 64                 // struct ready_pad_ring, 64-byte aligned
  static let output = 64 + 20544        // input + sizeof(struct ready_pad_ring)

  // struct ready_pad_ring
  static let ringHead = 0, ringWaiting = 8, ringSlots = 64
  // struct ready_pad_slot
  static let slotSize = 80, slotSequence = 0, slotLength = 4, slotTime = 8, slotData = 16
}

/// What the helper writes into the header before Ready maps it.
struct PadSharedHeader: Equatable {
  var vendor: UInt16
  var product: UInt16
  var interfaceNumber: UInt8
  var inEndpoint: UInt8
  var outEndpoint: UInt8
  var originalInterval: UInt8
  var interval: UInt8
  var speed: PadUSBSpeed
}

/// One mapping of struct ready_pad_shared. The memory is shared with Ready: the helper
/// never trusts what it reads back from it (only the output ring, read with bounds).
final class PadSharedMemory {
  let base: UnsafeMutableRawPointer

  /// Takes an fd sized PadSharedLayout.size; closes nothing.
  init(fd: Int32) throws {
    guard let address = mmap(nil, PadSharedLayout.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0),
      address != MAP_FAILED else { throw PadCaptureError("mmap: \(String(cString: strerror(errno)))") }
    base = address
  }
  deinit { munmap(base, PadSharedLayout.size) }

  /// Before the fd leaves the helper: the header, and output.waiting = 1 for good (the
  /// helper always sleeps on its pipe, so Ready wakes it after every output report).
  func fill(_ header: PadSharedHeader) {
    store(UInt32(READY_PAD_RING_MAGIC), PadSharedLayout.magic)
    store(UInt32(READY_PAD_RING_VERSION), PadSharedLayout.version)
    store(UInt32(PadSharedLayout.size), PadSharedLayout.sizeField)
    store(header.vendor, PadSharedLayout.vendor)
    store(header.product, PadSharedLayout.product)
    store(header.interfaceNumber, PadSharedLayout.interfaceNumber)
    store(header.inEndpoint, PadSharedLayout.inEndpoint)
    store(header.outEndpoint, PadSharedLayout.outEndpoint)
    store(header.originalInterval, PadSharedLayout.originalInterval)
    store(header.interval, PadSharedLayout.interval)
    store(header.speed.rawValue, PadSharedLayout.usbSpeed)
    store(UInt32(READY_PAD_RING_HELD.rawValue), PadSharedLayout.state)
    store(Int32(0), PadSharedLayout.error)
    store(UInt32(1), PadSharedLayout.output + PadSharedLayout.ringWaiting)
  }

  private func store<T>(_ value: T, _ offset: Int) {
    base.storeBytes(of: value, toByteOffset: offset, as: T.self)
  }

  var inputRing: OpaquePointer { OpaquePointer(base + PadSharedLayout.input) }

  /// `error` first, then `state` with release order: a reader that sees the state sees
  /// the error.
  @available(macOS 15, *)
  func setState(_ state: ready_pad_ring_state, error: Int32) {
    base.storeBytes(of: error, toByteOffset: PadSharedLayout.error, as: Int32.self)
    (base + PadSharedLayout.state).assumingMemoryBound(to: Atomic<UInt32>.self)
      .pointee.store(state.rawValue, ordering: .releasing)
  }

  @available(macOS 15, *)
  var state: UInt32 {
    (base + PadSharedLayout.state).assumingMemoryBound(to: Atomic<UInt32>.self).pointee.load(ordering: .acquiring)
  }

  /// POSIX shared memory of PadSharedLayout.size: random name, O_CREAT|O_EXCL|O_RDWR
  /// 0600, unlinked at once. Returns the fd.
  static func create() throws -> Int32 {
    for _ in 0..<8 {
      let name = String(format: "/rpad.%08x%08x", arc4random(), arc4random())
      let fd = name.withCString { PadShm.open($0, O_CREAT | O_EXCL | O_RDWR, 0o600) }
      if fd < 0 {
        if errno == EEXIST { continue }
        throw PadCaptureError("shm_open: \(String(cString: strerror(errno)))")
      }
      _ = name.withCString { shm_unlink($0) }
      _ = fcntl(fd, F_SETFD, FD_CLOEXEC)
      if ftruncate(fd, off_t(PadSharedLayout.size)) != 0 {
        let message = String(cString: strerror(errno))
        close(fd)
        throw PadCaptureError("ftruncate: \(message)")
      }
      return fd
    }
    throw PadCaptureError("shm_open: no free name")
  }
}

/// shm_open is variadic, which Swift cannot call: ReadyPadRing has a fixed-argument wrapper.
enum PadShm {
  static func open(_ name: UnsafePointer<CChar>, _ flags: Int32, _ mode: mode_t) -> Int32 {
    ready_pad_shm_open(name, flags, UInt32(mode))
  }
}

/// One outstanding USB OUT transfer. Kernel-backed IOUSBHost data cannot
/// be resized, even by setting its existing length. Reuse an exact-sized
/// allocation for consecutive reports of the same size, never padding HID.
final class PadOutputTransfer {
  private var transfer: NSMutableData?

  func prepare(bytes: UnsafeRawPointer, length: Int,
               allocate: (Int) throws -> NSMutableData) throws -> NSMutableData {
    guard (1...Int(READY_PAD_REPORT_MAX)).contains(length) else {
      throw PadCaptureError("invalid output report size")
    }
    if transfer?.length != length { transfer = try allocate(length) }
    guard let transfer, transfer.length == length else {
      throw PadCaptureError("unexpected USB output buffer size")
    }
    transfer.mutableBytes.copyMemory(from: bytes, byteCount: length)
    return transfer
  }
}

/// The reader of the output ring (Ready -> helper). ready_pad_ring_get's loop retries
/// for as long as a slot looks half written, which a broken or hostile writer can make
/// last forever: this one does what it does with a bound, and also checks that a slot
/// holds the report `tail` (written (tail / SLOTS + 1) times by ready_pad_ring_put), so
/// a writer that lapped the reader is skipped instead of read out of order.
@available(macOS 15, *)
struct PadOutputReader {
  private let ring: UnsafeMutableRawPointer
  private(set) var tail: UInt64 = 0

  init(ring: UnsafeMutableRawPointer) { self.ring = ring }

  private func atomic64(_ offset: Int) -> UnsafeMutablePointer<Atomic<UInt64>> {
    (ring + offset).assumingMemoryBound(to: Atomic<UInt64>.self)
  }
  private func atomic32(_ offset: Int) -> UnsafeMutablePointer<Atomic<UInt32>> {
    (ring + offset).assumingMemoryBound(to: Atomic<UInt32>.self)
  }

  /// Copies the next report into `buffer` (READY_PAD_REPORT_MAX bytes) and returns its
  /// length, or nil when there is none (or the writer kept it busy for 16 tries).
  mutating func next(into buffer: UnsafeMutableRawPointer) -> Int? {
    let slots = UInt64(READY_PAD_RING_SLOTS)
    for _ in 0..<16 {
      let head = atomic64(PadSharedLayout.ringHead).pointee.load(ordering: .acquiring)
      if tail >= head { return nil }
      if head - tail > slots { tail = head - slots + 1 }
      let slot = PadSharedLayout.ringSlots + Int(tail % slots) * PadSharedLayout.slotSize
      let sequence = atomic32(slot + PadSharedLayout.slotSequence)
      let before = sequence.pointee.load(ordering: .acquiring)
      if before & 1 != 0 { continue }
      let expected = UInt32(truncatingIfNeeded: (tail / slots + 1) * 2)
      if before != expected {
        // Newer: the writer lapped us, skip. Older: not published though head says so.
        if before &- expected < 0x8000_0000 { tail += 1; continue }
        return nil
      }
      let length = min(
        Int(ring.load(fromByteOffset: slot + PadSharedLayout.slotLength, as: UInt32.self)),
        Int(READY_PAD_REPORT_MAX))
      buffer.copyMemory(from: ring + slot + PadSharedLayout.slotData, byteCount: length)
      atomicMemoryFence(ordering: .acquiring)
      if sequence.pointee.load(ordering: .relaxed) != before { continue }
      tail += 1
      return length
    }
    return nil
  }
}

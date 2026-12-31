// SPDX-License-Identifier: GPL-3.0-only
// The helper's pure pad logic (PadPolicy.swift, PadShared.swift) without a device:
// built by run.sh with swiftc together with those two files (main.swift: top-level code).
import Foundation
import ReadyPadRing

var checks = 0, failures = 0
func check(_ condition: Bool, _ message: @autoclosure () -> String = "", line: Int = #line) {
  checks += 1
  if !condition { failures += 1; print("FAIL line \(line) \(message())") }
}

// USB transfers must not resize kernel allocations or send stale tail bytes.
do {
  let slot = PadOutputTransfer(), other = PadOutputTransfer()
  var allocations = [Int]()
  func make(_ n: Int) -> NSMutableData {
    allocations.append(n)
    return NSMutableData(length:n)!
  }
  let bytes = (0..<Int(READY_PAD_REPORT_MAX)).map { UInt8(truncatingIfNeeded:$0) }
  let first = try slot.prepare(bytes:bytes,length:48,allocate:make)
  let second = try slot.prepare(bytes:bytes,length:48,allocate:make)
  check(first === second && first.length == 48)
  let full = try slot.prepare(bytes:bytes,length:bytes.count,allocate:make)
  check(full.length == bytes.count && first.length == 48)
  let short = try slot.prepare(bytes:bytes,length:12,allocate:make)
  check(short.length == 12 && Data(referencing:short) == Data(bytes.prefix(12)))
  let concurrent = try other.prepare(bytes:bytes,length:12,allocate:make)
  check(concurrent !== short && allocations == [48,bytes.count,12,12])
  for n in [0,-1,bytes.count+1] {
    do {
      _ = try slot.prepare(bytes:bytes,length:n,allocate:make)
      check(false,"invalid transfer length accepted")
    } catch { check(allocations.count == 4) }
  }
  do {
    _ = try slot.prepare(bytes:bytes,length:48) { _ in NSMutableData(length:1)! }
    check(false,"undersized DMA buffer accepted")
  } catch { check(true) }
} catch { check(false,"fixed USB transfer: \(error)") }

// MARK: Descriptors

func interfaceDescriptor(_ number: UInt8, alternate: UInt8 = 0, endpoints: UInt8, cls: UInt8, subclass: UInt8 = 0) -> [UInt8] {
  [9, 4, number, alternate, endpoints, cls, subclass, 0, 0]
}
func endpoint(_ address: UInt8, attributes: UInt8, maxPacket: UInt16, interval: UInt8, audio: Bool = false) -> [UInt8] {
  audio ? [9, 5, address, attributes, UInt8(maxPacket & 0xff), UInt8(maxPacket >> 8), interval, 0, 0]
    : [7, 5, address, attributes, UInt8(maxPacket & 0xff), UInt8(maxPacket >> 8), interval]
}
func configuration(interfaces: UInt8, _ body: [UInt8]) -> [UInt8] {
  let total = UInt16(9 + body.count)
  return [9, 2, UInt8(total & 0xff), UInt8(total >> 8), interfaces, 1, 0, 0xc0, 0xfa] + body
}

/// The DualSense's configuration as measured: interfaces 0-2 audio (UAC 1.0), 3 HID with
/// interrupt IN 0x84 and OUT 0x03, 64 bytes, bInterval 6.
let dualSense: [UInt8] = configuration(interfaces: 4,
  interfaceDescriptor(0, endpoints: 0, cls: 1, subclass: 1)
    + [10, 0x24, 1, 0x00, 0x01, 0x49, 0x00, 2, 1, 2]  // AC header
    + [12, 0x24, 2, 1, 0x01, 0x01, 0, 4, 0x33, 0, 0, 0]  // input terminal
    + [9, 0x24, 3, 2, 0x01, 0x03, 0, 1, 0]  // output terminal
    + interfaceDescriptor(1, endpoints: 0, cls: 1, subclass: 2)
    + interfaceDescriptor(1, alternate: 1, endpoints: 1, cls: 1, subclass: 2)
    + [7, 0x24, 1, 1, 1, 1, 0]
    + [11, 0x24, 2, 1, 4, 2, 16, 1, 0x80, 0xbb, 0]
    + endpoint(0x01, attributes: 0x09, maxPacket: 392, interval: 1, audio: true)
    + [7, 0x25, 1, 0, 0, 0, 0]
    + interfaceDescriptor(2, endpoints: 0, cls: 1, subclass: 2)
    + interfaceDescriptor(2, alternate: 1, endpoints: 1, cls: 1, subclass: 2)
    + [7, 0x24, 1, 6, 1, 1, 0]
    + [11, 0x24, 2, 1, 2, 2, 16, 1, 0x80, 0xbb, 0]
    + endpoint(0x82, attributes: 0x05, maxPacket: 196, interval: 1, audio: true)
    + [7, 0x25, 1, 0, 0, 0, 0]
    + interfaceDescriptor(3, endpoints: 2, cls: 3)
    + [9, 0x21, 0x11, 0x01, 0x00, 1, 0x22, 0x11, 0x01]  // HID descriptor
    + endpoint(0x84, attributes: 0x03, maxPacket: 64, interval: 6)
    + endpoint(0x03, attributes: 0x03, maxPacket: 64, interval: 6))

let parsedDualSense = PadDescriptorParser.hidInterface(configuration: dualSense)
check(parsedDualSense == PadHIDInterface(
  interfaceNumber: 3, inEndpoint: 0x84, inMaxPacket: 64, inInterval: 6, outEndpoint: 0x03, outMaxPacket: 64),
  "DualSense: \(String(describing: parsedDualSense))")

/// DualShock 4-like, full speed (not verified on a real pad): an interrupt endpoint on the
/// audio control interface first (must be ignored), the HID interface's OUT before IN,
/// bInterval 5.
let dualShock4: [UInt8] = configuration(interfaces: 4,
  interfaceDescriptor(0, endpoints: 1, cls: 1, subclass: 1)
    + endpoint(0x85, attributes: 0x03, maxPacket: 16, interval: 10)
    + interfaceDescriptor(1, endpoints: 0, cls: 1, subclass: 2)
    + interfaceDescriptor(1, alternate: 1, endpoints: 1, cls: 1, subclass: 2)
    + endpoint(0x01, attributes: 0x09, maxPacket: 128, interval: 1, audio: true)
    + interfaceDescriptor(2, endpoints: 0, cls: 1, subclass: 2)
    + interfaceDescriptor(3, endpoints: 2, cls: 3)
    + [9, 0x21, 0x11, 0x01, 0x00, 1, 0x22, 0xfb, 0x01]
    + endpoint(0x03, attributes: 0x03, maxPacket: 64, interval: 5)
    + endpoint(0x84, attributes: 0x03, maxPacket: 64, interval: 5))
let parsedDualShock4 = PadDescriptorParser.hidInterface(configuration: dualShock4)
check(parsedDualShock4 == PadHIDInterface(
  interfaceNumber: 3, inEndpoint: 0x84, inMaxPacket: 64, inInterval: 5, outEndpoint: 0x03, outMaxPacket: 64),
  "DualShock 4: \(String(describing: parsedDualShock4))")

// HID only, interface 0, IN only.
let inOnly = configuration(interfaces: 1,
  interfaceDescriptor(0, endpoints: 1, cls: 3) + endpoint(0x81, attributes: 0x03, maxPacket: 32, interval: 1))
check(PadDescriptorParser.hidInterface(configuration: inOnly) == PadHIDInterface(
  interfaceNumber: 0, inEndpoint: 0x81, inMaxPacket: 32, inInterval: 1, outEndpoint: 0, outMaxPacket: 0))

// Refused or survived: no HID, HID without interrupt IN, alternate setting only, packets
// over a ring slot, broken lengths, truncation, not a configuration.
check(PadDescriptorParser.hidInterface(configuration: configuration(interfaces: 1,
  interfaceDescriptor(0, endpoints: 1, cls: 1) + endpoint(0x81, attributes: 3, maxPacket: 8, interval: 1))) == nil)
check(PadDescriptorParser.hidInterface(configuration: configuration(interfaces: 1,
  interfaceDescriptor(0, endpoints: 1, cls: 3) + endpoint(0x02, attributes: 3, maxPacket: 8, interval: 1))) == nil)
check(PadDescriptorParser.hidInterface(configuration: configuration(interfaces: 1,
  interfaceDescriptor(0, endpoints: 1, cls: 3) + endpoint(0x81, attributes: 2, maxPacket: 8, interval: 1))) == nil,
  "bulk is no interrupt endpoint")
check(PadDescriptorParser.hidInterface(configuration: configuration(interfaces: 1,
  interfaceDescriptor(0, alternate: 1, endpoints: 1, cls: 3) + endpoint(0x81, attributes: 3, maxPacket: 8, interval: 1))) == nil)
check(PadDescriptorParser.hidInterface(configuration: configuration(interfaces: 1,
  interfaceDescriptor(0, endpoints: 1, cls: 3) + endpoint(0x81, attributes: 3, maxPacket: 512, interval: 1))) == nil)
var zeroLength = dualSense
zeroLength[9] = 0
check(PadDescriptorParser.hidInterface(configuration: zeroLength) == nil)
var overlong = dualSense
overlong[9] = 255
check(PadDescriptorParser.hidInterface(configuration: overlong) == nil)
check(PadDescriptorParser.hidInterface(configuration: Array(dualSense.prefix(dualSense.count - 7))) == PadHIDInterface(
  interfaceNumber: 3, inEndpoint: 0x84, inMaxPacket: 64, inInterval: 6, outEndpoint: 0, outMaxPacket: 0),
  "truncated before the OUT endpoint")
var shortTotal = dualSense
shortTotal[2] = 9; shortTotal[3] = 0
check(PadDescriptorParser.hidInterface(configuration: shortTotal) == nil, "wTotalLength bounds the walk")
var notConfiguration = dualSense
notConfiguration[1] = 1
check(PadDescriptorParser.hidInterface(configuration: notConfiguration) == nil)
check(PadDescriptorParser.hidInterface(configuration: []) == nil)
check(PadDescriptorParser.hidInterface(configuration: [9, 2, 0xff, 0xff]) == nil)
for seed in 0..<2000 {  // random bytes after a valid header: no crash
  var generator = SystemRandomNumberGenerator()
  let body = (0..<(seed % 200)).map { _ in UInt8.random(in: 0...255, using: &generator) }
  _ = PadDescriptorParser.hidInterface(configuration: configuration(interfaces: 1, body))
}

// MARK: Policy

let sonyProducts: [UInt16] = [0x0ce6, 0x0df2, 0x05c4, 0x09cc]
for product in sonyProducts { check(PadCapturePolicy.capturable(vendor: 0x054c, product: product)) }
check(!PadCapturePolicy.capturable(vendor: 0x054c, product: 0x0ba0), "DS4 wireless adaptor")
check(!PadCapturePolicy.capturable(vendor: 0x045e, product: 0x028e), "Xbox 360")
check(!PadCapturePolicy.capturable(vendor: 0x045e, product: 0x0ce6))
check((0...0xffff).filter { PadCapturePolicy.capturable(vendor: 0x054c, product: UInt16($0)) }.count == 4)

check(PadCapturePolicy.speed(registry: 3, product: 0x0ce6) == .high)
check(PadCapturePolicy.speed(registry: 1, product: 0x05c4) == .full)
check(PadCapturePolicy.speed(registry: 2, product: 0x05c4) == nil, "low speed")
check(PadCapturePolicy.speed(registry: 4, product: 0x0ce6) == nil, "super speed")
check(PadCapturePolicy.speed(registry: nil, product: 0x0df2) == .high)
check(PadCapturePolicy.speed(registry: nil, product: 0x09cc) == .full)
check(PadCapturePolicy.speed(registry: nil, product: 0x0ba0) == nil)

check(PadCapturePolicy.fastInterval(original: 6, speed: .high) == 4, "DualSense 4 ms -> 1 ms")
check(PadCapturePolicy.fastInterval(original: 4, speed: .high) == 4)
check(PadCapturePolicy.fastInterval(original: 1, speed: .high) == 1, "never slower than the pad asks")
check(PadCapturePolicy.fastInterval(original: 16, speed: .high) == 4)
check(PadCapturePolicy.fastInterval(original: 0, speed: .high) == 0, "invalid: left alone")
check(PadCapturePolicy.fastInterval(original: 5, speed: .full) == 1, "DualShock 4 5 ms -> 1 ms")
check(PadCapturePolicy.fastInterval(original: 1, speed: .full) == 1)
check(PadCapturePolicy.fastInterval(original: 0, speed: .full) == 0)
for original in UInt8(1)...16 { check(PadCapturePolicy.fastInterval(original: original, speed: .high) != 1 || original == 1) }

// MARK: Control requests

func setup(_ type: UInt8, _ request: UInt8, _ value: UInt16, _ index: UInt16, _ length: UInt16) -> [UInt8] {
  [type, request, UInt8(value & 0xff), UInt8(value >> 8), UInt8(index & 0xff), UInt8(index >> 8), UInt8(length & 0xff), UInt8(length >> 8)]
}
func validate(_ bytes: [UInt8], _ interface: UInt8 = 3) -> PadControlRequest? {
  try? PadControlRequest.validate(bytes, interfaceNumber: interface)
}
let calibration = validate(setup(0xa1, 0x01, 0x0305, 0, 41))
check(calibration == PadControlRequest(bmRequestType: 0xa1, bRequest: 1, wValue: 0x0305, wIndex: 3, wLength: 41, data: []))
check(calibration?.isIn == true)
check(validate(setup(0xa1, 0x01, 0x0320, 0x7777, 64))?.wIndex == 3, "wIndex replaced by the HID interface")
let setReport = validate(setup(0x21, 0x09, 0x0308, 0, 3) + [8, 1, 2])
check(setReport?.data == [8, 1, 2] && setReport?.isIn == false)
check(validate(setup(0xa1, 0x01, 0x0101, 0, 64)) == nil, "input report GET_REPORT stalls: refused")
check(validate(setup(0x21, 0x09, 0x0202, 0, 1) + [2]) == nil, "output report type")
check(validate(setup(0x21, 0x09, 0x0308, 0, 3) + [8, 1]) == nil, "data shorter than wLength")
check(validate(setup(0x21, 0x09, 0x0308, 0, 1) + [8, 1]) == nil, "data longer than wLength")
check(validate(setup(0xa1, 0x01, 0x0305, 0, 41) + [0]) == nil, "GET_REPORT with data")
check(validate(setup(0xa1, 0x01, 0x0305, 0, 0)) == nil, "zero length")
check(validate(setup(0xa1, 0x01, 0x0305, 0, 257)) == nil, "too long")
check(validate(setup(0xa1, 0x01, 0x0305, 0, 256)) != nil)
check(validate(setup(0x21, 0x09, 0x0305, 0, 256) + [UInt8](repeating: 5, count: 256)) != nil)
check(validate(setup(0x21, 0x09, 0x0305, 0, 257) + [UInt8](repeating: 5, count: 257)) == nil)
check(validate(setup(0x80, 0x06, 0x0100, 0, 18)) == nil, "GET_DESCRIPTOR")
check(validate(setup(0x00, 0x09, 0x0001, 0, 0)) == nil, "SET_CONFIGURATION")
check(validate(setup(0x21, 0x0a, 0x0000, 0, 0)) == nil, "SET_IDLE")
check(validate(setup(0x22, 0x09, 0x0305, 0, 1) + [5]) == nil, "endpoint recipient")
check(validate(setup(0xa1, 0x02, 0x0305, 0, 1)) == nil, "GET_IDLE")
check(validate(Array(setup(0xa1, 0x01, 0x0305, 0, 41).prefix(7))) == nil, "short setup")

// MARK: Shared memory

if #available(macOS 15, *) {
  do {
    let fd = try PadSharedMemory.create()
    var info = stat()
    check(fstat(fd, &info) == 0)
    check(info.st_mode & 0o777 == 0o600, String(format: "mode %o", info.st_mode & 0o777))
    check(Int(info.st_size) >= PadSharedLayout.size, "size \(info.st_size)")
    let memory = try PadSharedMemory(fd: fd)
    let other = try PadSharedMemory(fd: fd)  // what Ready maps
    close(fd)
    memory.fill(PadSharedHeader(
      vendor: 0x054c, product: 0x0ce6, interfaceNumber: 3, inEndpoint: 0x84, outEndpoint: 0x03,
      originalInterval: 6, interval: 4, speed: .high))
    let base = other.base
    check(base.load(fromByteOffset: 0, as: UInt32.self) == READY_PAD_RING_MAGIC)
    check(base.load(fromByteOffset: 4, as: UInt32.self) == READY_PAD_RING_VERSION)
    check(base.load(fromByteOffset: 8, as: UInt32.self) == 41152)
    check(base.load(fromByteOffset: 12, as: UInt16.self) == 0x054c && base.load(fromByteOffset: 14, as: UInt16.self) == 0x0ce6)
    check(Array(UnsafeRawBufferPointer(start: base + 16, count: 6)) == [3, 0x84, 0x03, 6, 4, 2])
    check(other.state == READY_PAD_RING_HELD.rawValue)
    check(base.load(fromByteOffset: PadSharedLayout.output + 8, as: UInt32.self) == 1, "output.waiting stays 1")
    check(base.load(fromByteOffset: PadSharedLayout.input + 8, as: UInt32.self) == 0, "input.waiting is Ready's")
    memory.setState(READY_PAD_RING_FAILED, error: Int32(bitPattern: 0xe000_02c0))
    check(other.state == READY_PAD_RING_FAILED.rawValue && base.load(fromByteOffset: 28, as: Int32.self) == Int32(bitPattern: 0xe000_02c0))

    // The input ring through the C writer at the helper's offset: Ready's C reader sees it.
    let report: [UInt8] = [0x01, 0x80, 0x7f, 0x80, 0x7f]
    let wake = ready_pad_ring_put(memory.inputRing, report, UInt32(report.count), 1234)
    check(wake == 0, "Ready not waiting: no wake")
    var tail: UInt64 = 0
    var slot = ready_pad_slot()
    check(ready_pad_ring_get(OpaquePointer(other.base + PadSharedLayout.input), &tail, &slot) == 1)
    check(slot.length == 5 && slot.mach_time == 1234 && slot.data.0 == 1 && slot.data.4 == 0x7f)
    other.base.storeBytes(of: UInt32(1), toByteOffset: PadSharedLayout.input + 8, as: UInt32.self)
    check(ready_pad_ring_put(memory.inputRing, report, UInt32(report.count), 1235) == 1, "Ready waiting: wake")

    // The output ring: Ready's C writer, the helper's Swift reader.
    let output = OpaquePointer(other.base + PadSharedLayout.output)
    var reader = PadOutputReader(ring: memory.base + PadSharedLayout.output)
    let buffer = UnsafeMutableRawPointer.allocate(byteCount: Int(READY_PAD_REPORT_MAX), alignment: 8)
    check(reader.next(into: buffer) == nil, "empty")
    var outputReport = [UInt8](repeating: 0, count: 48)
    outputReport[0] = 0x02
    var ordered = true
    for n in 0..<1000 {
      outputReport[1] = UInt8(n & 0xff)
      check(ready_pad_ring_put(output, outputReport, 48, UInt64(n)) == 1, "the helper always wants a wake")
      guard let length = reader.next(into: buffer), length == 48,
        buffer.load(fromByteOffset: 0, as: UInt8.self) == 2, buffer.load(fromByteOffset: 1, as: UInt8.self) == UInt8(n & 0xff)
      else { ordered = false; continue }
    }
    check(ordered, "1000 output reports through the wrap")
    check(reader.next(into: buffer) == nil)
    // Left behind: like ready_pad_ring_get, it jumps to the newest SLOTS - 1, in order.
    for n in 1000..<1600 { outputReport[1] = UInt8(n & 0xff); _ = ready_pad_ring_put(output, outputReport, 48, UInt64(n)) }
    var got: [UInt8] = []
    while reader.next(into: buffer) != nil { got.append(buffer.load(fromByteOffset: 1, as: UInt8.self)) }
    check(got.count == Int(READY_PAD_RING_SLOTS) - 1, "\(got.count) after falling behind")
    check(got.first == UInt8((1600 - Int(READY_PAD_RING_SLOTS) + 1) & 0xff) && got.last == UInt8(1599 & 0xff))
    // A slot left half written (odd) or a head pushed past what was written: no report,
    // and no endless loop.
    _ = ready_pad_ring_put(output, outputReport, 48, 1600)
    let slotOffset = PadSharedLayout.output + PadSharedLayout.ringSlots + Int(1600 % 256) * PadSharedLayout.slotSize
    let sequence = other.base.load(fromByteOffset: slotOffset, as: UInt32.self)
    other.base.storeBytes(of: sequence | 1, toByteOffset: slotOffset, as: UInt32.self)
    check(reader.next(into: buffer) == nil, "odd sequence")
    other.base.storeBytes(of: sequence, toByteOffset: slotOffset, as: UInt32.self)
    check(reader.next(into: buffer) == 48, "published again")
    other.base.storeBytes(of: UInt64(1_000_000), toByteOffset: PadSharedLayout.output, as: UInt64.self)
    check(reader.next(into: buffer) == nil, "head beyond anything written")
    other.base.storeBytes(of: UInt64.max, toByteOffset: PadSharedLayout.output, as: UInt64.self)
    check(reader.next(into: buffer) == nil, "absurd head")
    buffer.deallocate()
  } catch {
    check(false, "shared memory: \(error)")
  }
} else {
  print("skipped shared memory checks: needs macOS 15")
}

print("pad_policy_test: \(checks) checks, \(failures) failures")
exit(failures == 0 ? 0 : 1)

// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import ReadyPadRing

/// The decisions of the Sony pad capture that need no device: which pads, which
/// interface and endpoints, which polling interval, which control transfers. Pure
/// functions over bytes and numbers, tested offline (Tests/ReadyPadCaptureTests).

struct PadCaptureError: Error, Equatable, CustomStringConvertible {
  let description: String
  init(_ description: String) { self.description = description }
  static func io(_ what: String, _ status: Int32) -> PadCaptureError {
    PadCaptureError(String(format: "%@ failed: 0x%08x", what, UInt32(bitPattern: status)))
  }
}

/// The header's usb_speed values.
enum PadUSBSpeed: UInt8 {
  case full = 1
  case high = 2
}

enum PadCapturePolicy {
  /// Only these pads, on USB: DualSense, DualSense Edge, DualShock 4 v1 and v2.
  static func capturable(vendor: UInt16, product: UInt16) -> Bool {
    ready_pad_capturable(vendor, product) != 0
  }

  /// The IOUSBHostDevice registry value "USBSpeed" (tIOUSBHostConnectionSpeed: 1 full,
  /// 2 low, 3 high, 4+ super). Without it, the family's known speed. Low and super speed
  /// are no Sony pad: refused.
  static func speed(registry: Int?, product: UInt16) -> PadUSBSpeed? {
    switch registry {
    case 1?: return .full
    case 3?: return .high
    case nil:
      switch product {
      case 0x0ce6, 0x0df2: return .high
      case 0x05c4, 0x09cc: return .full
      default: return nil
      }
    default: return nil
    }
  }

  /// The bInterval giving 1 ms polling, or the original when it already polls at least
  /// that often. High speed: 2^(bInterval-1) microframes of 125 us, so 4 = 1 ms (never 1:
  /// 8 kHz, the pad repeats samples). Full speed: milliseconds, so 1.
  static func fastInterval(original: UInt8, speed: PadUSBSpeed) -> UInt8 {
    switch speed {
    case .high: return (1...16).contains(original) ? min(original, 4) : original
    case .full: return original >= 1 ? 1 : original
    }
  }
}

/// The HID interface of a pad and its interrupt endpoints, read from the configuration
/// descriptor.
struct PadHIDInterface: Equatable {
  var interfaceNumber: UInt8
  var inEndpoint: UInt8
  var inMaxPacket: UInt16
  var inInterval: UInt8
  /// 0 when the interface has no interrupt OUT endpoint.
  var outEndpoint: UInt8
  var outMaxPacket: UInt16
}

enum PadDescriptorParser {
  static let maxConfigurationLength = 4096

  /// The first HID (class 3) interface, alternate setting 0, with an interrupt IN
  /// endpoint whose packets fit a ring slot. Nil for anything malformed.
  static func hidInterface(configuration bytes: [UInt8]) -> PadHIDInterface? {
    guard bytes.count >= 9, bytes[0] >= 9, bytes[1] == 2 else { return nil }
    let total = min(Int(UInt16(bytes[2]) | UInt16(bytes[3]) << 8), bytes.count, maxConfigurationLength)
    var offset = Int(bytes[0])
    var current: PadHIDInterface?
    var found: PadHIDInterface?
    func finish() {
      if found == nil, let candidate = current, candidate.inEndpoint != 0 { found = candidate }
      current = nil
    }
    while offset + 2 <= total {
      let length = Int(bytes[offset])
      guard length >= 2, offset + length <= total else { break }
      switch bytes[offset + 1] {
      case 4 where length >= 9:  // interface
        finish()
        if bytes[offset + 3] == 0, bytes[offset + 5] == 3 {
          current = PadHIDInterface(
            interfaceNumber: bytes[offset + 2], inEndpoint: 0, inMaxPacket: 0, inInterval: 0,
            outEndpoint: 0, outMaxPacket: 0)
        }
      case 5 where length >= 7:  // endpoint
        guard current != nil, bytes[offset + 3] & 3 == 3 else { break }
        let address = bytes[offset + 2]
        let maxPacket = (UInt16(bytes[offset + 4]) | UInt16(bytes[offset + 5]) << 8) & 0x7ff
        guard maxPacket >= 1, maxPacket <= UInt16(READY_PAD_REPORT_MAX) else { break }
        if address & 0x80 != 0 {
          if current!.inEndpoint == 0 {
            current!.inEndpoint = address
            current!.inMaxPacket = maxPacket
            current!.inInterval = bytes[offset + 6]
          }
        } else if current!.outEndpoint == 0 {
          current!.outEndpoint = address
          current!.outMaxPacket = maxPacket
        }
      default:
        break
      }
      offset += length
    }
    finish()
    return found
  }
}

/// One control transfer Ready may ask for: GET_REPORT or SET_REPORT of a Feature report
/// on the HID interface.
struct PadControlRequest: Equatable {
  static let maxLength = 256

  var bmRequestType: UInt8
  var bRequest: UInt8
  var wValue: UInt16
  var wIndex: UInt16
  var wLength: UInt16
  /// The data stage of a SET_REPORT.
  var data: [UInt8]
  var isIn: Bool { bmRequestType & 0x80 != 0 }

  /// request = 8-byte setup packet, little endian, then the OUT data. wIndex becomes the
  /// HID interface whatever Ready sent.
  static func validate(_ request: [UInt8], interfaceNumber: UInt8) throws -> PadControlRequest {
    guard request.count >= 8, request.count <= 8 + maxLength else {
      throw PadCaptureError("control request size \(request.count)")
    }
    let wValue = UInt16(request[2]) | UInt16(request[3]) << 8
    let wLength = UInt16(request[6]) | UInt16(request[7]) << 8
    let parsed = PadControlRequest(
      bmRequestType: request[0], bRequest: request[1], wValue: wValue,
      wIndex: UInt16(interfaceNumber), wLength: wLength, data: Array(request[8...]))
    switch (parsed.bmRequestType, parsed.bRequest) {
    case (0xa1, 0x01):  // GET_REPORT
      guard parsed.data.isEmpty else { throw PadCaptureError("GET_REPORT with data") }
    case (0x21, 0x09):  // SET_REPORT
      guard parsed.data.count == Int(wLength) else { throw PadCaptureError("SET_REPORT length mismatch") }
    default:
      throw PadCaptureError(String(format: "control request %02x/%02x not allowed", parsed.bmRequestType, parsed.bRequest))
    }
    guard wValue >> 8 == 3 else { throw PadCaptureError("only Feature reports (wValue high byte 3)") }
    guard wLength >= 1, Int(wLength) <= maxLength else { throw PadCaptureError("control length \(wLength)") }
    return parsed
  }
}

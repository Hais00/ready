// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import Security
import CoreWLAN

/// Ready's sensors helper: a launchd daemon (registered by Ready with
/// SMAppService) that samples the Mac's sensors continuously and hands the
/// latest reading to Ready over XPC. Only code signed by the same team as
/// the helper, with Ready's identifier, may connect.
@objc public protocol ReadySensorsHelperProtocol {
  /// The latest reading, JSON-encoded SystemSensorReading.
  func readSensors(reply:@escaping(Data?)->Void)
  func control(_ request: Data, reply: @escaping (Data?, String?) -> Void)
  func join(_ network: CWNetwork, password: String?, reply: @escaping (String?) -> Void)
  func version(reply:@escaping(String)->Void)

  /// Takes the whole USB device of a Sony pad (see ready_pad_capturable) at this locationID (the IOHID kIOHIDLocationIDKey, equal to the USB device's locationID).
  /// Replies the shared memory (struct ready_pad_shared, mmap it with that size), the pipe Ready reads to wake (helper writes 1 byte after publishing input when input.waiting != 0, also on state changes), the pipe Ready writes to wake the helper (after publishing to the output ring when output.waiting != 0); or an error text.
  func capturePad(_ locationID: UInt32, reply: @escaping (FileHandle?, FileHandle?, FileHandle?, String?) -> Void)
  func releasePad(_ locationID: UInt32, reply: @escaping (String?) -> Void)
  /// One control transfer on the pad's HID interface: request = 8-byte setup packet little endian (bmRequestType, bRequest, wValue, wIndex, wLength) + data for OUT. Only GET_REPORT (0xA1, 0x01) and SET_REPORT (0x21, 0x09) with report type Feature (wValue high byte 3) are allowed; the helper overwrites wIndex with the HID interface number it read from the descriptors. Reply = IN data, or error text.
  func padControl(_ locationID: UInt32, request: Data, reply: @escaping (Data?, String?) -> Void)
}

public enum ReadySensorsHelperService {
  public static let machServiceName="app.ready.sensors"
  public static let plistName="app.ready.sensors.plist"
  public static func clientRequirement(team: String) -> String {
    "anchor apple generic and (identifier \"app.ready.launcher\" or identifier \"app.ready.inprocess\") and certificate leaf[subject.OU] = \"\(team)\""
  }
  public static let helperIdentifier="app.ready.sensors"
  // Version 4 requires fixed-length USB transfers. Version 3 can abort on pad capture.
  public static let version="4"

  /// Team identifier of the running code's signature, if it has one.
  public static func ownTeamIdentifier()->String? {
    var code:SecCode?
    guard SecCodeCopySelf([],&code)==errSecSuccess,let code else{return nil}
    var staticCode:SecStaticCode?
    guard SecCodeCopyStaticCode(code,[],&staticCode)==errSecSuccess,let staticCode else{return nil}
    var info:CFDictionary?
    guard SecCodeCopySigningInformation(staticCode,SecCSFlags(rawValue:kSecCSSigningInformation),&info)==errSecSuccess,
      let dictionary=info as? [String:Any] else{return nil}
    return dictionary[kSecCodeInfoTeamIdentifier as String] as? String
  }

  /// Requirement the other side of the connection must satisfy.
  public static func requirement(identifier:String,team:String)->String {
    "anchor apple generic and identifier \"\(identifier)\" and certificate leaf[subject.OU] = \"\(team)\""
  }
}

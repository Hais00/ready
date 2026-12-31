// SPDX-License-Identifier: GPL-3.0-only
import AudioToolbox
import CoreAudio
import CoreWLAN
import Foundation

public struct ReadyAudioDevice: Codable, Equatable {
  public let uid: String
  public let name: String
  public let selected: Bool
  public let volume: Float?
  public let muted: Bool?
}

public struct ReadyAudioState: Codable, Equatable {
  public let outputs: [ReadyAudioDevice]
  public let inputs: [ReadyAudioDevice]
}

public enum ReadySystemCommand: Codable {
  case audio
  case select(uid: String, input: Bool)
  case volume(uid: String, input: Bool, level: Float)
  case mute(uid: String, input: Bool, muted: Bool)
  case wifiPower(Bool)
}

public enum ReadyControlError: String, Error {
  case invalid, device, unavailable, restricted, association, timeout
}

public enum ReadyWiFiSecurity: String {
  case open, personal, unsupported

  public init(_ network: CWNetwork) {
    if network.supportsSecurity(.wpa2Personal) || network.supportsSecurity(.wpa3Personal)
      || network.supportsSecurity(.wpa3Transition) || network.supportsSecurity(.wpaPersonalMixed) {
      self = .personal
    } else if network.supportsSecurity(.none) {
      self = .open
    } else {
      self = .unsupported
    }
  }

  public func accepts(_ password: String?) -> Bool {
    switch self {
    case .open: return password == nil
    case .personal:
      guard let password, !password.utf8.contains(0) else { return false }
      return (1...63).contains(password.utf8.count)
        || (password.utf8.count == 64 && password.allSatisfy { $0.isASCII && $0.isHexDigit })
    case .unsupported: return false
    }
  }
}

/// Shared implementation for the signed daemon and the unprivileged launcher.
/// No caller-supplied property addresses, interface names or shell commands.
public enum ReadySystemControls {
  public static func associate(_ network: CWNetwork, password: String?) throws {
    guard let ssid = network.ssidData, (1...32).contains(ssid.count),
      ReadyWiFiSecurity(network).accepts(password) else { throw ReadyControlError.invalid }
    guard let wifi = CWWiFiClient.shared().interface(), wifi.powerOn() else { throw ReadyControlError.unavailable }
    guard wifi.configuration()?.requireAdministratorForAssociation == false else { throw ReadyControlError.restricted }
    do { try wifi.associate(to: network, password: password) }
    catch { throw ReadyControlError.association }
  }

  public static func perform(_ command: ReadySystemCommand) throws -> ReadyAudioState? {
    switch command {
    case .wifiPower(let on):
      guard let wifi = CWWiFiClient.shared().interface() else { throw ReadyControlError.unavailable }
      guard wifi.configuration()?.requireAdministratorForPower == false else { throw ReadyControlError.restricted }
      do { try wifi.setPower(on) } catch { throw ReadyControlError.unavailable }
      return nil
    case .audio: break
    case .select(let uid, let input):
      let device = try resolve(uid, input, current: false)
      try write(system, defaultSelector(input), global, device)
    case .volume(let uid, let input, let level):
      guard level.isFinite, (0...1).contains(level) else { throw ReadyControlError.invalid }
      let device = try resolve(uid, input, current: true)
      try write(device, volume, scope(input), level)
    case .mute(let uid, let input, let muted):
      let device = try resolve(uid, input, current: true)
      try write(device, mute, scope(input), UInt32(muted ? 1 : 0))
    }
    let ids = try deviceIDs()
    return ReadyAudioState(outputs: devices(ids, false), inputs: devices(ids, true))
  }

  private static let system = AudioObjectID(kAudioObjectSystemObject)
  private static let global = kAudioObjectPropertyScopeGlobal
  private static let volume = kAudioHardwareServiceDeviceProperty_VirtualMainVolume
  private static let mute = kAudioDevicePropertyMute

  private static func defaultSelector(_ input: Bool) -> AudioObjectPropertySelector {
    input ? kAudioHardwarePropertyDefaultInputDevice : kAudioHardwarePropertyDefaultOutputDevice
  }

  private static func scope(_ input: Bool) -> AudioObjectPropertyScope {
    input ? kAudioObjectPropertyScopeInput : kAudioObjectPropertyScopeOutput
  }

  private static func address(_ key: UInt32, _ scope: UInt32) -> AudioObjectPropertyAddress {
    AudioObjectPropertyAddress(mSelector: key, mScope: scope, mElement: kAudioObjectPropertyElementMain)
  }

  private static func deviceIDs() throws -> [AudioDeviceID] {
    var key = address(kAudioHardwarePropertyDevices, global)
    var size: UInt32 = 0
    guard AudioObjectGetPropertyDataSize(system, &key, 0, nil, &size) == noErr,
      size <= 65536, size % 4 == 0 else { throw ReadyControlError.device }
    if size == 0 { return [] }
    var ids = [AudioDeviceID](repeating: 0, count: Int(size / 4))
    guard AudioObjectGetPropertyData(system, &key, 0, nil, &size, &ids) == noErr else {
      throw ReadyControlError.device
    }
    return Array(ids.prefix(Int(size / 4)))
  }

  private static func read<T>(_ id: UInt32, _ key: UInt32, _ scope: UInt32, _ initial: T,
                              writable: Bool = false) -> T? {
    var address = address(key, scope)
    var value = initial
    var size = UInt32(MemoryLayout<T>.size)
    var canSet: DarwinBoolean = false
    guard !writable || (AudioObjectIsPropertySettable(id, &address, &canSet) == noErr && canSet.boolValue),
      withUnsafeMutablePointer(to: &value, { AudioObjectGetPropertyData(id, &address, 0, nil, &size, $0) }) == noErr,
      size == MemoryLayout<T>.size else { return nil }
    return value
  }

  private static func string(_ id: UInt32, _ key: UInt32) -> String? {
    let empty: Unmanaged<CFString>? = nil
    guard let result = read(id, key, global, empty) ?? nil else { return nil }
    return result.takeRetainedValue() as String
  }

  private static func write<T>(_ id: UInt32, _ key: UInt32, _ scope: UInt32, _ value: T) throws {
    var address = address(key, scope)
    var canSet: DarwinBoolean = false
    guard AudioObjectIsPropertySettable(id, &address, &canSet) == noErr, canSet.boolValue,
      withUnsafePointer(to: value, { AudioObjectSetPropertyData(id, &address, 0, nil, UInt32(MemoryLayout<T>.size), $0) }) == noErr
      else { throw ReadyControlError.device }
  }

  private static func eligible(_ id: UInt32, _ input: Bool) -> Bool {
    read(id, kAudioDevicePropertyDeviceIsAlive, global, UInt32(0)) == 1
      && read(id, kAudioDevicePropertyDeviceCanBeDefaultDevice, scope(input), UInt32(0)) == 1
  }

  private static func resolve(_ uid: String, _ input: Bool, current: Bool) throws -> AudioDeviceID {
    guard !uid.isEmpty, uid.utf8.count <= 1024,
      let id = try deviceIDs().first(where: { eligible($0, input) && string($0, kAudioDevicePropertyDeviceUID) == uid }),
      !current || read(system, defaultSelector(input), global, UInt32(0)) == id else { throw ReadyControlError.device }
    return id
  }

  private static func devices(_ ids: [AudioDeviceID], _ input: Bool) -> [ReadyAudioDevice] {
    let selected = read(system, defaultSelector(input), global, UInt32(0))
    return ids.compactMap { id in
      guard eligible(id, input), let uid = string(id, kAudioDevicePropertyDeviceUID),
        let name = string(id, kAudioObjectPropertyName) else { return nil }
      let level = read(id, volume, scope(input), Float(0), writable: true)
      let muted = read(id, mute, scope(input), UInt32(0), writable: true)
      return ReadyAudioDevice(uid: uid, name: name, selected: selected == id,
        volume: level.flatMap { $0.isFinite ? $0 : nil }, muted: muted.map { $0 != 0 })
    }
  }
}

// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import ReadyInput

/// One connected controller as the service reports it.
struct ControllerDevice: Equatable, Identifiable {
  enum Access { case exclusive, shared, denied }
  enum Transport { case usb, bluetooth, other }
  /// How it is read: beside macOS, seized through HID, or held whole by the helper over USB.
  enum Mode { case shared, hid, usb }

  let id: UInt64
  /// Serial number or port: files the calibration, never shown or logged.
  let key: String
  let name: String
  let family: ControllerFamily
  var transport = Transport.usb
  var access = Access.exclusive
  /// The kernel lists Ready as the one exclusive client.
  var confirmed = false
  var error: Int32 = 0
  var mode = Mode.hid
  /// Why a DualSense or DualShock 4 on USB is seized through HID instead of held by the helper.
  var fallback = ""
  var pad = 0
  var capabilities: UInt32 = 0
  var battery: UInt8 = 255
  var charging = false
  var reportRate: Float = 0
  var axisBits = 8
  var vendor: UInt16 = 0

  var labels: ControllerLabels { ControllerLabels(family, vendor: vendor) }
  func has(_ capability: ready_input_capability) -> Bool { capabilities & capability.rawValue != 0 }
}

extension ControllerDevice {
  init(_ info: ready_controller_info) {
    id = info.id
    key = withUnsafeBytes(of: info.key) { String(decoding: $0.prefix { $0 != 0 }, as: UTF8.self) }
    let reported = withUnsafeBytes(of: info.name) { String(decoding: $0.prefix { $0 != 0 }, as: UTF8.self) }
    family = ControllerFamily(info.family)
    vendor = info.vendor
    name = reported.isEmpty ? ControllerLabels(family, vendor: info.vendor).kind : reported
    transport = info.transport == READY_TRANSPORT_USB ? .usb : info.transport == READY_TRANSPORT_BLUETOOTH ? .bluetooth : .other
    access = info.access == READY_ACCESS_EXCLUSIVE ? .exclusive : info.access == READY_ACCESS_SHARED ? .shared : .denied
    confirmed = info.confirmed
    error = Int32(info.error)
    mode = info.mode == READY_MODE_USB ? .usb : info.mode == READY_MODE_HID ? .hid : .shared
    fallback = withUnsafeBytes(of: info.fallback) { String(decoding: $0.prefix { $0 != 0 }, as: UTF8.self) }
    pad = Int(info.pad)
    capabilities = info.capabilities
    battery = info.battery
    charging = info.charging != 0
    reportRate = info.report_rate
    axisBits = Int(info.axis_bits)
  }
}

struct ControllerLiveState {
  var processed = ready_input_state()
  /// 0-255: left x, left y, right x, right y as the hardware reports them.
  var raw: [Float] = [128, 128, 128, 128]
}

enum ControllerBackendEvent {
  case controllers
  case input(UInt64, ready_input_state)
  case settings(UInt64)
}

/// The controller service, or a stand-in for it in tests and previews.
protocol ControllerBackend: AnyObject {
  var bus: String { get }
  func controllers() -> [ControllerDevice]
  func latest(_ id: UInt64) -> ControllerLiveState?
  func configure(_ id: UInt64, _ config: ready_controller_config)
  func configuration(_ id: UInt64) -> ready_controller_config?
  func assign(_ id: UInt64, pad: Int) -> Bool
  func setInterface(_ active: Bool)
  func setExclusive(_ exclusive: Bool)
  func feedback(_ id: UInt64, _ feedback: ready_input_feedback)
  func clearGameFeedback()
  func latency(_ id: UInt64) -> ready_controller_latency
  func resetLatency(_ id: UInt64)
  func captureBegin(_ id: UInt64, stick: Int, step: ready_capture_step)
  func captureSnapshot(_ id: UInt64, stick: Int) -> ready_capture_snapshot?
  func captureCenterSession(_ id: UInt64, stick: Int) -> Bool
  func captureFinish(_ id: UInt64, stick: Int) -> ready_flick_result?
  func captureCancel(_ id: UInt64, stick: Int)
  /// Connects controllers that only exist in software (ready_input_simulator.h).
  func simulate(_ specification: String) -> Bool
  var simulated: Set<UInt64> { get }
}
extension ControllerBackend {
  func simulate(_ specification: String) -> Bool { false }
  var simulated: Set<UInt64> { [] }
  func clearGameFeedback() {}
}

/// Owns the one ready_input_service of this process: it runs while this object lives.
final class ReadyInputBackend: ControllerBackend {
  private final class Relay {
    let deliver: (ControllerBackendEvent) -> Void
    init(_ deliver: @escaping (ControllerBackendEvent) -> Void) { self.deliver = deliver }
  }
  let service: OpaquePointer
  let bus: String
  private(set) var simulator: OpaquePointer?
  private let relay: Unmanaged<Relay>

  /// EVENTS arrive on a service thread. Nil when the bus or its threads cannot start.
  /// The pads start shared with macOS unless EXCLUSIVE; USB lets the helper hold the
  /// Sony pads on USB while they are exclusive (ready_input_usb.h).
  init?(
    events: @escaping (ControllerBackendEvent) -> Void, discoverHardware: Bool = true, exclusive: Bool = false,
    usb: ControllerUSBCapture? = .shared
  ) {
    let relay = Unmanaged.passRetained(Relay(events))
    let callback: ready_input_callback = { context, event, controller, state in
      guard let context else { return }
      let relay = Unmanaged<Relay>.fromOpaque(context).takeUnretainedValue()
      switch event {
      case READY_EVENT_INPUT: if let state { relay.deliver(.input(controller, state.pointee)) }
      case READY_EVENT_SETTINGS: relay.deliver(.settings(controller))
      default: relay.deliver(.controllers)
      }
    }
    var options = ready_input_options()
    options.exclusive = exclusive
    options.isolated = !discoverHardware
    var provider = usb?.provider ?? ready_usb_provider()
    let started = withUnsafePointer(to: &provider) { pointer -> OpaquePointer? in
      if usb != nil && discoverHardware { options.usb = pointer }
      return ready_input_service_start_with(nil, callback, relay.toOpaque(), &options)
    }
    guard let started else { relay.release(); return nil }
    service = started
    bus = ready_input_service_bus(started).map { String(cString: $0) } ?? ""
    self.relay = relay
  }

  deinit {
    if let simulator { ready_input_simulator_stop(simulator) }
    ready_input_service_stop(service)
    relay.release()
  }

  func controllers() -> [ControllerDevice] {
    var infos = [ready_controller_info](repeating: ready_controller_info(), count: 16)
    let count = infos.withUnsafeMutableBufferPointer { ready_input_service_controllers(service, $0.baseAddress, Int32($0.count)) }
    return infos.prefix(max(0, Int(count))).map(ControllerDevice.init)
  }
  func latest(_ id: UInt64) -> ControllerLiveState? {
    var live = ControllerLiveState()
    let valid = live.raw.withUnsafeMutableBufferPointer {
      ready_input_service_latest(service, id, &live.processed, $0.baseAddress)
    }
    return valid ? live : nil
  }
  func configure(_ id: UInt64, _ config: ready_controller_config) {
    withUnsafePointer(to: config) { ready_input_service_configure(service, id, $0) }
  }
  func configuration(_ id: UInt64) -> ready_controller_config? {
    var config = ready_controller_config()
    return ready_input_service_configuration(service, id, &config) ? config : nil
  }
  func assign(_ id: UInt64, pad: Int) -> Bool { ready_input_service_assign(service, id, Int32(pad)) }
  func setInterface(_ active: Bool) { ready_input_service_set_interface(service, active) }
  func setExclusive(_ exclusive: Bool) { ready_input_service_set_exclusive(service, exclusive) }
  func feedback(_ id: UInt64, _ feedback: ready_input_feedback) {
    withUnsafePointer(to: feedback) { ready_input_service_feedback(service, id, $0) }
  }
  func clearGameFeedback() { ready_input_service_clear_feedback(service) }
  func latency(_ id: UInt64) -> ready_controller_latency {
    var value = ready_controller_latency()
    ready_input_service_latency(service, id, &value)
    return value
  }
  func resetLatency(_ id: UInt64) { ready_input_service_latency_reset(service, id) }
  func captureBegin(_ id: UInt64, stick: Int, step: ready_capture_step) {
    ready_input_service_capture_begin(service, id, Int32(stick), step)
  }
  func captureSnapshot(_ id: UInt64, stick: Int) -> ready_capture_snapshot? {
    var value = ready_capture_snapshot()
    return ready_input_service_capture_snapshot(service, id, Int32(stick), &value) ? value : nil
  }
  func captureCenterSession(_ id: UInt64, stick: Int) -> Bool {
    ready_input_service_capture_center_session(service, id, Int32(stick))
  }
  func captureFinish(_ id: UInt64, stick: Int) -> ready_flick_result? {
    var result = ready_flick_result()
    return ready_input_service_capture_finish(service, id, Int32(stick), &result) ? result : nil
  }
  func captureCancel(_ id: UInt64, stick: Int) { ready_input_service_capture_cancel(service, id, Int32(stick)) }

  func simulate(_ specification: String) -> Bool {
    guard simulator == nil else { return false }
    simulator = ready_input_simulator_start(service, specification)
    return simulator != nil
  }
  var simulated: Set<UInt64> {
    guard let simulator else { return [] }
    return Set((0..<ready_input_simulator_count(simulator)).map { ready_input_simulator_controller(simulator, $0) }).subtracting([0])
  }
}

/// Gives the bus to the Linux Wine of one session, through a socket in the private
/// folder that its guest sees as /run/obelisk. Lives as long as the session.
final class ControllerSocket {
  private var socket: OpaquePointer?

  /// Nil without a running service; a game starts without controllers then.
  init?(directory: URL, bus: String = ControllerBus.address) {
    guard !bus.isEmpty else { return nil }
    socket = ready_input_socket_start(bus, directory.appendingPathComponent(READY_INPUT_SOCKET_NAME).path)
    guard socket != nil else {
      FileHandle.standardError.write(Data("READY_INPUT Linux socket unavailable: \(String(cString: strerror(errno)))\n".utf8))
      return nil
    }
  }
  var clients: Int { socket.map { Int(ready_input_socket_clients($0)) } ?? 0 }
  func stop() {
    ready_input_socket_stop(socket)
    socket = nil
  }
  deinit { stop() }
}

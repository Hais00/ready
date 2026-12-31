// SPDX-License-Identifier: GPL-3.0-only
import CoreBluetooth
import Foundation
import IOBluetooth
import IOKit
import LauncherCore

/// The consent, and the state of the adapter. CoreBluetooth tells both without
/// waiting; IOBluetooth would stop the calling thread until the person answers.
@MainActor final class MacBluetoothAccess: NSObject, CBCentralManagerDelegate {
  static let shared = MacBluetoothAccess()

  /// macOS ends a process that asks without the sentence for the dialog. Without
  /// Ready's own bundle, as in the unit tests, the dialog would name another app.
  static let usable = Bundle.main.object(forInfoDictionaryKey: "NSBluetoothAlwaysUsageDescription") != nil
    && Bundle.main.bundleURL.pathExtension == "app"
    && Bundle.main.bundleIdentifier?.hasPrefix("app.ready.") == true

  /// Reads the stored choice. Never asks.
  static var consent: ReadyPermissionState {
    guard usable else { return .unavailable }
    switch CBManager.authorization {
    case .allowedAlways: return .authorized
    case .denied: return .denied
    case .restricted: return .restricted
    case .notDetermined: return .unknown
    @unknown default: return .unavailable
    }
  }

  private var central: CBCentralManager?
  var onConsent: (() -> Void)?
  var onState: ((BluetoothState) -> Void)? { didSet { report() } }

  /// The first call without a stored choice shows macOS's question.
  func open() {
    guard Self.usable, central == nil else { return }
    central = CBCentralManager(delegate: self, queue: .main, options: [CBCentralManagerOptionShowPowerAlertKey: false])
  }

  nonisolated func centralManagerDidUpdateState(_ central: CBCentralManager) {
    MainActor.assumeIsolated {
      onConsent?()
      report()
    }
  }

  private func report() {
    switch central?.state {
    case .poweredOn: onState?(.on)
    case .poweredOff: onState?(.off)
    case .unsupported: onState?(.unsupported)
    case .resetting: onState?(.resetting)
    default: break // the first state is still to come, or there is no consent
    }
  }
}

/// macOS's Bluetooth in this user's session. All of IOBluetooth runs on one
/// thread of its own: its calls wait for the system service.
@MainActor final class MacBluetooth: BluetoothSystem {
  var onEvent: ((BluetoothEvent) -> Void)?
  let canForget = MacBluetoothAccess.usable && IOBluetoothDevice.instancesRespond(to: BluetoothWorker.remove)

  /// Undocumented, like the switch of every tool that has one. Missing: no switch.
  private typealias SetPower = @convention(c) (Int32) -> Int32
  private let power: SetPower? = MacBluetoothAccess.usable
    ? dlsym(UnsafeMutableRawPointer(bitPattern: -2), "IOBluetoothPreferenceSetControllerPowerState").map { unsafeBitCast($0, to: SetPower.self) }
    : nil
  var canSwitchPower: Bool { power != nil }
  private var worker: BluetoothWorker?

  func observe() {
    guard worker == nil, MacBluetoothAccess.consent == .authorized else { return }
    let access = MacBluetoothAccess.shared
    access.open()
    access.onState = { [weak self] state in
      guard let self else { return }
      // Its first call waits until the adapter has a state, so not before it.
      if self.worker == nil, state != .unsupported {
        self.worker = BluetoothWorker { [weak self] event in
          DispatchQueue.main.async { MainActor.assumeIsolated { self?.onEvent?(event) } }
        }
        self.worker?.perform { $0.observe() }
      }
      if state != .on { self.worker?.perform { $0.reset() } }
      self.onEvent?(.state(state))
    }
  }

  /// Returns at once; the new state arrives as an event, or never.
  func setPower(_ on: Bool) {
    guard let power else { return }
    worker?.perform { _ in _ = power(on ? 1 : 0) }
  }

  func refresh() { worker?.perform { $0.refresh() } }
  func search(_ on: Bool) { worker?.perform { $0.search(on) } }
  func connect(_ id: String) { worker?.perform { $0.connect(id) } }
  func disconnect(_ id: String) { worker?.perform { $0.disconnect(id) } }
  func pair(_ id: String) { worker?.perform { $0.pair(id) } }
  func answer(_ answer: BluetoothAnswer, to id: String) { worker?.perform { $0.answer(answer, to: id) } }
  func cancelPairing(_ id: String) { worker?.perform { $0.cancelPairing(id) } }
  func forget(_ id: String) { worker?.perform { $0.forget(id) } }
}

/// Everything here runs on the thread of `perform`. The callbacks of
/// IOBluetooth, some of which come on the main thread, go through it too.
private final class BluetoothWorker: NSObject, IOBluetoothDeviceInquiryDelegate, IOBluetoothDevicePairDelegate {
  /// IOBluetoothDevice has no public way to undo a pairing.
  static let remove = NSSelectorFromString("remove")

  private let deliver: (BluetoothEvent) -> Void
  private var loop: CFRunLoop?
  private var inquiry: IOBluetoothDeviceInquiry?
  private var pairer: IOBluetoothDevicePair?
  private var ended: IOBluetoothDevicePair?
  /// The person has not compared the codes yet, and the pairing ended meanwhile.
  private var asked = false, over = false
  /// Found by the search. A device that is not paired cannot be made from its
  /// address alone: that would lose how it was found.
  private var seen = [String: IOBluetoothDevice]()
  private var details = [String: BluetoothReport.Entry]()
  private var watched = [String: IOBluetoothUserNotification]()
  private var observers = [Any]()

  init(deliver: @escaping (BluetoothEvent) -> Void) {
    self.deliver = deliver
    super.init()
    let ready = DispatchSemaphore(value: 0)
    let thread = Thread { [weak self] in
      let loop = CFRunLoopGetCurrent()
      var source = CFRunLoopSourceContext()
      CFRunLoopAddSource(loop, CFRunLoopSourceCreate(nil, 0, &source), .defaultMode) // keeps the loop alive
      self?.loop = loop
      ready.signal()
      CFRunLoopRun()
    }
    thread.name = "app.ready.bluetooth"
    thread.qualityOfService = .userInitiated
    thread.start()
    ready.wait()
  }

  func perform(_ work: @escaping (BluetoothWorker) -> Void) {
    guard let loop else { return }
    CFRunLoopPerformBlock(loop, CFRunLoopMode.defaultMode.rawValue) { autoreleasepool { work(self) } }
    CFRunLoopWakeUp(loop)
  }

  // MARK: Devices

  func observe() {
    if let note = IOBluetoothDevice.register(forConnectNotifications: self, selector: #selector(connected(_:device:))) { observers.append(note) }
    let center = NotificationCenter.default
    for name in [kIOBluetoothDeviceNotificationNameConnected, kIOBluetoothDeviceNotificationNameDisconnected, kIOBluetoothDeviceNameChangedNotification] {
      observers.append(center.addObserver(forName: Notification.Name(name), object: nil, queue: nil) { [weak self] _ in
        self?.perform { $0.publish() }
      })
    }
    refresh()
  }

  @objc private func connected(_ note: IOBluetoothUserNotification, device: IOBluetoothDevice) { perform { $0.publish() } }
  @objc private func disconnected(_ note: IOBluetoothUserNotification, device: IOBluetoothDevice) {
    note.unregister()
    perform {
      if let id = $0.id(of: device) { $0.watched[id] = nil }
      $0.publish()
    }
  }

  /// First what is known at once, then with the batteries.
  func refresh() {
    publish()
    let before = details
    details = BluetoothReport.read()
    if details != before { publish() }
  }

  private func id(of device: IOBluetoothDevice) -> String? { device.addressString.flatMap(BluetoothDevice.address) }

  private func publish() {
    let devices = (IOBluetoothDevice.pairedDevices() as? [IOBluetoothDevice] ?? []).compactMap { device -> BluetoothDevice? in
      guard let id = id(of: device) else { return nil }
      let connected = device.isConnected()
      if connected, watched[id] == nil {
        watched[id] = device.register(forDisconnectNotification: self, selector: #selector(disconnected(_:device:)))
      }
      return describe(device, id: id, paired: true, connected: connected)
    }
    deliver(.devices(devices))
  }

  private func describe(_ device: IOBluetoothDevice, id: String, paired: Bool, connected: Bool) -> BluetoothDevice {
    let name = device.name ?? "", entry = details[id]
    var kind = BluetoothDevice.Kind(major: device.deviceClassMajor, minor: device.deviceClassMinor, name: name)
    if kind == .other, let known = entry?.kind { kind = known }
    return BluetoothDevice(id: id, name: name, kind: kind, paired: paired, connected: connected, battery: connected ? entry?.battery : nil)
  }

  private func device(_ id: String) -> IOBluetoothDevice? {
    (IOBluetoothDevice.pairedDevices() as? [IOBluetoothDevice])?.first { self.id(of: $0) == id } ?? seen[id]
  }

  /// The adapter went off: nothing under way can end.
  func reset() {
    search(false)
    stopPairing()
    seen.removeAll()
  }

  // MARK: Search

  func search(_ on: Bool) {
    guard on else {
      inquiry?.delegate = nil
      _ = inquiry?.stop()
      inquiry = nil
      return
    }
    guard inquiry == nil, let next = IOBluetoothDeviceInquiry(delegate: self) else { return }
    next.searchType = IOBluetoothDeviceSearchTypes(kIOBluetoothDeviceSearchClassic.rawValue | kIOBluetoothDeviceSearchLE.rawValue)
    next.inquiryLength = 10
    next.updateNewDeviceNames = true
    inquiry = next
    if next.start() != kIOReturnSuccess {
      inquiry = nil
      deliver(.searchEnded(failed: true))
    }
  }

  private func found(_ device: IOBluetoothDevice?) {
    guard let device else { return }
    perform {
      guard $0.inquiry != nil, let id = $0.id(of: device) else { return }
      $0.seen[id] = device
      $0.deliver(.found($0.describe(device, id: id, paired: false, connected: false)))
    }
  }
  func deviceInquiryDeviceFound(_ sender: IOBluetoothDeviceInquiry!, device: IOBluetoothDevice!) { found(device) }
  func deviceInquiryDeviceNameUpdated(_ sender: IOBluetoothDeviceInquiry!, device: IOBluetoothDevice!, devicesRemaining: UInt32) { found(device) }
  func deviceInquiryComplete(_ sender: IOBluetoothDeviceInquiry!, error: IOReturn, aborted: Bool) {
    perform {
      guard let current = $0.inquiry, current === sender else { return } // stopped here: nobody waits for it
      $0.inquiry = nil
      $0.deliver(.searchEnded(failed: error != kIOReturnSuccess && !aborted))
    }
  }

  // MARK: Connection

  func connect(_ id: String) {
    guard let device = device(id) else { deliver(.connected(id, .unreachable)); return }
    // With a target it returns at once and connectionComplete has the result.
    let result = device.openConnection(self)
    if result != kIOReturnSuccess { deliver(.connected(id, Self.failure(result))) }
  }

  @objc func connectionComplete(_ device: IOBluetoothDevice!, status: IOReturn) {
    guard let device else { return }
    perform {
      guard let id = $0.id(of: device) else { return }
      $0.deliver(.connected(id, status == kIOReturnSuccess ? nil : Self.failure(status)))
      $0.publish()
    }
  }

  func disconnect(_ id: String) {
    ended = nil
    _ = device(id)?.closeConnection()
    publish()
  }

  func forget(_ id: String) {
    ended = nil
    device(id).map(unpair)
    publish()
  }

  private func unpair(_ device: IOBluetoothDevice) {
    guard device.responds(to: Self.remove), let method = device.method(for: Self.remove) else { return }
    typealias Remove = @convention(c) (AnyObject, Selector) -> Void
    unsafeBitCast(method, to: Remove.self)(device, Self.remove)
  }

  // MARK: Pairing

  func pair(_ id: String) {
    search(false)
    stopPairing()
    guard let device = device(id), let next = IOBluetoothDevicePair(device: device) else { deliver(.paired(id, .unreachable)); return }
    next.delegate = self
    pairer = next
    let result = next.start()
    if result != kIOReturnSuccess {
      stopPairing()
      deliver(.paired(id, Self.failure(result)))
    }
  }

  private func stopPairing() {
    ended = nil
    guard let pairer else { return }
    self.pairer = nil
    if asked { pairer.replyUserConfirmation(false) }
    asked = false
    over = false
    pairer.delegate = nil
    pairer.stop()
  }

  func answer(_ answer: BluetoothAnswer, to id: String) {
    guard let pairer, pairer.device().flatMap(self.id) == id else { return }
    switch answer {
    case .confirm:
      asked = false
      pairer.replyUserConfirmation(true)
      if over { end() }
    case .code(let text): send(code: text, to: pairer)
    }
  }

  private func send(code: String, to pairer: IOBluetoothDevicePair) {
    var pin = BluetoothPINCode(), length = 0
    withUnsafeMutableBytes(of: &pin) { room in
      for byte in code.utf8.prefix(room.count) { room[length] = byte; length += 1 }
    }
    pairer.replyPINCode(numericCast(length), pinCode: &pin)
  }

  func cancelPairing(_ id: String) {
    let device = pairer?.device() ?? device(id)
    stopPairing()
    // macOS may have accepted the codes by itself while the person compared them.
    if let device, device.isPaired() { unpair(device) }
  }

  /// WORK for the pairing under way, and not for one that was cancelled.
  private func pairing(_ sender: Any!, _ work: @escaping (BluetoothWorker, IOBluetoothDevicePair, String) -> Void) {
    let sender = sender as AnyObject
    perform {
      guard let pairer = $0.pairer, pairer === sender, let id = pairer.device().flatMap($0.id) else { return }
      work($0, pairer, id)
    }
  }

  func devicePairingPINCodeRequest(_ sender: Any!) {
    pairing(sender) { worker, pairer, id in
      // An old keyboard has no code: the Mac makes one, to be typed on it.
      if let device = pairer.device(), BluetoothDevice.Kind(major: device.deviceClassMajor, minor: device.deviceClassMinor, name: "") == .keyboard {
        let code = String(format: "%06d", Int.random(in: 0..<1_000_000))
        worker.send(code: code, to: pairer)
        worker.deliver(.question(id, .show(code)))
      } else { worker.deliver(.question(id, .enter)) }
    }
  }
  func devicePairingUserConfirmationRequest(_ sender: Any!, numericValue: BluetoothNumericValue) {
    pairing(sender) { worker, _, id in
      worker.asked = true
      worker.deliver(.question(id, .compare(String(format: "%06u", numericValue))))
    }
  }
  func devicePairingUserPasskeyNotification(_ sender: Any!, passkey: BluetoothPasskey) {
    pairing(sender) { worker, _, id in worker.deliver(.question(id, .show(String(format: "%06u", passkey)))) }
  }
  func devicePairingFinished(_ sender: Any!, error: IOReturn) {
    pairing(sender) { worker, pairer, id in
      let failed = error != kIOReturnSuccess && !pairer.device().isPaired()
      if failed || !worker.asked { worker.end() } else { worker.over = true }
      worker.deliver(.paired(id, failed ? Self.failure(error) : nil))
    }
  }

  /// The pairing is over. When its object goes it lets go of a Low Energy device,
  /// which by then has to be in the hands of macOS's own input service.
  private func end() {
    guard let pairer else { return }
    pairer.delegate = nil
    ended = pairer
    self.pairer = nil
    asked = false
    over = false
    DispatchQueue.main.asyncAfter(deadline: .now() + 10) { [weak self] in
      self?.perform { if $0.ended === pairer { $0.ended = nil } }
    }
  }

  private static func failure(_ code: IOReturn) -> BluetoothFailure {
    // Codes of the Bluetooth controller, or an error of IOKit.
    switch Int(code) {
    case kBluetoothHCIErrorAuthenticationFailure, kBluetoothHCIErrorKeyMissing, kBluetoothHCIErrorHostRejectedSecurityReasons,
         kBluetoothHCIErrorPairingNotAllowed: return .refused
    case kBluetoothHCIErrorPageTimeout, kBluetoothHCIErrorConnectionTimeout, kBluetoothHCIErrorHostTimeout: return .unreachable
    default: return .other
    }
  }
}

extension BluetoothReport {
  /// The two public sources of batteries. Neither needs the consent: the
  /// profiler is a tool of macOS, and the registry lists input devices.
  static func read() -> [String: Entry] {
    var result = [String: Entry]()
    let tool = Process(), pipe = Pipe()
    tool.executableURL = URL(fileURLWithPath: "/usr/sbin/system_profiler")
    tool.arguments = ["-json", "SPBluetoothDataType"]
    tool.standardOutput = pipe
    tool.standardError = FileHandle.nullDevice
    if (try? tool.run()) != nil {
      let limit = DispatchWorkItem { if tool.isRunning { tool.terminate() } }
      DispatchQueue.global().asyncAfter(deadline: .now() + 5, execute: limit)
      let data = pipe.fileHandleForReading.readDataToEndOfFile()
      tool.waitUntilExit()
      limit.cancel()
      if tool.terminationStatus == 0 { result = parse(data) }
    }
    var list: io_iterator_t = 0
    guard IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("AppleDeviceManagementHIDEventService"), &list) == KERN_SUCCESS else { return result }
    defer { IOObjectRelease(list) }
    while case let service = IOIteratorNext(list), service != 0 {
      func value(_ key: String) -> Any? { IORegistryEntryCreateCFProperty(service, key as CFString, nil, 0)?.takeRetainedValue() }
      if let id = (value("DeviceAddress") as? String).flatMap(BluetoothDevice.address), let level = BluetoothBattery.percent(value("BatteryPercent")),
         result[id]?.battery == nil { result[id, default: Entry()].battery = BluetoothBattery(main: level) }
      IOObjectRelease(service)
    }
    return result
  }
}

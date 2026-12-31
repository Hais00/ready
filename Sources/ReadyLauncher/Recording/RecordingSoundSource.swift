// SPDX-License-Identifier: GPL-3.0-only
import AVFoundation
import CoreAudio
import LauncherCore
@preconcurrency import ScreenCaptureKit

protocol RecordingSoundSource: AnyObject {
  /// Blocks arrive on a queue of the source, never after `stop` returned.
  func start(deliver: @escaping (RecordingSound) -> Void) throws
  func stop()
}

/// macOS asks separately for the sound of other processes ("registrazione dell'audio di sistema").
/// The consent has no public query: the same call the Privacy panel's list is based on tells the
/// state without asking, and recording works without it, with Ready's own sound only.
enum ReadySystemAudioAccess {
  enum State { case granted, denied, unknown }
  private static let service = "kTCCServiceAudioCapture" as CFString
  private static let library = dlopen("/System/Library/PrivateFrameworks/TCC.framework/TCC", RTLD_LAZY)

  static var available: Bool {
    guard let library else { return false }
    return dlsym(library, "TCCAccessPreflight") != nil && dlsym(library, "TCCAccessRequest") != nil
  }

  static var state: State {
    typealias Preflight = @convention(c) (CFString, CFDictionary?) -> Int32
    guard let library, let symbol = dlsym(library, "TCCAccessPreflight") else { return .unknown }
    switch unsafeBitCast(symbol, to: Preflight.self)(service, nil) {
    case 0: return .granted
    case 1: return .denied
    default: return .unknown
    }
  }

  /// The question needs its text in Info.plist, and is Ready's only when macOS attributes this
  /// process to Ready itself: a test or a start from a terminal would ask for another app.
  @MainActor static var canAsk: Bool {
    Bundle.main.object(forInfoDictionaryKey: "NSAudioCaptureUsageDescription") != nil && library != nil
      && ReadySystemPermissions.selfResponsible() != false
  }

  /// Shows macOS's question once. COMPLETION runs on the main thread.
  @MainActor static func request(_ completion: @escaping @MainActor (Bool) -> Void) {
    typealias Request = @convention(c) (CFString, CFDictionary?, @escaping @convention(block) (Bool) -> Void) -> Void
    func reply(_ granted: Bool) { DispatchQueue.main.async { MainActor.assumeIsolated { completion(granted) } } }
    guard canAsk, let library, let symbol = dlsym(library, "TCCAccessRequest") else { reply(false); return }
    unsafeBitCast(symbol, to: Request.self)(service, nil) { reply($0) }
  }
}

/// Everything Ready, its games and its web pages play, mixed by Core Audio before the volume and
/// without touching what is heard. Processes that begin to play later join the same tap.
@available(macOS 14.2, *)
final class ProcessTapSoundSource: RecordingSoundSource, @unchecked Sendable {
  private let queue = DispatchQueue(label: "app.ready.recording.sound", qos: .userInitiated)
  private var tap = AudioObjectID(kAudioObjectUnknown)
  private var device = AudioObjectID(kAudioObjectUnknown)
  private var procedure: AudioDeviceIOProcID?
  private var description: CATapDescription?
  private var listener: AudioObjectPropertyListenerBlock?
  private var rate = RecordingSoundTrack.rate
  private var deliver: ((RecordingSound) -> Void)?
  private(set) var processes = [AudioObjectID]()

  deinit { stop() }

  private static func check(_ status: OSStatus, _ step: String) throws {
    guard status == noErr else { throw RecordingError(detail: "Core Audio \(step) (\(status))") }
  }

  private static func address(_ selector: AudioObjectPropertySelector) -> AudioObjectPropertyAddress {
    .init(mSelector: selector, mScope: kAudioObjectPropertyScopeGlobal, mElement: kAudioObjectPropertyElementMain)
  }

  /// The processes of Ready that Core Audio knows now.
  static func members() -> [AudioObjectID] {
    var property = address(kAudioHardwarePropertyProcessObjectList), size: UInt32 = 0
    let system = AudioObjectID(kAudioObjectSystemObject)
    guard AudioObjectGetPropertyDataSize(system, &property, 0, nil, &size) == noErr, size > 0 else { return [] }
    var list = [AudioObjectID](repeating: 0, count: Int(size) / MemoryLayout<AudioObjectID>.stride)
    guard AudioObjectGetPropertyData(system, &property, 0, nil, &size, &list) == noErr else { return [] }
    return list.prefix(Int(size) / MemoryLayout<AudioObjectID>.stride).filter { object in
      var property = address(kAudioProcessPropertyPID), pid: pid_t = 0, size = UInt32(MemoryLayout<pid_t>.size)
      return AudioObjectGetPropertyData(object, &property, 0, nil, &size, &pid) == noErr && ReadyProcessFamily.contains(pid)
    }.sorted()
  }

  func start(deliver: @escaping (RecordingSound) -> Void) throws {
    try queue.sync {
      self.deliver = deliver
      do { try open() } catch { close(); throw error }
    }
  }

  func stop() { queue.sync { close() } }

  private func open() throws {
    processes = Self.members()
    let description = CATapDescription(stereoMixdownOfProcesses: processes)
    description.uuid = UUID()
    description.name = "Ready"
    description.isPrivate = true
    description.muteBehavior = .unmuted
    self.description = description
    try Self.check(AudioHardwareCreateProcessTap(description, &tap), "tap")
    var format = AudioStreamBasicDescription(), size = UInt32(MemoryLayout<AudioStreamBasicDescription>.size)
    var property = Self.address(kAudioTapPropertyFormat)
    try Self.check(AudioObjectGetPropertyData(tap, &property, 0, nil, &size, &format), "tap format")
    guard format.mFormatID == kAudioFormatLinearPCM, format.mFormatFlags & kAudioFormatFlagIsFloat != 0,
          format.mBitsPerChannel == 32, format.mSampleRate > 0 else { throw RecordingError(detail: "Core Audio tap format") }
    rate = format.mSampleRate
    // Only the tap: no output device belongs to it, so another output does not end it.
    let aggregate: [String: Any] = [
      kAudioAggregateDeviceNameKey: "Ready",
      kAudioAggregateDeviceUIDKey: "app.ready.recording." + UUID().uuidString,
      kAudioAggregateDeviceIsPrivateKey: true,
      kAudioAggregateDeviceIsStackedKey: false,
      kAudioAggregateDeviceTapAutoStartKey: false,
      kAudioAggregateDeviceTapListKey: [[
        kAudioSubTapUIDKey: description.uuid.uuidString,
        kAudioSubTapDriftCompensationKey: false,
      ]],
    ]
    try Self.check(AudioHardwareCreateAggregateDevice(aggregate as CFDictionary, &device), "aggregate device")
    try Self.check(AudioDeviceCreateIOProcIDWithBlock(&procedure, device, queue) { [weak self] _, input, time, _, _ in
      self?.receive(input, time)
    }, "input")
    try Self.check(AudioDeviceStart(device, procedure), "start")
    let changed: AudioObjectPropertyListenerBlock = { [weak self] _, _ in self?.refresh() }
    var list = Self.address(kAudioHardwarePropertyProcessObjectList)
    if AudioObjectAddPropertyListenerBlock(AudioObjectID(kAudioObjectSystemObject), &list, queue, changed) == noErr {
      listener = changed
    }
  }

  private func close() {
    deliver = nil
    if let listener {
      var list = Self.address(kAudioHardwarePropertyProcessObjectList)
      AudioObjectRemovePropertyListenerBlock(AudioObjectID(kAudioObjectSystemObject), &list, queue, listener)
    }
    listener = nil
    if device != kAudioObjectUnknown {
      if let procedure {
        AudioDeviceStop(device, procedure)
        AudioDeviceDestroyIOProcID(device, procedure)
      }
      AudioHardwareDestroyAggregateDevice(device)
    }
    procedure = nil
    device = AudioObjectID(kAudioObjectUnknown)
    if tap != kAudioObjectUnknown { AudioHardwareDestroyProcessTap(tap) }
    tap = AudioObjectID(kAudioObjectUnknown)
    description = nil
  }

  /// A game or a page that plays its first sound appears in the list then.
  private func refresh() {
    guard let description, tap != kAudioObjectUnknown else { return }
    let now = Self.members()
    guard now != processes else { return }
    description.processes = now
    var property = Self.address(kAudioTapPropertyDescription)
    var value = description
    let status = withUnsafePointer(to: &value) {
      AudioObjectSetPropertyData(tap, &property, 0, nil, UInt32(MemoryLayout<CATapDescription>.stride), $0)
    }
    if status == noErr { processes = now }
    else { FileHandle.standardError.write(Data("READY_RECORDING tap update=\(status)\n".utf8)) }
  }

  private func receive(_ input: UnsafePointer<AudioBufferList>, _ time: UnsafePointer<AudioTimeStamp>) {
    guard let deliver, time.pointee.mFlags.contains(.hostTimeValid) else { return }
    let buffers = UnsafeMutableAudioBufferListPointer(UnsafeMutablePointer(mutating: input))
    guard let first = buffers.first, let data = first.mData, first.mNumberChannels > 0 else { return }
    let channels = Int(first.mNumberChannels)
    let frames = Int(first.mDataByteSize) / (4 * channels)
    guard frames > 0 else { return }
    let left = data.assumingMemoryBound(to: Float.self)
    let split = channels == 1 && buffers.count > 1 ? buffers[1].mData?.assumingMemoryBound(to: Float.self) : nil
    let samples = [Float](unsafeUninitializedCapacity: frames * 2) { result, count in
      for frame in 0..<frames {
        result[2 * frame] = left[frame * channels]
        result[2 * frame + 1] = split?[frame] ?? left[frame * channels + (channels > 1 ? 1 : 0)]
      }
      count = frames * 2
    }
    guard let host = RecordingClock.nanoseconds(CMClockMakeHostTimeFromSystemUnits(time.pointee.mHostTime)) else { return }
    deliver(RecordingSound(samples: samples, rate: rate, time: host))
  }
}

/// Without the consent: ScreenCaptureKit gives a process the sound it plays itself. That is the
/// interface, Linux games and Linux web pages; Windows games and WebKit play from other processes.
final class OwnSoundSource: NSObject, RecordingSoundSource, SCStreamOutput, SCStreamDelegate, @unchecked Sendable {
  private let window: @MainActor () -> NSWindow?
  private let queue = DispatchQueue(label: "app.ready.recording.sound", qos: .userInitiated)
  private var deliver: ((RecordingSound) -> Void)?
  private let lock = NSLock()
  private var stream: SCStream?
  private var stopped = false

  init(window: @escaping @MainActor () -> NSWindow?) { self.window = window }

  func start(deliver: @escaping (RecordingSound) -> Void) throws {
    queue.sync { self.deliver = deliver }
    Task { @MainActor in
      do { try await begin() }
      catch { FileHandle.standardError.write(Data("READY_RECORDING own sound error=\(error.localizedDescription)\n".utf8)) }
    }
  }

  @MainActor private func begin() async throws {
    guard let number = window()?.windowNumber, number > 0 else { return }
    let content: SCShareableContent
    if #available(macOS 14.4, *) { content = try await SCShareableContent.currentProcess }
    else { content = try await SCShareableContent.current }
    guard let own = content.windows.first(where: { $0.windowID == CGWindowID(number) }) else { return }
    let configuration = SCStreamConfiguration()
    // A stream always has a picture; nobody reads this one.
    configuration.width = 16
    configuration.height = 16
    configuration.minimumFrameInterval = CMTime(value: 1, timescale: 1)
    configuration.capturesAudio = true
    configuration.sampleRate = RecordingWriter.soundRate
    configuration.channelCount = 2
    configuration.excludesCurrentProcessAudio = false
    let stream = SCStream(filter: SCContentFilter(desktopIndependentWindow: own), configuration: configuration, delegate: self)
    try stream.addStreamOutput(self, type: .audio, sampleHandlerQueue: queue)
    try await stream.startCapture()
    let late = lock.withLock {
      if !stopped { self.stream = stream }
      return stopped
    }
    if late { try? await stream.stopCapture() }
  }

  func stop() {
    let current = lock.withLock {
      stopped = true
      defer { stream = nil }
      return stream
    }
    queue.sync { deliver = nil }
    current?.stopCapture { _ in }
  }

  func stream(_ stream: SCStream, didStopWithError error: Error) {
    FileHandle.standardError.write(Data("READY_RECORDING own sound ended=\(error.localizedDescription)\n".utf8))
  }

  func stream(_ stream: SCStream, didOutputSampleBuffer sample: CMSampleBuffer, of type: SCStreamOutputType) {
    guard type == .audio, let deliver, sample.numSamples > 0, let time = RecordingClock.nanoseconds(sample.presentationTimeStamp),
          let format = sample.formatDescription?.audioStreamBasicDescription, format.mBitsPerChannel == 32 else { return }
    let frames = sample.numSamples
    let samples: [Float]? = try? sample.withAudioBufferList { list, _ in
      guard let first = list.first, let data = first.mData?.assumingMemoryBound(to: Float.self) else { return [] }
      let channels = Int(first.mNumberChannels)
      guard channels > 0, Int(first.mDataByteSize) >= frames * channels * 4 else { return [] }
      let split = channels == 1 && list.count > 1 ? list[1].mData?.assumingMemoryBound(to: Float.self) : nil
      return [Float](unsafeUninitializedCapacity: frames * 2) { result, count in
        for frame in 0..<frames {
          result[2 * frame] = data[frame * channels]
          result[2 * frame + 1] = split?[frame] ?? data[frame * channels + (channels > 1 ? 1 : 0)]
        }
        count = frames * 2
      }
    }
    guard let samples, !samples.isEmpty else { return }
    deliver(RecordingSound(samples: samples, rate: format.mSampleRate, time: time))
  }
}

// SPDX-License-Identifier: GPL-3.0-only
import AVFoundation
import Darwin
import LauncherCore

/// One movie file. Pictures are copied as they were encoded, sound becomes AAC. The file is
/// written in fragments of a second, each complete with its index: what is on disk plays, also
/// when Ready or the Mac stops without closing it. Used from one queue.
final class RecordingWriter {
  static let soundRate = 48_000
  /// The ticks of the picture track: exact for 24, 30, 60, 120 and 240 pictures per second.
  private static let ticks: Int32 = 240_000

  let url: URL
  let origin: UInt64
  let format: CMVideoFormatDescription
  private let writer: AVAssetWriter
  private let video: AVAssetWriterInput
  private let audio: AVAssetWriterInput?
  private let soundFormat: CMAudioFormatDescription?
  /// A picture lasts until the next one, so the newest waits for it.
  private var held: RecordingPicture?
  private var lastTick: Int64 = -1
  private var pictures = [CMSampleBuffer](), sounds = [CMSampleBuffer]()
  private(set) var pictureCount = 0
  private(set) var end: UInt64
  private let sync: Int32

  /// FIRST must be a key picture; its time becomes the start of the file.
  init(url: URL, first: RecordingPicture, sound: Bool, bitRate: Int = 256_000) throws {
    self.url = url
    origin = first.time
    end = first.time
    format = first.format
    writer = try AVAssetWriter(outputURL: url, fileType: .mov)
    writer.movieFragmentInterval = CMTime(value: 1, timescale: 1)
    writer.movieTimeScale = Self.ticks
    video = AVAssetWriterInput(mediaType: .video, outputSettings: nil, sourceFormatHint: first.format)
    video.expectsMediaDataInRealTime = true
    video.mediaTimeScale = Self.ticks
    writer.add(video)
    if sound {
      var description = AudioStreamBasicDescription(mSampleRate: Float64(Self.soundRate), mFormatID: kAudioFormatLinearPCM,
        mFormatFlags: kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked, mBytesPerPacket: 8, mFramesPerPacket: 1,
        mBytesPerFrame: 8, mChannelsPerFrame: 2, mBitsPerChannel: 32, mReserved: 0)
      var layout = AudioChannelLayout()
      layout.mChannelLayoutTag = kAudioChannelLayoutTag_Stereo
      var format: CMAudioFormatDescription?
      CMAudioFormatDescriptionCreate(allocator: nil, asbd: &description, layoutSize: MemoryLayout<AudioChannelLayout>.size,
        layout: &layout, magicCookieSize: 0, magicCookie: nil, extensions: nil, formatDescriptionOut: &format)
      let input = AVAssetWriterInput(mediaType: .audio, outputSettings: [
        AVFormatIDKey: kAudioFormatMPEG4AAC, AVSampleRateKey: Self.soundRate, AVNumberOfChannelsKey: 2,
        AVEncoderBitRateKey: bitRate,
      ], sourceFormatHint: format)
      input.expectsMediaDataInRealTime = true
      writer.add(input)
      audio = input
      soundFormat = format
    } else {
      audio = nil
      soundFormat = nil
    }
    guard writer.startWriting() else { throw writer.error ?? RecordingError(loc("Il file della registrazione non può essere creato.")) }
    writer.startSession(atSourceTime: .zero)
    sync = open(url.path, O_RDONLY | O_CLOEXEC)
    append(first)
  }

  deinit { if sync >= 0 { close(sync) } }

  var error: Error? { writer.status == .failed ? writer.error ?? RecordingError(loc("il file non può essere scritto")) : nil }
  /// What waits for the disk. It stays near zero unless the disk is slower than the recording.
  var waiting: Int { pictures.count + sounds.count }

  func append(_ picture: RecordingPicture) {
    if let previous = held { queue(previous, until: picture.time) }
    held = picture
    end = max(end, picture.time)
    drain()
  }

  private func tick(_ time: UInt64) -> Int64 {
    let elapsed = time > origin ? time - origin : 0
    return Int64((Double(elapsed) * Double(Self.ticks) / 1e9).rounded())
  }

  private func queue(_ picture: RecordingPicture, until next: UInt64) {
    let start = max(tick(picture.time), lastTick + 1)
    lastTick = start
    var timing = CMSampleTimingInfo(duration: CMTime(value: max(1, tick(next) - start), timescale: Self.ticks),
      presentationTimeStamp: CMTime(value: start, timescale: Self.ticks), decodeTimeStamp: .invalid)
    var size = picture.bytes, sample: CMSampleBuffer?
    let status = CMSampleBufferCreateReady(allocator: nil, dataBuffer: picture.data, formatDescription: picture.format,
      sampleCount: 1, sampleTimingEntryCount: 1, sampleTimingArray: &timing, sampleSizeEntryCount: 1,
      sampleSizeArray: &size, sampleBufferOut: &sample)
    guard status == noErr, let sample else { return }
    if !picture.isKey, let list = CMSampleBufferGetSampleAttachmentsArray(sample, createIfNecessary: true) {
      let attachments = unsafeBitCast(CFArrayGetValueAtIndex(list, 0), to: CFMutableDictionary.self)
      CFDictionarySetValue(attachments, Unmanaged.passUnretained(kCMSampleAttachmentKey_NotSync).toOpaque(),
        Unmanaged.passUnretained(kCFBooleanTrue).toOpaque())
    }
    pictures.append(sample)
    pictureCount += 1
  }

  /// Interleaved stereo at `soundRate`. FRAME counts from the start of the file, without gaps.
  func append(sound: UnsafeBufferPointer<Float>, frame: Int64) {
    guard let soundFormat, !sound.isEmpty else { return }
    let size = sound.count * MemoryLayout<Float>.stride
    guard let memory = malloc(size) else { return }
    memcpy(memory, sound.baseAddress!, size)
    guard let block = try? AnnexB.block(memory, size) else { return }
    var sample: CMSampleBuffer?
    let status = CMAudioSampleBufferCreateReadyWithPacketDescriptions(allocator: nil, dataBuffer: block,
      formatDescription: soundFormat, sampleCount: sound.count / 2,
      presentationTimeStamp: CMTime(value: frame, timescale: Int32(Self.soundRate)), packetDescriptions: nil,
      sampleBufferOut: &sample)
    guard status == noErr, let sample else { return }
    sounds.append(sample)
    drain()
  }

  func drain() {
    guard writer.status == .writing else { return }
    Self.move(&pictures, to: video)
    if let audio { Self.move(&sounds, to: audio) }
  }

  private static func move(_ list: inout [CMSampleBuffer], to input: AVAssetWriterInput) {
    var count = 0
    while count < list.count, input.isReadyForMoreMediaData, input.append(list[count]) { count += 1 }
    if count > 0 { list.removeFirst(count) }
  }

  /// Hands the written fragments to the disk itself: a power cut loses what macOS still held.
  func flush() { if sync >= 0 { fsync(sync) } }

  /// Ends the file at TIME and calls COMPLETION on any thread with the error, if there was one.
  func finish(at time: UInt64, on queue: DispatchQueue, completion: @escaping (Error?) -> Void) {
    end = max(end, time)
    if let last = held { self.queue(last, until: max(end, last.time + 1_000_000)) }
    held = nil
    let begin = RecordingClock.now
    func close() {
      drain()
      // The inputs take what is left as fast as the disk does.
      if writer.status == .writing, waiting > 0, RecordingClock.now - begin < 5_000_000_000 {
        queue.asyncAfter(deadline: .now() + .milliseconds(5)) { close() }
        return
      }
      guard writer.status == .writing else { completion(writer.error ?? RecordingError(detail: "writer status \(writer.status.rawValue)")); return }
      video.markAsFinished()
      audio?.markAsFinished()
      writer.endSession(atSourceTime: CMTime(value: tick(end), timescale: Self.ticks))
      writer.finishWriting { [writer] in completion(writer.status == .completed ? nil : writer.error ?? RecordingError(loc("il file non è stato completato"))) }
    }
    close()
  }
}

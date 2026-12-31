// SPDX-License-Identifier: GPL-3.0-only
import CoreMedia
import Foundation
import LauncherCore
import VideoToolbox

/// The Mac's media engine. A software encoder is refused: it would take the CPU from the game.
final class PictureEncoder {
  enum Outcome { case taken, busy }
  private let session: VTCompressionSession
  private let deliver: (RecordingPicture) -> Void
  private let failed: (OSStatus) -> Void
  private let lock = NSLock()
  private var waiting = 0
  private var broken = false
  /// Each waiting picture keeps one of the capture's few surfaces.
  private let limit: Int

  /// DELIVER and FAILED run on the encoder's own thread, in order.
  init(_ request: RecordingRequest, frameRate: Double, limit: Int = 4,
       deliver: @escaping (RecordingPicture) -> Void, failed: @escaping (OSStatus) -> Void) throws {
    self.deliver = deliver
    self.failed = failed
    self.limit = limit
    let hevc = request.codec == .hevc
    var created: VTCompressionSession?
    let status = VTCompressionSessionCreate(allocator: nil, width: Int32(request.width), height: Int32(request.height),
      codecType: hevc ? kCMVideoCodecType_HEVC : kCMVideoCodecType_H264,
      encoderSpecification: [kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder: true] as CFDictionary,
      imageBufferAttributes: nil, compressedDataAllocator: nil, outputCallback: nil, refcon: nil,
      compressionSessionOut: &created)
    guard status == noErr, let created else {
      throw RecordingError(loc("Il codificatore video del Mac non accetta %1$@×%2$@ (codice %3$@).",
        "\(request.width)", "\(request.height)", "\(status)"))
    }
    session = created
    let properties: [CFString: Any] = [
      kVTCompressionPropertyKey_RealTime: true,
      // Without later references a file cut anywhere still shows every picture it holds.
      kVTCompressionPropertyKey_AllowFrameReordering: false,
      kVTCompressionPropertyKey_ProfileLevel: hevc ? kVTProfileLevel_HEVC_Main_AutoLevel : kVTProfileLevel_H264_High_AutoLevel,
      kVTCompressionPropertyKey_AverageBitRate: request.bitsPerSecond,
      // A scene change may take twice the average, for one second.
      kVTCompressionPropertyKey_DataRateLimits: [request.bitsPerSecond / 4, 1],
      kVTCompressionPropertyKey_ExpectedFrameRate: frameRate,
      kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration: 2,
      kVTCompressionPropertyKey_MaxKeyFrameInterval: Int(frameRate * 2),
      kVTCompressionPropertyKey_ColorPrimaries: kCMFormatDescriptionColorPrimaries_ITU_R_709_2,
      // The capture keeps the sRGB values of the interface; every player then shows the same picture.
      kVTCompressionPropertyKey_TransferFunction: kCMFormatDescriptionTransferFunction_sRGB,
      kVTCompressionPropertyKey_YCbCrMatrix: kCMFormatDescriptionYCbCrMatrix_ITU_R_709_2,
    ]
    for (key, value) in properties {
      let result = VTSessionSetProperty(session, key: key, value: value as CFTypeRef)
      if result != noErr, result != kVTPropertyNotSupportedErr {
        VTCompressionSessionInvalidate(session)
        throw RecordingError(loc("Il codificatore video del Mac non si è avviato (codice %1$@).", "\(result)"))
      }
    }
    VTCompressionSessionPrepareToEncodeFrames(session)
  }

  deinit { VTCompressionSessionInvalidate(session) }

  var isHardware: Bool {
    var value: CFTypeRef?
    let status = withUnsafeMutablePointer(to: &value) {
      VTSessionCopyProperty(session, key: kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder,
                            allocator: nil, valueOut: $0)
    }
    return status == noErr && (value as? Bool) == true
  }

  func encode(_ image: CVPixelBuffer, time: UInt64, key: Bool = false) -> Outcome {
    lock.lock()
    guard !broken, waiting < limit else { lock.unlock(); return .busy }
    waiting += 1
    lock.unlock()
    let options = key ? [kVTEncodeFrameOptionKey_ForceKeyFrame: true] as CFDictionary : nil
    let status = VTCompressionSessionEncodeFrame(session, imageBuffer: image,
      presentationTimeStamp: CMTime(value: Int64(time), timescale: 1_000_000_000), duration: .invalid,
      frameProperties: options, infoFlagsOut: nil) { [weak self] status, _, sample in
      self?.finished(status, sample)
    }
    if status != noErr { finished(status, nil) }
    return .taken
  }

  private func finished(_ status: OSStatus, _ sample: CMSampleBuffer?) {
    lock.lock()
    waiting -= 1
    let first = status != noErr && !broken
    if status != noErr { broken = true }
    lock.unlock()
    guard status == noErr else {
      if first { failed(status) }
      return
    }
    guard let sample, let data = sample.dataBuffer, let format = sample.formatDescription,
          let time = RecordingClock.nanoseconds(sample.presentationTimeStamp) else { return }
    let attachments = CMSampleBufferGetSampleAttachmentsArray(sample, createIfNecessary: false) as? [[CFString: Any]]
    let dependent = attachments?.first?[kCMSampleAttachmentKey_NotSync] as? Bool ?? false
    deliver(RecordingPicture(data: data, format: format, time: time, isKey: !dependent, bytes: CMBlockBufferGetDataLength(data)))
  }

  /// Returns once every accepted picture was delivered.
  func finish() { VTCompressionSessionCompleteFrames(session, untilPresentationTimeStamp: .invalid) }
}

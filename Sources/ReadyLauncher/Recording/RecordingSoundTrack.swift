// SPDX-License-Identifier: GPL-3.0-only
import Foundation

/// Captured sound as it arrives: interleaved stereo with the time of its first frame.
struct RecordingSound {
  var samples: [Float]
  let rate: Double
  let time: UInt64
  var frames: Int { samples.count / 2 }
}

/// Makes one gapless 48 kHz track out of blocks that carry their own time.
///
/// The device that plays the sound and the clock of the pictures differ by some parts per million:
/// minutes later that is a visible delay. The track compares each block's time with its place in
/// the file and stretches the sound by at most 0.05 %, far below what is audible. A real gap (the
/// output changed, nothing played, the source was replaced) becomes silence of the same length.
/// Used from one queue.
final class RecordingSoundTrack {
  static let rate = Double(RecordingWriter.soundRate)
  /// Beyond this the difference is a gap or an overlap and not the clocks.
  static let jump = 0.04
  private static let correctionTime = 2.0
  private static let strongest = 0.0005

  let origin: UInt64
  private let output: (UnsafeBufferPointer<Float>, Int64) -> Void
  /// Frames written to the file.
  private(set) var written: Int64 = 0
  /// Input that is still needed, and the place in it of the next frame to write.
  private var input = [Float](), position = 0.0
  private var sourceRate = rate
  private var filter = Kernel(ratio: 1)
  /// How far the newest block was from its place, in seconds, averaged.
  private(set) var error = 0.0
  private var started = false

  init(origin: UInt64, output: @escaping (UnsafeBufferPointer<Float>, Int64) -> Void) {
    self.origin = origin
    self.output = output
  }

  private func frame(at time: UInt64) -> Double {
    (time >= origin ? Double(time - origin) : -Double(origin - time)) * Self.rate / 1e9
  }

  func append(_ sound: RecordingSound) {
    guard sound.rate > 0, sound.frames > 0 else { return }
    if sound.rate != sourceRate {
      flush()
      sourceRate = sound.rate
      filter = Kernel(ratio: min(1, Self.rate / sound.rate))
    }
    let step = sourceRate / Self.rate
    let expected = frame(at: sound.time)
    let place = Double(written) + (Double(input.count / 2) - position) / step
    var samples = sound.samples[...]
    var difference = expected - place
    if !started || abs(difference) > Self.jump * Self.rate {
      if difference > 0 {
        flush()
        silence(Int64((expected - Double(written)).rounded()))
      } else {
        // Already in the file, usually as silence written while this was on its way.
        let late = Int((-difference * step).rounded()) * 2
        guard late < samples.count else { return }
        samples = samples.dropFirst(late)
      }
      started = true
      difference = 0
      error = 0
    }
    error += (difference / Self.rate - error) * 0.05
    input.append(contentsOf: samples)
    let correction = max(-Self.strongest, min(Self.strongest, error / Self.correctionTime))
    // A difference that cannot be heard or seen is left alone, and equal rates copy the samples.
    produce(step: abs(error) < 0.0002 ? step : step * (1 - correction), all: false)
  }

  /// Nothing arrived for the time before TIME: the file goes on without sound.
  func fill(until time: UInt64) {
    let missing = frame(at: time) - Double(written)
    guard missing > Self.jump * Self.rate else { return }
    flush()
    silence(Int64((frame(at: time) - Double(written)).rounded()))
  }

  func finish(at time: UInt64) {
    flush()
    silence(Int64((frame(at: time) - Double(written)).rounded(.up)))
  }

  private func silence(_ frames: Int64) {
    var left = frames
    while left > 0 {
      let count = min(left, 4800)
      write([Float](repeating: 0, count: Int(count) * 2))
      left -= count
    }
  }

  private func flush() {
    if !input.isEmpty { produce(step: sourceRate / Self.rate, all: true) }
    input.removeAll(keepingCapacity: true)
    position = 0
  }

  private func write(_ samples: [Float]) {
    samples.withUnsafeBufferPointer { output($0, written) }
    written += Int64(samples.count / 2)
  }

  private func produce(step: Double, all: Bool) {
    let frames = input.count / 2
    let reach = filter.reach
    if step == 1, position == position.rounded() {
      let first = Int(position)
      guard first < frames else { return }
      write(Array(input[(first * 2)...]))
      // A later correction looks back at these.
      let used = max(0, frames - reach - 1)
      input.removeFirst(used * 2)
      position = Double(frames - used)
      return
    }
    let limit = Double(frames - (all ? 0 : reach + 1))
    guard position < limit else { return }
    var result = [Float]()
    result.reserveCapacity(Int((limit - position) / step) * 2 + 4)
    input.withUnsafeBufferPointer { samples in
      while position < limit {
        let (left, right) = filter.value(samples, frames: frames, at: position)
        result.append(left)
        result.append(right)
        position += step
      }
    }
    // The filter looks back; the rest was used.
    let used = max(0, Int(position) - reach - 1)
    if used > 0 {
      input.removeFirst(min(used, frames) * 2)
      position -= Double(min(used, frames))
    }
    if !result.isEmpty { write(result) }
  }

  /// A windowed sine: sharp enough that 44.1 kHz and small corrections stay clean.
  private struct Kernel {
    static let phases = 512
    let reach: Int
    private let table: [Float]

    init(ratio: Double) {
      let zeros = 16.0
      let cutoff = ratio < 1 ? ratio * 0.96 : 0.98
      reach = Int((zeros / cutoff).rounded(.up))
      var table = [Float]()
      for phase in 0...Self.phases {
        let shift = Double(phase) / Double(Self.phases)
        var row = [Double]()
        for tap in -reach + 1...reach {
          let x = Double(tap) - shift, edge = x / Double(reach)
          let window = abs(edge) >= 1 ? 0 : 0.42 + 0.5 * cos(.pi * edge) + 0.08 * cos(2 * .pi * edge)
          row.append((x == 0 ? cutoff : sin(.pi * x * cutoff) / (.pi * x)) * window)
        }
        let sum = row.reduce(0, +)
        table += row.map { Float($0 / sum) }
      }
      self.table = table
    }

    func value(_ samples: UnsafeBufferPointer<Float>, frames: Int, at position: Double) -> (Float, Float) {
      let whole = Int(position), exact = (position - Double(whole)) * Double(Self.phases)
      let phase = Int(exact), mix = Float(exact - Double(phase)), taps = 2 * reach
      var left: Float = 0, right: Float = 0
      table.withUnsafeBufferPointer { table in
        for tap in max(0, reach - 1 - whole)..<min(taps, frames - whole + reach - 1) {
          let weight = table[phase * taps + tap] * (1 - mix) + table[(phase + 1) * taps + tap] * mix
          let index = (whole + tap - reach + 1) * 2
          left += samples[index] * weight
          right += samples[index + 1] * weight
        }
      }
      return (left, right)
    }
  }
}

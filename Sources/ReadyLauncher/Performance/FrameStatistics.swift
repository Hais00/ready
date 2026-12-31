// SPDX-License-Identifier: GPL-3.0-only
import Foundation

struct FrameSample: Equatable {
  let end: UInt64
  let ms: Double
}

/// Durations are indexed by their end time. The session distribution is
/// bounded. Only the rolling ten-second window retains individual intervals.
struct FrameStatistics {
  static let bucketMilliseconds = 0.05
  static let bucketCount = 20_000
  static let second: UInt64 = 1_000_000_000
  private(set) var presented = 0
  private(set) var frames = 0
  private(set) var seconds = 0.0
  private(set) var minimumFPS = Double.nan
  private(set) var maximumFPS = Double.nan
  private(set) var stutters = 0
  private(set) var lastTime: UInt64 = 0
  private var histogram = [UInt32](repeating: 0, count: bucketCount)
  private var totals = [Double](repeating: 0, count: bucketCount)
  private var slowestBucket = 0
  private var history = [FrameSample]()
  private var first = 0
  private var secondStart: UInt64 = 0
  private var inSecond = 0
  private var normal = 0.0
  private var warmup = 0

  mutating func reset() { self = FrameStatistics() }

  private mutating func restart(at time: UInt64) {
    history.removeAll(keepingCapacity: true)
    first = 0
    secondStart = time
    inSecond = 1
    normal = 0
    warmup = 0
  }

  mutating func add(_ time: UInt64, gap: Bool = false) {
    presented += 1
    defer { lastTime = time }
    guard !gap, lastTime != 0, time > lastTime, time - lastTime < Self.second else {
      restart(at: time)
      return
    }

    // Fixed, contiguous one-second bins. Never count the frame at the
    // right boundary twice or compare a partial second to complete bins.
    if time - secondStart >= Self.second {
      let fps = Double(inSecond)
      minimumFPS = minimumFPS.isNaN ? fps : min(minimumFPS, fps)
      maximumFPS = maximumFPS.isNaN ? fps : max(maximumFPS, fps)
      secondStart += Self.second
      inSecond = 0
    }
    inSecond += 1

    let ms = Double(time - lastTime) * 1e-6
    // Ignore isolated spikes when learning the usual interval. A sustained
    // cadence change still moves the baseline. Count intervals, not events.
    if warmup >= 30 && ms >= max(2 * normal, normal + 4) { stutters += 1 }
    normal = warmup == 0 ? ms : normal + (min(ms, normal * 2) - normal) / Double(min(warmup + 1, 32))
    warmup += 1
    frames += 1
    seconds += ms / 1000
    let index = min(Self.bucketCount - 1, Int(ms / Self.bucketMilliseconds))
    slowestBucket = max(slowestBucket, index)
    histogram[index] += 1
    totals[index] += ms
    history.append(FrameSample(end: time, ms: ms))
    while first < history.count && time - history[first].end >= 10 * Self.second { first += 1 }
    if first >= 1024 && first * 2 >= history.count {
      history.removeFirst(first)
      first = 0
    }
  }

  var lastFrameTime: Double? { history.last?.ms }
  var averageFPS: Double? { seconds > 0 ? Double(frames) / seconds : nil }
  func isStale(at now: UInt64) -> Bool {
    lastTime > 0 && now > lastTime && now - lastTime >= Self.second
  }

  private func window(at now: UInt64, span: UInt64) -> ArraySlice<FrameSample> {
    let end = max(lastTime, now)
    var i = history.count
    while i > first && end - history[i - 1].end < span { i -= 1 }
    return history[i...]
  }

  var currentFPS: Double? {
    let samples = window(at: lastTime, span: Self.second)
    let sum = samples.reduce(0) { $0 + $1.ms }
    return sum > 0 ? Double(samples.count) * 1000 / sum : nil
  }

  func graph(at now: UInt64) -> [FrameSample] {
    Array(window(at: now, span: Self.second))
  }

  /// Exact slowest 1% in the live window. Runs only for visible snapshots.
  func liveLow(at now: UInt64) -> Double? {
    let samples = window(at: now, span: 10 * Self.second)
    guard !samples.isEmpty, !isStale(at: now) else { return nil }
    let count = (samples.count + 99) / 100
    // Only the slowest k intervals contribute. An ascending prefix is
    // already a min-heap, with the shortest retained interval at index 0.
    // Replace that root only when a slower interval enters the tail.
    var tail = samples.prefix(count).map(\.ms).sorted()
    for sample in samples.dropFirst(count) where sample.ms > tail[0] {
      var index = 0
      while index * 2 + 1 < count {
        var child = index * 2 + 1
        if child + 1 < count && tail[child + 1] < tail[child] { child += 1 }
        if sample.ms <= tail[child] { break }
        tail[index] = tail[child]
        index = child
      }
      tail[index] = sample.ms
    }
    // Preserve the descending summation order of the reference sort.
    tail.sort(by: >)
    let total = tail.reduce(0, +)
    return 1000 * Double(count) / total
  }

  func percentile(_ fraction: Double) -> Double? {
    guard frames > 0 else { return nil }
    let target = Int((Double(frames) * fraction).rounded(.up))
    var seen = 0
    for index in 0...slowestBucket {
      seen += Int(histogram[index])
      if seen >= target { return (Double(index) + 0.5) * Self.bucketMilliseconds }
    }
    return nil
  }

  /// Full buckets use their actual duration sum. Only the boundary bucket
  /// can be approximate, with a maximum duration error of 0.05 ms.
  func low(_ fraction: Double) -> Double? {
    guard frames > 0 else { return nil }
    let target = max(1, Int((Double(frames) * fraction).rounded(.up)))
    var remaining = target
    var total = 0.0
    for index in stride(from: slowestBucket, through: 0, by: -1) where histogram[index] > 0 {
      let count = Int(histogram[index])
      let take = min(remaining, count)
      total += totals[index] * Double(take) / Double(count)
      remaining -= take
      if remaining == 0 { break }
    }
    return total > 0 ? 1000 * Double(target - remaining) / total : nil
  }
}

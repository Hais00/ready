// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import ReadyTelemetry

/// The last good reading of each card counter. The engine reads the counters
/// in turn, so a single failed query, or a value it has not read again yet,
/// would leave a dash on screen until that counter's next turn. The reading
/// from before stays instead, never past the age at which any reading expires.
struct GPUReadingHold {
  /// A card that stopped answering shows dashes after this long.
  static let limit: UInt64 = 6_000_000_000
  /// Shorter gaps are not worth a line in the log.
  static let reported: UInt64 = 300_000_000

  private struct Reading {
    let value: Double?
    let text: String?
    let time: UInt64
  }
  private struct Gap {
    let start: UInt64
    let reason: String
    var ids: Set<String>
    var blank = false
  }
  private var readings = [String: Reading]()
  private var gap: Gap?

  /// Another game, or nobody looking: the next values start from nothing.
  mutating func forget() {
    readings.removeAll(keepingCapacity: true)
    gap = nil
  }

  /// Completes SNAPSHOT with the readings GPU lacks at NOW (nil when the block
  /// could not be read). Returns a line for the log when a gap has just ended.
  mutating func complete(_ snapshot: inout PerformanceSnapshot, from gpu: ReadyTelemetryGPU?,
                         requested: UInt64, now: UInt64) -> String? {
    guard let supported = snapshot.gpuProfile?.supported else { return nil }
    var missing = Set<String>(), blank = false
    for entry in GPUCounters.entries {
      let id = entry.sensor.id, mask = entry.reading.mask
      if let gpu, snapshot.values[id] != nil || snapshot.texts[id] != nil {
        readings[id] = Reading(value: snapshot.values[id], text: snapshot.texts[id], time: gpu.updated_ns)
        continue
      }
      guard let old = readings[id] else { continue }
      let wanted = requested & mask != 0
      // A counter the card no longer offers must not come back from memory.
      guard entry.reading.available(supported) else { readings[id] = nil; continue }
      let held = now < old.time || now - old.time <= Self.limit
      if held {
        snapshot.values[id] = old.value
        snapshot.texts[id] = old.text
      }
      if wanted {
        missing.insert(id)
        blank = blank || !held
      } else if !held {
        readings[id] = nil
      }
    }
    if !missing.isEmpty {
      var open = gap ?? Gap(start: now, reason: Self.reason(missing, gpu, now: now), ids: [])
      open.ids.formUnion(missing)
      open.blank = open.blank || blank
      gap = open
      return nil
    }
    guard let ended = gap else { return nil }
    gap = nil
    guard now >= ended.start, now - ended.start >= Self.reported else { return nil }
    return "READY_SENSORS gap ms=\((now - ended.start) / 1_000_000) reason=\(ended.reason) blank=\(ended.blank ? 1 : 0) " +
      "counters=\(ended.ids.sorted().joined(separator: ","))"
  }

  private static func reason(_ ids: Set<String>, _ gpu: ReadyTelemetryGPU?, now: UInt64) -> String {
    guard let gpu else { return "unreadable" }
    if now > gpu.updated_ns, now - gpu.updated_ns > limit { return "old" }
    // Failed now, to be tried again. Otherwise the engine has not had its turn yet.
    return gpu.block.retry & GPUCounters.requested(Array(ids)) != 0 ? "failed" : "unread"
  }
}

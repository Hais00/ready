// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import LauncherCore
import ReadyInput

/// The calibration in the mapper's three steps, on both sticks together:
/// centre (optional), circularity (always), flick tables (optional). No view
/// here: the page draws it and the tests drive it.
@MainActor final class ControllerCalibrationWizard {
  enum Step: Equatable { case center, circle, flick, finished, cancelled }
  static let centerSessions = 6
  static let requiredCoverage: Float = 0.70
  static let requiredFlickSamples = 60  // FLICK_MIN_SAMPLES in ready_stick_capture.c
  static let stickNames = [loc("sinistra"), loc("destra")]

  let device: ControllerDevice
  let includesCenter: Bool, includesFlick: Bool
  private(set) var step = Step.circle
  private(set) var snapshots: [ready_capture_snapshot?] = [nil, nil]
  /// Why the last press of "next" did not go on, or what happened.
  private(set) var notice = ""
  private(set) var flickResults: [ready_flick_result?] = [nil, nil]
  var onChange: (() -> Void)?
  private let service: ControllerService
  private var done = [false, false]
  private var measured = false

  init(service: ControllerService, device: ControllerDevice, center: Bool, flick: Bool) {
    self.service = service
    self.device = device
    includesCenter = center
    includesFlick = flick
  }

  var isActive: Bool { step != .finished && step != .cancelled }
  var stepNumber: Int { step == .center ? 1 : step == .circle ? (includesCenter ? 2 : 1) : (includesCenter ? 3 : 2) }
  var stepCount: Int { 1 + (includesCenter ? 1 : 0) + (includesFlick ? 1 : 0) }
  var recordedSessions: Int { snapshots.map { Int($0?.center_sessions ?? 0) }.min() ?? 0 }
  func coverage(_ stick: Int) -> Float { snapshots[stick]?.circularity_sectors ?? 0 }
  /// The mapper's measure of a complete flick table: the weakest of the three.
  func flickCompleteness(_ stick: Int) -> Float {
    guard let s = snapshots[stick] else { return 0 }
    return min(s.magnitude_coverage, s.angular_coverage, min(1, s.peak_magnitude))
  }

  var title: String {
    let prefix = loc("Passo %1$@ di %2$@: ", "\(stepNumber)", "\(stepCount)")
    switch step {
    case .center: return prefix + loc("centro")
    case .circle: return prefix + loc("circolarità")
    case .flick: return prefix + loc("andata e ritorno")
    case .finished: return loc("Calibrazione completata")
    case .cancelled: return loc("Calibrazione annullata")
    }
  }
  var instructions: String {
    switch step {
    case .center:
      return loc("Muovi entrambe le leve lontano dal centro, poi lasciale tornare da sole. Quando sono ferme registra la posizione. ")
        + loc("Ripeti sei volte: la media elimina le differenze fra un ritorno e l’altro.")
    case .circle:
      return loc("Ruota lentamente entrambe le leve lungo tutto il bordo, diagonali comprese, per due o tre giri. ")
        + loc("Serve almeno il %1$@ % dei settori di ogni leva.", "\(Int(Self.requiredCoverage * 100))")
    case .flick:
      return loc("Porta le leve dal centro al bordo e ritorno molte volte e in tutte le direzioni; vanno bene anche movimenti rapidi. ")
        + loc("Tratto pieno: andata e ritorno. Metà esterna o superiore: solo andata. Metà interna o inferiore: solo ritorno.")
    case .finished: return loc("Le misure sono salvate per questo controller e valgono con ogni profilo.")
    case .cancelled: return loc("Resta attiva la calibrazione precedente.")
    }
  }
  var nextTitle: String {
    switch step {
    case .center: return recordedSessions >= Self.centerSessions ? loc("Conferma il centro") : loc("Registra il centro (%1$@/%2$@)", "\(recordedSessions)", "\(Self.centerSessions)")
    case .circle: return includesFlick ? loc("Conferma e continua") : loc("Salva")
    case .flick: return loc("Salva")
    case .finished, .cancelled: return loc("Chiudi")
    }
  }
  var skipTitle: String? {
    switch step {
    case .center: return loc("Salta il centro")
    case .circle: return includesFlick ? loc("Salva senza andata e ritorno") : nil
    case .flick: return loc("Salta questo passo")
    case .finished, .cancelled: return nil
    }
  }

  func start() { begin(includesCenter ? .center : .circle) }

  private func begin(_ next: Step) {
    step = next
    done = [false, false]
    notice = ""
    let capture = next == .center ? READY_CAPTURE_CENTER : next == .circle ? READY_CAPTURE_CIRCULARITY : READY_CAPTURE_FLICK
    service.beginCapture(device, step: capture)
    update()
  }

  /// Reads what the sticks did since the last call. The page calls it while visible.
  func update() {
    guard isActive else { return }
    guard service.device(device.id) != nil else {
      step = .cancelled
      notice = loc("Il controller si è scollegato.")
      onChange?()
      return
    }
    for stick in 0...1 where !done[stick] { snapshots[stick] = service.snapshot(device, stick: stick) ?? snapshots[stick] }
  }

  func next() {
    defer { onChange?() }
    guard isActive else { return }
    update()
    notice = ""
    switch step {
    case .center:
      if recordedSessions >= Self.centerSessions {
        finishStep()
        measured = true
        begin(.circle)
        return
      }
      // Both or none, so that the two counts stay together.
      let moving = (0...1).filter { snapshots[$0]?.center_stable != true }
      let recorded = moving.isEmpty && (0...1).allSatisfy { service.captureCenter(device, stick: $0) }
      update()
      if !recorded {
        notice = moving.count == 1
          ? loc("La leva %1$@ non è ancora ferma: lasciala andare e aspetta un istante.", "\(Self.stickNames[moving[0]])")
          : loc("Le leve non sono ancora ferme: lasciale andare e aspetta un istante.")
      }
    case .circle:
      if finishCircle() { includesFlick ? begin(.flick) : complete() }
    case .flick:
      let ready = (0...1).allSatisfy { stick in
        guard let s = snapshots[stick] else { return false }
        return Int(s.outbound_samples) >= Self.requiredFlickSamples && Int(s.inbound_samples) >= Self.requiredFlickSamples
      }
      guard ready, finishStep() else {
        notice = loc("Servono almeno %1$@ campioni per verso. ", "\(Self.requiredFlickSamples)") + (0...1).compactMap { stick in
          let out = Int(snapshots[stick]?.outbound_samples ?? 0), back = Int(snapshots[stick]?.inbound_samples ?? 0)
          guard min(out, back) < Self.requiredFlickSamples else { return nil }
          return loc("Leva %1$@: andata %2$@, ritorno %3$@.", "\(Self.stickNames[stick])", "\(out)", "\(back)")
        }.joined(separator: " ")
        return
      }
      complete(flick: true)
    case .finished, .cancelled: break
    }
  }

  func skip() {
    defer { onChange?() }
    switch step {
    case .center:
      service.cancelCapture(device)
      begin(.circle)
    case .circle:
      if includesFlick, finishCircle() { complete() }
    case .flick:
      service.cancelCapture(device)
      complete()
    case .finished, .cancelled: break
    }
  }

  /// Nothing of this run stays, not even the steps already confirmed.
  func cancel() {
    guard isActive else { return }
    service.cancelCapture(device)
    service.endCapture(device, save: false)
    step = .cancelled
    onChange?()
  }

  private func finishCircle() -> Bool {
    let missing = (0...1).filter { coverage($0) < Self.requiredCoverage }
    guard missing.isEmpty, finishStep() else {
      notice = missing.count == 1
        ? loc("Continua a ruotare la leva %1$@: è al %2$@ %, serve almeno il %3$@ %.", "\(Self.stickNames[missing[0]])", "\(Int(coverage(missing[0]) * 100))", "\(Int(Self.requiredCoverage * 100))")
        : loc("Continua a ruotare le leve: serve almeno il %1$@ % del bordo di entrambe.", "\(Int(Self.requiredCoverage * 100))")
      return false
    }
    measured = true
    return true
  }

  @discardableResult private func finishStep() -> Bool {
    for stick in 0...1 where !done[stick] {
      if let result = service.finishCapture(device, stick: stick) {
        done[stick] = true
        flickResults[stick] = result
      }
    }
    return !done.contains(false)
  }

  private func complete(flick: Bool = false) {
    service.endCapture(device, save: measured, flick: flick)
    step = .finished
  }
}

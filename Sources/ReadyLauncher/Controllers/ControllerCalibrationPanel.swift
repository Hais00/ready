// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore
import ReadyInput

/// The calibration of one pad: what is measured now, what to measure, and the
/// three steps with their drawings. The settings page and the widget of the game
/// overlay show the same one.
@MainActor final class ControllerCalibrationPanel {
  private let service: ControllerService
  private let state: ControllerSettingsState
  private let device: () -> ControllerDevice?
  private let profile: () -> ControllerProfile
  /// Rows appeared or left.
  var onChange: (() -> Void)?
  private(set) var wizard: ControllerCalibrationWizard?
  let drawing = ControllerMapPair()

  init(service: ControllerService, state: ControllerSettingsState,
       device: @escaping () -> ControllerDevice?, profile: @escaping () -> ControllerProfile) {
    self.service = service
    self.state = state
    self.device = device
    self.profile = profile
  }

  /// A new one each time: a view keeps its rows only as long as their pad.
  func makeCard() -> ControllerCard {
    let running: () -> Bool = { [weak self] in self?.wizard != nil }
    let status = ControllerTextRow { [weak self] in self?.statusText ?? "" }
    let options = [
      ControllerToggleRow(loc("Includi il centro"), detail: loc("Sei registrazioni a leva ferma. Serve se la leva riposa lontano dal centro."),
        get: { [weak self] in self?.state.includesCenter ?? false }, set: { [weak self] in self?.state.includesCenter = $0 }),
      ControllerToggleRow(loc("Includi andata e ritorno"), detail: loc("Misura come la leva risponde verso il bordo e verso il centro. Serve per la compensazione omonima nella scheda Levette."),
        get: { [weak self] in self?.state.includesFlick ?? false }, set: { [weak self] in self?.state.includesFlick = $0 }),
    ]
    let start = ControllerButtonsRow([
      .init(loc("Avvia la calibrazione"), style: .primary, enabled: { [weak self] in self?.device().map { $0.access != .denied } ?? false }) { [weak self] in self?.start() },
      .init(loc("Usa quella del profilo"), visible: { [weak self] in self?.profile().importedCalibration != nil && self?.device() != nil }) { [weak self] in
        if let self, let device = self.device() { self.service.useImportedCalibration(device, from: self.profile()); self.onChange?() }
      },
      .init(loc("Dimentica le misure"), style: .destructive, enabled: { [weak self] in
        self.flatMap { $0.device() }.flatMap { self?.service.calibration($0) } != nil
      }) { [weak self] in if let self, let device = self.device() { self.service.forgetCalibration(device) } },
    ])
    for row in [status, start] + options as [ControllerRow] { row.visible = { !running() } }

    let title = ControllerTextRow(size: 16, weight: .bold, color: ControllerStyle.text) { [weak self] in self?.wizard?.title ?? "" }
    let instructions = ControllerTextRow(size: 13, color: ControllerStyle.text) { [weak self] in self?.wizard?.instructions ?? "" }
    let progress = ControllerTextRow(weight: .semibold, color: ControllerStyle.text) { [weak self] in self?.progressText ?? "" }
    progress.label.identifier = Self.progressIdentifier
    let notice = ControllerTextRow(weight: .semibold, color: ControllerStyle.text) { [weak self] in self?.wizard?.notice ?? "" }
    var next = ControllerButtonsRow.Item("", style: .primary) { [weak self] in self?.advance() }
    next.title = { [weak self] in self?.wizard?.nextTitle ?? "" }
    var skip = ControllerButtonsRow.Item("", visible: { [weak self] in self?.wizard?.skipTitle != nil }) { [weak self] in self?.wizard?.skip() }
    skip.title = { [weak self] in self?.wizard?.skipTitle ?? "" }
    let cancel = ControllerButtonsRow.Item(loc("Annulla"), visible: { [weak self] in self?.wizard?.isActive ?? false }) { [weak self] in self?.dismiss() }
    let keys = ControllerTextRow(size: 11) { [weak self] in
      let labels = self?.device()?.labels ?? .generic
      let skip = self?.wizard?.skipTitle == nil ? "" : loc("%1$@ salta il passo facoltativo, ", "\(labels.nextTab)")
      return loc("Con il controller: %1$@ prosegue, %2$@%3$@ ", "\(labels.confirm)", skip, "\(labels.back)") + (self?.wizard?.isActive == true ? loc("annulla.") : loc("chiude."))
    }
    for row in [title, instructions, progress, notice, keys] as [ControllerRow] { row.visible = running }
    let actions = ControllerButtonsRow([next, skip, cancel])
    actions.visible = running
    let drawing = drawing
    return ControllerCard("", [title, instructions, status, ControllerViewRow(drawing) { drawing.height($0) }, progress, notice, actions, keys] + options + [start])
  }
  /// Its text changes while the sticks move: the external display receives it with the drawings.
  static let progressIdentifier = NSUserInterfaceItemIdentifier("controller.calibration.progress")

  // MARK: Texts

  var statusText: String {
    guard let device = device() else { return loc("Collega un controller per calibrare le levette. Le misure appartengono al controller e valgono con ogni profilo.") }
    func line(_ name: String, _ c: StickCalibration) -> String {
      let edge: String = c.hasMap ? loc("bordo misurato") : loc("bordo non misurato")
      let center: String = c.centerCalibrated ? loc("centro misurato") : loc("centro standard")
      let flick: String = c.flickCalibrated ? loc("andata e ritorno misurati (%1$@ %)", "\(wholeNumber(Double(c.flickQuality) * 100))") : loc("andata e ritorno non misurati")
      return name + ": " + edge + ", " + center + ", " + flick + "."
    }
    let own = service.calibration(device).flatMap { $0.isNeutral ? nil : $0 }
    guard let calibration = own ?? profile().importedCalibration else {
      return loc("Questo controller non è ancora calibrato. Bastano un paio di giri lungo il bordo: la corsa diventa uguale in ogni direzione.")
    }
    let origin = own == nil ? loc("In uso le misure arrivate con il profilo importato.") : loc("Misure di questo controller, valide con ogni profilo.")
    return origin + "\n" + line(loc("Sinistra"), calibration.left) + "\n" + line(loc("Destra"), calibration.right)
  }

  var progressText: String {
    guard let wizard, wizard.isActive else { return "" }
    func percent(_ value: Float) -> String { "\(wholeNumber(Double(value) * 100)) %" }
    switch wizard.step {
    case .center:
      let still = (0...1).map { wizard.snapshots[$0]?.center_stable == true ? loc("ferma") : loc("in movimento") }
      return loc("Sinistra %1$@ · Destra %2$@ · Registrazioni %3$@ di %4$@", still[0], still[1], "\(wizard.recordedSessions)", "\(ControllerCalibrationWizard.centerSessions)")
    case .circle:
      return loc("Bordo coperto: sinistra %1$@ · destra %2$@", percent(wizard.coverage(0)), percent(wizard.coverage(1)))
    case .flick:
      func samples(_ stick: Int) -> String { wizard.snapshots[stick].map { "\($0.outbound_samples)/\($0.inbound_samples)" } ?? "0/0" }
      return loc("Sinistra %1$@ (campioni %2$@) · destra %3$@ (campioni %4$@)", percent(wizard.flickCompleteness(0)), samples(0), percent(wizard.flickCompleteness(1)), samples(1))
    default: return ""
    }
  }

  // MARK: Steps

  func start() {
    guard let device = device(), device.access != .denied, wizard == nil else { return }
    let wizard = ControllerCalibrationWizard(service: service, device: device, center: state.includesCenter, flick: state.includesFlick)
    wizard.onChange = { [weak self] in self?.onChange?() }
    self.wizard = wizard
    wizard.start()
    onChange?()
  }
  func advance() {
    if wizard?.isActive == true { wizard?.next() } else { dismiss() }
  }
  /// Undoes a run that is not over and goes back to the overview.
  func dismiss() {
    guard wizard != nil else { return }
    wizard?.cancel()
    wizard = nil
    onChange?()
  }
  /// The view is leaving: nothing to show any more.
  func close() {
    wizard?.onChange = nil
    wizard?.cancel()
    wizard = nil
  }

  /// The sticks belong to the wizard while it is open. False: none is.
  func handleController(_ action: ControllerNavigation.Action) -> Bool {
    guard let wizard else { return false }
    switch action {
    case .activate: advance()
    case .nextStore: wizard.skip()
    case .cancel: dismiss()
    default: break
    }
    return true
  }

  // MARK: Drawings

  /// Reads the sticks while a step runs. True: there is something new to draw.
  func update() -> Bool {
    guard let wizard, wizard.isActive else { return false }
    wizard.update()
    draw()
    return true
  }
  func draw() {
    drawing.show(sticks)
  }
  private var sticks: [ControllerStickDrawing] {
    if let wizard, wizard.isActive {
      return wizard.snapshots.map { snapshot in
        guard let snapshot else { return .measured([], point: nil) }
        return wizard.step == .flick ? .flick(snapshot) : .map(snapshot)
      }
    }
    let calibration = device().flatMap { service.calibration($0) }.flatMap { $0.isNeutral ? nil : $0 } ?? profile().importedCalibration
    return (0...1).map { stick in
      guard let c = calibration?[stick], c.hasMap else { return .measured([], point: nil) }
      return .measured(ControllerDrawing.edge(c.map, filled: c.mapFilled), point: nil)
    }
  }
}

/// What one drawing shows, for AppKit and for the external display alike.
enum ControllerStickDrawing: Equatable {
  /// One radius per degree (raw units, at most 140); POINT is where the stick is now.
  case measured([CGFloat], point: CGPoint?)
  /// Directions and distances seen outwards (1), inwards (2) or both (3).
  case flick(spokes: [Int], bars: [Int], point: CGPoint)

  static func map(_ snapshot: ready_capture_snapshot) -> Self {
    .measured(ControllerDrawing.edge(readArray(snapshot.map, as: Float.self), filled: readArray(snapshot.map_filled, as: Bool.self)),
      point: CGPoint(x: CGFloat(snapshot.raw_x - 128), y: CGFloat(snapshot.raw_y - 128)))
  }
  static func flick(_ snapshot: ready_capture_snapshot) -> Self {
    func seen(_ out: [Int32], _ back: [Int32]) -> [Int] { zip(out, back).map { ($0 > 0 ? 1 : 0) + ($1 > 0 ? 2 : 0) } }
    return .flick(
      spokes: seen(readArray(snapshot.angular_outbound_counts, as: Int32.self), readArray(snapshot.angular_inbound_counts, as: Int32.self)),
      bars: seen(readArray(snapshot.outbound_counts, as: Int32.self), readArray(snapshot.inbound_counts, as: Int32.self)),
      point: CGPoint(x: CGFloat(snapshot.raw_x - 128), y: CGFloat(snapshot.raw_y - 128)))
  }
}

/// The drawings of both sticks side by side.
@MainActor final class ControllerMapPair: NSView {
  static let names = [loc("Leva sinistra"), loc("Leva destra")]
  private let maps = [NSImageView(), NSImageView()]
  private let titles = ControllerMapPair.names.map { ControllerStyle.label($0, size: 12, weight: .semibold) }
  private(set) var sticks = [ControllerStickDrawing]()
  /// The external display draws them itself from `sticks`, which its owner sends.
  var drawnByDisplay = false
  override var isFlipped: Bool { true }

  init() {
    super.init(frame: .zero)
    maps.forEach { $0.imageScaling = .scaleProportionallyUpOrDown }
    titles.forEach { $0.alignment = .center }
    (maps as [NSView] + titles).forEach(addSubview)
  }
  required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }

  func show(_ sticks: [ControllerStickDrawing]) {
    for (index, stick) in sticks.enumerated() where !self.sticks.indices.contains(index) || self.sticks[index] != stick {
      maps[index].image = ControllerDrawing.image(stick)
    }
    self.sticks = sticks
  }

  private static func side(_ width: CGFloat) -> CGFloat { min(240, (width - 20) / 2) }
  func height(_ width: CGFloat) -> CGFloat { Self.side(width) + 24 }
  static func frames(_ width: CGFloat) -> [(title: NSRect, map: NSRect)] {
    let side = side(width)
    return (0...1).map { index in
      let x = width / 2 + (index == 0 ? -side - 10 : 10)
      return (NSRect(x: x, y: 0, width: side, height: 18), NSRect(x: x, y: 20, width: side, height: side))
    }
  }
  override func layout() {
    super.layout()
    for (index, frame) in Self.frames(bounds.width).enumerated() {
      titles[index].frame = frame.title
      maps[index].frame = frame.map
    }
  }
}

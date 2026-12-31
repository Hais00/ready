// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore
import ReadyTelemetry

/// The HUD settings editor. Qt projects
/// the same controls and applies edits through the same view actions.
final class PerformanceCustomizeView: ReadyListDocument, ReadyPageMenuCancellation {
  private enum Menu: Hashable {
    case group(PerformanceSensorGroup)
    case corner, layout, size, graph, stream, chroma

    var id: String {
      switch self {
      case .group(let group): group.rawValue
      case .corner: "corner"
      case .layout: "layout"
      case .size: "size"
      case .graph: "graph-source"
      case .stream: "stream"
      case .chroma: "chroma"
      }
    }

    var title: String {
      switch self {
      case .group(let group): group.title
      case .corner: loc("Posizione")
      case .layout: loc("Disposizione")
      case .size: loc("Dimensione")
      case .graph: loc("Sorgente grafico")
      case .stream: loc("Preset PyroWave")
      case .chroma: loc("Colore PyroWave")
      }
    }

    var options: [String] {
      switch self {
      case .group: []
      case .corner: PerformanceOverlaySettings.Corner.allCases.map(\.title)
      case .layout: PerformanceOverlaySettings.Layout.allCases.map(\.title)
      case .size: PerformanceOverlaySettings.Size.allCases.map(\.title)
      case .graph: [loc("Gioco"), loc("Uscita"), loc("Gioco + uscita"), "GPU"]
      case .stream: [loc("Auto"), loc("Personalizzato")]
      case .chroma: ["4:4:4", "4:2:0"]
      }
    }
  }

  private struct Moves {
    let up: PerformancePickerButton
    let down: PerformancePickerButton
  }

  private typealias Style = PerformancePickerStyle
  private let fixedSettings: Bool
  private let showsStreamControls: Bool
  private let showsUnavailableSensors: Bool
  private var settings: PerformanceOverlaySettings
  private var streamSettings: StreamSettings
  private var snapshot = PerformanceSnapshot()
  private var channels = PerformanceChannels()
  private var observation: PerformanceObservation?
  private var observers = [NSObjectProtocol]()
  private var availableSections = [PerformanceSensorSection]()
  private var openMenu: Menu?
  private var previewExpanded = false
  private var headers = [Menu: PerformancePickerButton]()
  private var choices = [Menu: [PerformancePickerButton]]()
  private var toggles = [String: PerformancePickerButton]()
  private var sensorMoves = [String: Moves]()
  private var groupMoves = [PerformanceSensorGroup: Moves]()
  private var orderedControls = [PerformancePickerButton]()
  private let panel = NSView()
  private let preview = PerformancePickerPreviewView()
  private let previewHeading = PerformancePickerLabel(loc("Anteprima"), size: 15, weight: .semibold, color: Style.label)
  private let previewSize = PerformancePickerButton("⤢", id: "preview-size")
  private let appearanceHeading = PerformancePickerLabel(loc("Aspetto"), size: 15, weight: .semibold, color: Style.label)
  private let sensorsHeading = PerformancePickerLabel(loc("Sensori"), size: 15, weight: .semibold, color: Style.label)
  private let streamHeading = PerformancePickerLabel("PyroWave", size: 15, weight: .semibold, color: Style.label)
  private let visibility = PerformancePickerButton(loc("Mostra sopra il gioco"), id: "visibility")
  private let graph = PerformancePickerButton(loc("Grafico del frametime"), id: "graph")
  private let opacityDown = PerformancePickerButton("−", id: "opacity-down")
  private let opacityUp = PerformancePickerButton("+", id: "opacity-up")
  private let opacity = PerformancePickerSlider(value: 0.45, minValue: 0, maxValue: 0.9, step: 0.05)
  private let opacityLabel = PerformancePickerLabel("")
  private let bitrate = PerformancePickerSlider(value: 2000, minValue: 50, maxValue: 8000, step: 25)
  private let bitrateDown = PerformancePickerButton("−", id: "bitrate-down")
  private let bitrateUp = PerformancePickerButton("+", id: "bitrate-up")
  private let bitrateLabel = PerformancePickerLabel(loc("Bitrate"))
  private lazy var bitrateField = PerformancePickerNumberField(frame: .zero)
  private let bitrateUnit = PerformancePickerLabel("Mbps")
  private let bitrateNote = PerformancePickerLabel("", wraps: true)
  private let helperStatus = PerformancePickerLabel("", wraps: true)
  private let helperButton = PerformancePickerButton("", id: "helper")

  var onHeightChange: (() -> Void)?
  var onHelperStatusLoaded: (() -> Void)?
  var onKey: ((NSEvent) -> Bool)?
  override var isFlipped: Bool { true }

  init(settings: PerformanceOverlaySettings? = nil, stream: StreamSettings? = nil,
       showsStreamControls: Bool = true, showsUnavailableSensors: Bool = false) {
    self.showsUnavailableSensors = showsUnavailableSensors
    self.showsStreamControls = showsStreamControls
    fixedSettings = settings != nil
    self.settings = settings ?? PerformanceOverlaySettings.load()
    streamSettings = stream ?? (showsStreamControls && settings == nil ? StreamSettings.load() : StreamSettings())
    super.init(frame: NSRect(x: 0, y: 0, width: 900, height: 600))
    appearance = NSAppearance(named: .darkAqua)
    panel.wantsLayer = true
    panel.layer?.backgroundColor = Style.background
    panel.layer?.borderColor = Style.stroke
    panel.layer?.borderWidth = 1
    panel.layer?.cornerRadius = ReadyControlStyle.menuRadius
    addSubview(panel)
    let views: [NSView] = [previewHeading, appearanceHeading, preview, sensorsHeading, opacityLabel, opacity, helperStatus]
    views.forEach { addSubview($0) }
    if showsStreamControls {
      let streamViews: [NSView] = [streamHeading, bitrateLabel, bitrate, bitrateField, bitrateUnit, bitrateNote]
      streamViews.forEach { addSubview($0) }
      bitrate.changed = { [weak self] in self?.bitrateSlid() }
      bitrate.setAccessibilityLabel(loc("Bitrate PyroWave"))
      bitrateField.setAccessibilityLabel(loc("Bitrate PyroWave in Mbps"))
      bitrateField.onCommit = { [weak self] number in self?.bitrateTyped(number) }
      bitrateField.onKey = { [weak self] event in self?.onKey?(event) ?? false }
      bitrate.onKey = { [weak self] event in self?.onKey?(event) ?? false }
    }
    opacity.setAccessibilityLabel(loc("Opacità dello sfondo"))
    opacity.changed = { [weak self] in
      guard let self else { return }
      self.edit { $0.backgroundOpacity = self.opacity.doubleValue }
    }
    opacity.onKey = { [weak self] event in self?.onKey?(event) ?? false }
    previewSize.centered = true
    register(previewSize) { [weak self] in
      guard let self else { return }
      self.previewExpanded.toggle()
      self.updateControls()
    }
    register(visibility) { [weak self] in self?.edit { $0.showOnGame.toggle() } }
    register(graph) { [weak self] in self?.edit { $0.showGraph.toggle() } }
    register(helperButton) { [weak self] in self?.helperAction() }
    helperButton.centered = true
    for (button, step) in [(opacityDown, -0.05), (opacityUp, 0.05)] {
      button.centered = true
      button.setAccessibilityLabel(step < 0 ? loc("Diminuisci opacità") : loc("Aumenta opacità"))
      register(button) { [weak self] in
        self?.edit { $0.backgroundOpacity = min(0.9, max(0, $0.backgroundOpacity + step)) }
      }
    }
    var menus: [Menu] = [.corner, .layout, .size, .graph]
    if showsStreamControls {
      menus += [.stream, .chroma]
      for (button, step) in [(bitrateDown, -25), (bitrateUp, 25)] {
        button.centered = true
        button.setAccessibilityLabel(step < 0 ? loc("Diminuisci bitrate") : loc("Aumenta bitrate"))
        register(button) { [weak self] in
          self?.editStream { $0.megabitsPerSecond = min(20_000, max(50, $0.megabitsPerSecond + step)) }
        }
      }
    }
    for menu in menus + PerformanceSensorGroup.allCases.map(Menu.group) {
      let button = PerformancePickerButton(menu.title, id: "menu." + menu.id)
      headers[menu] = button
      register(button) { [weak self] in self?.setOpenMenu(self?.openMenu == menu ? nil : menu, focus: menu) }
      choices[menu] = menu.options.enumerated().map { index, title in
        let option = PerformancePickerButton(title, id: "option.\(menu.id).\(index)")
        option.isVerticalRow = true
        register(option) { [weak self] in self?.choose(menu, index) }
        return option
      }
      if case .group(let group) = menu {
        button.isVerticalRow = true
        groupMoves[group] = makeMoves(id: "group." + group.rawValue, name: menu.title) { [weak self] step in
          self?.moveGroup(group, by: step)
        }
      }
    }
    if !fixedSettings {
      var changes = [PerformanceOverlaySettings.changed]
      if showsStreamControls { changes.append(StreamSettings.changed) }
      observers = changes.map { name in
        NotificationCenter.default.addObserver(forName: name, object: nil, queue: .main) { [weak self] _ in
          MainActor.assumeIsolated { self?.reload() }
        }
      }
    }
    if fixedSettings || showsStreamControls {
      updateHelper()
    } else {
      // Service Management can block on the first query. Keep the helper
      // disabled until its real state is available, off the navigation path.
      helperStatus.stringValue = loc("Caricamento…")
      helperButton.isEnabled = false
      let state = Task.detached(priority:.utility) { SystemSensorsProvider.helperState }
      Task { @MainActor [weak self] in
        let result = await state.value
        guard let self else { return }
        self.updateHelper(result)
        self.helperButton.isEnabled = true
        self.needsLayout = true
        self.onHeightChange?()
        self.onHelperStatusLoaded?()
      }
    }
    refreshChannels(settings == nil ? PerformanceMonitor.shared.latest : PerformanceSnapshot(), force: true)
  }

  required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }
  deinit {
    for observer in observers { NotificationCenter.default.removeObserver(observer) }
    observation?.invalidate()
  }

  override func viewDidMoveToWindow() {
    super.viewDidMoveToWindow()
    if window == nil {
      observation?.invalidate()
      observation = nil
    } else if !fixedSettings && observation == nil {
      refreshChannels(PerformanceMonitor.shared.latest)
      observation = PerformanceMonitor.shared.observe { [weak self] snapshot in
        MainActor.assumeIsolated { self?.refreshChannels(snapshot) }
      }
    }
  }

  func refreshChannels(_ snapshot: PerformanceSnapshot, force: Bool = false) {
    let previousStream = self.snapshot.streamInfo
    self.snapshot = snapshot
    preview.show(snapshot, settings: settings)
    let available = snapshot.availableChannels
    guard force || channels != available || previousStream != snapshot.streamInfo else { return }
    let focused = window?.firstResponder as? PerformancePickerButton
    channels = available
    availableSections = snapshot.sensorCatalogue(includeUnavailable: showsUnavailableSensors)
    if case .group(let group) = openMenu, !availableSections.contains(where: { $0.group == group }) { openMenu = nil }
    if openMenu == .chroma && streamSettings.preset != .custom { openMenu = nil }
    installOpenSensorRows()
    updateControls()
    if let focused, focused.isHidden, let alternative = headers[openMenu ?? .corner], !alternative.isHidden {
      window?.makeFirstResponder(alternative)
    }
  }

  var focusableControls: [NSView] {
    layoutSubtreeIfNeeded()
    return orderedControls.filter(\.isEnabled)
  }

  var projectedSubviews: [NSView] {
    let staticViews = subviews.filter { !($0 is PerformancePickerButton) && $0 !== opacity && (!showsStreamControls || ($0 !== bitrate && $0 !== bitrateField)) }
    var interactive: [NSView] = orderedControls
    interactive.append(opacity)
    if showsStreamControls { interactive += [bitrate, bitrateField] }
    interactive.sort { a, b in
      if abs(a.frame.minY - b.frame.minY) > 8 { return a.frame.minY < b.frame.minY }
      return a.frame.minX < b.frame.minX
    }
    return staticViews + interactive
  }

  func dismissOpenMenu(focused: NSView) -> Bool {
    guard focused === self || focused.isDescendant(of: self), let openMenu else { return false }
    setOpenMenu(nil, focus: openMenu)
    return true
  }

  private func register(_ button: PerformancePickerButton, action: @escaping () -> Void) {
    button.invoke = action
    button.onKey = { [weak self, weak button] event in
      guard let self, let button else { return false }
      if event.keyCode == 53, self.dismissOpenMenu(focused: button) { return true }
      return self.onKey?(event) ?? false
    }
    addSubview(button)
  }

  private func makeMoves(id: String, name: String, move: @escaping (Int) -> Void) -> Moves {
    let up = PerformancePickerButton("↑", id: id + ".up")
    let down = PerformancePickerButton("↓", id: id + ".down")
    for (button, step) in [(up, -1), (down, 1)] {
      button.centered = true
      button.setAccessibilityLabel(step < 0 ? loc("Sposta più in alto: %1$@", name) : loc("Sposta più in basso: %1$@", name))
      register(button) { move(step) }
    }
    return Moves(up: up, down: down)
  }

  private func setOpenMenu(_ menu: Menu?, focus: Menu) {
    if let old = openMenu { headers[old]?.menuExpanded = false }
    openMenu = menu
    installOpenSensorRows()
    updateControls()
    if let button = headers[focus], let window, window.firstResponder !== button { window.makeFirstResponder(button) }
  }

  private func installOpenSensorRows() {
    guard case .group(let group) = openMenu,
      let section = availableSections.first(where: { $0.group == group }) else { return }
    for sensor in section.sensors where toggles[sensor.id] == nil {
      let button = PerformancePickerButton(sensor.title, id: "sensor." + sensor.id)
      register(button) { [weak self] in self?.edit { $0.toggle(sensor.id) } }
      button.isVerticalRow = true
      toggles[sensor.id] = button
      sensorMoves[sensor.id] = makeMoves(id: "sensor." + sensor.id, name: sensor.title) { [weak self] step in
        self?.moveSensor(sensor.id, by: step)
      }
    }
  }

  private func selectedIndex(_ menu: Menu) -> Int {
    switch menu {
    case .group: return -1
    case .corner: return PerformanceOverlaySettings.Corner.allCases.firstIndex(of: settings.corner) ?? 0
    case .layout: return PerformanceOverlaySettings.Layout.allCases.firstIndex(of: settings.layout) ?? 0
    case .size: return PerformanceOverlaySettings.Size.allCases.firstIndex(of: settings.size) ?? 0
    case .graph: return PerformanceOverlaySettings.GraphSource.allCases.firstIndex(of: settings.graphSource) ?? 0
    case .stream: return streamSettings.preset == .auto ? 0 : 1
    case .chroma: return resolvedStream.chroma == 420 ? 1 : 0
    }
  }

  private func choose(_ menu: Menu, _ index: Int) {
    guard choices[menu]?[index].isEnabled == true else { return }
    switch menu {
    case .group: return
    case .corner: edit { $0.corner = PerformanceOverlaySettings.Corner.allCases[index] }
    case .layout: edit { $0.layout = PerformanceOverlaySettings.Layout.allCases[index] }
    case .size: edit { $0.size = PerformanceOverlaySettings.Size.allCases[index] }
    case .graph: edit { $0.graphSource = PerformanceOverlaySettings.GraphSource.allCases[index] }
    case .stream: editStream { $0.preset = index == 0 ? .auto : .custom }
    case .chroma: editStream { $0.chroma = index == 0 ? 444 : 420 }
    }
    setOpenMenu(nil, focus: menu)
  }

  private var displayedSections: [PerformanceSensorSection] {
    settings.groupOrder.compactMap { group in availableSections.first { $0.group == group } }
  }

  private func moveGroup(_ group: PerformanceSensorGroup, by step: Int) {
    let visible = displayedSections.map(\.group)
    edit { $0.moveGroup(group, by: step, among: visible) }
    if let header = headers[.group(group)] { restoreFocus(header) }
  }

  private func moveSensor(_ id: String, by step: Int) {
    let visible = showsUnavailableSensors ? settings.sensors : settings.visible(in: snapshot).sensors
    edit { $0.move(id, by: step, among: visible) }
    if let toggle = toggles[id] { restoreFocus(toggle) }
  }

  private func restoreFocus(_ view: NSView) {
    guard let focused = window?.firstResponder as? NSView, focused.isDescendant(of: self) else { return }
    window?.makeFirstResponder(view)
    view.scrollToVisible(view.bounds.insetBy(dx: 0, dy: -6))
  }

  private func edit(_ change: (inout PerformanceOverlaySettings) -> Void) {
    var updated = fixedSettings ? settings : PerformanceOverlaySettings.load()
    change(&updated)
    if fixedSettings {
      settings = updated
      updateControls()
    } else {
      updated.save()
    }
  }

  private func editStream(_ change: (inout StreamSettings) -> Void) {
    if fixedSettings {
      change(&streamSettings)
      updateControls()
    } else {
      StreamSettings.update(change)
    }
  }

  private func bitrateSlid() {
    let value = Int(bitrate.doubleValue)
    editStream { $0.preset = .custom; $0.megabitsPerSecond = value }
  }

  private func bitrateTyped(_ number: Int) {
    editStream { $0.preset = .custom; $0.megabitsPerSecond = min(20_000, max(50, number)) }
  }

  private var resolvedStream: ReadyStreamPreset {
    streamSettings.resolved(width: Int(snapshot.streamInfo.outputWidth), height: Int(snapshot.streamInfo.outputHeight))
  }

  private func reload() {
    settings = PerformanceOverlaySettings.load()
    if showsStreamControls { streamSettings = StreamSettings.load() }
    updateControls()
  }

  private func updateControls() {
    let selected = Set(settings.sensors)
    previewSize.title = previewExpanded ? "⤡" : "⤢"
    previewSize.setAccessibilityLabel(previewExpanded ? loc("Riduci anteprima") : loc("Ingrandisci anteprima"))
    previewSize.setAccessibilityExpanded(previewExpanded)
    for (menu, button) in headers {
      let expanded = openMenu == menu
      button.menuExpanded = expanded
      button.emphasized = expanded
      let glyph = expanded ? "▴" : "▾"
      if case .group(let group) = menu {
        let section = availableSections.first { $0.group == group }
        let count = section?.sensors.filter { selected.contains($0.id) }.count ?? 0
        button.title = section?.title ?? group.title
        button.accessory = "\(count)  \(glyph)"
        button.setAccessibilityValue(loc("%1$@ sensori selezionati", "\(count)"))
      } else {
        let value = menu.options[selectedIndex(menu)]
        button.accessory = value + "  " + glyph
        button.setAccessibilityValue(value)
      }
      button.setAccessibilityExpanded(expanded)
      for (index, option) in (choices[menu] ?? []).enumerated() {
        let enabled = showsUnavailableSensors || menu != .graph || index == 0 || (index == 3 ? channels.offers("frametime.gpu") : !channels.outputTimeMissing)
        option.isEnabled = enabled
        option.emphasized = selectedIndex(menu) == index
        option.accessory = option.emphasized ? "✓" : ""
      }
    }
    for (id, button) in toggles {
      button.emphasized = selected.contains(id)
      let unavailable = showsUnavailableSensors && !channels.offers(id)
      let status = button.emphasized ? loc("Attivo") : loc("Disattivato")
      let mark = button.emphasized ? "✓" : "+"
      button.accessory = unavailable ? mark + " · " + loc("Non disponibile") : mark
      button.setAccessibilityValue(unavailable ? status + " · " + loc("Non disponibile") : status)
    }
    for (button, active) in [(visibility, settings.showOnGame), (graph, settings.showGraph)] {
      button.emphasized = active
      button.accessory = active ? loc("Attivo") : loc("Disattivato")
      button.setAccessibilityValue(button.accessory)
    }
    opacityLabel.stringValue = loc("Sfondo  %1$@%", "\(Int((settings.backgroundOpacity * 100).rounded()))")
    opacity.doubleValue = settings.backgroundOpacity
    opacityDown.isEnabled = settings.backgroundOpacity > 0.001
    opacityUp.isEnabled = settings.backgroundOpacity < 0.899
    if showsStreamControls { updateBitrate() }
    preview.show(snapshot, settings: settings)
    needsLayout = true
    onHeightChange?()
  }

  private func updateBitrate() {
    let resolved = resolvedStream
    let custom = streamSettings.preset == .custom
    let info = snapshot.streamInfo
    let known = info.transport == .pyrowave && info.outputWidth > 0 && info.outputHeight > 0
    bitrate.isEnabled = custom
    bitrateField.isEnabled = custom
    bitrateDown.isEnabled = custom && streamSettings.megabitsPerSecond > 50
    bitrateUp.isEnabled = custom && streamSettings.megabitsPerSecond < 20_000
    bitrate.doubleValue = Double(resolved.mbps)
    bitrateField.stringValue = custom || known ? String(resolved.mbps) : loc("Auto")
    if !custom && !known {
      bitrateNote.stringValue = loc("Auto · 4K 2.000 e 2K 900 Mbps in 4:4:4. Full HD 500 e HD 225 Mbps in 4:2:0.")
      return
    }
    let hz = info.refresh > 0 ? info.refresh : 60
    var effective = streamSettings
    effective.megabitsPerSecond = Int(resolved.mbps)
    let megabytes = effective.frameBytes(refresh: hz) / 1_048_576
    var note = String(format: loc("≈ %.2f MB per frame a %.0f Hz."), locale: .current, megabytes, hz)
    if abs(effective.effectiveMegabits(refresh: hz) - Double(resolved.mbps)) > 1 {
      note += String(format: loc(" Limite effettivo %.0f Mbps."), locale: .current, effective.effectiveMegabits(refresh: hz))
    }
    bitrateNote.stringValue = note
  }

  private func updateHelper(_ state:SystemSensorsProvider.HelperState? = nil) {
    if fixedSettings {
      helperStatus.stringValue = loc("L’helper fornisce i sensori del Mac e gestisce audio e Wi-Fi.")
      helperButton.title = loc("Installa helper")
      helperButton.isEnabled = false
      return
    }
    switch state ?? SystemSensorsProvider.helperState {
    case .enabled:
      helperStatus.stringValue = loc("Helper attivo per sensori, audio e Wi-Fi.")
      helperButton.title = loc("Verifica stato")
    case .requiresApproval:
      helperStatus.stringValue = loc("Consenti l’helper in Impostazioni di Sistema › Generali › Elementi di login.")
      helperButton.title = loc("Apri Impostazioni")
    case .notInstalled:
      helperStatus.stringValue = loc("L’helper fornisce anche il consumo della CPU. Richiede l’approvazione di macOS.")
      helperButton.title = loc("Installa helper")
    case .unavailable(let reason):
      helperStatus.stringValue = loc("Helper non disponibile. %1$@", reason)
      helperButton.title = loc("Riprova")
    }
  }

  private func helperAction() {
    helperButton.isEnabled = false
    ReadyStartupHelper().check(installIfMissing: true) { [weak self] result in
      guard let self else { return }
      self.updateHelper()
      self.helperStatus.stringValue = result.message
      self.helperButton.isEnabled = true
      self.needsLayout = true
      self.onHeightChange?()
      if result == .approval { SystemSensorsProvider.openApprovalSettings() }
    }
  }

  func preferredHeight(for width: CGFloat) -> CGFloat { arrange(width: width, apply: false) }
  override func layout() { super.layout(); _ = arrange(width: bounds.width, apply: true) }

  private func arrange(width: CGFloat, apply: Bool) -> CGFloat {
    let gap: CGFloat = 7, control: CGFloat = 32, row: CGFloat = control + gap
    let stepWidth: CGFloat = 32
    var y: CGFloat = 0
    var ordered = [PerformancePickerButton]()
    var panelFrame = CGRect.zero

    func place(_ view: NSView, _ x: CGFloat, _ top: CGFloat, _ w: CGFloat, _ h: CGFloat) {
      if let button = view as? PerformancePickerButton { ordered.append(button) }
      if apply { view.frame = CGRect(x: x, y: top, width: max(0, w), height: h) }
    }

    func placeMoves(_ moves: Moves, x: CGFloat, y: CGFloat, previous: Bool, next: Bool) {
      if apply { moves.up.isEnabled = previous; moves.down.isEnabled = next }
      place(moves.up, x, y, stepWidth, control)
      place(moves.down, x + stepWidth + gap, y, stepWidth, control)
    }

    func expansion(_ menu: Menu, menuWidth: CGFloat? = nil, options: () -> Void) {
      guard openMenu == menu else { return }
      let top = y - 3
      y += gap
      options()
      panelFrame = CGRect(x: 0, y: top, width: menuWidth ?? width, height: y - top)
      y += gap + 3
    }

    func placeMenus(_ menus: [Menu], width menuWidth: CGFloat) {
      let compact = menuWidth < 470
      let cell = compact ? menuWidth : (menuWidth - gap) / 2
      let columns = compact ? 1 : 2
      for start in stride(from: 0, to: menus.count, by: columns) {
        let segment = Array(menus[start..<min(start + columns, menus.count)])
        for (index, menu) in segment.enumerated() {
          if let button = headers[menu] { place(button, CGFloat(index) * (cell + gap), y, cell, control) }
        }
        y += row
        for menu in segment {
          expansion(menu, menuWidth: menuWidth) {
            for option in choices[menu] ?? [] { place(option, gap, y, menuWidth - gap * 2, control); y += row }
          }
        }
      }
    }

    let split = width >= 735 && !previewExpanded
    let splitGap: CGFloat = 18
    let previewWidth = split ? max(300, width * 0.41) : width
    let appearanceWidth = split ? width - previewWidth - splitGap : width
    let previewX = split ? width - previewWidth : 0
    place(previewHeading, previewX, 6, previewWidth - 44, 19)
    place(previewSize, width - stepWidth, 0, stepWidth, control)
    if !split {
      let height: CGFloat = previewExpanded ? min(680, max(510, width * 0.7)) : 265
      place(preview, 0, row, width, height)
      y = row + height + 12
    }

    place(appearanceHeading, 0, y + 6, appearanceWidth, 19)
    y += row
    if appearanceWidth < 510 {
      place(visibility, 0, y, appearanceWidth, control)
      place(graph, 0, y + row, appearanceWidth, control)
      y += row * 2
    } else {
      let toggleWidth = (appearanceWidth - gap) / 2
      place(visibility, 0, y, toggleWidth, control)
      place(graph, toggleWidth + gap, y, toggleWidth, control)
      y += row
    }
    placeMenus([.corner, .layout, .size, .graph], width: appearanceWidth)
    let opacityWidth = min(appearanceWidth, 400)
    let opacityActions = opacityWidth - 2 * stepWidth - gap
    let sliderX: CGFloat = 82
    place(opacityLabel, 0, y + 8, sliderX, 18)
    place(opacity, sliderX, y, opacityActions - sliderX - gap, control)
    place(opacityDown, opacityActions, y, stepWidth, control)
    place(opacityUp, opacityActions + stepWidth + gap, y, stepWidth, control)
    y += row
    if split {
      let previewHeight = max(300, min(440, y - row - gap))
      place(preview, previewX, row, previewWidth, previewHeight)
      y = max(y, row + previewHeight + gap)
    }
    y += 12

    place(sensorsHeading, 0, y, width, 19)
    y += 25
    let sections = displayedSections
    let visible = showsUnavailableSensors ? settings.sensors : settings.visible(in: snapshot).sensors
    for (index, section) in sections.enumerated() {
      let menu = Menu.group(section.group)
      guard let header = headers[menu], let moves = groupMoves[section.group] else { continue }
      let actionWidth = 2 * stepWidth + 2 * gap
      place(header, 0, y, width - actionWidth, control)
      placeMoves(moves, x: width - actionWidth + gap, y: y, previous: index > 0, next: index + 1 < sections.count)
      y += row
      expansion(menu) {
        let catalogue = section.sensors.map(\.id)
        let active = visible.filter { PerformanceSensors.byID[$0]?.group == section.group }
        let activeSet = Set(active)
        for id in active + catalogue.filter({ !activeSet.contains($0) }) {
          guard let button = toggles[id] else { continue }
          if let position = active.firstIndex(of: id), let moves = sensorMoves[id] {
            place(button, gap, y, width - actionWidth - gap * 2, control)
            placeMoves(moves, x: width - actionWidth, y: y,
                       previous: position > 0, next: position + 1 < active.count)
          } else {
            place(button, gap, y, width - gap * 2, control)
          }
          y += row
        }
      }
    }

    if showsStreamControls {
      y += 12
      place(streamHeading, 0, y, width, 19)
      y += 25
      let colorAvailable = streamSettings.preset == .custom || (snapshot.streamInfo.transport == .pyrowave && snapshot.streamInfo.outputWidth > 0)
      if apply { headers[.chroma]?.isEnabled = streamSettings.preset == .custom }
      placeMenus(colorAvailable ? [.stream, .chroma] : [.stream], width: width)
      place(bitrateLabel, 0, y + 8, 58, 18)
      if width < 345 {
        place(bitrate, 62, y, width - 62, control)
        y += row
        place(bitrateField, 0, y + 4, 64, 24)
        place(bitrateUnit, 70, y + 8, 38, 18)
      } else {
        let editorX = width - 195
        place(bitrate, 62, y, editorX - 70, control)
        place(bitrateField, editorX, y + 4, 64, 24)
        place(bitrateUnit, editorX + 70, y + 8, 38, 18)
      }
      place(bitrateDown, width - 2 * stepWidth - gap, y, stepWidth, control)
      place(bitrateUp, width - stepWidth, y, stepWidth, control)
      y += row

      let noteHeight = bitrateNote.preferredHeight(for: width)
      place(bitrateNote, 0, y, width, noteHeight)
      y += noteHeight + 14
    } else {
      y += 14
    }
    let helperWidth: CGFloat = 146
    let helperTextWidth = width - helperWidth - 14
    let helperHeight = helperStatus.preferredHeight(for: helperTextWidth)
    place(helperStatus, 0, y + 6, helperTextWidth, helperHeight)
    place(helperButton, width - helperWidth, y, helperWidth, control)
    if apply {
      panel.frame = panelFrame
      panel.isHidden = panelFrame.isEmpty
      let displayed = Set(ordered.map(ObjectIdentifier.init))
      for case let button as PerformancePickerButton in subviews { button.isHidden = !displayed.contains(ObjectIdentifier(button)) }
      orderedControls = ordered
    }
    return y + max(control, helperHeight + 6)
  }
}

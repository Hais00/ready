// SPDX-License-Identifier: GPL-3.0-only
import CoreGraphics
import Foundation
import LauncherCore
import ReadySystemSensors

@MainActor final class ControlPopover {
  let panel: ControlPanel
  let token = UUID().uuidString
  let audio = ReadyAudioControls()
  let wifi: ReadyWiFiControls
  let bluetooth: ReadyBluetoothControls
  private(set) var frame: ControlFrame?
  /// Pixels per Ready point of the screen that shows the panel. Never below
  /// 2: a monitor at 100 % reduces the same picture as the Mac.
  var scale: CGFloat = 2 { didSet { if scale != oldValue, frame != nil { draw() } } }
  /// How wide its elements are: as the tools of the header that shows them.
  var span: CGFloat = 266 { didSet { if span != oldValue, frame != nil { draw() } } }
  /// How much TEXT needs below its first LINES.
  private func more(_ text: String, than lines: Int) -> CGFloat {
    CGFloat(max(0, ControlPopoverDrawing.lines(text, width: span - 8).count - lines)) * 18
  }
  /// Changes when other elements take the place of these, not when one of them
  /// is redrawn or joins the others.
  var place: String {
    let name: String
    switch panel {
    case .audio: name = devices.map { "\($0) \(page)" } ?? ""
    case .wifi: name = wifi.selected.map(\.name) ?? (wifi.showingOthers && !wifi.busy ? "others \(page)" : "")
    case .bluetooth: name = "\(bluetooth.page) \(page)"
    }
    return "\(panel.rawValue) \(name.hashValue)"
  }
  private(set) var highlight: ControlItem?
  var highlightedChoice: CGRect? {
    switch highlight {
    case .choice, .bluetooth(.device): break
    default: return nil
    }
    // Inside the round ends of its row.
    return frame?.hits.first(where: { $0.item == highlight })?.rect.insetBy(dx: 6, dy: 0)
  }

  private func refreshHighlight(from previous: ControlItem?) {
    guard previous != highlight else { return }
    // A row preview is composited separately. Reuse the text and icons
    // while moving between choices, including the gaps between them.
    func separate(_ item: ControlItem?) -> Bool {
      switch item {
      case .choice, .bluetooth(.device), nil: return true
      default: return false
      }
    }
    if separate(previous) && separate(highlight) { changed?() }
    else { draw() }
  }

  private var pressed: ControlItem?
  private var dragLevel: Float?
  private var devices: Bool?
  var page = 0
  private let pageSize = 5
  var editing = false
  /// The Wi-Fi password, or the code of a Bluetooth device.
  private(set) var password = ""
  /// The controller or the keyboard moves the focus, not the pointer. Then one
  /// element always has it, from the start until Back closes the panel.
  private var guided = false
  /// Whether the focus was moved here, or only waits for something better.
  private var moved = false
  /// The Bluetooth device whose page was open last.
  private(set) var lastDevice: String?
  private var entering = false
  var changed: (() -> Void)?
  var dismiss: (() -> Void)?

  init(
    _ panel: ControlPanel, permissions: ReadyPermissionBackend,
    wifiControls: ReadyWiFiControls? = nil, bluetoothControls: ReadyBluetoothControls? = nil
  ) {
    self.panel = panel
    wifi = wifiControls ?? ReadyWiFiControls(permissions: permissions)
    bluetooth = bluetoothControls ?? ReadyBluetoothControls(permissions: permissions)
    audio.changed = { [weak self] in self?.draw() }
    wifi.changed = { [weak self] in
      guard let self else { return }
      if self.wifi.selected == nil && (self.editing || !self.password.isEmpty) { self.reset() }
      self.draw()
    }
    if panel == .bluetooth { bluetooth.changed = { [weak self] in self?.draw() } }
  }

  func start() {
    draw()
    switch panel {
    case .audio: audio.start()
    case .wifi: wifi.start()
    case .bluetooth: bluetooth.start()
    }
  }

  func stop() {
    password = ""
    audio.stop()
    wifi.stop()
    if panel == .bluetooth { bluetooth.stop() }
    changed = nil
    dismiss = nil
  }

  private func items(_ input: Bool) -> [ReadyAudioDevice] {
    (input ? audio.state?.inputs : audio.state?.outputs) ?? []
  }

  private func selected(_ input: Bool) -> ReadyAudioDevice? {
    items(input).first(where: \.selected)
  }

  private func list(_ names: [String], heading: String, selected: Int?, networks: [WiFiEntry] = [])
    -> ControlPopoverDrawing?
  {
    let count = names.count
    page = min(page, max(0, (count - 1) / pageSize))
    let start = page * pageSize
    let end = min(start + pageSize, count)
    let footer = 86 + CGFloat(end - start) * ControlPopoverDrawing.rowPitch
    guard
      let d = ControlPopoverDrawing(height: footer + (count > pageSize ? 32 : 0), heading: heading, highlight: highlight, span: span, scale: scale)
    else { return nil }
    for i in start..<end {
      d.option(
        names[i], index: i, y: 81 + CGFloat(i - start) * ControlPopoverDrawing.rowPitch, checked: i == selected,
        network: networks.indices.contains(i) ? networks[i] : nil)
    }
    if count > pageSize {
      d.pages(back: page > 0, next: end < count, y: footer)
    }
    return d
  }

  private func audioDrawing() -> ControlPopoverDrawing? {
    if let input = devices {
      let values = items(input)
      let d = list(values.map(\.name), heading: input ? loc("Microfono") : loc("Uscita audio"), selected: values.firstIndex(where: \.selected))
      d?.bar(loc("Audio"), back: true)
      return d
    }
    guard
      let d = ControlPopoverDrawing(height: audio.error.map { 362 + more($0, than: 2) } ?? 312, highlight: highlight, span: span, scale: scale)
    else { return nil }
    d.bar(loc("Audio"))
    for input in [false, true] {
      let value = selected(input)
      let level = pressed == .volume(input) ? dragLevel : value?.volume
      d.channel(
        input: input,
        name: value?.name ?? (audio.reading ? loc("Ricerca dispositivi…") : loc("Nessun dispositivo")),
        level: level, silenced: value?.muted, available: !items(input).isEmpty, y: input ? 224 : 91)
    }
    if let error = audio.error { d.note(error, y: 350) }
    return d
  }

  private func wifiDrawing() -> ControlPopoverDrawing? {
    if let network = wifi.selected {
      let extra = more(wifi.message, than: 2)
      guard let d = ControlPopoverDrawing(height: 258 + extra, heading: network.name, highlight: highlight, span: span, scale: scale) else {
        return nil
      }
      d.bar(loc("Wi-Fi"), back: true)
      d.subtitle(network.security == .personal ? loc("Rete protetta") : network.detail, y: 91)
      if network.security == .personal {
        d.password(count: password.count, editing: editing && !wifi.busy)
      }
      d.note(wifi.message, y: 178)
      d.action(
        .join, loc("Connetti"), x: 38, y: 226 + extra, w: span - 4, primary: true,
        enabled: !wifi.busy && network.security != .unsupported)
      return d
    }
    if wifi.showingOthers && !wifi.busy {
      let d: ControlPopoverDrawing?
      if wifi.networks.isEmpty {
        d = ControlPopoverDrawing(height: 142 + more(wifi.message, than: 3), heading: loc("Altre reti"), highlight: highlight, span: span, scale: scale)
        d?.note(wifi.message, y: 104)
      } else {
        d = list(wifi.networks.map(\.name), heading: loc("Altre reti"), selected: nil, networks: wifi.networks)
      }
      d?.bar(loc("Wi-Fi"), back: true, power: wifi.status?.powered)
      return d
    }
    if let status = wifi.status {
      let showNetwork = status.powered && !wifi.busy
      let names = wifi.canReadNames
      let note = showNetwork && !names && wifi.message.isEmpty ? wifi.locationHint : wifi.message
      let height: CGFloat = showNetwork ? (note.isEmpty ? 207 : 261 + more(note, than: 2)) : 136 + more(note, than: 3)
      guard let d = ControlPopoverDrawing(height: height, highlight: highlight, span: span, scale: scale) else {
        return nil
      }
      d.bar(loc("Wi-Fi"), power: status.powered, enabled: !wifi.busy && !wifi.asking)
      if showNetwork {
        d.association(names ? status : status.anonymous)
        if names {
          d.action(.otherNetworks, status.connected ? loc("Altre reti") : loc("Cerca reti"), y: 174)
        } else {
          d.action(.authorize, wifi.canRequest ? loc("Autorizza localizzazione") : loc("Apri Impostazioni"),
                   x:38, y:174, w:span-4, enabled:!wifi.asking)
        }
      }
      if !note.isEmpty { d.note(note, y: showNetwork ? 233 : 98) }
      return d
    }
    guard let d = ControlPopoverDrawing(height:142 + more(wifi.message,than:3),highlight:highlight,span:span,scale:scale)
    else { return nil }
    d.bar(loc("Wi-Fi"))
    d.note(wifi.message, y:97)
    return d
  }

  private func drawing() -> ControlPopoverDrawing? {
    switch panel {
    case .audio: return audioDrawing()
    case .wifi: return wifiDrawing()
    case .bluetooth: return bluetoothDrawing()
    }
  }

  func draw() {
    if panel == .bluetooth { followBluetooth() }
    frame = drawing()?.finish()
    if guided, let frame, case let focus = focus(frame.hits), focus != highlight {
      highlight = focus
      self.frame = drawing()?.finish()
    }
    changed?()
  }

  /// The controller opened the panel: it is in it at once.
  func guide() {
    guard !guided else { return }
    guided = true
    draw()
  }

  /// What has the focus among HITS. The switch only until there is more: a
  /// second press must not turn Wi-Fi off.
  private func focus(_ hits: [ControlHit]) -> ControlItem? {
    let items = hits.map(\.item)
    if let highlight, items.contains(highlight), moved || highlight != .power { return highlight }
    if panel == .bluetooth { return bluetoothFocus(hits) }
    if items.contains(.password) { return .password }
    if let devices, let index = self.items(devices).firstIndex(where: \.selected), items.contains(.choice(index)) { return .choice(index) }
    return items.first { ![.back, .power, .previous, .next].contains($0) } ?? items.first { $0 != .back } ?? items.first
  }

  /// The hits as the eye finds them: rows from the top, each from the left.
  private var rows: [[ControlHit]] {
    var rows = [[ControlHit]]()
    for hit in (frame?.hits ?? []).sorted(by: { $0.rect.midY < $1.rect.midY }) {
      if let first = rows.last?.first, abs(first.rect.midY - hit.rect.midY) < 14 { rows[rows.count - 1].append(hit) }
      else { rows.append([hit]) }
    }
    return rows.map { $0.sorted { $0.rect.minX < $1.rect.minX } }
  }

  private func neighbor(_ item: ControlItem, _ direction: ControllerNavigation.Direction) -> ControlItem {
    let rows = rows
    guard let row = rows.firstIndex(where: { $0.contains { $0.item == item } }),
          let column = rows[row].firstIndex(where: { $0.item == item }) else { return item }
    switch direction {
    case .left, .right:
      let next = column + (direction == .right ? 1 : -1)
      return rows[row].indices.contains(next) ? rows[row][next].item : item
    case .up, .down:
      let next = rows[(row + rows.count + (direction == .down ? 1 : -1)) % rows.count], x = rows[row][column].rect.midX
      return next.min { abs($0.rect.midX - x) < abs($1.rect.midX - x) }?.item ?? item
    }
  }

  /// Tab goes through everything, also what stands on one row.
  func step(_ delta: Int) {
    let items = rows.flatMap { $0 }.map(\.item), previous = highlight
    guard !items.isEmpty else { return }
    let known = guided ? highlight.flatMap { items.firstIndex(of: $0) } : nil
    guided = true
    moved = true
    editing = false
    highlight = known.map { items[($0 + items.count + delta) % items.count] } ?? focus(frame?.hits ?? [])
    refreshHighlight(from: previous)
  }

  /// The page changes also by itself: a device asks for its code.
  private func followBluetooth() {
    if case .device(let id) = bluetooth.page { lastDevice = id }
    let asks: Bool
    if case .question(_, .enter) = bluetooth.page { asks = true } else { asks = false }
    guard asks != entering else { return }
    entering = asks
    password = ""
    editing = asks
  }

  private func reset() {
    highlight = nil
    moved = false
    pressed = nil
    dragLevel = nil
    editing = false
    password = ""
    page = 0
  }

  private func back() {
    if panel == .bluetooth, bluetooth.page != .list {
      pressed = nil
      bluetooth.back()
      return
    }
    if devices != nil || wifi.showingOthers {
      guard !wifi.busy else { return }
      // Back on what was opened.
      let input = devices, network = wifi.selected.flatMap { chosen in
        wifi.networks.firstIndex { $0.name == chosen.name && $0.security == chosen.security }
      }
      devices = nil
      wifi.back()
      reset()
      if let network { page = network / pageSize }
      if guided { highlight = network.map(ControlItem.choice) ?? input.map(ControlItem.device) }
      draw()
    } else {
      dismiss?()
    }
  }

  private func activate(_ item: ControlItem) {
    guard frame?.hits.contains(where: { $0.item == item }) == true else { return }
    editing = false
    switch item {
    case .device(let input):
      reset()
      devices = input
      page = (items(input).firstIndex(where: \.selected) ?? 0) / pageSize
    case .mute(let input):
      if let device = selected(input), let muted = device.muted {
        audio.send(.mute(uid: device.uid, input: input, muted: !muted))
      }
    case .volume(let input): if guided { activate(.mute(input)) }
    case .previous, .next:
      page = max(0, page + (item == .next ? 1 : -1))
      if panel == .bluetooth { lastDevice = nil }
    case .choice(let index):
      if let input = devices {
        let values = items(input)
        guard values.indices.contains(index) else { return }
        audio.send(.select(uid: values[index].uid, input: input))
        devices = nil
        reset()
        if guided { highlight = .device(input) }
      } else {
        reset()
        wifi.select(index)
        editing = wifi.selected?.security == .personal
      }
    case .back:
      back()
      return
    case .power where panel == .bluetooth: bluetooth.togglePower()
    case .power:
      reset()
      wifi.togglePower()
    case .otherNetworks:
      reset()
      wifi.showOtherNetworks()
    case .authorize: wifi.authorize()
    case .password: editing = true
    case .join:
      wifi.join(password)
      password = ""
    case .bluetooth(let item):
      activate(item)
    }
    draw()
  }

  enum Pointer: String { case move, down, drag, up }
  func pointer(_ kind: Pointer, at p: CGPoint) {
    guard let frame else { return }
    guided = false
    let item = frame.hit(p)
    let previous = highlight
    highlight = item
    if kind == .down { pressed = item }
    if case .volume(let input) = pressed, let device = selected(input),
      let track = frame.hits.first(where: { $0.item == pressed })?.rect
    {
      let level = Float(min(1, max(0, (p.x - track.minX) / track.width)))
      if kind == .up {
        pressed = nil
        dragLevel = nil
        audio.send(.volume(uid: device.uid, input: input, level: level))
      } else {
        if dragLevel == level && previous == highlight { return }
        dragLevel = level
      }
      draw()
      return
    }
    if kind == .up {
      let last = pressed
      pressed = nil
      if let item, last == item {
        activate(item)
        return
      }
    }
    refreshHighlight(from:previous)
  }

  func navigate(_ action: ControllerNavigation.Action) {
    let previous = highlight, targets = frame?.hits.map(\.item) ?? []
    // After the pointer, the first press only shows where the focus is.
    let known = guided && highlight.map(targets.contains) == true
    guided = true
    switch action {
    case .cancel:
      back()
      return
    case .activate:
      if editing {
        activate(panel == .bluetooth ? .bluetooth(.confirm) : .join)
        return
      }
      if known, let highlight {
        activate(highlight)
        return
      }
      highlight = focus(frame?.hits ?? [])
    case .move(let direction):
      if known, case .volume(let input) = highlight, direction == .left || direction == .right,
        let device = selected(input), let level = device.volume
      {
        audio.send(
          .volume(
            uid: device.uid, input: input, level: min(1, max(0, level + (direction == .right ? 0.05 : -0.05)))))
        return
      }
      editing = false
      moved = true
      highlight = known ? highlight.map { neighbor($0, direction) } : focus(frame?.hits ?? [])
    case .previousStore, .nextStore:
      let turn: ControlItem = action == .nextStore ? .next : .previous
      guard targets.contains(turn) else { return }
      highlight = nil // the page of the row that had it would stay
      moved = false
      activate(turn)
      return
    default: return
    }
    refreshHighlight(from:previous)
  }

  var acceptsText: Bool {
    panel == .bluetooth ? editing && entering : editing && wifi.selected?.security == .personal && !wifi.busy
  }
  var hasPassword: Bool { acceptsText && !password.isEmpty }
  /// The keys that the on-screen keyboard shows.
  var textField: OnScreenKeyboard.Field { panel == .bluetooth ? .number : .password }
  func insert(_ text: String) {
    guard acceptsText, password.utf8.count + text.utf8.count <= (panel == .bluetooth ? ReadyBluetoothControls.longestCode : 64),
      !text.unicodeScalars.contains(where: CharacterSet.controlCharacters.contains)
    else { return }
    password += text
    draw()
  }
  func deleteBackward() {
    guard acceptsText, !password.isEmpty else { return }
    password.removeLast()
    draw()
  }
}

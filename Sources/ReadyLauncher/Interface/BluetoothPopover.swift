// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore

/// What can be pressed in the Bluetooth panel.
enum BluetoothItem: Equatable {
  /// By address: the row keeps the focus when others appear above it.
  case device(String)
  case connect, disconnect, forget, confirm, cancel, search, allow, settings, code
}

/// The Bluetooth panel. ControlPopover has the input, ReadyBluetoothControls
/// the state; here are only the pages.
extension ControlPopover {
  private static let pageRows = 5

  /// The elements start 22 below the raster's edge.
  private func sheet(until bottom: CGFloat, heading: String? = nil, on: Bool? = nil) -> ControlPopoverDrawing? {
    let d = ControlPopoverDrawing(height: max(136, bottom - 22), heading: heading, highlight: highlight, span: span, scale: scale)
    d?.bar(loc("Bluetooth"), back: heading != nil, power: on, enabled: bluetooth.canSwitchPower && !bluetooth.switching)
    return d
  }
  private var devices: [BluetoothDevice] { bluetooth.paired + bluetooth.nearby }

  func bluetoothDrawing() -> ControlPopoverDrawing? {
    switch bluetooth.access {
    case .allowed: break
    case .asking: return notice(loc("Rispondi alla richiesta di macOS per usare il Bluetooth in Ready."))
    case .unknown:
      return notice(bluetooth.message.isEmpty
        ? loc("Consenti a Ready di usare il Bluetooth per collegare controller, cuffie, tastiere e mouse.") : bluetooth.message,
        button: (.allow, loc("Autorizza Bluetooth")))
    case .denied:
      return notice(loc("Ready non può usare il Bluetooth. Consentilo in Impostazioni di Sistema › Privacy e sicurezza › Bluetooth."),
                    button: (.settings, loc("Apri Impostazioni di Sistema")))
    case .unavailable: return notice(loc("Il Bluetooth non è disponibile in questa copia di Ready."))
    }
    switch bluetooth.state {
    case .on?: break
    case .off?: return notice(bluetooth.message.isEmpty ? loc("Bluetooth disattivato") : bluetooth.message, on: false)
    case .unsupported?: return notice(loc("Questo Mac non ha un adattatore Bluetooth utilizzabile."))
    case .resetting?: return notice(loc("Il Bluetooth si sta riavviando…"))
    case nil: return notice(loc("Verifica dello stato Bluetooth…"))
    }
    switch bluetooth.page {
    case .list: return bluetooth.message.isEmpty ? listDrawing() : notice(bluetooth.message, on: true)
    case .device(let id): return bluetooth.device(id).flatMap(deviceDrawing)
    case .confirm(let subject): return confirmationDrawing(subject)
    case .question(let id, let question): return questionDrawing(bluetooth.device(id)?.label ?? loc("Bluetooth"), question)
    }
  }

  /// One sentence, and one button when there is something to do.
  private func notice(_ text: String, button: (item: BluetoothItem, label: String)? = nil, on: Bool? = nil) -> ControlPopoverDrawing? {
    let lines = ControlPopoverDrawing.lines(text, width: span - 8), end = 106 + CGFloat(lines.count - 1) * 18
    guard let d = sheet(until: button == nil ? end + 24 : end + 70, on: on) else { return nil }
    d.paragraph(lines, y: 97)
    if let button { d.action(.bluetooth(button.item), button.label, y: end + 16, primary: true) }
    return d
  }

  private func listDrawing() -> ControlPopoverDrawing? {
    enum Line {
      case heading(String), device(BluetoothDevice), text([String]), search, pages
      var height: CGFloat {
        switch self {
        case .heading: return 28
        case .device: return ControlPopoverDrawing.rowPitch
        case .text(let lines): return CGFloat(lines.count) * 18 + 8
        case .search, .pages: return 44
        }
      }
    }
    let all = devices, known = bluetooth.paired.count
    // The page of the row that has the focus, also after others came before it.
    if case .bluetooth(.device(let id))? = highlight, let index = all.firstIndex(where: { $0.id == id }) { page = index / Self.pageRows }
    page = min(page, max(0, (all.count - 1) / Self.pageRows))
    let start = page * Self.pageRows, end = min(start + Self.pageRows, all.count)
    var lines = [Line]()
    for index in start..<end {
      if index == start || index == known { lines.append(.heading(index < known ? loc("I tuoi dispositivi") : loc("Nelle vicinanze"))) }
      lines.append(.device(all[index]))
    }
    if end == all.count {
      if all.count == known { lines.append(.heading(loc("Nelle vicinanze"))) }
      let status = bluetooth.searchActive ? loc("Ricerca in corso… Metti il dispositivo in modalità di abbinamento.")
        : bluetooth.searchFailed ? loc("Ricerca non riuscita. Riprova tra poco.")
        : bluetooth.nearby.isEmpty && bluetooth.searched ? loc("Nessun altro dispositivo trovato.") : ""
      if !status.isEmpty { lines.append(.text(ControlPopoverDrawing.lines(status, width: span - 8))) }
      if bluetooth.canSearch { lines.append(.search) }
    }
    if all.count > Self.pageRows { lines.append(.pages) }
    var y: CGFloat = 81
    guard let d = sheet(until: lines.reduce(y + 20) { $0 + $1.height }, on: true) else { return nil }
    for line in lines {
      switch line {
      case .heading(let title): d.subtitle(title, y: y + 13)
      case .device(let device):
        d.device(device, detail: detail(device), alert: bluetooth.note(device.id) != nil, y: y)
      case .text(let text): d.paragraph(text, y: y + 9)
      case .search: d.action(.bluetooth(.search), loc("Cerca dispositivi"), y: y + 6)
      case .pages:
        d.pages(back: page > 0, next: end < all.count, y: y + 6)
      }
      y += line.height
    }
    return d
  }

  /// The second line of a row: what happens, what went wrong, or the state.
  private func detail(_ device: BluetoothDevice) -> String {
    switch bluetooth.work(device.id) {
    case .connecting?: return loc("Connessione…")
    case .disconnecting?: return loc("Disconnessione…")
    case .pairing?: return loc("Abbinamento…")
    case .forgetting?: return loc("Rimozione…")
    case nil: break
    }
    if let note = bluetooth.note(device.id) { return note }
    if !device.paired { return device.kind.title }
    guard device.connected else { return loc("Non connesso") }
    return device.battery?.level.map { loc("Connesso · %1$@%", String($0)) } ?? loc("Connesso")
  }

  private func deviceDrawing(_ device: BluetoothDevice) -> ControlPopoverDrawing? {
    let work = bluetooth.work(device.id)
    var actions = [(BluetoothItem, String)]()
    if work == .pairing { actions = [(.cancel, loc("Annulla"))] }
    else if work == nil {
      actions = [device.connected ? (.disconnect, loc("Disconnetti")) : (.connect, loc("Connetti"))]
      if bluetooth.canForget { actions.append((.forget, loc("Dimentica dispositivo"))) }
    }
    let battery = work == nil && bluetooth.note(device.id) == nil && device.connected ? device.battery?.details ?? "" : ""
    let bottom: CGFloat = battery.isEmpty ? 144 : 164
    guard let d = sheet(until: bottom + CGFloat(actions.count) * 44 + 12, heading: device.label) else { return nil }
    d.element("device", at: 84)
    d.symbol(device.kind.symbol, at: CGPoint(x: 54, y: 107), size: 20)
    d.text(device.kind.title, x: 80, y: 97, width: span - 48, size: 13, bold: true)
    d.text(battery.isEmpty ? detail(device) : loc("Connesso"), x: 80, y: 116, width: span - 48, size: 13,
           color: bluetooth.note(device.id) != nil ? d.alert : device.connected ? d.accent : d.muted)
    d.text(battery, x: 80, y: 135, width: span - 48, size: 13, color: d.muted)
    for (index, action) in actions.enumerated() {
      d.action(.bluetooth(action.0), action.1, y: bottom + CGFloat(index) * 44, primary: index == 0 && action.0 != .cancel)
    }
    return d
  }

  private func confirmationDrawing(_ subject: ReadyBluetoothControls.Confirmation) -> ControlPopoverDrawing? {
    let title: String, text: String, button: String
    switch subject {
    case .powerOff:
      title = loc("Disattivare il Bluetooth?")
      let leaving = bluetooth.leavingWithPower
      var names = leaving.prefix(3).map(\.label)
      if leaving.count > 3 { names.append(loc("altri %1$@", String(leaving.count - 3))) }
      text = loc("Si disconnetteranno: %1$@.", names.joined(separator: ", "))
        + (leaving.first { bluetooth.isInUse($0.id) }.map { " " + loc("%1$@ è il controller che stai usando: Ready non lo riceverà più.", $0.label) } ?? "")
      button = loc("Disattiva")
    case .disconnect(let id):
      title = loc("Disconnettere il controller?")
      text = loc("%1$@ si disconnetterà.", bluetooth.device(id)?.label ?? "") + reach(true)
      button = loc("Disconnetti")
    case .forget(let id):
      title = loc("Dimenticare il dispositivo?")
      text = loc("Per usare di nuovo %1$@ dovrai abbinarlo un’altra volta.", bluetooth.device(id)?.label ?? "") + reach(bluetooth.isInUse(id))
      button = loc("Dimentica")
    }
    let lines = ControlPopoverDrawing.lines(text, width: span - 8), end = 106 + CGFloat(lines.count - 1) * 18
    guard let d = sheet(until: end + 70, heading: title) else { return nil }
    d.paragraph(lines, y: 97)
    d.actions((.bluetooth(.cancel), loc("Annulla")), (.bluetooth(.confirm), button), y: end + 16)
    return d
  }

  private func reach(_ inUse: Bool) -> String {
    inUse ? " " + loc("È il controller che stai usando: Ready non lo riceverà più.") : ""
  }

  private func questionDrawing(_ name: String, _ question: BluetoothQuestion) -> ControlPopoverDrawing? {
    let text: String
    switch question {
    case .compare: text = loc("Il dispositivo mostra lo stesso codice?")
    case .show: text = loc("Scrivi questo codice sul dispositivo, poi premi Invio.")
    case .enter: text = loc("Inserisci il codice del dispositivo. Spesso è 0000 o 1234.")
    }
    let lines = ControlPopoverDrawing.lines(text, width: span - 8), end = 106 + CGFloat(lines.count - 1) * 18
    guard let d = sheet(until: end + 142, heading: name) else { return nil }
    d.paragraph(lines, y: 97)
    let box = CGRect(x: 38, y: end + 14, width: span - 4, height: 58), buttons = box.maxY + 14
    switch question {
    case .compare(let code):
      d.code(code, in: box)
      d.actions((.bluetooth(.cancel), loc("Annulla")), (.bluetooth(.confirm), loc("Conferma")), y: buttons)
    case .show(let code):
      d.code(code, in: box)
      d.action(.bluetooth(.cancel), loc("Annulla"), y: buttons)
    case .enter:
      d.codeField(password, editing: editing, in: box.insetBy(dx: 0, dy: 6))
      d.actions((.bluetooth(.cancel), loc("Annulla")), (.bluetooth(.confirm), loc("Abbina")), y: buttons,
                enabled: ReadyBluetoothControls.accepts(code: password))
    }
    return d
  }

  // MARK: Input

  func activate(_ item: BluetoothItem) {
    switch item {
    case .device(let id): bluetooth.select(id)
    case .connect: if case .device(let id) = bluetooth.page { bluetooth.connect(id) }
    case .disconnect: if case .device(let id) = bluetooth.page { bluetooth.disconnect(id) }
    case .forget: if case .device(let id) = bluetooth.page { bluetooth.forget(id) }
    case .confirm: bluetooth.confirm(code: password)
    case .cancel:
      if case .device(let id) = bluetooth.page { bluetooth.cancelPairing(id) }
      bluetooth.back()
    case .search: bluetooth.search()
    case .allow: bluetooth.allow()
    case .settings:
      bluetooth.openSettings()
      dismiss?()
    case .code: editing = true
    }
  }

  /// Where the focus of the controller and the keyboard starts. A page
  /// opens on its first choice, and on "Annulla" where the other would undo
  /// something; the list returns to the device that was open.
  func bluetoothFocus(_ hits: [ControlHit]) -> ControlItem? {
    func first(_ items: BluetoothItem...) -> ControlItem? { items.map(ControlItem.bluetooth).first { item in hits.contains { $0.item == item } } }
    switch bluetooth.page {
    case .confirm: return first(.cancel)
    case .question(_, .enter): return first(.code)
    case .question: return first(.confirm, .cancel)
    case .device: return first(.connect, .disconnect, .cancel) ?? hits.first?.item
    case .list:
      if let lastDevice, let row = first(.device(lastDevice)) { return row }
      return hits.first { if case .bluetooth = $0.item { return true } else { return false } }?.item ?? hits.first?.item
    }
  }
}

extension ControlPopoverDrawing {
  /// A failure in a row.
  var alert: CGColor { CGColor(srgbRed: 1, green: 0.62, blue: 0.5, alpha: 1) }

  /// TEXT in lines as wide as the panel. Names in it cannot make it longer than six.
  static func lines(_ text: String, size: CGFloat = 13, width: CGFloat) -> [String] {
    guard let font = CTFontCreateUIFontForLanguage(.system, size, nil) else { return [text] }
    let full = NSAttributedString(string: text, attributes: [.init(kCTFontAttributeName as String): font])
    let setter = CTTypesetterCreateWithAttributedString(full)
    var lines = [String](), start = 0
    while start < full.length, lines.count < 6 {
      let count = max(1, CTTypesetterSuggestLineBreak(setter, start, Double(width)))
      lines.append((full.string as NSString).substring(with: NSRange(location: start, length: count)).trimmingCharacters(in: .whitespaces))
      start += count
    }
    return lines.isEmpty ? [""] : lines
  }

  func paragraph(_ lines: [String], y: CGFloat) {
    element("text", at: y - 11)
    for (index, line) in lines.enumerated() { text(line, x: 40, y: y + CGFloat(index) * 18, width: span - 6, size: 13, color: muted) }
  }

  func symbol(_ name: String, at center: CGPoint, size: CGFloat, color: CGColor? = nil) {
    NSGraphicsContext.saveGraphicsState()
    NSGraphicsContext.current = NSGraphicsContext(cgContext: c, flipped: true)
    HeaderGlyph.draw(name, at: center, size: size, tint: NSColor(cgColor: color ?? ink) ?? .white)
    NSGraphicsContext.restoreGraphicsState()
  }

  func device(_ device: BluetoothDevice, detail: String, alert: Bool, y: CGFloat) {
    let rect = CGRect(x: 36, y: y, width: span, height: Self.rowHeight), end = rect.maxX
    element("device." + device.label, at: y - 3)
    hit(.bluetooth(.device(device.id)), rect)
    row(rect, chosen: device.connected)
    symbol(device.kind.symbol, at: CGPoint(x: 60, y: rect.midY), size: 16, color: device.connected ? ink : muted)
    text(device.label, x: 84, y: y + 14, width: device.connected ? span - 88 : span - 60, bold: device.connected)
    text(detail, x: 84, y: y + 31, width: device.connected ? span - 88 : span - 60, size: 12, color: alert ? self.alert : muted)
    if device.connected {
      stroke([CGPoint(x: end - 32, y: rect.midY), CGPoint(x: end - 27, y: rect.midY + 5), CGPoint(x: end - 18, y: rect.midY - 5)], accent, width: 2.3)
    }
  }

  func code(_ code: String, in box: CGRect) {
    element("field", at: box.minY - 3)
    fill(box, well, radius: Self.rowRadius)
    // Two groups of three are easier to compare.
    let shown = code.count == 6 ? code.prefix(3) + " " + code.suffix(3) : Substring(code)
    text(String(shown), x: box.minX, y: box.midY, width: box.width, size: 30, bold: true, align: 0.5)
  }

  func codeField(_ value: String, editing: Bool, in box: CGRect) {
    element("field", at: box.minY - 3)
    field(.bluetooth(.code), box, editing: editing)
    text(value.isEmpty ? loc("Codice") : value, x: box.minX + 13, y: box.midY, width: box.width - 26,
         size: value.isEmpty ? 14 : 18, bold: !value.isEmpty, color: value.isEmpty ? muted : ink)
  }
}

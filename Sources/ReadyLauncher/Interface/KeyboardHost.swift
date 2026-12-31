// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import GameController
import LauncherCore

/// A text field that Ready draws itself. AppKit's own need nothing.
@MainActor protocol KeyboardTextField: NSView {
  var keyboardField: OnScreenKeyboard.Field { get }
  func keyboard(_ command: OnScreenKeyboard.Command)
}

/// A field of the monitor's scene, from ReadyLibrary.qml.
struct MonitorTextField: Decodable, Equatable {
  let kind: OnScreenKeyboard.Field
  /// Return sends a message and leaves the field ready for the next.
  let staysOpen: Bool
  let area: ClosedRange<CGFloat>?

  init?(_ json: String) {
    struct Value: Decodable { let kind: OnScreenKeyboard.Field; let stays: Bool; let top, bottom: Double }
    guard let value = try? JSONDecoder().decode(Value.self, from: Data(json.utf8)), value.top.isFinite, value.bottom.isFinite else { return nil }
    kind = value.kind
    staysOpen = value.stays
    let top = min(1, max(0, value.top))
    area = top...min(1, max(top, value.bottom))
  }
}

/// The on-screen keyboard. The controller opens it by pressing a text field
/// and then only moves in it. A real keyboard or the pointer closes it.
///
/// The field keeps the focus: this only gives it text. The Mac or the external
/// monitor draws the keyboard, whichever shows the interface.
@MainActor final class KeyboardHost {
  enum Target {
    /// AppKit's editor, and the field it belongs to: many fields share one editor.
    case editor(NSTextView, owner: AnyObject?)
    case drawn(KeyboardTextField)
    /// The Wi-Fi password, or the code of a Bluetooth device.
    case controls
    case page(WebAppTab)
    /// A field of the monitor's own scene. A message field stays after Return.
    case monitor(staysOpen: Bool)
  }

  private weak var app: AppDelegate?
  private(set) var keyboard: OnScreenKeyboard?
  private(set) var target: Target?
  private(set) var view: ReadyKeyboardView?
  private var area: ClosedRange<CGFloat>?
  private var onMonitor = false
  private var responder: NSKeyValueObservation?
  private var observers = [NSObjectProtocol]()

  /// Whether the keys of the controller are for Ready's window.
  var isFront: () -> Bool = { NSApp.isActive }

  init(_ app: AppDelegate) { self.app = app }
  var isOpen: Bool { keyboard != nil }

  // MARK: Open and close

  func open(_ target: Target, field: OnScreenKeyboard.Field, area: ClosedRange<CGFloat>? = nil) {
    guard let app, let canvas = app.canvas, let window = app.window else { return }
    close()
    self.target = target
    self.area = area
    onMonitor = canvas.externalLibraryActive
    if case .monitor = target, !onMonitor { self.target = nil; return }
    keyboard = OnScreenKeyboard(field: field)
    responder = window.observe(\.firstResponder) { [weak self] _, _ in
      // Between two fields the window has the focus for a moment.
      DispatchQueue.main.async { MainActor.assumeIsolated { self?.verify() } }
    }
    let center = NSWorkspace.shared.notificationCenter
    observers = [center.addObserver(forName: NSWorkspace.accessibilityDisplayOptionsDidChangeNotification, object: nil, queue: .main) {
      [weak self] _ in MainActor.assumeIsolated { self?.show() }
    }]
    show()
  }

  /// LEAVING: the controller goes back to the page, also from the text field of
  /// the monitor's scene. A key or a click still belongs to the field.
  func close(leaving: Bool = false) {
    guard keyboard != nil else { return }
    keyboard = nil
    target = nil
    responder = nil
    observers.forEach(NSWorkspace.shared.notificationCenter.removeObserver)
    observers.removeAll()
    view?.leave()
    view = nil
    if onMonitor { app?.displayLibraryProbe?.closeKeyboard(leaving: leaving) }
  }

  /// The field, the page or the screen went away.
  func verify() {
    guard let target, let app else { return }
    let valid: Bool
    switch target {
    case .editor(let editor, let owner):
      valid = editor.window != nil && editor.window?.firstResponder === editor && editor.delegate === owner
    case .drawn(let field): valid = field.window != nil && field.window?.firstResponder === field
    case .controls: valid = app.controlPopover.current?.acceptsText == true
    case .page(let tab): valid = tab.field != nil && app.webApps.editedTab === tab
    case .monitor: valid = app.canvas.externalLibraryActive
    }
    if !valid || app.canvas.externalLibraryActive != onMonitor || app.controllerBelongsToGame { close() }
  }

  // MARK: The text field with the focus

  /// What a press of the controller would edit now.
  private func candidate() -> (target: Target, field: OnScreenKeyboard.Field, area: ClosedRange<CGFloat>?)? {
    guard let app, let canvas = app.canvas, let window = app.window, isFront(),
          NSApp.modalWindow == nil, window.attachedSheet == nil else { return nil }
    if let controls = app.controlPopover.current { return controls.acceptsText ? (.controls, controls.textField, nil) : nil }
    if !app.dialogs.isPresenting, let page = app.webApps.controlledPage {
      if page.editingAddress { return editor(in: window) }
      guard !page.toolbarFocused, let field = page.tab.field else { return nil }
      return (.page(page.tab), field.kind, page.area(of: field))
    }
    guard !canvas.externalLibraryActive else { return nil } // ReadyLibrary.qml says when one of its fields is pressed
    return editor(in: window)
  }

  private func editor(in window: NSWindow) -> (target: Target, field: OnScreenKeyboard.Field, area: ClosedRange<CGFloat>?)? {
    if let field = window.firstResponder as? KeyboardTextField { return (.drawn(field), field.keyboardField, area(of: field)) }
    guard let editor = window.firstResponder as? NSTextView, editor.isEditable else { return nil }
    let owner = editor.isFieldEditor ? editor.delegate as? NSView : nil
    let kind: OnScreenKeyboard.Field = owner is NSSecureTextField ? .password : owner?.superview is BrowserBar ? .url : .text
    return (.editor(editor, owner: editor.delegate), kind, area(of: owner ?? editor))
  }

  private func area(of view: NSView) -> ClosedRange<CGFloat>? {
    guard let canvas = app?.canvas, view.window === canvas.window, canvas.bounds.height > 0, !canvas.externalLibraryActive else { return nil }
    let box = canvas.convert(view.visibleRect, from: view)
    let top = (canvas.isFlipped ? box.minY : canvas.bounds.height - box.maxY) / canvas.bounds.height
    let low = min(1, max(0, top)), high = min(1, max(low, top + box.height / canvas.bounds.height))
    return low...high
  }

  private func same(_ a: Target, _ b: Target) -> Bool {
    switch (a, b) {
    case (.editor(let x, let o), .editor(let y, let p)): x === y && o === p
    case (.drawn(let x), .drawn(let y)): x === y
    case (.controls, .controls): true
    case (.page(let x), .page(let y)): x === y
    default: false
    }
  }

  /// Runs PRESS, the controller's button on whatever has the focus. A text
  /// field that already has it opens the keyboard instead. One that gets it
  /// from the press opens it afterwards.
  func pressing(_ press: () -> Void) {
    let before = candidate()
    if let before, !(app?.controlPopover.current?.hasPassword == true) {
      open(before.target, field: before.field, area: before.area)
      return
    }
    press()
    DispatchQueue.main.async { [weak self] in
      MainActor.assumeIsolated {
        guard let self, !self.isOpen, let after = self.candidate() else { return }
        if let before, self.same(before.target, after.target) { return }
        self.open(after.target, field: after.field, area: after.area)
      }
    }
  }

  /// The focus moved in a web page. A press that led to a text field, such as a
  /// search button, opens the keyboard. Pages often leave and return at once.
  func fieldChanged(_ tab: WebAppTab) {
    if case .page(let edited)? = target, edited === tab {
      guard tab.field == nil else { return }
      DispatchQueue.main.asyncAfter(deadline: .now() + 0.15) { [weak self] in MainActor.assumeIsolated { self?.verify() } }
    } else if !isOpen, tab.field != nil, ProcessInfo.processInfo.systemUptime - tab.pressed < 1,
              let next = candidate(), case .page(let page) = next.target, page === tab {
      tab.pressed = -.infinity
      open(next.target, field: next.field, area: next.area)
    }
  }

  /// The monitor's scene took the focus away from its field.
  func monitorFieldEnded() {
    if case .monitor? = target { close() }
  }

  // MARK: The controller

  /// Everything the controller does belongs to the open keyboard. Guide also
  /// does what it does elsewhere.
  func controller(_ event: ControllerNavigator.Event) -> Bool {
    guard keyboard != nil else { return false }
    verify()
    guard keyboard != nil else { return false }
    guard isFront() else { return true }
    switch event {
    case .move(let direction):
      keyboard?.move(direction)
      ReadyInterfaceSounds.play(.movement)
      showFocus()
    case .activate: press(keyboard?.selected ?? "")
    case .cancel:
      ReadyInterfaceSounds.play(.back)
      close(leaving: true)
    case .west: press("delete")
    case .north: press("space", otherwise: nil)
    case .previous: press("left", otherwise: .left)
    case .next: press("right", otherwise: .right)
    case .menu: press("enter")
    case .settingsTab(let step): press(step < 0 ? "shift" : "symbols")
    case .guide:
      close()
      return false
    }
    return true
  }

  /// The pointer on a key, on either screen.
  func pointer(_ id: String) {
    keyboard?.select(id)
    press(id)
  }

  /// OTHERWISE is for a layout without that key.
  private func press(_ id: String, otherwise: OnScreenKeyboard.Command? = nil) {
    guard var next = keyboard else { return }
    guard next[id] != nil else {
      if let otherwise { perform(otherwise) }
      return
    }
    let command = next.press(id)
    let changed = next.page != keyboard?.page || next.shift != keyboard?.shift
    keyboard = next
    if changed { show() } else { showFocus() }
    if let command { perform(command) }
  }

  // MARK: Text

  private func perform(_ command: OnScreenKeyboard.Command) {
    guard let app, let target else { return }
    if command == .close { close(leaving: true); return }
    switch target {
    case .editor(let editor, _):
      switch command {
      case .insert(let text): editor.insertText(text, replacementRange: NSRange(location: NSNotFound, length: 0))
      case .deleteBackward: editor.deleteBackward(nil)
      case .left: editor.moveLeft(nil)
      case .right: editor.moveRight(nil)
      case .enter: submit(editor)
      case .close: break
      }
    case .drawn(let field):
      field.keyboard(command)
      if command == .enter { close() }
    case .controls:
      switch command {
      case .insert(let text): app.controlPopover.current?.insert(text)
      case .deleteBackward: app.controlPopover.current?.deleteBackward()
      case .enter:
        close()
        app.controlPopover.current?.navigate(.activate)
      case .left, .right, .close: break
      }
    case .page(let tab):
      tab.keyboard(command)
      app.webApps.pageChanged()
    case .monitor(let staysOpen):
      app.displayLibraryProbe?.type(command)
      if command == .enter && !staysOpen { close() }
    }
  }

  /// Return. A field without an action of its own gives it to the page, which
  /// then presses its main button.
  private func submit(_ editor: NSTextView) {
    let newline = #selector(NSResponder.insertNewline(_:))
    guard editor.isFieldEditor, let field = editor.delegate as? NSTextField else {
      editor.doCommand(by: newline) // several lines: the keyboard stays
      return
    }
    // A message is sent and the next one follows.
    if field.identifier != ReadySocialView.chatDraftIdentifier { close() }
    if field.delegate?.control?(field, textView: editor, doCommandBy: newline) == true { return }
    editor.doCommand(by: newline) // ends the editing and sends the field's action
    if field.action == nil { app?.routeController(.activate) }
  }

  // MARK: Other input

  /// A key of a real keyboard, before anything else sees it. Escape only closes.
  func physicalKey(_ event: NSEvent) -> Bool {
    guard isOpen, event.type == .keyDown else { return false }
    close()
    return event.keyCode == 53
  }

  /// A click outside the keyboard goes where it was aimed.
  func physicalPointer(_ event: NSEvent) {
    guard isOpen, !onMonitor, let view, event.window === view.window,
          !view.bounds.contains(view.convert(event.locationInWindow, from: nil)) else { return }
    close()
  }

  // MARK: Drawing

  private func show() {
    guard let app, let canvas = app.canvas, let keyboard else { return }
    let picture = KeyboardPicture(keyboard, labels: labels, field: area)
    if onMonitor { app.displayLibraryProbe?.show(picture) }
    else if let view { view.show(picture) }
    else {
      let view = ReadyKeyboardView(picture)
      view.onPress = { [weak self] in self?.pointer($0) }
      canvas.addSubview(view, positioned: .above, relativeTo: nil)
      self.view = view
      view.enter()
    }
    showFocus()
  }

  private func showFocus() {
    guard let keyboard else { return }
    let focus = KeyboardFocus(selected: keyboard.selected, pressed: keyboard.pressed, presses: keyboard.presses)
    if onMonitor { app?.displayLibraryProbe?.show(focus) } else { view?.show(focus) }
  }

  private var labels: ControllerLabels? {
    if let device = app?.controllerService.inUse { return device.labels }
    guard let pad = GCController.current ?? GCController.controllers().first else { return nil }
    switch pad.productCategory {
    case GCProductCategoryDualSense: return .dualSense
    case GCProductCategoryDualShock4: return .dualShock4
    default: return pad.productCategory.contains("Switch") || pad.productCategory.contains("Joy-Con") ? .nintendo : .xbox
    }
  }
}

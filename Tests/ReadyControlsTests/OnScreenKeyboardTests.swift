// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore
import Metal
import XCTest
@testable import ReadyLauncher

final class OnScreenKeyboardTests: XCTestCase {
  // MARK: Keys

  private let fields: [OnScreenKeyboard.Field] = [.text, .url, .email, .password, .number]

  func testKeysDoNotTouchAndFillOnePanel() {
    for language in ReadyLanguage.allCases {
      for field in fields {
        var keyboard = OnScreenKeyboard(field: field, language: language)
        let size = keyboard.size
        for page in field == .number ? [""] : ["", "symbols", "accents"] {
          if !page.isEmpty { XCTAssertNil(keyboard.press(page)) }
          XCTAssertEqual(keyboard.size, size, "the panel never changes its size")
          XCTAssertEqual(Set(keyboard.keys.map(\.id)).count, keyboard.keys.count)
          let panel = CGRect(origin: .zero, size: size).insetBy(dx: OnScreenKeyboard.margin, dy: OnScreenKeyboard.margin)
          for (index, key) in keyboard.keys.enumerated() {
            XCTAssertTrue(panel.contains(key.frame), "\(language) \(field) \(key.id)")
            for other in keyboard.keys[(index + 1)...] {
              XCTAssertFalse(key.frame.insetBy(dx: -OnScreenKeyboard.gap + 0.1, dy: -OnScreenKeyboard.gap + 0.1).intersects(other.frame),
                             "\(language) \(key.id) \(other.id)")
            }
          }
          let area = keyboard.keys.reduce(0) { $0 + ($1.frame.width + 8) * ($1.frame.height + 8) }
          XCTAssertEqual(area, (panel.width + 8) * (panel.height + 8), accuracy: 0.5, "no hole: \(language) \(field) \(page)")
        }
      }
    }
  }

  /// A password can contain any of them.
  func testEveryPrintableCharacterCanBeTyped() {
    let special: [ReadyLanguage: String] = [.italian: "àèéìòù", .english: "", .french: "àâæçéèêëîïôœùûüÿ".replacingOccurrences(of: "ÿ", with: ""),
      .spanish: "áéíñóúü¿¡", .german: "äöüß"]
    for language in ReadyLanguage.allCases {
      for field in fields where field != .number {
        var keyboard = OnScreenKeyboard(field: field, language: language), found = Set<String>()
        for page in ["", "symbols", "accents"] {
          if !page.isEmpty { _ = keyboard.press(page) }
          for _ in 0..<2 {
            for key in keyboard.keys { if let text = keyboard.text(key) { found.insert(text) } }
            _ = keyboard.press("shift")
          }
          _ = keyboard.press("shift")
          XCTAssertEqual(keyboard.shift, .off)
        }
        let wanted = (33...126).map { String(UnicodeScalar($0)) } + special[language, default: ""].map(String.init) + ["€"]
        XCTAssertEqual(wanted.filter { !found.contains($0) }, [], "\(language) \(field)")
      }
    }
  }

  func testTheControllerReachesEveryKeyAndComesBack() {
    for language in ReadyLanguage.allCases {
      for field in fields {
        let start = OnScreenKeyboard(field: field, language: language)
        var seen = Set([start.selected]), open = [start]
        while let next = open.popLast() {
          for direction in [ControllerNavigator.Direction.up, .down, .left, .right] {
            var moved = next
            moved.move(direction)
            XCTAssertNotEqual(moved.selected, next.selected, "\(direction) from \(next.selected) does nothing")
            if seen.insert(moved.selected).inserted { open.append(moved) }
          }
        }
        XCTAssertEqual(seen, Set(start.keys.map(\.id)), "\(language) \(field)")
      }
    }
  }

  func testAWideKeyKeepsTheColumn() {
    var keyboard = OnScreenKeyboard(language: .english)
    keyboard.select("r3c7")
    keyboard.move(.down)
    XCTAssertEqual(keyboard.selected, "space")
    keyboard.move(.up)
    XCTAssertEqual(keyboard.selected, "r3c7")
    // Return is two rows tall: it leaves on the row it was entered from.
    keyboard.select("r2c10")
    keyboard.move(.right)
    XCTAssertEqual(keyboard.selected, "enter")
    keyboard.move(.left)
    XCTAssertEqual(keyboard.selected, "r2c10")
    keyboard.move(.right)
    keyboard.move(.up)
    XCTAssertEqual(keyboard.selected, "delete")
    // The edges are joined.
    keyboard.select("r0c0")
    keyboard.move(.left)
    XCTAssertEqual(keyboard.selected, "delete")
    keyboard.select("r0c0")
    keyboard.move(.up)
    XCTAssertEqual(keyboard.selected, "shift")
  }

  func testShiftAndPages() throws {
    var keyboard = OnScreenKeyboard(language: .german)
    let e = try XCTUnwrap(keyboard.keys.first { $0.role == .type("e") }).id
    XCTAssertEqual(keyboard.press(e), .insert("e"))
    XCTAssertNil(keyboard.press("shift"))
    XCTAssertEqual(keyboard.press(e), .insert("E"))
    XCTAssertEqual(keyboard.press(e), .insert("e"), "one capital letter")
    _ = keyboard.press("shift"); _ = keyboard.press("shift")
    XCTAssertEqual(keyboard.shift, .locked)
    XCTAssertEqual([keyboard.press(e), keyboard.press(e)], [.insert("E"), .insert("E")])
    let sharp = try XCTUnwrap(keyboard.keys.first { $0.role == .type("ß") })
    XCTAssertEqual(keyboard.text(sharp), "ẞ")
    _ = keyboard.press("shift")
    XCTAssertEqual(keyboard.shift, .off)
    keyboard.select("symbols")
    XCTAssertNil(keyboard.press("symbols"))
    XCTAssertEqual(keyboard.page, .symbols)
    XCTAssertEqual(keyboard.selected, "symbols", "the selection stays where it was")
    XCTAssertNil(keyboard.press("accents"))
    XCTAssertEqual(keyboard.page, .accents)
    XCTAssertNil(keyboard.press("accents"))
    XCTAssertEqual(keyboard.page, .letters)
    XCTAssertEqual([keyboard.press("space"), keyboard.press("delete"), keyboard.press("enter"), keyboard.press("left"), keyboard.press("right"),
      keyboard.press("close")], [.insert(" "), .deleteBackward, .enter, .left, .right, .close])
    XCTAssertEqual(keyboard.pressed, "close")
    XCTAssertGreaterThan(keyboard.presses, 10)
  }

  // MARK: Controller

  func testTheLeftFaceButtonRepeatsAndTheTopOneDoesNot() {
    var n = ControllerNavigator()
    XCTAssertEqual(n.update(buttons: [.west, .north], x: 0, y: 0, time: 0), [.west, .north])
    XCTAssertEqual(n.update(buttons: [.west, .north], x: 0, y: 0, time: 0.1), [])
    XCTAssertEqual(n.nextRepeat, ControllerNavigator.repeatDelay)
    XCTAssertEqual(n.tick(0.37), [.west])
    // A direction and the button have their own time.
    XCTAssertEqual(n.update(buttons: [.west, .left], x: 0, y: 0, time: 0.4), [.move(.left)])
    XCTAssertEqual(n.tick(0.52), [.west])
    XCTAssertEqual(n.tick(0.77), [.move(.left), .west])
    XCTAssertEqual(n.update(buttons: .left, x: 0, y: 0, time: 0.8), [])
    XCTAssertEqual(n.tick(0.92), [.move(.left)])
    n.confirm(buttons: [], x: 0, y: 0)
    XCTAssertNil(n.nextRepeat)
    XCTAssertEqual(n.update(buttons: [], x: 0, y: 0, time: 1), [])
    XCTAssertEqual(n.update(buttons: .west, x: 0, y: 0, time: 1.1), [.west])
    n.confirm(buttons: [], x: 0, y: 0)
    XCTAssertEqual(n.tick(5), [], "released without a report")
    n.release()
    XCTAssertEqual(n.update(buttons: .west, x: 0, y: 0, time: 6), [.west])
    n.stopRepeating()
    XCTAssertNil(n.nextRepeat)
  }

  // MARK: What is drawn

  @MainActor func testPictureAvoidsTheField() throws {
    let keyboard = OnScreenKeyboard(language: .italian)
    let free = KeyboardPicture(keyboard, labels: nil, field: nil)
    let page = CGSize(width: 1440, height: 810)
    let place = free.place(in: page)
    XCTAssertEqual(place.scale, 810 * 0.46 / 326, accuracy: 0.001)
    XCTAssertEqual(place.frame.maxY, 810 - 24, accuracy: 0.01)
    XCTAssertEqual(place.frame.midX, 720, accuracy: 0.01)
    XCTAssertEqual(KeyboardPicture(keyboard, labels: nil, field: 0.8...0.86).place(in: page).frame.minY, 24, accuracy: 0.01)
    XCTAssertEqual(KeyboardPicture(keyboard, labels: nil, field: 0.2...0.26).place(in: page).frame, place.frame)
    // A field as high as the page: the side that hides less of it.
    XCTAssertEqual(KeyboardPicture(keyboard, labels: nil, field: 0.1...1).place(in: page).frame.minY, 24, accuracy: 0.01)
    let small = free.place(in: CGSize(width: 640, height: 480))
    XCTAssertGreaterThanOrEqual(small.frame.minX, 16)
    XCTAssertLessThanOrEqual(small.frame.maxX, 624)
  }

  @MainActor func testHintsFollowTheController() throws {
    let keyboard = OnScreenKeyboard(language: .italian)
    func hints(_ labels: ControllerLabels?) throws -> [String: KeyboardPicture.Key] {
      Dictionary(uniqueKeysWithValues: KeyboardPicture(keyboard, labels: labels, field: nil).keys.map { ($0.id, $0) })
    }
    XCTAssertEqual(try hints(.xbox)["delete"]?.hint, "X")
    XCTAssertEqual(try hints(.xbox)["space"]?.hint, "Y")
    XCTAssertEqual(try hints(.nintendo)["delete"]?.hint, "Y")
    XCTAssertEqual(try hints(.nintendo)["symbols"]?.hint, "ZR")
    XCTAssertEqual(try hints(.dualSense)["delete"]?.hintIcon, KeyboardIcon.square)
    XCTAssertEqual(try hints(.dualSense)["shift"]?.hint, "L2")
    XCTAssertNil(try hints(.xbox)["r1c1"]?.hint)
    XCTAssertTrue(try hints(nil).values.allSatisfy { $0.hint == nil && $0.hintIcon == nil })
  }

  func testIconsStayInTheirBox() {
    let icons = [KeyboardIcon.delete, KeyboardIcon.enter, KeyboardIcon.shift, KeyboardIcon.lock, KeyboardIcon.left, KeyboardIcon.right,
      KeyboardIcon.space, KeyboardIcon.close, KeyboardIcon.menu, KeyboardIcon.square, KeyboardIcon.triangle, KeyboardIcon.circle]
    for icon in icons {
      let box = KeyboardIcon.path(icon, scale: 2).boundingBoxOfPath
      XCTAssertTrue(CGRect(x: 0, y: 0, width: 48, height: 48).contains(box), icon)
      XCTAssertGreaterThan(max(box.width, box.height), 24, icon)
    }
    XCTAssertEqual(KeyboardIcon.path("M4 10 V14.5 H20 V10", scale: 1).boundingBoxOfPath, CGRect(x: 4, y: 10, width: 16, height: 4.5))
  }

  // MARK: Fields of the Mac

  private final class Target: NSObject, NSTextFieldDelegate {
    var sent = [String](), takesReturn = false, returns = 0
    @MainActor @objc func send(_ field: NSTextField) { sent.append(field.stringValue) }
    func control(_ control: NSControl, textView: NSTextView, doCommandBy selector: Selector) -> Bool {
      guard takesReturn, selector == #selector(NSResponder.insertNewline(_:)) else { return false }
      returns += 1
      return true
    }
  }

  @MainActor private func withApp(_ check: (AppDelegate, ReadyWindow) throws -> Void) throws {
    _ = NSApplication.shared
    guard let device = MTLCreateSystemDefaultDevice() else { throw XCTSkip("No Metal device") }
    let root = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
    let app = AppDelegate(project: root, paths: LauncherPaths(root: root))
    let frame = CGRect(x: 0, y: 0, width: 1240, height: 760)
    let window = ReadyWindow(contentRect: frame, styleMask: .borderless, backing: .buffered, defer: false)
    window.isReleasedWhenClosed = false
    app.window = window
    app.canvas = MetalCanvas(frame: frame, device: device, artworkCache: ArtworkCache(directory: nil, networkEnabled: false))
    window.contentView = app.canvas
    app.keyboard.isFront = { true }
    defer {
      app.keyboard.close()
      _ = app.pages.detachForSession()
      app.canvas.releaseGraphics()
      window.contentView = nil
      window.close()
    }
    try check(app, window)
  }

  @MainActor private func field(_ app: AppDelegate, y: CGFloat = 40) -> NSTextField {
    let field = NSTextField(frame: CGRect(x: 40, y: y, width: 300, height: 28))
    field.isEditable = true
    app.canvas.addSubview(field)
    return field
  }

  @MainActor private func turn() { RunLoop.main.run(until: Date().addingTimeInterval(0.05)) }

  private func key(_ code: UInt16, _ text: String, _ window: NSWindow) throws -> NSEvent {
    try XCTUnwrap(NSEvent.keyEvent(with: .keyDown, location: .zero, modifierFlags: [], timestamp: 0, windowNumber: window.windowNumber,
      context: nil, characters: text, charactersIgnoringModifiers: text, isARepeat: false, keyCode: code))
  }

  @MainActor func testTheControllerTypesInAField() throws {
    try withApp { app, window in
      let field = field(app), target = Target()
      field.target = target
      field.action = #selector(Target.send(_:))
      field.stringValue = "ab"
      window.makeFirstResponder(field)
      var pressed = 0
      app.keyboard.pressing { pressed += 1 }
      XCTAssertEqual(pressed, 0, "the field already had the focus")
      let view = try XCTUnwrap(app.keyboard.view)
      XCTAssertTrue(view.superview === app.canvas)
      XCTAssertTrue(app.canvas.bounds.contains(view.frame))
      // The glass shows the canvas below it, so both parts are the canvas's own views.
      XCTAssertEqual(view.layer?.backgroundFilters?.count, view.picture.solid ? 0 : 2)
      let below = try XCTUnwrap(app.canvas.subviews.last { $0 !== view })
      XCTAssertEqual(below.frame, view.frame)
      XCTAssertEqual(below.layer?.zPosition, ReadyKeyboardView.level - 1)
      XCTAssertEqual(below.layer?.shadowOpacity, 0.42)
      XCTAssertFalse(view.frame.intersects(app.canvas.convert(field.bounds, from: field)))
      let editor = try XCTUnwrap(field.currentEditor() as? NSTextView)
      editor.setSelectedRange(NSRange(location: 2, length: 0))
      app.keyboard.pointer("r0c0")
      XCTAssertEqual(editor.string, "ab1")
      XCTAssertTrue(app.keyboard.controller(.move(.right)))
      XCTAssertEqual(view.focus.selected, "r0c1")
      XCTAssertTrue(app.keyboard.controller(.activate))
      XCTAssertEqual(editor.string, "ab12")
      XCTAssertTrue(app.keyboard.controller(.west))
      XCTAssertTrue(app.keyboard.controller(.previous))
      XCTAssertTrue(app.keyboard.controller(.north))
      XCTAssertEqual(editor.string, "ab 1")
      XCTAssertTrue(app.keyboard.controller(.next))
      XCTAssertTrue(app.keyboard.controller(.settingsTab(1)))
      XCTAssertEqual(app.keyboard.keyboard?.page, .symbols)
      app.keyboard.pointer("r0c10")
      XCTAssertEqual(editor.string, "ab 1€")
      XCTAssertTrue(app.keyboard.controller(.menu))
      XCTAssertEqual(target.sent, ["ab 1€"])
      XCTAssertFalse(app.keyboard.isOpen)
      XCTAssertFalse(app.keyboard.controller(.move(.left)), "closed, the controller is the page's again")
      let gone = Date().addingTimeInterval(2)
      while view.superview != nil, Date() < gone { turn() }
      XCTAssertNil(view.superview)
      XCTAssertNil(below.superview)
    }
  }

  @MainActor func testAPressThatEntersAFieldOpensIt() throws {
    try withApp { app, window in
      let field = field(app, y: 700), other = self.field(app, y: 40)
      app.keyboard.pressing {}
      turn()
      XCTAssertFalse(app.keyboard.isOpen)
      app.keyboard.pressing { window.makeFirstResponder(field) }
      XCTAssertFalse(app.keyboard.isOpen)
      turn()
      XCTAssertTrue(app.keyboard.isOpen)
      // Another field, or none, closes it.
      window.makeFirstResponder(other)
      turn()
      XCTAssertFalse(app.keyboard.isOpen)
      // B only closes it.
      app.keyboard.pressing {}
      XCTAssertTrue(app.keyboard.isOpen)
      XCTAssertTrue(app.keyboard.controller(.cancel))
      XCTAssertFalse(app.keyboard.isOpen)
      XCTAssertNotNil(other.currentEditor())
      // The Guide button closes it and still opens what it opens.
      app.keyboard.pressing {}
      XCTAssertFalse(app.keyboard.controller(.guide))
      XCTAssertFalse(app.keyboard.isOpen)
      // The interface moved to the external monitor.
      app.keyboard.pressing {}
      app.canvas.externalLibraryActive = true
      XCTAssertFalse(app.keyboard.controller(.move(.up)))
      XCTAssertFalse(app.keyboard.isOpen)
      app.canvas.externalLibraryActive = false
    }
  }

  @MainActor func testARealKeyboardAndThePointerCloseIt() throws {
    try withApp { app, window in
      window.keyboardInput = { event in
        MainActor.assumeIsolated {
          if event.type == .keyDown { return app.keyboard.physicalKey(event) }
          app.keyboard.physicalPointer(event)
          return false
        }
      }
      let field = field(app)
      window.makeFirstResponder(field)
      app.keyboard.pressing {}
      XCTAssertTrue(app.keyboard.physicalKey(try key(53, "\u{1b}", window)), "Escape only closes")
      XCTAssertFalse(app.keyboard.isOpen)
      XCTAssertFalse(app.keyboard.physicalKey(try key(53, "\u{1b}", window)))
      app.keyboard.pressing {}
      window.sendEvent(try key(0, "a", window))
      XCTAssertFalse(app.keyboard.isOpen)
      XCTAssertEqual(field.currentEditor()?.string, "a", "the key was for the field")
      app.keyboard.pressing {}
      let view = try XCTUnwrap(app.keyboard.view)
      func click(_ point: CGPoint) throws -> NSEvent {
        try XCTUnwrap(NSEvent.mouseEvent(with: .leftMouseDown, location: point, modifierFlags: [], timestamp: 0,
          windowNumber: window.windowNumber, context: nil, eventNumber: 0, clickCount: 1, pressure: 1))
      }
      let one = try XCTUnwrap(view.picture.keys.first { $0.id == "r0c0" })
      let inside = view.convert(CGPoint(x: (one.x + one.w / 2) * view.scale, y: (one.y + one.h / 2) * view.scale), to: nil)
      XCTAssertTrue(app.canvas.hitTest(inside) === view)
      let press = try click(inside)
      app.keyboard.physicalPointer(press)
      XCTAssertTrue(app.keyboard.isOpen)
      view.mouseDown(with: press)
      XCTAssertEqual(field.currentEditor()?.string, "a1")
      app.keyboard.physicalPointer(try click(CGPoint(x: 5, y: 5)))
      XCTAssertFalse(app.keyboard.isOpen)
    }
  }

  @MainActor func testReturnBelongsToTheField() throws {
    try withApp { app, window in
      let field = field(app), target = Target()
      field.delegate = target
      target.takesReturn = true
      window.makeFirstResponder(field)
      app.keyboard.pressing {}
      XCTAssertTrue(app.keyboard.controller(.menu))
      XCTAssertEqual(target.returns, 1)
      XCTAssertFalse(app.keyboard.isOpen)
      // Several lines: a new one, and the keyboard stays.
      let text = NSTextView(frame: CGRect(x: 40, y: 100, width: 300, height: 120))
      app.canvas.addSubview(text)
      window.makeFirstResponder(text)
      app.keyboard.pressing {}
      app.keyboard.pointer("r0c0")
      app.keyboard.pointer("enter")
      app.keyboard.pointer("r0c1")
      XCTAssertEqual(text.string, "1\n2")
      XCTAssertTrue(app.keyboard.isOpen)
      text.isEditable = false
      app.keyboard.close()
      app.keyboard.pressing {}
      turn()
      XCTAssertFalse(app.keyboard.isOpen)
    }
  }

  /// A message field stays ready for the next message.
  @MainActor func testAMessageIsSentAndTheKeyboardStays() throws {
    try withApp { app, window in
      let field = field(app), target = Target()
      field.identifier = ReadySocialView.chatDraftIdentifier
      field.target = target
      field.action = #selector(Target.send(_:))
      window.makeFirstResponder(field)
      app.keyboard.pressing {}
      app.keyboard.pointer("r0c0")
      app.keyboard.pointer("enter")
      XCTAssertEqual(target.sent, ["1"])
      turn()
      XCTAssertTrue(app.keyboard.isOpen)
    }
  }

  @MainActor func testNumbersHaveTheirOwnKeys() throws {
    try withApp { app, window in
      let number = PerformancePickerNumberField(frame: CGRect(x: 40, y: 40, width: 80, height: 28))
      app.canvas.addSubview(number)
      window.makeFirstResponder(number)
      var committed = [Int]()
      number.onCommit = { committed.append($0) }
      app.keyboard.pressing {}
      XCTAssertEqual(app.keyboard.keyboard?.page, .digits)
      for id in ["r0c0", "r2c1", "r3c0", "delete", "r3c1"] { app.keyboard.pointer(id) }
      app.keyboard.pointer("enter")
      XCTAssertEqual(committed, [70])
      XCTAssertFalse(app.keyboard.isOpen)
    }
  }

  @MainActor func testMonitorFieldsAreRead() throws {
    let field = try XCTUnwrap(MonitorTextField(#"{"kind":"email","stays":false,"top":0.5,"bottom":0.55}"#))
    XCTAssertEqual(field.kind, .email)
    XCTAssertFalse(field.staysOpen)
    XCTAssertEqual(field.area, 0.5...0.55)
    XCTAssertEqual(MonitorTextField(#"{"kind":"text","stays":true,"top":-3,"bottom":-4}"#)?.area, 0...0)
    XCTAssertNil(MonitorTextField(#"{"kind":"other","stays":true,"top":0,"bottom":1}"#))
    XCTAssertNil(MonitorTextField("text"))
    try withApp { app, _ in
      app.keyboard.open(.monitor(staysOpen: false), field: .text)
      XCTAssertFalse(app.keyboard.isOpen, "the monitor no longer shows the interface")
    }
  }
}

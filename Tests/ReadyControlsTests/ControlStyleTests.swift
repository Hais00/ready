// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import Metal
import XCTest

@testable import LauncherCore
@testable import ReadyLauncher

@MainActor private final class StyleTestPermissions: ReadyPermissionBackend {
  var changed: (() -> Void)?
  func state(_ permission: ReadyPermission) -> ReadyPermissionState {
    let states: [ReadyPermissionState] = [.authorized, .denied, .waiting, .restricted, .unavailable, .unknown]
    return states[ReadyPermission.allCases.firstIndex(of: permission)! % states.count]
  }
  func request(_ permission: ReadyPermission, completion: @escaping (ReadyPermissionState) -> Void) {}
  func openSettings(_ permission: ReadyPermission) {}
}

/// One look for the controls of Settings and of the pages that share them: no
/// coloured states, no opaque grey boxes, words that can be read.
final class ControlStyleTests: XCTestCase {
  private typealias Pixel = (red: Double, green: Double, blue: Double, alpha: Double)

  private func pixel(_ color: NSColor) throws -> Pixel {
    let value = try XCTUnwrap(color.usingColorSpace(.sRGB))
    return (value.redComponent, value.greenComponent, value.blueComponent, value.alphaComponent)
  }
  private func pixel(_ text: String) throws -> Pixel {
    var digits = String(text.dropFirst())
    if digits.count == 6 { digits = "ff" + digits }
    let value = try XCTUnwrap(UInt32(digits, radix: 16), text)
    func part(_ shift: UInt32) -> Double { Double(value >> shift & 255) / 255 }
    return (part(16), part(8), part(0), part(24))
  }
  private func over(_ top: Pixel, _ below: Pixel) -> Pixel {
    func mix(_ a: Double, _ b: Double) -> Double { a * top.alpha + b * (1 - top.alpha) }
    return (mix(top.red, below.red), mix(top.green, below.green), mix(top.blue, below.blue), 1)
  }
  private func contrast(_ a: Pixel, _ b: Pixel) -> Double {
    func light(_ p: Pixel) -> Double {
      func part(_ c: Double) -> Double { c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4) }
      return 0.2126 * part(p.red) + 0.7152 * part(p.green) + 0.0722 * part(p.blue)
    }
    let x = light(a), y = light(b)
    return (max(x, y) + 0.05) / (min(x, y) + 0.05)
  }

  func testWordsStayReadableOverTheBackdrop() throws {
    // Black, and the brightest band of the dimmed shader.
    for gray in [0.0, 0.4] {
      let ground: Pixel = (gray, gray, gray, 1)
      XCTAssertGreaterThanOrEqual(contrast(over(try pixel(ReadyControlStyle.note), ground), ground), 4.5)
      for role in [ReadyDialogRole.normal, .cancel, .primary, .destructive] {
        for (picked, down) in [(false, false), (true, false), (true, true)] {
          let look = ReadyControlStyle.look(role, picked: picked, down: down)
          let surface = over(try pixel(look.fill), ground)
          // The pressed surface lasts as long as the click.
          XCTAssertGreaterThanOrEqual(contrast(over(try pixel(look.text), surface), surface), down ? 3 : 4,
            "\(role) \(picked) \(down) over \(gray)")
        }
        let look = ReadyControlStyle.look(role), surface = over(try pixel(look.fill), ground)
        XCTAssertGreaterThanOrEqual(contrast(over(try pixel(look.text), surface), surface), 4.5, "\(role) over \(gray)")
      }
    }
  }

  func testOnlyADestructiveActionInHandIsRed() throws {
    func colored(_ color: NSColor) throws -> Bool {
      let p = try pixel(color)
      return max(p.red, p.green, p.blue) - min(p.red, p.green, p.blue) > 0.02
    }
    for role in [ReadyDialogRole.normal, .cancel, .primary, .destructive] {
      for enabled in [true, false] {
        for picked in [true, false] where enabled || !picked {
          let look = ReadyControlStyle.look(role, enabled: enabled, picked: picked)
          XCTAssertEqual(try colored(look.fill), role == .destructive && picked, "\(role) \(enabled) \(picked)")
          XCTAssertFalse(try colored(look.text))
          XCTAssertFalse(try colored(look.border))
        }
      }
    }
    XCTAssertEqual(ReadyControlStyle.look(.destructive, picked: true).fill, GameLaunchFailure.picked)
  }

  @MainActor private func withPages(_ check: (AppDelegate, ReadyWindow) throws -> Void) throws {
    _ = NSApplication.shared
    guard let device = MTLCreateSystemDefaultDevice() else { throw XCTSkip("No Metal device") }
    let root = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
    let app = AppDelegate(project: root, paths: LauncherPaths(root: root))
    let frame = CGRect(x: 0, y: 0, width: 1240, height: 760)
    let window = ReadyWindow(contentRect: frame, styleMask: .borderless, backing: .buffered, defer: false)
    window.isReleasedWhenClosed = false
    app.window = window
    app.session = SessionManager(paths: app.paths, project: root, runtimeRoot: root)
    app.canvas = MetalCanvas(frame: frame, device: device,
      artworkCache: ArtworkCache(directory: nil, networkEnabled: false))
    window.contentView = app.canvas
    defer {
      _ = app.pages.detachForSession()
      app.canvas.releaseGraphics()
      window.contentView = nil
      window.close()
    }
    try check(app, window)
  }

  @MainActor private func pages() -> [(SettingsPageSection, NSView)] {
    let storage = StorageSettingsView(frame: NSRect(x: 0, y: 0, width: 680, height: 220))
    let kinds: [StorageLibraryStatus.Availability] = [.online, .offline, .changedVolume, .readOnly, .unavailable]
    storage.update(kinds.enumerated().map { index, kind in
      StorageLibraryStatus(library: StorageLibraryRecord(id: UUID(), name: "Disco", rootPath: "/Volumes/Disco", volumeUUID: nil,
          deviceID: 1, rootFileID: 1, createdAt: Date(), isRemoved: false),
        availability: kind, freeBytes: 20_000_000_000, totalBytes: 1_000_000_000_000, reservedBytes: 0,
        isDefault: index == 0, isStandard: index == 0, unplannedReservations: 0)
    })
    var profile = GPUTuningProfile(name: "Prova")
    profile.fanMode = .fixed
    var tuning = GPUTuningStore()
    tuning.profiles = [profile, GPUTuningProfile(name: "Altro")]
    tuning.defaultProfile = profile.id
    let controllers = ControllerSettingsView(service: ControllerService(store: ControllerStore(file: nil)) { ControllerBackendStub($0) },
      state: ControllerSettingsState())
    return [
      (.storage, storage),
      (.storage, RuntimeLocationSettingsView(runtimeRoot: URL(fileURLWithPath: "/tmp/motori"), configPath: URL(fileURLWithPath: "/tmp/runtime.json"),
        origin: "environment", validation: nil, hasPrevious: true, issue: "Prova")),
      (.storage, DataMaintenanceView(archived: true, retainedCount: 1, conflictsCount: 0, unmergedRegistries: true)),
      (.overview, EvaluationSettingsView(isEvaluationActive: true)),
      (.privacy, ReadyPermissionView(coordinator: ReadyPermissionCoordinator(backend: StyleTestPermissions()), startup: false)),
      (.performance, GPUTuningView(place: .settings, store: tuning)),
      (.controllers, controllers)
    ]
  }

  @MainActor func testSettingsPagesHaveNoColoursAndNoGreyBoxesOnEitherDisplay() throws {
    try withPages { app, _ in
      for (section, page) in pages() {
        app.beginSettingsSection(section)
        app.pages.present(title: section.title, message: "Una nota.", content: page,
          actions: [.init("Salva", role: .primary), .init("Rimuovi", role: .destructive), .init("Chiudi", role: .cancel)]) { _ in }
        app.pages.layoutCurrentNow()
        let controls = DisplayPageControls()
        controls.select(app.pages.displayDocument, title: "", message: "")
        let elements = try XCTUnwrap(controls.capture()).elements
        XCTAssertGreaterThan(elements.count, 4, "\(section)")
        // The colour of the LEDs is a value, not a decoration.
        for element in elements where !(element.role == "panel" && element.width == 14 && element.height == 14) {
          let name = "\(section) \(element.role) \(element.title)"
          for value in [element.fill, element.stroke, element.color] {
            let p = try pixel(value)
            XCTAssertLessThan(max(p.red, p.green, p.blue) - min(p.red, p.green, p.blue), p.alpha > 0 ? 0.02 : 2, name + " " + value)
          }
          let fill = try pixel(element.fill)
          XCTAssertTrue(fill.alpha <= 0.6 || fill.red > 0.85, name + " is a grey box: " + element.fill)
          if element.role == "label" {
            let text = try pixel(element.color)
            XCTAssertGreaterThanOrEqual(contrast(over(text, (0, 0, 0, 1)), (0, 0, 0, 1)), 4.5, name)
            XCTAssertGreaterThanOrEqual(text.red * text.alpha, 0.83, name)
          }
          if element.role == "button", let picked = element.pickedFill, element.title == "Rimuovi" {
            XCTAssertGreaterThan(try pixel(picked).red, try pixel(picked).blue + 0.3)
          }
        }
      }
    }
  }

  @MainActor func testBadgesShowEveryWordAndButtonsFitTheirs() throws {
    try withPages { app, _ in
      let storage = try XCTUnwrap(pages().first?.1)
      app.beginSettingsSection(.storage)
      app.pages.present(title: "", message: "", content: storage, actions: []) { _ in }
      app.pages.layoutCurrentNow()
      @MainActor func all<T: NSView>(_ type: T.Type, _ view: NSView) -> [T] {
        ((view as? T).map { [$0] } ?? []) + view.subviews.flatMap { all(type, $0) }
      }
      let badges = all(MetalStatusBadge.self, storage).filter { !$0.isHidden }
      XCTAssertEqual(badges.count, 6)
      for badge in badges { XCTAssertGreaterThanOrEqual(badge.frame.width, badge.fittingWidth, badge.text) }
      for button in all(PopupButton.self, storage) where button.title != "Predefinita" {
        XCTAssertGreaterThanOrEqual(button.frame.width, button.titleWidth - 6, button.title)
      }
    }
  }

  @MainActor func testPopupsReadFromTheTop() throws {
    try withPages { app, window in
      @MainActor func rows(_ view: NSView) throws -> [DisplayPageProjection.Element] {
        view.frame = app.canvas.bounds
        app.canvas.addSubview(view)
        view.layoutSubtreeIfNeeded()
        defer { view.removeFromSuperview() }
        let controls = DisplayPageControls()
        controls.select(view, title: "", message: "")
        return try XCTUnwrap(controls.capture()).elements
      }
      func top(_ rows: [DisplayPageProjection.Element], _ title: String) throws -> Double {
        try XCTUnwrap(rows.first { $0.title == title }, title).y
      }
      let rename = try rows(MetalInputPopup(title: "Titolo", message: "Spiegazione", initialValue: "Nome"))
      let field = try XCTUnwrap(rename.first { $0.role == "input" })
      XCTAssertEqual(field.text, "Nome")
      XCTAssertLessThan(try top(rename, "Titolo"), try top(rename, "Spiegazione"))
      XCTAssertLessThan(try top(rename, "Spiegazione"), field.y)
      XCTAssertLessThan(field.y, try top(rename, loc("Salva")))

      let popup = StoreAccountPopup(store: .steam, appDelegate: app)
      popup.update(state: SteamClientState(connection: "online", displayName: "Giocatore", steamID: "1"))
      let account = try rows(popup)
      XCTAssertLessThan(try top(account, loc("Account %1$@", "Steam")), try top(account, "Giocatore"))
      XCTAssertLessThan(try top(account, "Giocatore"), try top(account, loc("Sincronizza libreria")))
      XCTAssertLessThan(try top(account, loc("Sincronizza libreria")), try top(account, loc("Esci dall’account")))
      XCTAssertLessThan(try top(account, loc("Esci dall’account")), try top(account, loc("Chiudi")))
      XCTAssertTrue(window.contentView === app.canvas)
    }
  }

  @MainActor func testRenamePopupIsKnownToTheMonitorWhileItIsOpen() throws {
    try withPages { _, window in
      XCTAssertNil(MetalInputPopup.presented)
      let popup = MetalInputPopup(title: "Titolo", message: "", initialValue: "Nome")
      var cancelled = 0
      popup.onCancel = { cancelled += 1 }
      popup.present(in: window)
      popup.layoutSubtreeIfNeeded()
      XCTAssertTrue(MetalInputPopup.presented === popup)
      XCTAssertTrue(popup.bounds.contains(popup.displayPanelFrame))
      popup.cancelClicked()
      XCTAssertNil(MetalInputPopup.presented)
      popup.cancelClicked()
      let limit = Date().addingTimeInterval(3)
      while popup.superview != nil, Date() < limit { RunLoop.main.run(until: Date().addingTimeInterval(0.02)) }
      XCTAssertNil(popup.superview)
      XCTAssertEqual(cancelled, 1)
    }
  }

  @MainActor func testSwitchSaysItsStateWithoutColour() throws {
    let toggle = MetalToggleSwitch()
    let off = try pixel(try XCTUnwrap(toggle.displayTrack.fill))
    XCTAssertEqual(toggle.accessibilityValue() as? Int, 0)
    XCTAssertLessThanOrEqual(off.alpha, 0.5)
    var changes: [Bool] = []
    toggle.onToggle = { changes.append($0) }
    XCTAssertTrue(toggle.accessibilityPerformPress())
    let on = try pixel(try XCTUnwrap(toggle.displayTrack.fill))
    XCTAssertEqual(changes, [true])
    XCTAssertEqual(toggle.accessibilityValue() as? Int, 1)
    XCTAssertGreaterThan(on.alpha, 0.85)
    XCTAssertEqual(on.red, 1, accuracy: 0.01)
    XCTAssertEqual(on.blue, 1, accuracy: 0.01)
    toggle.isEnabled = false
    XCTAssertFalse(toggle.accessibilityPerformPress())
    XCTAssertEqual(changes, [true])
  }

  @MainActor func testFanCurveReachesTheMonitorAsAPicture() throws {
    let curve = CurveEditorView(frame: NSRect(x: 0, y: 0, width: 600, height: 130))
    curve.points = [CGPoint(x: 30, y: 30), CGPoint(x: 80, y: 100)]
    curve.marker = CGPoint(x: 55, y: 40)
    let picture = try XCTUnwrap(curve.displayPicture)
    let bitmap = try XCTUnwrap(picture.representations.first as? NSBitmapImageRep)
    XCTAssertLessThanOrEqual(bitmap.pixelsWide, 1024)
    var bright = 0
    for x in stride(from: 0, to: bitmap.pixelsWide, by: 3) {
      for y in stride(from: 0, to: bitmap.pixelsHigh, by: 3) {
        guard let color = bitmap.colorAt(x: x, y: y), color.alphaComponent > 0.05 else { continue }
        XCTAssertLessThan(max(color.redComponent, color.greenComponent, color.blueComponent)
          - min(color.redComponent, color.greenComponent, color.blueComponent), 0.05)
        if color.redComponent * color.alphaComponent > 0.7 { bright += 1 }
      }
    }
    XCTAssertGreaterThan(bright, 20)
  }
}

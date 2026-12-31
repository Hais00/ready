// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import XCTest

@testable import ReadyLauncher

final class GPUTuningControlsTests: XCTestCase {
  func testPreviewSliderCommitsOnReleaseAndPreservesStepAndLimits() async throws {
    try await MainActor.run {
      _ = NSApplication.shared
      let row = TuningSliderRow("Frequenza")
      row.frame = NSRect(x: 0, y: 0, width: 240, height: 42)
      row.layoutSubtreeIfNeeded()
      row.step = 5
      row.set(range: 3...97, value: 35)
      var commits: [Int] = []
      row.onCommit = { commits.append($0) }

      @MainActor func event(_ type: NSEvent.EventType, sliderX: CGFloat) throws -> NSEvent {
        let local = NSPoint(x: sliderX, y: row.slider.bounds.midY)
        return try XCTUnwrap(
          NSEvent.mouseEvent(
            with: type,
            location: row.slider.convert(local, to: nil), modifierFlags: [], timestamp: 0,
            windowNumber: 0, context: nil, eventNumber: 1, clickCount: 1, pressure: 1))
      }

      row.slider.mouseDown(with: try event(.leftMouseDown, sliderX: 120))
      row.slider.mouseDragged(with: try event(.leftMouseDragged, sliderX: 220))
      XCTAssertTrue(commits.isEmpty)
      row.slider.mouseUp(with: try event(.leftMouseUp, sliderX: 240))
      XCTAssertEqual(row.slider.maxValue, 97)
      XCTAssertEqual(commits, [95])
      XCTAssertEqual(row.slider.doubleValue, 95)
      XCTAssertTrue(row.slider.accessibilityPerformDecrement())
      XCTAssertEqual(commits, [95, 90])
      row.set(range: 3...98, value: 95)
      row.slider.setValue(100)
      XCTAssertEqual(commits, [95, 90, 98])
      row.slider.setValue(.infinity)
      XCTAssertEqual(commits, [95, 90, 98])
    }
  }

  func testTuningSelectionsAndRGBProjectFromAnInMemoryProfile() async throws {
    try await MainActor.run {
      _ = NSApplication.shared
      var profile = GPUTuningProfile(name: "Profilo di prova")
      profile.ledMode = .steady
      profile.ledColor = "2D8CFF"
      var store = GPUTuningStore()
      store.profiles = [profile, GPUTuningProfile(name: "Secondo profilo")]
      store.defaultProfile = profile.id

      let window = ReadyWindow(
        contentRect: NSRect(x: 0, y: 0, width: 1160, height: 780),
        styleMask: [.borderless], backing: .buffered, defer: false)
      let view = GPUTuningView(place: .settings, store: store)
      let host = try XCTUnwrap(window.contentView)
      host.addSubview(view)
      let projection = DisplayPageControls()
      projection.select(view, title: "Performance della scheda", message: "")

      @MainActor func capture() throws -> DisplayPageProjection {
        view.frame = NSRect(x: 0, y: 0, width: 1160, height: view.preferredHeight(for: 1160))
        view.layoutSubtreeIfNeeded()
        return try XCTUnwrap(projection.capture())
      }

      @MainActor func select(
        _ element: DisplayPageProjection.Element, value: Double,
        from layout: DisplayPageProjection
      ) {
        projection.invoke(
          .init(
            version: layout.version, id: element.id, value: value, text: nil,
            activate: true, context: nil, scroll: nil))
      }

      let initial = try capture()
      let profileMenu = try XCTUnwrap(
        initial.elements.first {
          $0.role == "menu" && $0.options.contains(where: { $0.title == "Secondo profilo" })
        })
      let newProfile = try XCTUnwrap(
        initial.elements.first { $0.role == "button" && $0.title == "Nuovo" })
      XCTAssertGreaterThan(profileMenu.width, 220)
      XCTAssertLessThan(profileMenu.x + profileMenu.width, newProfile.x)
      let fan = try XCTUnwrap(
        initial.elements.first {
          $0.role == "menu"
            && $0.options.map(\.title) == GPUTuningProfile.FanMode.allCases.map(\.title)
        })
      let fixed = try XCTUnwrap(GPUTuningProfile.FanMode.allCases.firstIndex(of: .fixed))
      select(fan, value: Double(fixed), from: initial)
      let fixedLayout = try capture()
      let fanSlider = try XCTUnwrap(
        fixedLayout.elements.first {
          $0.role == "slider" && $0.minimum == 0 && $0.maximum == 100
        })
      select(fanSlider, value: 47, from: fixedLayout)
      let colorLayout = try capture()
      let color = try XCTUnwrap(
        colorLayout.elements.first { $0.role == "button" && $0.title == "#2D8CFF" })
      select(color, value: 0, from: colorLayout)
      let expanded = try capture()
      let channels = expanded.elements.filter { $0.role == "slider" && $0.maximum == 255 }
      XCTAssertEqual(channels.map(\.value), [45, 140, 255])
      XCTAssertTrue(
        view.focusableControls.compactMap { $0 as? SettingsSlider }
          .contains { $0.accessibilityLabel() == "LED rosso" })
      select(try XCTUnwrap(channels.first), value: 128, from: expanded)
      let updated = try capture()
      XCTAssertTrue(updated.elements.contains { $0.title == "#808CFF" })
      XCTAssertEqual(
        updated.elements.filter { $0.role == "slider" && $0.maximum == 255 }.map(\.value),
        [128, 140, 255])
      XCTAssertFalse(
        view.subviews.contains {
          $0 is NSPopUpButton || $0 is NSSegmentedControl || $0 is NSColorWell
        })

      if let directory = ProcessInfo.processInfo.environment["READY_TUNING_PREVIEW"] {
        let root = URL(fileURLWithPath: directory, isDirectory: true)
        let bitmap = try XCTUnwrap(view.bitmapImageRepForCachingDisplay(in: view.bounds))
        view.cacheDisplay(in: view.bounds, to: bitmap)
        let png = try XCTUnwrap(bitmap.representation(using: .png, properties: [:]))
        try png.write(to: root.appendingPathComponent("mac-gpu-tuning.png"))
        try JSONEncoder().encode(updated).write(
          to: root.appendingPathComponent("page-gpu-tuning.json"))
      }
    }
  }

  func testRenameEditorUsesTheOriginalProfileAndDiscardsStaleInput() async throws {
    try await MainActor.run {
      _ = NSApplication.shared
      var store = GPUTuningStore()
      let first = GPUTuningProfile(name: "Prima")
      let second = GPUTuningProfile(name: "Seconda")
      store.profiles = [first, second]
      store.defaultProfile = first.id
      let window = ReadyWindow(
        contentRect: NSRect(x: 0, y: 0, width: 900, height: 760),
        styleMask: [.borderless], backing: .buffered, defer: false)
      let view = GPUTuningView(place: .settings, store: store)
      try XCTUnwrap(window.contentView).addSubview(view)
      let projection = DisplayPageControls()
      projection.select(view, title: "Performance della scheda", message: "")

      @MainActor func capture() throws -> DisplayPageProjection {
        view.frame = NSRect(x: 0, y: 0, width: 900, height: view.preferredHeight(for: 900))
        view.layoutSubtreeIfNeeded()
        return try XCTUnwrap(projection.capture())
      }

      @MainActor func input(
        _ node: DisplayPageProjection.Element, in page: DisplayPageProjection,
        value: Double = 0, text: String? = nil, activate: Bool = false
      ) {
        projection.invoke(
          .init(
            version: page.version, id: node.id, value: value, text: text,
            activate: activate, context: nil, scroll: nil))
      }

      @MainActor func openEditor() throws -> DisplayPageProjection {
        let page = try capture()
        let action = try XCTUnwrap(page.elements.first { $0.focusKey == "gpu.profile.rename" })
        input(action, in: page)
        return try capture()
      }

      let editor = try openEditor()
      let field = try XCTUnwrap(editor.elements.first { $0.context == "gpuProfileName" })
      XCTAssertEqual(field.text, "Prima")
      XCTAssertTrue(view.focusableControls.contains { $0 is GPUProfileNameField })
      input(field, in: editor, text: "  ")
      let blank = try capture()
      XCTAssertFalse(try XCTUnwrap(blank.elements.first { $0.title == "Conferma" }).enabled)
      input(field, in: blank, text: "  Città – 日本語 🎮  ")
      let valid = try capture()
      let confirm = try XCTUnwrap(valid.elements.first { $0.title == "Conferma" })
      XCTAssertTrue(confirm.enabled)
      input(confirm, in: valid)

      let saved = try capture()
      let menu = try XCTUnwrap(saved.elements.first { $0.role == "menu" && $0.options.count == 2 })
      XCTAssertEqual(menu.options.map(\.title), ["Città – 日本語 🎮 (predefinito)", "Seconda"])
      XCTAssertFalse(saved.elements.contains { $0.context == "gpuProfileName" })

      let obsolete = try openEditor()
      let oldField = try XCTUnwrap(obsolete.elements.first { $0.context == "gpuProfileName" })
      let oldMenu = try XCTUnwrap(
        obsolete.elements.first { $0.role == "menu" && $0.options.count == 2 })
      input(oldMenu, in: obsolete, value: 1)
      let switched = try capture()
      XCTAssertFalse(switched.elements.contains { $0.context == "gpuProfileName" })
      input(oldField, in: obsolete, text: "Nome obsoleto", activate: true)
      let secondEditor = try openEditor()
      let secondField = try XCTUnwrap(
        secondEditor.elements.first { $0.context == "gpuProfileName" })
      XCTAssertEqual(secondField.text, "Seconda")
      input(secondField, in: secondEditor, text: "Bozza")
      let draft = try capture()
      let cancel = try XCTUnwrap(draft.elements.first { $0.context == "gpuProfileRenameCancel" })
      input(cancel, in: draft)
      let reopened = try openEditor()
      XCTAssertEqual(reopened.elements.first { $0.context == "gpuProfileName" }?.text, "Seconda")
    }
  }

  func testProfileNameFieldComposesAndCancelsWithoutSavingDraft() async {
    await MainActor.run {
      let field = GPUProfileNameField(name: "Originale")
      field.setMarkedText(
        "日", selectedRange: NSRange(location: 1, length: 0),
        replacementRange: NSRange(location: NSNotFound, length: 0))
      XCTAssertTrue(field.hasMarkedText())
      XCTAssertNil(field.normalizedName)
      field.insertText("日本", replacementRange: NSRange(location: NSNotFound, length: 0))
      XCTAssertFalse(field.hasMarkedText())
      XCTAssertEqual(field.normalizedName, "日本")
      field.insertText("\nnuova riga", replacementRange: NSRange(location: NSNotFound, length: 0))
      XCTAssertEqual(field.normalizedName, "日本")
      field.updateFromProjection(String(repeating: "x", count: 257), commit: true)
      XCTAssertEqual(field.normalizedName, "日本")

      var confirms = 0
      var cancels = 0
      field.onActivate = { confirms += 1 }
      field.onCancel = { cancels += 1 }
      field.doCommand(by: NSSelectorFromString("cancelOperation:"))
      XCTAssertEqual(cancels, 1)
      XCTAssertEqual(confirms, 0)
      field.doCommand(by: NSSelectorFromString("insertNewline:"))
      XCTAssertEqual(confirms, 1)
    }
  }

}

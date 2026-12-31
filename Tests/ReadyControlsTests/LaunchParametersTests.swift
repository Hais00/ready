// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore
import XCTest

@testable import ReadyLauncher

/// Launch parameters a player attaches to one executable (Opzioni › Avvio).
final class LaunchParametersTests: XCTestCase {
  func testArgumentsSplitLikeAShell() throws {
    XCTAssertEqual(
      try LaunchParameters.parseArguments(#"run "Z:\Giochi\Un gioco\game.exe" --execute  --console series-s"#),
      ["run", #"Z:\Giochi\Un gioco\game.exe"#, "--execute", "--console", "series-s"])
    XCTAssertEqual(try LaunchParameters.parseArguments(#"a\"b 'c "d"' "" e 'f\' "g\"h" C:\x\"#),
      [#"a"b"#, #"c "d""#, "", "e", #"f\"#, #"g"h"#, #"C:\x\"#])
    XCTAssertThrowsError(try LaunchParameters.parseArguments(#"run "aperto"#))
    for arguments in [["run", #"Z:\a b\c.exe"#, "--x=1"], ["", #"q"uote"#, #"back\slash"#, "tab\there", "it's", #"end\"#, #"\"x"#]] {
      XCTAssertEqual(try LaunchParameters.parseArguments(LaunchParameters.formatArguments(arguments)), arguments)
    }
  }

  func testEnvironmentRefusesReadysNames() throws {
    XCTAssertEqual(
      try LaunchParameters.parseEnvironment("# commento\nLARP_FRAME_GENERATION=off\n\n DXVK_HUD = fps\nVUOTA=\n"),
      ["LARP_FRAME_GENERATION": "off", "DXVK_HUD": " fps", "VUOTA": ""])
    for line in ["WINEDLLOVERRIDES=d3dcompiler_47=n", "READY_WINE_GPU=0", "DYLD_INSERT_LIBRARIES=x", "1ABC=x", "senza uguale"] {
      XCTAssertThrowsError(try LaunchParameters.parseEnvironment(line), line)
    }
    let environment = ["B": "2", "A": "x=y"]
    XCTAssertEqual(try LaunchParameters.parseEnvironment(LaunchParameters.formatEnvironment(environment)), environment)
  }

  func testDLLOverridesJoinReadysWithoutChangingThem() throws {
    let parameters = try LaunchParameters.parse(
      arguments: "", environment: "", dllOverrides: "D3DCompiler_47.dll=n; mscoree=n ;d3d12=b;xaudio2_9,xinput1_3=n,b")
    XCTAssertEqual(parameters.dllOverrides, "d3dcompiler_47=n;mscoree=n;d3d12=b;xaudio2_9,xinput1_3=n,b")
    let ready = "mscoree=b;mshtml=d"
    XCTAssertEqual(parameters.mergedDLLOverrides(into: ready), "mscoree=b;mshtml=d;d3dcompiler_47=n;xaudio2_9,xinput1_3=n,b")
    XCTAssertEqual(parameters.ignoredDLLOverrides(given: ready), ["mscoree", "d3d12"])
    XCTAssertEqual(parameters.mergedDLLOverrides(into: nil), "d3dcompiler_47=n;mscoree=n;xaudio2_9,xinput1_3=n,b",
      "without Ready's variable only the engine's DLLs stay Ready's")
    XCTAssertThrowsError(try LaunchParameters.parseDLLOverrides("d3dcompiler_47"))
    XCTAssertThrowsError(try LaunchParameters.parseDLLOverrides("d3dcompiler_47=native"))
    XCTAssertThrowsError(try LaunchParameters.parseDLLOverrides("a b=n"))
  }

  func testKeptPerExecutableInTheLibrary() throws {
    let profile = Profile(name: "Prova")
    let vodka = GameVariant(id: "windows", platform: .windows, executable: "/Giochi/VODKA/./vodka.exe", installed: true)
    let other = GameVariant(id: "mac", platform: .macOS, executable: "/Giochi/VODKA/Altro.app/Contents/MacOS/a", installed: true)
    var state = LibraryState(profiles: [profile], activeProfile: profile.id,
      games: [Game(id: "local:1", store: .local, storeID: "", title: "VODKA", variants: [vodka, other])])
    let parameters = LaunchParameters(
      arguments: ["run", #"Z:\Giochi\gioco.exe"#, "--execute"], environment: ["LARP_FRAME_GENERATION": "off"],
      dllOverrides: "d3dcompiler_47=n")
    state.gamePreferences = [GamePreferences.key(profile: profile.id, gameID: "local:1"):
      GamePreferences(selectedVariant: "windows", launchParameters: [LaunchParameters.key(vodka)!: parameters])]
    let decoded = LibraryProtobufCodec.decodeState(from: LibraryProtobufCodec.encodeState(state))
    let game = decoded.configured(decoded.games[0])
    XCTAssertEqual(LaunchParameters.key(vodka), "/Giochi/VODKA/vodka.exe")
    XCTAssertEqual(game.launchParameters(for: vodka), parameters)
    XCTAssertNil(game.launchParameters(for: other), "another executable of the game has its own")
    let elsewhere = Profile(name: "Altro")
    XCTAssertNil(decoded.configured(decoded.games[0], profile: elsewhere.id).launchParameters(for: vodka))
  }

  @MainActor func testOptionsEditThem() throws {
    let vodka = GameVariant(id: "windows", platform: .windows, executable: "/Giochi/VODKA/vodka.exe", installed: true)
    var game = Game(id: "local:1", store: .local, storeID: "", title: "VODKA", variants: [vodka])
    game.launchParameters = [LaunchParameters.key(vodka)!: LaunchParameters(arguments: ["--vecchio"])]
    let options = GameOptionsPopup(game: game, selectedVariantID: "windows")
    var saved: GameOptionsSelection?
    options.onCommit = { selection, _ in saved = selection }
    let window = NSWindow(contentRect: NSRect(x: 0, y: 0, width: 1000, height: 700), styleMask: .borderless,
      backing: .buffered, defer: true)
    window.isReleasedWhenClosed = false
    options.frame = NSRect(x: 0, y: 0, width: 1000, height: 700)
    window.contentView?.addSubview(options)
    options.focusInitial()
    for _ in 0..<3 { _ = options.handleController(.move(.down)) }
    XCTAssertEqual(options.draftSnapshot.section, "launch")
    func find<T: NSView>(_ id: String, in view: NSView = options) -> T? {
      if view.identifier?.rawValue == id || view.accessibilityIdentifier() == id, let match = view as? T { return match }
      return view.subviews.lazy.compactMap { find(id, in: $0) as T? }.first
    }
    let arguments: NSTextField = try XCTUnwrap(find("game.options.launch.arguments"))
    let environment: NSTextView = try XCTUnwrap(find("game.options.launch.environment"))
    let dll: NSTextField = try XCTUnwrap(find("game.options.launch.dll"))
    let save: NSButton = try XCTUnwrap(find("game.options.save"))
    XCTAssertEqual(arguments.stringValue, "--vecchio")
    // The controller reaches the three fields, one below the other.
    _ = options.handleController(.move(.right))
    XCTAssertNotNil(arguments.currentEditor())
    _ = options.handleController(.move(.down))
    XCTAssertTrue(window.firstResponder === environment)
    _ = options.handleController(.move(.down))
    XCTAssertNotNil(dll.currentEditor())
    _ = options.handleController(.move(.up))
    XCTAssertTrue(window.firstResponder === environment)
    _ = options.handleController(.move(.down))
    _ = options.handleController(.move(.down))
    XCTAssertTrue(window.firstResponder is NSButton)
    _ = options.handleController(.move(.up))
    XCTAssertNotNil(arguments.currentEditor())
    _ = options.handleController(.move(.left))
    XCTAssertNil(arguments.currentEditor())
    environment.string = "WINEDLLOVERRIDES=x"
    save.performClick(nil)
    XCTAssertNil(saved, "Ready's variables are refused before saving")
    XCTAssertTrue(options.layoutSnapshot.error.contains("WINEDLLOVERRIDES"))
    arguments.stringValue = #"run "Z:\Giochi\Un gioco\game.exe" --execute"#
    environment.string = "LARP_FRAME_GENERATION=off"
    dll.stringValue = "d3dcompiler_47=n"
    options.showError("")
    save.performClick(nil)
    XCTAssertEqual(saved?.launchParameters, LaunchParameters(
      arguments: ["run", #"Z:\Giochi\Un gioco\game.exe"#, "--execute"],
      environment: ["LARP_FRAME_GENERATION": "off"], dllOverrides: "d3dcompiler_47=n"))
    options.finish()
  }
}

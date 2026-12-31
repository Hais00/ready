// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import Darwin
import Metal
import XCTest

@testable import LauncherCore
@testable import ReadyLauncher

/// Every folder of these tests is a temporary one, and the disks are made up:
/// nothing looks at, or writes to, a disk of this Mac.
final class InstallChoiceTests: XCTestCase {
  private static let giga: UInt64 = 1_000_000_000
  private func id(_ number: Int) -> UUID { UUID(uuidString: String(format: "00000000-0000-0000-0000-%012d", number))! }

  private func place(_ number: Int, free: UInt64 = 100, total: UInt64 = 1000, isDefault: Bool = false,
                     obstacle: InstallPlace.Obstacle? = nil) -> InstallPlace {
    InstallPlace(target: .library(id(number)), title: "Disco \(number)", symbol: "internaldrive",
                 freeBytes: free * Self.giga, totalBytes: total * Self.giga, isDefault: isDefault, obstacle: obstacle)
  }

  // MARK: Disks

  func testOnlySuitableDisksCanReceiveALibrary() {
    typealias Mount = InstallVolumes.Mount
    let local = UInt32(MNT_LOCAL), room = 50 * Self.giga
    func mount(_ path: String, _ device: String = "/dev/disk4s1", type: String = "apfs", flags: UInt32 = UInt32(MNT_LOCAL),
               free: UInt64 = 50_000_000_000) -> Mount {
      Mount(path: path, device: device, type: type, flags: flags, freeBytes: free, totalBytes: 2 * room)
    }
    let good = [mount("/Volumes/SSD", free: 2 * room), mount("/Volumes/Giochi", type: "exfat"), mount("/Volumes/Vecchio", type: "hfs", free: 3 * room)]
    let bad = [
      mount("/", flags: local | UInt32(MNT_ROOTFS)), mount("/System/Volumes/Data"),
      mount("/Volumes/Server", "//guest@server/share", type: "smbfs", flags: 0),
      mount("/Volumes/Falso", "/dev/disk9", flags: 0), mount("/Volumes/Protetto", flags: local | UInt32(MNT_RDONLY)),
      mount("/Volumes/Nascosto", flags: local | UInt32(MNT_DONTBROWSE)), mount("/Volumes/.timemachine/abc"),
      mount("/Volumes/Automatico", flags: local | UInt32(MNT_AUTOMOUNTED)), mount("/Volumes/Chiavetta", type: "msdos"),
      mount("/Volumes/Pieno", free: 10_000_000), mount("/Volumes/Rete", "map auto_home", type: "autofs"),
    ]
    for mount in bad { XCTAssertFalse(InstallVolumes.suitable(mount), mount.path) }
    var asked = [String]()
    let found = InstallVolumes.choose(bad + good) { asked.append($0.path); return .init() }
    XCTAssertEqual(found.map(\.name), ["Vecchio", "SSD", "Giochi"], "The roomiest first")
    XCTAssertEqual(Set(asked), Set(good.map(\.path)), "Nothing else is looked at more closely, a dead mount least of all")
    for traits in [InstallVolumes.Traits(diskImage: true), .init(backup: true), .init(system: true), .init(writable: false)] {
      XCTAssertTrue(InstallVolumes.choose(good) { _ in traits }.isEmpty)
    }
    XCTAssertEqual(InstallVolumes.diskName("/Volumes/SSD/Ready Games"), "SSD")
    XCTAssertFalse(InstallVolumes.diskName("/Users/x/Ready Games").isEmpty)
  }

  private func status(_ number: Int, _ path: String, name: String = "Ready Games", availability: StorageLibraryStatus.Availability = .online,
                      isDefault: Bool = false) throws -> StorageLibraryStatus {
    let json: [String: Any] = ["id": id(number).uuidString, "name": name, "rootPath": path, "deviceID": 1, "rootFileID": number,
                               "createdAt": 0, "isRemoved": false]
    let record = try JSONDecoder().decode(StorageLibraryRecord.self, from: JSONSerialization.data(withJSONObject: json))
    return StorageLibraryStatus(library: record, availability: availability, freeBytes: 100, totalBytes: 200, reservedBytes: 0,
                                isDefault: isDefault, unplannedReservations: 0)
  }

  func testLibrariesAreToldApartAndSayWhatIsWrong() throws {
    let root = URL(fileURLWithPath: "/Users/x/Ready Games")
    let statuses = [
      try status(1, "/Volumes/SSD/Ready Games"), try status(2, "/Volumes/SSD/Altri", name: "Preferiti"),
      try status(3, root.path), try status(4, "/Volumes/Via/Ready Games", availability: .offline),
      try status(5, "/Volumes/SSD/Tolta", name: "Tolta", availability: .offline), try status(6, "/Volumes/DATI/Ready Games", isDefault: true),
      try status(7, "/Volumes/Fermo/Ready Games", availability: .readOnly), try status(8, "/Volumes/Altro/Ready Games", availability: .changedVolume),
    ]
    let mounts = [InstallVolumes.Mount(path: "/", device: "a"), .init(path: "/Volumes/SSD", device: "b")]
    let places = InstallPlace.libraries(statuses, standardRoot: root, mounts: mounts)
    XCTAssertEqual(places.map(\.target), [6, 3, 1, 2, 4, 5, 7, 8].map { .library(id($0)) }, "Default, Ready's own, then as added")
    XCTAssertEqual(places[0].title, "DATI")
    XCTAssertTrue(places[0].isDefault)
    XCTAssertEqual(places[1].title, InstallVolumes.diskName("/"))
    XCTAssertEqual(places[2].title, "Ready Games · SSD", "Two on one disk cannot look the same")
    XCTAssertEqual(places[3].title, "Preferiti · SSD", "A name that someone gave stays")
    XCTAssertTrue((places + InstallPlace.volumes([InstallVolume(root: URL(fileURLWithPath: "/Volumes/Nuovo"), name: "Nuovo", freeBytes: 1, totalBytes: 2)], statuses: [])).allSatisfy(\.subtitle.isEmpty), "No folder on the card")
    XCTAssertEqual(places.map(\.obstacle), [nil, nil, nil, nil, .offline, .missing, .readOnly, .changed])
    let volumes = [InstallVolume(root: URL(fileURLWithPath: "/Volumes/SSD"), name: "SSD", freeBytes: 1, totalBytes: 2),
                   InstallVolume(root: URL(fileURLWithPath: "/Volumes/Nuovo"), name: "Nuovo", freeBytes: 1, totalBytes: 2)]
    let new = InstallPlace.volumes(volumes, statuses: statuses)
    XCTAssertEqual(new.map(\.target), [.newLibrary(URL(fileURLWithPath: "/Volumes/Nuovo"))], "Not where a library is already")
    XCTAssertEqual(new[0].title, loc("Nuova libreria su %1$@", "Nuovo"))
    XCTAssertTrue(places.allSatisfy { InstallPlace.symbols.contains($0.symbol) } && new.allSatisfy { InstallPlace.symbols.contains($0.symbol) })
  }

  // MARK: State

  @MainActor private func choice(_ surface: InstallChoice.Surface = .shelf, continues: Bool = false,
                                 answer: @escaping (InstallPlace) -> Void = { _ in }) -> (InstallChoice, InstallChoice.Question) {
    let choice = InstallChoice()
    return (choice, .init(surface: surface, gameID: "a", heading: "Dove", primary: "Installa qui", continues: continues,
                          current: { true }, answer: answer))
  }

  @MainActor func testTheDefaultComesFirstAndTheSizeMovesTheFocus() {
    let (choice, question) = choice()
    var returned = [Bool]()
    choice.onChange = { returned.append($0) }
    let token = choice.ask(question, size: .asking)
    XCTAssertEqual(choice.content?.places.count, 0, "The question is there before any disk has answered")
    XCTAssertEqual(choice.content?.size, loc("Calcolo dello spazio…"))
    XCTAssertEqual(choice.content?.enabled, false)
    choice.update(token, places: [place(1, free: 20, isDefault: true), place(2, obstacle: .offline), place(3, free: 300)])
    XCTAssertEqual(choice.content?.focused, 0)
    XCTAssertEqual(choice.content?.places[0].mark, loc("Predefinita"))
    XCTAssertEqual(try XCTUnwrap(choice.content?.places[0].used), 0.98, accuracy: 0.001)
    XCTAssertEqual(choice.content?.places[1].note, "Disco non collegato")
    choice.update(token, size: .bytes(48 * Self.giga))
    XCTAssertEqual(choice.content?.size, loc("Richiede %1$@", InstallPlace.bytes(48 * Self.giga)))
    XCTAssertEqual(choice.content?.places.map(\.enabled), [false, false, true])
    XCTAssertEqual(choice.content?.places[0].note, loc("Spazio insufficiente: %1$@ liberi", InstallPlace.bytes(20 * Self.giga)))
    XCTAssertEqual(choice.content?.focused, 2, "The focus never stays on a place that cannot be chosen")
    choice.update(token - 1, places: [])
    XCTAssertEqual(choice.content?.places.count, 3, "An answer to an earlier question is ignored")
    XCTAssertFalse(returned.contains(true))
    choice.close(returning: true)
    XCTAssertNil(choice.content)
    XCTAssertEqual(returned.last, true)
  }

  @MainActor func testMovementSkipsWhatCannotBeChosenAndStaysThroughLateDisks() {
    let (choice, question) = choice()
    let places = [place(1), place(2, obstacle: .readOnly), place(3), place(4)]
    let token = choice.ask(question, places: places)
    XCTAssertTrue(choice.handle(.move(.left)))
    XCTAssertEqual(choice.content?.focused, 0, "The ends do not wrap")
    choice.handle(.move(.right))
    XCTAssertEqual(choice.content?.focused, 2)
    choice.update(token, places: places + [place(5)])
    XCTAssertEqual(choice.content?.focused, 2)
    choice.focus(id(2).uuidString)
    XCTAssertEqual(choice.content?.focused, 2)
    choice.handle(.move(.down))
    XCTAssertEqual(choice.content?.stop, .here)
    choice.handle(.move(.right))
    XCTAssertEqual(choice.content?.stop, .back, "On the shelf the back button is on the right")
    choice.handle(.move(.left))
    XCTAssertEqual(choice.content?.stop, .here)
    choice.handle(.move(.up))
    XCTAssertEqual(choice.content?.stop, .places)
    XCTAssertEqual(choice.content?.focused, 2)
    XCTAssertFalse(choice.handle(.nextStore), "On the shelf the bumpers change tab")
    XCTAssertTrue(choice.handle(.cancel))
    XCTAssertNil(choice.content)
    XCTAssertFalse(choice.handle(.cancel), "Closed, it takes no input")
  }

  @MainActor func testOnAPageTheBackButtonIsOnTheLeftAndTheBumpersMove() {
    let (choice, question) = choice(.page)
    choice.ask(question, places: [place(1), place(2)])
    XCTAssertTrue(choice.handle(.nextStore))
    XCTAssertEqual(choice.content?.focused, 1)
    choice.handle(.move(.down))
    choice.handle(.move(.left))
    XCTAssertEqual(choice.content?.stop, .back)
    choice.handle(.activate)
    XCTAssertNil(choice.content)
  }

  @MainActor func testNothingUsableLeavesOnlyTheWayBack() {
    let (choice, question) = choice()
    let token = choice.ask(question, places: [place(1, obstacle: .offline)])
    XCTAssertEqual(choice.content?.focused, -1)
    XCTAssertEqual(choice.content?.stop, .places, "A disk may still answer")
    choice.update(token, places: [place(1, obstacle: .offline)], complete: true)
    XCTAssertEqual(choice.content?.stop, .back)
    choice.handle(.move(.left))
    XCTAssertEqual(choice.content?.stop, .back)
    choice.handle(.move(.up))
    XCTAssertEqual(choice.content?.stop, .back)
    choice.update(token, places: [place(1, obstacle: .offline), place(2)])
    XCTAssertEqual(choice.content?.focused, 1)
  }

  @MainActor func testTheClickThatOpenedItCannotInstall() {
    var answers = [InstallPlace](), now = 10.0
    let (choice, question) = choice { answers.append($0) }
    choice.clock = { now }
    choice.ask(question, places: [place(1), place(2, obstacle: .offline), place(3)])
    now += 0.1
    choice.pickFocused()
    XCTAssertTrue(answers.isEmpty)
    XCTAssertNotNil(choice.content)
    now += 0.2
    choice.pick(id(2).uuidString)
    XCTAssertTrue(answers.isEmpty)
    choice.pick(id(3).uuidString)
    XCTAssertEqual(answers.map(\.target), [.library(id(3))], "A click installs where it was made")
    XCTAssertNil(choice.content)
    choice.pick(id(3).uuidString)
    XCTAssertEqual(answers.count, 1)
  }

  @MainActor func testOneQuestionFollowsTheOtherInTheSamePlace() {
    var now = 0.0, closed = 0
    let choice = InstallChoice()
    choice.clock = { now }
    choice.onChange = { if $0 { closed += 1 } }
    let second = InstallChoice.Question(surface: .shelf, gameID: "a", heading: "Dove", primary: "Installa qui", current: { true }, answer: { _ in })
    let editions = ["win", "mac"].map { InstallPlace(target: .edition($0), title: $0, subtitle: "", symbol: "desktopcomputer", note: "") }
    choice.ask(.init(surface: .shelf, gameID: "a", heading: "Quale", primary: "Continua", continues: true, current: { true }, answer: { _ in
      choice.ask(second, places: [self.place(1)])
    }), places: editions)
    let first = choice.content?.id
    now = 1
    choice.pickFocused()
    XCTAssertEqual(choice.content?.heading, "Dove")
    XCTAssertNotEqual(choice.content?.id, first)
    XCTAssertEqual(closed, 0, "It never closed in between")
    choice.pickFocused()
    XCTAssertNotNil(choice.content, "The answer to one question does not answer the next")
  }

  @MainActor func testItEndsWithWhatItWasAskedFor() {
    var there = true
    let choice = InstallChoice()
    choice.ask(.init(surface: .shelf, gameID: "a", current: { there }, answer: { _ in XCTFail("Installed") }), places: [place(1)])
    choice.validate()
    XCTAssertNotNil(choice.content)
    there = false
    choice.validate()
    XCTAssertNil(choice.content)
  }

  // MARK: Geometry

  func testThePlacesStandBetweenTheCoversAndTheButtons() {
    for size in [CGSize(width: 900, height: 620), CGSize(width: 760, height: 480), CGSize(width: 1240, height: 720),
                 CGSize(width: 1440, height: 810), CGSize(width: 1920, height: 1080), CGSize(width: 3008, height: 1692)] {
      for factor in [CGFloat(1), 1.25, 1.5] {
        let layout = LibraryGeometry(size: size, factor: factor), places = InstallChoiceGeometry(shelf: layout)
        XCTAssertGreaterThan(places.heading.minY, layout.rowY + layout.rowHeight, "\(size) \(factor)")
        XCTAssertLessThan(places.bottom, layout.primary.minY)
        check(places, "\(size) \(factor)")
      }
    }
    for size in [CGSize(width: 900, height: 390), CGSize(width: 700, height: 440), CGSize(width: 1440, height: 576)] {
      let narrow = size.width < 840
      let buttons = CGRect(x: size.width - 272, y: size.height - 88, width: 240, height: 52)
      let places = InstallChoiceGeometry(page: size, buttons: buttons)
      for index in 0..<6 where !narrow {
        let visible = places.place(index, offset: places.offset(index, count: 6)).intersection(places.strip)
        XCTAssertLessThan(visible.maxX, buttons.minX)
      }
      XCTAssertGreaterThan(places.heading.minY, 104, "Below the page's back arrow")
      if narrow { XCTAssertLessThan(places.bottom, buttons.minY) }
      check(places, "page \(size)")
    }
  }

  private func check(_ places: InstallChoiceGeometry, _ name: String) {
    XCTAssertEqual(places.offset(0, count: 1), 0)
    for count in 1...8 {
      for focused in 0..<count {
        let frame = places.place(focused, offset: places.offset(focused, count: count))
        XCTAssertGreaterThanOrEqual(frame.minX, places.left - 0.5, name)
        XCTAssertLessThanOrEqual(frame.maxX, places.right + 0.5, name)
      }
      let last = places.place(count - 1, offset: places.offset(count - 1, count: count))
      if places.offset(count - 1, count: count) > 0 { XCTAssertEqual(last.maxX, places.right, accuracy: 1, name) }
    }
    XCTAssertEqual(InstallChoiceGeometry.phase(1, delay: InstallChoiceGeometry.delay(9)), 1, accuracy: 0.001)
    XCTAssertEqual(InstallChoiceGeometry.phase(0, delay: 0), 0)
  }

  @MainActor func testALongNameKeepsItsDisk() {
    let name = "Nouvelle bibliothèque sur Macintosh HD"
    XCTAssertEqual(InstallChoiceScene.shortened("SSD", size: 17, width: 100), "SSD")
    let cut = InstallChoiceScene.shortened(name, size: 17, weight: .semibold, width: 220)
    XCTAssertTrue(cut.hasPrefix("Nouvelle") && cut.contains("…") && cut.hasSuffix("tosh HD"), cut)
    XCTAssertTrue(InstallChoiceScene.shortened(name, size: 17, width: 120, middle: false).hasSuffix("…"))
    XCTAssertEqual(InstallChoiceScene.shortened(name, size: 17, width: 1), "…")
  }

  // MARK: The shelf, the page and the installation

  private var folder: URL!
  override func setUpWithError() throws {
    let base = ProcessInfo.processInfo.environment["TMPDIR"].map { URL(fileURLWithPath: $0, isDirectory: true) } ?? FileManager.default.temporaryDirectory
    folder = base.appendingPathComponent("ready-install-" + UUID().uuidString)
    try FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true, attributes: [.posixPermissions: 0o700])
    folder = try XCTUnwrap(realpath(folder.path, nil).map { path in defer { free(path) }; return URL(fileURLWithPath: String(cString: path)) })
  }
  override func tearDown() { try? FileManager.default.removeItem(at: folder) }

  private func disk(_ name: String) throws -> URL {
    let url = folder.appendingPathComponent(name, isDirectory: true)
    try FileManager.default.createDirectory(at: url, withIntermediateDirectories: true)
    return url
  }

  /// The stores never answer here: what they would do is not under test.
  private static let silent = DispatchQueue(label: "ready.tests.no-store", attributes: .initiallyInactive)

  private func game(_ id: String, _ platforms: [GamePlatform] = [.windows]) -> Game {
    Game(id: id, store: .gog, storeID: id, title: id,
         variants: platforms.map { GameVariant(id: $0.rawValue, platform: $0, installed: false) })
  }

  @MainActor private func withLibrary(_ games: [Game], _ check: (AppDelegate) throws -> Void) throws {
    _ = NSApplication.shared
    guard let device = MTLCreateSystemDefaultDevice() else { throw XCTSkip("No Metal device") }
    let root = folder.appendingPathComponent("state")
    let app = AppDelegate(project: root, paths: LauncherPaths(root: root))
    app.storeClient = StoreClient(project: root, stateRoot: root, credentialAccess: .init(load: { _, _ in nil }, save: { _, _, _ in }),
                                  workerQueue: Self.silent)
    app.session = SessionManager(paths: app.paths, project: root, runtimeRoot: root)
    let frame = CGRect(x: 0, y: 0, width: 1440, height: 810)
    let window = ReadyWindow(contentRect: frame, styleMask: .borderless, backing: .buffered, defer: false)
    window.isReleasedWhenClosed = false
    app.window = window
    app.canvas = MetalCanvas(frame: frame, device: device, artworkCache: ArtworkCache(directory: nil, networkEnabled: false))
    window.contentView = app.canvas
    app.installVolumes = { [] }
    app.installPlanSource = { _, _, receive in receive(Self.info(2_000_000), [:], nil) }
    app.connectLibraryNavigation()
    app.state.games = games
    app.canvas.state = app.state
    app.canvas.switchLibrary(to: .browse, sound: false)
    var now = 0.0
    app.installChoice.clock = { now += 1; return now }
    defer {
      app.installChoice.close()
      _ = app.pages.detachForSession()
      app.canvas.releaseGraphics()
      window.contentView = nil
      window.close()
    }
    try check(app)
  }

  private static func info(_ bytes: UInt64) -> GameStorageInfo {
    GameStorageInfo(installedBytes: bytes, downloadBytes: bytes, requiredBytes: bytes, source: "test", verified: true, status: "available")
  }

  @MainActor private func wait(_ what: String, _ done: () -> Bool) {
    let end = Date(timeIntervalSinceNow: 4)
    while !done(), Date() < end { RunLoop.main.run(mode: .default, before: Date(timeIntervalSinceNow: 0.01)) }
    XCTAssertTrue(done(), what)
  }

  /// Presses "Installa" and waits until the disks have answered.
  @MainActor private func open(_ app: AppDelegate, _ game: String, places: Int) {
    app.canvas.selectLibraryItem("game." + game, sound: false)
    app.action(.primaryGame(game))
    wait("The places did not arrive") { app.installChoice.content?.places.count == places }
  }

  @MainActor private func reservations(_ app: AppDelegate) throws -> [URL] {
    app.storageWork.sync {}
    let file = try XCTUnwrap(FileManager.default.enumerator(at: folder.appendingPathComponent("state"), includingPropertiesForKeys: nil)?
      .compactMap { $0 as? URL }.first { (try? String(contentsOf: $0, encoding: .utf8))?.contains("ready-game-storage-v1") == true })
    let registry = try JSONDecoder().decode(StorageLibraryRegistry.self, from: Data(contentsOf: file))
    return registry.reservations.compactMap { reservation in
      registry.libraries.first { $0.id == reservation.libraryID }.map { URL(fileURLWithPath: $0.rootPath) }
    }
  }

  @MainActor func testInstallOnTheShelfAsksThereAndInstallsInTheChosenLibrary() throws {
    try withLibrary([game("a"), game("b")]) { app in
      let first = try app.storageLibraries.create(in: disk("Uno")), second = try app.storageLibraries.create(in: disk("Due"))
      var asked = 0
      app.installPlanSource = { _, _, receive in asked += 1; receive(Self.info(2_000_000), [:], nil) }
      open(app, "a", places: 3)
      XCTAssertTrue(app.installChoice.isOpen(on: .shelf))
      XCTAssertEqual(app.canvas.section, .library, "No page")
      XCTAssertNil(app.gameDetailView)
      let content = try XCTUnwrap(app.installChoice.content)
      XCTAssertEqual(content.places.map(\.id), [first.id.uuidString, second.id.uuidString, "standard"])
      XCTAssertEqual(content.focused, 0)
      XCTAssertEqual(content.size, loc("Richiede %1$@", InstallPlace.bytes(2_000_000)))
      XCTAssertFalse(FileManager.default.fileExists(atPath: app.storageLibraries.standardRoot.path), "Offering a library does not make it")
      // The covers stay where they are.
      XCTAssertTrue(app.canvas.handleHomeNavigation(.move(.right)))
      XCTAssertEqual(app.canvas.selectedLibraryItem?.gameID, "a")
      XCTAssertEqual(app.installChoice.content?.focused, 1)
      app.action(.primaryGame("a"))
      XCTAssertEqual(app.installChoice.content?.id, content.id, "The button that opened it cannot open it again")
      app.action(.installHere)
      XCTAssertNil(app.installChoice.content)
      wait("No installation") { app.automaticInstallations.isEmpty }
      XCTAssertEqual(try reservations(app).map(\.path), [second.rootPath])
      XCTAssertEqual(asked, 1, "The installation uses the plan that the choice asked for")
    }
  }

  @MainActor func testANewDiskAndTheStandardLocationMakeTheirLibraryOnlyWhenChosen() throws {
    let extra = try disk("Nuovo")
    try withLibrary([game("a")]) { app in
      app.installVolumes = { [InstallVolume(root: extra, name: "Nuovo", freeBytes: 900 * Self.giga, totalBytes: 1000 * Self.giga)] }
      open(app, "a", places: 2)
      XCTAssertEqual(app.installChoice.content?.places.map(\.id), ["standard", "new:" + extra.path], "Ready's own location first")
      XCTAssertTrue(try app.storageLibraries.list().isEmpty)
      XCTAssertFalse(FileManager.default.fileExists(atPath: extra.appendingPathComponent("Ready Games").path))
      app.action(.installPlace("new:" + extra.path))
      wait("No installation") { app.automaticInstallations.isEmpty }
      XCTAssertEqual(try reservations(app).map(\.path), [extra.appendingPathComponent("Ready Games").path])
      XCTAssertEqual(try app.storageLibraries.list().count, 1)
    }
  }

  @MainActor func testALibraryThatDisappearsBringsTheChoiceBackWithTheReason() throws {
    try withLibrary([game("a")]) { app in
      let first = try app.storageLibraries.create(in: disk("Uno"))
      try app.storageLibraries.create(in: disk("Due"))
      var asked = 0
      app.installPlanSource = { _, _, receive in asked += 1; receive(Self.info(2_000_000), [:], nil) }
      open(app, "a", places: 3)
      let before = app.installChoice.content?.id
      try FileManager.default.removeItem(atPath: first.rootPath)
      app.action(.installHere)
      XCTAssertNil(app.installChoice.content)
      wait("The choice did not come back") { app.installChoice.content?.places.count == 3 }
      let content = try XCTUnwrap(app.installChoice.content)
      XCTAssertNotEqual(content.id, before)
      XCTAssertEqual(content.heading, InstallChoiceReason.disconnected(InstallVolumes.diskName(first.rootPath)).text)
      XCTAssertEqual(content.places.map(\.enabled), [false, true, true])
      XCTAssertEqual(content.focused, 1)
      XCTAssertTrue(app.automaticInstallations.isEmpty)
      XCTAssertTrue(try reservations(app).isEmpty)
      XCTAssertFalse(app.pages.isPresenting)
      XCTAssertEqual(asked, 1)
    }
  }

  func testOnlyWhatAnotherLibraryCanSolveAsksAgain() {
    XCTAssertEqual(InstallChoiceReason(StorageLibraryFailure.insufficientSpace, library: "SSD"), .full("SSD"))
    XCTAssertEqual(InstallChoiceReason(StorageLibraryFailure.readOnly, library: "SSD"), .readOnly("SSD"))
    for failure in [StorageLibraryFailure.offline, .notFound, .changedVolume] {
      XCTAssertEqual(InstallChoiceReason(failure, library: "SSD"), .disconnected("SSD"))
    }
    XCTAssertNil(InstallChoiceReason(StorageLibraryFailure.busy, library: "SSD"))
    XCTAssertNil(InstallChoiceReason(LauncherError.busy, library: "SSD"))
  }

  @MainActor func testTheChoiceEndsWithItsGame() throws {
    try withLibrary([game("a"), game("b")]) { app in
      try app.storageLibraries.create(in: disk("Uno"))
      let ends: [(String, (AppDelegate) -> Void)] = [
        ("another cover", { $0.canvas.selectLibraryItem("game.b", sound: false) }),
        ("another tab", { $0.canvas.switchLibrary(to: .home, sound: false) }),
        ("a search", { $0.canvas.query = "b" }),
        ("removed", { $0.state.games.removeAll { $0.id == "a" } }),
        ("installed", { $0.state.games[0].variants[0].installed = true }),
        ("started", { $0.canvas.loadingGameID = "a" }),
        ("another profile", { $0.state.activeProfile = UUID() }),
        ("a page", { $0.showGameDetails(id: "a") }),
        ("the back button", { $0.action(.installBack) }),
      ]
      for (name, end) in ends {
        let games = app.state.games, profile = app.state.activeProfile
        open(app, "a", places: 2)
        end(app)
        app.canvas.state = app.state
        XCTAssertNil(app.installChoice.content, name)
        XCTAssertTrue(app.automaticInstallations.isEmpty, name)
        app.canvas.loadingGameID = nil
        app.state.activeProfile = profile
        app.state.games = games
        app.canvas.state = app.state
        app.navigateToLibrary()
        app.canvas.switchLibrary(to: .browse, sound: false)
      }
      XCTAssertTrue(try reservations(app).isEmpty)
    }
  }

  @MainActor func testTheEditionComesFirstInTheSamePlace() throws {
    try withLibrary([game("a", [.windows, .macOS])]) { app in
      try app.storageLibraries.create(in: disk("Uno"))
      open(app, "a", places: 2)
      XCTAssertEqual(app.installChoice.content?.places.map(\.title), ["Windows", "macOS"])
      XCTAssertEqual(app.installChoice.content?.primary, loc("Continua"))
      XCTAssertEqual(app.canvas.section, .library)
      _ = app.canvas.handleHomeNavigation(.move(.right))
      _ = app.canvas.handleHomeNavigation(.activate)
      wait("No libraries") { app.installChoice.content?.primary == loc("Installa qui") && app.installChoice.content?.places.count == 2 }
      XCTAssertTrue(app.installChoice.isOpen(on: .shelf))
      app.action(.installHere)
      wait("No installation") { app.automaticInstallations.isEmpty }
      XCTAssertEqual(try reservations(app).count, 1)
    }
  }

  @MainActor func testThePageAsksInPlaceOfItsTitle() throws {
    try withLibrary([game("a", [.windows, .macOS]), game("b")]) { app in
      try app.storageLibraries.create(in: disk("Uno"))
      app.showGameDetails(id: "b")
      let page = try XCTUnwrap(app.gameDetailView)
      let resting = page.displayContent.primaryTitle
      page.activateDisplayPrimary()
      wait("The places did not arrive") { app.installChoice.content?.places.count == 2 }
      XCTAssertTrue(app.installChoice.isOpen(on: .page))
      XCTAssertTrue(app.gameDetailView === page)
      XCTAssertEqual(page.displayContent.primaryTitle, loc("Installa qui"))
      XCTAssertTrue(page.displayContent.primaryEnabled)
      XCTAssertTrue(page.handleController(.move(.right)))
      XCTAssertEqual(app.installChoice.content?.focused, 1)
      page.activateDisplayOptions()
      XCTAssertNil(app.installChoice.content, "The options button is the way back")
      XCTAssertNil(page.displayOptions)
      XCTAssertEqual(page.displayContent.primaryTitle, resting)
      page.activateDisplayPrimary()
      wait("The places did not arrive") { app.installChoice.content?.places.count == 2 }
      XCTAssertTrue(page.handleController(.cancel))
      XCTAssertNil(app.installChoice.content)
      XCTAssertTrue(app.gameDetailView === page, "B closes the choice, not the page")
      page.activateDisplayPrimary()
      app.navigateToLibrary()
      XCTAssertNil(app.installChoice.content)
      // An edition chosen here is the one that the page shows afterwards.
      app.showGameDetails(id: "a")
      let other = try XCTUnwrap(app.gameDetailView)
      other.activateDisplayPrimary()
      XCTAssertEqual(app.installChoice.content?.places.map(\.title), ["Windows", "macOS"])
      app.installChoice.pick("edition:" + GamePlatform.macOS.rawValue)
      wait("No libraries") { app.installChoice.content?.primary == loc("Installa qui") && app.installChoice.content?.places.count == 2 }
      XCTAssertTrue(app.installChoice.isOpen(on: .page))
    }
  }

  @MainActor func testTheShelfKeepsItsHitsAndTheFocusReturns() throws {
    // Two games in the row of the same letter.
    try withLibrary([game("a"), game("a2"), game("b")]) { app in
      try app.storageLibraries.create(in: disk("Uno"))
      open(app, "a", places: 2)
      func hits() -> [String] {
        _ = app.canvas.makeReferenceRaster()
        return app.canvas.interactionSnapshot.hits.map(\.id)
      }
      XCTAssertEqual(hits().filter { $0.hasPrefix("install.") }.count, 2)
      XCTAssertTrue(hits().contains("hub.primary") && hits().contains("hub.more"))
      XCTAssertTrue(hits().contains("game.a2"), "The covers can still be clicked")
      // The alphabet makes room, and its button does not leave the choice.
      XCTAssertFalse(app.canvas.showsAlphabet || hits().contains(MetalCanvas.alphabetHit("B")))
      app.canvas.toggleAlphabet()
      XCTAssertNotEqual(app.canvas.interactionSnapshot.focus, MetalCanvas.alphabetFocus)
      XCTAssertTrue(app.installChoice.isOpen(on: .shelf))
      _ = app.canvas.handleHomeNavigation(.move(.down))
      XCTAssertEqual(app.canvas.interactionSnapshot.focus, "hub.primary")
      _ = app.canvas.handleHomeNavigation(.move(.right))
      XCTAssertEqual(app.canvas.interactionSnapshot.focus, "hub.more")
      _ = app.canvas.handleHomeNavigation(.cancel)
      XCTAssertEqual(app.canvas.interactionSnapshot.focus, "hub.primary", "Back on the Install button")
      XCTAssertEqual(app.canvas.libraryTab, .browse, "B only closed the choice")
      XCTAssertTrue(hits().allSatisfy { !$0.hasPrefix("install.") })
      XCTAssertTrue(app.canvas.showsAlphabet && hits().contains(MetalCanvas.alphabetHit("B")))
    }
  }

  @MainActor func testTheMonitorReceivesTheSameChoice() throws {
    try withLibrary([game("a")]) { app in
      try app.storageLibraries.create(in: disk("Uno"))
      let model = try DisplayLibraryState(canvas: app.canvas)
      defer { model.close() }
      @MainActor func read(_ page: String) throws -> [String: Any]? {
        try model.write(page: page, activeGame: "a")
        let json = try JSONSerialization.jsonObject(with: Data(contentsOf: model.model)) as? [String: Any]
        for symbol in InstallPlace.symbols { XCTAssertNotNil((json?["icons"] as? [String: String])?["install-" + symbol], symbol) }
        return json?["installChoice"] as? [String: Any]
      }
      XCTAssertNil(try read("library"))
      open(app, "a", places: 2)
      let sent = try XCTUnwrap(read("library"))
      let content = try XCTUnwrap(app.installChoice.content)
      XCTAssertEqual(sent["heading"] as? String, content.heading)
      XCTAssertEqual(sent["size"] as? String, content.size)
      XCTAssertEqual(sent["focused"] as? Int, 0)
      XCTAssertEqual(sent["stop"] as? String, "places")
      XCTAssertEqual((sent["places"] as? [[String: Any]])?.map { $0["id"] as? String }, content.places.map(\.id))
      XCTAssertNil(try read("game"), "The page would show a choice of its own")
      XCTAssertNil(try read("downloads"))
    }
  }

  @MainActor func testAPlanIsReusedOnlyWhileItHolds() {
    let owner = UUID(), a = game("a"), b = game("b")
    var receive: ((GameStorageInfo, [String: JSONValue]?, String?) -> Void)?
    let request = GameInstallPlan(game: a, variant: a.variants[0], profile: owner) { receive = $2 }
    XCTAssertTrue(request.serves(a, a.variants[0], profile: owner), "Still in flight")
    XCTAssertFalse(request.serves(b, b.variants[0], profile: owner))
    XCTAssertFalse(request.serves(a, a.variants[0], profile: UUID()))
    var answers = 0
    request.whenAnswered { _ in answers += 1 }
    receive?(Self.info(1), [:], nil)
    receive?(Self.info(1), [:], nil)
    request.whenAnswered { _ in answers += 1 }
    XCTAssertEqual(answers, 2)
    XCTAssertTrue(request.serves(a, a.variants[0], profile: owner))
    let refused = GameInstallPlan(game: a, variant: a.variants[0], profile: owner) { $2(Self.info(1), nil, "not_online") }
    XCTAssertFalse(refused.serves(a, a.variants[0], profile: owner), "After signing in the store is asked again")
  }
}

// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import Metal
import IOKit.hid
import LauncherCore
import ReadySystemSensors
import XCTest
@testable import ReadyLauncher

/// No real TCC requests, XPC connection, GPU enumeration or installation.
@MainActor final class ReadyStartupRequirementsTests: XCTestCase {
  private final class Permissions: ReadyPermissionBackend {
    var changed: (() -> Void)?
    var requiredPermissions = ReadyPermission.startup
    var resourcesToCheck: [ReadyPermission] = [.documents, .localNetwork]
    var grants: [ReadyPermission: ReadyPermissionState] = [:]
    var locationServicesOff = false
    var requests: [ReadyPermission] = []
    var queries: [ReadyPermission] = []
    var settings: [ReadyPermission] = []
    var pause = false
    var answer: ((ReadyPermissionState) -> Void)?
    func state(_ permission: ReadyPermission) -> ReadyPermissionState { queries.append(permission); return grants[permission] ?? .authorized }
    func request(_ permission: ReadyPermission, completion: @escaping (ReadyPermissionState) -> Void) {
      requests.append(permission)
      if pause { answer = completion }
      else { completion(state(permission)) }
    }
    func openSettings(_ permission: ReadyPermission) { settings.append(permission) }
  }

  func testStartupCannotEnterLibraryWithoutBothChecks() async throws {
    _ = NSApplication.shared
    guard let device = MTLCreateSystemDefaultDevice() else { throw XCTSkip("No Metal device") }
    for returning in [false, true] {
      let root = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
      if returning { try ReadySetupRecord.complete(in:root) }
      let app = AppDelegate(project:root,paths:LauncherPaths(root:root))
      let frame = CGRect(x:0,y:0,width:1240,height:760)
      let window = ReadyWindow(contentRect:frame,styleMask:.borderless,backing:.buffered,defer:false)
      window.isReleasedWhenClosed = false
      app.window = window
      app.session = SessionManager(paths:app.paths,project:root,runtimeRoot:root)
      app.canvas = MetalCanvas(frame:frame,device:device,artworkCache:ArtworkCache(directory:nil,networkEnabled:false))
      window.contentView = app.canvas
      let grants = Permissions()
      grants.grants = [.camera:.denied]
      app.permissionCoordinator = ReadyPermissionCoordinator(backend:grants)
      let helper = ReadyStartupHelper(registration: { install, _ in
        if returning { return .enabled("test") }
        return install ? .approval : .absent
      }, probe: { _ in ReadySensorsHelperService.version })
      let flow = ReadyOnboarding(app,helper:helper)
      app.onboarding = flow
      defer {
        flow.cancel()
        app.onboarding = nil
        app.canvas.releaseGraphics()
        window.contentView = nil
        window.close()
        try? FileManager.default.removeItem(at:root)
      }
      flow.begin()
      XCTAssertEqual(flow.view.screen.step,returning ? .checking : .welcome)
      if !returning { flow.view.performAction(.next) }
      let blocked: ReadySetupScreen.Step = returning ? .permissions : .helper
      for _ in 0..<80 where flow.view.screen.step != blocked || !flow.view.screen.back {
        try await Task.sleep(nanoseconds:25_000_000)
      }
      try await Task.sleep(nanoseconds:400_000_000)
      XCTAssertEqual(flow.view.screen.step,blocked)
      XCTAssertFalse(flow.view.screen.next)
      XCTAssertTrue(flow.view.screen.back)
      XCTAssertEqual(grants.requests,returning ? [.documents,.localNetwork] : [])
      flow.view.performAction(.next)
      XCTAssertEqual(flow.view.screen.step,blocked)
      XCTAssertFalse(app.normalStartupCompleted)
      XCTAssertFalse(app.canvas.interactionEnabled)
      XCTAssertTrue(app.canvas.setupActive)
      XCTAssertTrue(app.permissionStartupActive)
      XCTAssertEqual(ReadySetupRecord.finished(in:root),returning)
      if !returning {
        flow.view.performAction(.back)
        XCTAssertEqual(flow.view.screen.step,.welcome)
      }
    }
  }

  /// Setup installs D3DMetal behind its other steps, and the library waits for it only while it moves.
  func testSetupInstallsTheAppleToolkit() async throws {
    _ = NSApplication.shared
    guard let device = MTLCreateSystemDefaultDevice() else { throw XCTSkip("No Metal device") }
    let root = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
    let app = AppDelegate(project:root,paths:LauncherPaths(root:root))
    let frame = CGRect(x:0,y:0,width:1240,height:760)
    let window = ReadyWindow(contentRect:frame,styleMask:.borderless,backing:.buffered,defer:false)
    window.isReleasedWhenClosed = false
    app.window = window
    app.session = SessionManager(paths:app.paths,project:root,runtimeRoot:root)
    app.canvas = MetalCanvas(frame:frame,device:device,artworkCache:ArtworkCache(directory:nil,networkEnabled:false))
    window.contentView = app.canvas
    let grants = Permissions()
    grants.grants = [.camera:.denied] // the last check before the library stops there
    app.permissionCoordinator = ReadyPermissionCoordinator(backend:grants)
    let helper = ReadyStartupHelper(registration: { _, _ in .enabled("test") }, probe: { _ in ReadySensorsHelperService.version })
    let gate = Gate(), here = Box(false), runs = Box(0), report = Box<(@Sendable (Double) -> Void)?>(nil)
    let toolkit = D3DMetalInstallation(usable:true, installed: { here.value }, install: { _, progress in
      runs.value += 1
      report.value = progress
      if gate.wait() { here.value = true } else { throw URLError(.notConnectedToInternet) }
    })
    let flow = ReadyOnboarding(app,helper:helper,toolkit:toolkit)
    app.onboarding = flow
    defer {
      flow.cancel()
      app.onboarding = nil
      app.canvas.releaseGraphics()
      window.contentView = nil
      window.close()
      try? FileManager.default.removeItem(at:root)
    }
    func until(_ done: () -> Bool) async throws {
      for _ in 0..<200 where !done() { try await Task.sleep(nanoseconds:20_000_000) }
      XCTAssertTrue(done())
    }
    var row: ReadySetupScreen.Row? { flow.view.screen.step == .toolkit ? flow.view.screen.rows.first : nil }
    flow.begin()
    try await Task.sleep(nanoseconds:100_000_000)
    XCTAssertEqual(runs.value,0,"nothing before the player goes on")
    flow.view.performAction(.next)
    try await until { runs.value == 1 }
    flow.view.show(.init(step:.accounts,title:"Ready"))
    try await Task.sleep(nanoseconds:500_000_000)
    flow.view.performAction(.next)
    XCTAssertEqual(row?.value,loc("Download · %1$@ %","0"))
    XCTAssertEqual(row?.enabled,false)
    XCTAssertTrue(flow.view.screen.next,"the player need not wait here")
    report.value?(0.47)
    try await until { row?.value == loc("Download · %1$@ %","45") }
    gate.open(false)
    try await until { row?.value == loc("Riprova") }
    XCTAssertTrue(flow.view.screen.note.contains(loc("Non c’è connessione a Internet.")))
    try await Task.sleep(nanoseconds:400_000_000)
    flow.view.performAction(.toolkit)
    try await until { runs.value == 2 }
    XCTAssertFalse(flow.view.screen.note.contains(loc("Non c’è connessione a Internet.")))
    // The end of the setup: it waits while the download moves, and goes on without it when it stands still.
    report.value?(0.6)
    flow.finishToolkit(by:CACurrentMediaTime()+60)
    try await until { flow.view.screen.note == loc("Download di D3DMetal · %1$@ %","60") }
    XCTAssertEqual(flow.view.screen.step,.preparing)
    gate.open(true)
    try await until { flow.view.screen.step == .permissions }
    XCTAssertEqual(toolkit.state,.installed)
    here.value = false
    toolkit.start(notices:root)
    try await until { runs.value == 3 }
    let start = CACurrentMediaTime()
    flow.finishToolkit(by:start+60)
    XCTAssertEqual(flow.view.screen.step,.preparing)
    for _ in 0..<400 where flow.view.screen.step == .preparing { try await Task.sleep(nanoseconds:20_000_000) }
    XCTAssertEqual(flow.view.screen.step,.permissions)
    XCTAssertLessThan(CACurrentMediaTime()-start,7)
    gate.open(true)
    // Who quits during that wait has not lost the setup.
    flow.view.show(.init(step:.colors,title:"Ready"))
    try await Task.sleep(nanoseconds:500_000_000)
    XCTAssertFalse(ReadySetupRecord.finished(in:root))
    flow.view.performAction(.next)
    XCTAssertTrue(ReadySetupRecord.finished(in:root))
  }

  func testAutomaticPromptsWaitForTheUserAndNeverGrantAccess() {
    let store = Permissions()
    store.grants = [.microphone:.unknown,.camera:.unknown,.wifiLocation:.unknown,
                    .bluetooth:.unknown,.screenCapture:.unknown,.inputMonitoring:.unknown,
                    .accessibility:.unknown]
    let coordinator = ReadyPermissionCoordinator(backend:store)
    coordinator.checkRequirements { XCTAssertFalse($0) }
    store.pause = true
    coordinator.queueStartupPrompts()
    let resources: [ReadyPermission] = [.documents,.localNetwork]
    coordinator.presentNextStartupPrompt(foreground:false,now:0)
    XCTAssertEqual(store.requests,resources)
    coordinator.presentNextStartupPrompt(foreground:true,now:1)
    coordinator.presentNextStartupPrompt(foreground:true,now:10)
    XCTAssertEqual(store.requests,resources + [.microphone])
    store.grants[.microphone] = .authorized
    store.answer?(.authorized)
    coordinator.presentNextStartupPrompt(foreground:false,now:11)
    XCTAssertEqual(store.requests.last,.microphone)
    coordinator.presentNextStartupPrompt(foreground:true,now:12)
    XCTAssertEqual(store.requests.last,.camera)
    store.grants[.camera] = .denied
    store.answer?(.denied)
    coordinator.presentNextStartupPrompt(foreground:true,now:14)
    XCTAssertEqual(store.requests.last,.bluetooth)
    store.answer?(.waiting)
    coordinator.presentNextStartupPrompt(foreground:true,now:100)
    XCTAssertEqual(store.requests.last,.bluetooth)
    store.grants[.bluetooth] = .authorized
    store.changed?()
    coordinator.presentNextStartupPrompt(foreground:true,now:101)
    XCTAssertEqual(store.requests.last,.screenCapture)
    store.answer?(.waiting)
    coordinator.presentNextStartupPrompt(foreground:true,now:101.1)
    XCTAssertEqual(store.requests.last,.screenCapture)
    coordinator.resolve(.screenCapture)
    XCTAssertEqual(store.settings,[.screenCapture])
    coordinator.presentNextStartupPrompt(foreground:false,now:104)
    XCTAssertEqual(store.requests.last,.screenCapture)
    coordinator.presentNextStartupPrompt(foreground:true,now:105)
    store.answer?(.waiting)
    coordinator.presentNextStartupPrompt(foreground:true,now:107)
    store.answer?(.waiting)
    coordinator.presentNextStartupPrompt(foreground:true,now:109)
    XCTAssertEqual(store.requests,resources + [.microphone,.camera,.bluetooth,.screenCapture,.inputMonitoring,.accessibility])
    XCTAssertFalse(coordinator.sequenceActive)
    XCTAssertFalse(coordinator.requirementsMet)
    coordinator.queueStartupPrompts()
    coordinator.presentNextStartupPrompt(foreground:true,now:120)
    XCTAssertEqual(store.requests.count,8)
    store.grants.removeAll()
    coordinator.refresh()
    XCTAssertTrue(coordinator.requirementsMet)
  }

  func testLeavingPermissionsCancelsQueuedDialogs() {
    let store = Permissions()
    store.grants = [.camera:.unknown,.microphone:.unknown]
    store.pause = true
    let coordinator = ReadyPermissionCoordinator(backend:store)
    coordinator.queueStartupPrompts()
    coordinator.presentNextStartupPrompt(foreground:true,now:1)
    coordinator.cancel()
    store.answer?(.authorized)
    coordinator.presentNextStartupPrompt(foreground:true,now:5)
    XCTAssertEqual(store.requests,[.microphone])
    XCTAssertFalse(coordinator.sequenceActive)
    XCTAssertFalse(coordinator.requirementsMet)
  }

  func testInputMonitoringUsesHIDAndDoesNotInheritAccessibility() {
    XCTAssertEqual(ReadySystemPermissions.inputState(kIOHIDAccessTypeGranted),.authorized)
    XCTAssertEqual(ReadySystemPermissions.inputState(kIOHIDAccessTypeDenied),.denied)
    XCTAssertEqual(ReadySystemPermissions.inputState(kIOHIDAccessTypeUnknown),.unknown)
    let store = Permissions()
    store.grants = [.inputMonitoring:.unknown,.accessibility:.authorized]
    let coordinator = ReadyPermissionCoordinator(backend:store)
    XCTAssertFalse(coordinator.requirementsMet)
    coordinator.queueStartupPrompts()
    coordinator.presentNextStartupPrompt(foreground:true,now:1)
    XCTAssertEqual(store.requests,[.inputMonitoring])
    store.grants[.inputMonitoring] = .authorized
    coordinator.refresh()
    coordinator.presentNextStartupPrompt(foreground:true,now:3)
    XCTAssertTrue(coordinator.requirementsMet)
  }

  func testLocationIsNeverRequiredOrPromptedAtStartup() {
    for state: ReadyPermissionState in [.denied,.restricted,.unknown,.waiting,.unavailable,.authorized] {
      let store = Permissions()
      store.requiredPermissions = ReadyPermission.allCases
      store.grants = [.wifiLocation:state]
      store.locationServicesOff = true
      let coordinator = ReadyPermissionCoordinator(backend:store)
      coordinator.checkRequirements { XCTAssertTrue($0) }
      coordinator.queueStartupPrompts()
      coordinator.presentNextStartupPrompt(foreground:true,now:10)
      coordinator.startSequence()
      coordinator.checkRequirements { XCTAssertTrue($0) }
      XCTAssertTrue(coordinator.requirementsMet)
      XCTAssertNil(coordinator.setupGuidance)
      XCTAssertFalse(coordinator.requiredPermissions.contains(.wifiLocation))
      XCTAssertFalse(store.queries.contains(.wifiLocation))
      XCTAssertFalse(store.requests.contains(.wifiLocation))
      XCTAssertTrue(store.settings.isEmpty)
      coordinator.includeOptional = true
      coordinator.refresh()
      XCTAssertEqual(coordinator.states[.wifiLocation],state)
    }
  }

  func testLocalNetworkStillRequiredWithoutLocation() {
    let store = Permissions()
    store.locationServicesOff = true
    store.grants = [.wifiLocation:.denied,.localNetwork:.waiting]
    let coordinator = ReadyPermissionCoordinator(backend:store)
    XCTAssertNotNil(coordinator.setupGuidance)
    XCTAssertFalse(coordinator.requirementsMet)
    store.grants[.localNetwork] = .denied
    coordinator.refresh()
    XCTAssertFalse(coordinator.requirementsMet)
    store.pause = true
    coordinator.recheckNetwork()
    coordinator.recheckNetwork()
    XCTAssertEqual(store.requests,[.localNetwork])
    XCTAssertFalse(coordinator.requirementsMet)
    store.grants[.localNetwork] = .authorized
    store.answer?(.authorized)
    XCTAssertTrue(coordinator.requirementsMet)
    XCTAssertNil(coordinator.setupGuidance)
    store.grants[.localNetwork] = .waiting
    coordinator.refresh()
    store.grants[.localNetwork] = .unavailable
    coordinator.refresh()
    XCTAssertEqual(coordinator.states[.localNetwork],.unavailable)
    XCTAssertFalse(coordinator.requirementsMet)
  }

  func testMandatoryPermissionsAreRecheckedWhenRevoked() {
    let store = Permissions()
    let check = ReadyPermissionCoordinator(backend: store)
    var results: [Bool] = []
    check.checkRequirements { results.append($0) }
    XCTAssertEqual(results, [true])
    XCTAssertEqual(store.requests, [.documents, .localNetwork])
    for permission in ReadyPermission.startup {
      store.grants = [permission: .denied]
      check.checkRequirements { results.append($0) }
      XCTAssertEqual(results.last, false)
      XCTAssertFalse(check.requirementsMet)
      check.resolve(permission)
      XCTAssertEqual(store.settings.last, permission)
      store.grants = [:]
      check.checkRequirements { results.append($0) }
      XCTAssertEqual(results.last, true)
    }
    for value in [ReadyPermissionState.unknown, .restricted, .waiting, .unavailable] {
      store.grants = [.camera: value]
      check.refresh()
      XCTAssertFalse(check.requirementsMet)
    }
  }

  func testOnlyCurrentResourcesAreProbedAndCancelledAnswersAreIgnored() {
    let store = Permissions()
    store.grants = [.localNetwork: .unavailable]
    store.requiredPermissions.removeAll { $0 == .localNetwork }
    let check = ReadyPermissionCoordinator(backend: store)
    check.checkRequirements { XCTAssertTrue($0) }
    XCTAssertEqual(store.requests, [.documents])
    store.pause = true
    check.checkRequirements { _ in XCTFail("Cancelled checks must not unlock launch") }
    XCTAssertFalse(check.requirementsMet)
    check.checkRequirements { XCTAssertFalse($0) }
    XCTAssertEqual(store.requests.count, 2)
    check.cancel()
    store.answer?(.denied)
    XCTAssertEqual(check.states[.documents], .authorized)
    store.requiredPermissions = ReadyPermission.startup
    store.pause = false
    check.checkRequirements { XCTAssertFalse($0) }
    XCTAssertEqual(store.requests.last, .localNetwork)
  }

  func testHelperNeedsLiveCompatibleServiceAndConsent() async {
    let waiting = ReadyStartupHelper(registration: { _, _ in .approval }, probe: { _ in XCTFail(); return nil })
    let approval = await waiting.verify(install: true)
    XCTAssertEqual(approval, .approval)
    XCTAssertFalse(approval.isReady)

    let absent = ReadyStartupHelper(registration: { install, _ in install ? .enabled("team") : .absent },
                                    probe: { team in
      XCTAssertEqual(team, "team")
      return ReadySensorsHelperService.version
    })
    let passive = await absent.verify(install: false)
    let installed = await absent.verify(install: true)
    XCTAssertFalse(passive.isReady)
    XCTAssertTrue(installed.isReady)

    var attempts = 0
    let starting = ReadyStartupHelper(registration: { _, replace in
      XCTAssertFalse(replace)
      return .enabled("team")
    }, probe: { _ in
      attempts += 1
      return attempts == 1 ? nil : ReadySensorsHelperService.version
    })
    let recovered = await starting.verify(install:true)
    XCTAssertTrue(recovered.isReady)
    XCTAssertEqual(attempts,2)
    XCTAssertNotEqual(ReadySensorsHelperService.version,"3")
    let unresponsive = ReadyStartupHelper(registration: { _, _ in .enabled("team") }, probe: { _ in nil })
    let failed = await unresponsive.verify(install: true)
    XCTAssertFalse(failed.isReady)
    let stale = ReadyStartupHelper(registration: { _, replace in .enabled(replace ? "fresh" : "old") },
                                  probe: { $0 == "fresh" ? ReadySensorsHelperService.version : "3" })
    let before = await stale.verify(install: false)
    let after = await stale.verify(install: true)
    XCTAssertFalse(before.isReady)
    XCTAssertTrue(after.isReady)
    let invalid = ReadyStartupHelper(registration: { _, _ in .failure("unsigned") }, probe: { _ in XCTFail(); return nil })
    let signature = await invalid.verify(install: true)
    XCTAssertEqual(signature, .failure("unsigned"))
  }

  func testDriverControlsFollowRegistrationAndActiveSessions() async {
    for registration in [OpenPCIRegistration.missing, .installed(.engineMinimum),
                         .installed(OpenPCIReleaseVersion(tag: "v1.29.90")), .pending, .finishingUpgrade] {
      let setup = OpenPCISetupCoordinator(readRegistration: { registration })
      await withCheckedContinuation { wait in
        setup.onStatusChanged = { wait.resume() }
        setup.refreshStatus()
      }
      setup.onStatusChanged = nil
      XCTAssertFalse(setup.status.detail.isEmpty)
      XCTAssertEqual(setup.registration, registration)
      switch registration {
      case .missing:
        XCTAssertTrue(setup.canInstall)
        XCTAssertFalse(setup.canUninstall)
      case .installed(let version):
        XCTAssertTrue(setup.canUninstall)
        XCTAssertEqual(setup.canInstall, version != .engineMinimum)
      case .pending, .finishingUpgrade:
        XCTAssertFalse(setup.canInstall)
        XCTAssertFalse(setup.canUninstall)
      }
      setup.changesAllowed = { false }
      XCTAssertFalse(setup.canInstall)
      XCTAssertFalse(setup.canUninstall)
      setup.stop()
    }
  }

  func testRemovalRequiresTheCorrectCommandAndFreshRegistration() {
    let done = #"{"bundleID":"org.openpci.driver","operation":"deactivate","state":"completed"}"#
    func removal(_ output: String, _ status: Int32 = 0, _ registration: OpenPCIRegistration? = .missing) -> OpenPCIInstaller.Removal {
      OpenPCIInstaller.removal(status: status, output: output, registration: registration)
    }
    XCTAssertEqual(removal(done), .removed)
    XCTAssertEqual(removal(done, 0, .installed(.engineMinimum)), .unconfirmed)
    XCTAssertEqual(removal(done, 0, nil), .unconfirmed)
    XCTAssertEqual(removal(done.replacingOccurrences(of: "deactivate", with: "activate")), .unconfirmed)
    XCTAssertEqual(removal(done.replacingOccurrences(of: "driver", with: "other")), .unconfirmed)
    XCTAssertEqual(removal(done.replacingOccurrences(of: "completed", with: "requires-restart"), 4, .pending), .restart)
    XCTAssertEqual(removal(done.replacingOccurrences(of: "completed", with: "needs-user-approval"), 5, .pending), .approval)
    XCTAssertEqual(removal(done, 1), .unconfirmed)
  }
}

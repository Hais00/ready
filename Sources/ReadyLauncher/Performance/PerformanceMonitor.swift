// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import LauncherCore
import ReadySystemSensors
import ServiceManagement

/// The Mac's sensors, from Ready's privileged helper when it is installed and
/// allowed (CPU energy needs root on recent macOS), otherwise read by Ready itself.
final class SystemSensorsProvider:@unchecked Sendable {
  enum HelperState:Equatable {case notInstalled,requiresApproval,enabled,unavailable(String)}
  private let queue=DispatchQueue(label:"app.ready.performance.system",qos:.utility)
  private var local:SystemSensorSampler?
  private var connection:NSXPCConnection?
  private var latest=SystemSensorReading()
  private var helperFailures=0

  static var service:SMAppService{SMAppService.daemon(plistName:ReadySensorsHelperService.plistName)}

  static var helperState:HelperState {
    switch service.status {
    case .enabled:.enabled
    case .requiresApproval:.requiresApproval
    case .notRegistered,.notFound:.notInstalled
    @unknown default:.unavailable(loc("Stato sconosciuto"))
    }
  }
  static func installHelper() throws {try service.register()}
  static func removeHelper() throws {try service.unregister()}
  static func openApprovalSettings(){SMAppService.openSystemSettingsLoginItems()}

  /// The latest reading; asks for a new one in the background.
  func reading()->SystemSensorReading {
    queue.async{[self] in refresh()}
    return queue.sync{latest}
  }

  private func refresh() {
    if Self.helperState == .enabled,helperFailures<5 {
      if connection==nil {
        let c=NSXPCConnection(machServiceName:ReadySensorsHelperService.machServiceName,options:.privileged)
        c.remoteObjectInterface=NSXPCInterface(with:ReadySensorsHelperProtocol.self)
        if let team=ReadySensorsHelperService.ownTeamIdentifier() {
          c.setCodeSigningRequirement(ReadySensorsHelperService.requirement(identifier:ReadySensorsHelperService.helperIdentifier,team:team))
        }
        c.invalidationHandler={[weak self] in self?.queue.async{self?.connection=nil}}
        c.resume();connection=c
      }
      let proxy=connection?.remoteObjectProxyWithErrorHandler{[weak self] _ in
        self?.queue.async{self?.helperFailures+=1;self?.connection?.invalidate();self?.connection=nil}
      } as? ReadySensorsHelperProtocol
      proxy?.readSensors{[weak self] data in
        guard let data,let reading=try? JSONDecoder().decode(SystemSensorReading.self,from:data) else{return}
        self?.queue.async{self?.latest=reading;self?.helperFailures=0}
      }
      // The helper's first reading arrives a second later; until then read here.
      if latest.source=="helper"{return}
    }
    if local==nil{local=SystemSensorSampler()}
    if let reading=local?.sample(){latest=reading}
  }
}

/// Session rings are drained even with the HUD hidden. Only observers
/// request full snapshots and system sensors.
final class PerformanceMonitor:@unchecked Sendable {
  static let shared=PerformanceMonitor()
  static let changed=Notification.Name("app.ready.performance.changed")
  private let queue=DispatchQueue(label:"app.ready.performance",qos:.userInitiated)
  private let system=SystemSensorsProvider()
  /// A mirror forwards snapshots for the controls already mounted by the
  /// launcher. It should not turn on the entire HUD selection by itself.
  enum SensorDemand { case selected, summary, mirror }
  private struct Observer {
    let background: Bool
    let demand: SensorDemand
    let handler: (PerformanceSnapshot) -> Void
  }
  private var observers = [UUID: Observer]()
  private var timer:DispatchSourceTimer?
  private var session:GameTelemetrySession?
  private var measurement: FrameMeasurement?
  private let measurementJobs = DispatchGroup()
  private var gameStarted: UInt64?
  private var lastTick: UInt64?

  /// Follow the game, including hosts without a telemetry file. Reopening
  /// the menu or resetting frame statistics must not restart this clock.
  func trackGame(_ running: Bool) {
    let began = running ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) : nil
    queue.async { [self] in gameStarted = began }
  }
  private var lastSystem=SystemSensorReading(),lastSystemTime:UInt64=0
  private var lastSnapshot=PerformanceSnapshot()
  private var service: (socket: String, file: TelemetryFile)?
  private var gpuInventory: (owner: UUID, profile: GPUCounterProfile)?
  private var systemChannels: Set<String>?

  // Only metadata survives a game. Never reuse the previous game's
  // temperature, clock or load when a reader stops reporting values.
  func acquire(_ profile: GPUCounterProfile, owner: UUID) {
    queue.async { [self] in
      gpuInventory = (owner, profile)
      if session == nil { lastSnapshot.gpuProfile = profile }
    }
  }

  func release(owner: UUID) {
    queue.async { [self] in
      guard gpuInventory?.owner == owner else { return }
      gpuInventory = nil
      if session == nil { lastSnapshot.gpuProfile = nil }
    }
  }

  private var tuningObserver:NSObjectProtocol?,streamObserver:NSObjectProtocol?,sensorObserver:NSObjectProtocol?
  /// Off in previews: what a card allows is saved only from real sessions.
  var remembersCards=true
  private var lastCapabilities=GPUTuningCapabilities()

  private let tuningStore: () -> GPUTuningStore
  private let overlaySettings: () -> PerformanceOverlaySettings

  init(tuningStore: @escaping () -> GPUTuningStore = GPUTuningStore.load,
       overlaySettings: @escaping () -> PerformanceOverlaySettings = { PerformanceOverlaySettings.load() }) {
    self.tuningStore = tuningStore
    self.overlaySettings = overlaySettings
    let center = NotificationCenter.default
    sensorObserver = center.addObserver(forName: PerformanceOverlaySettings.changed, object: nil, queue: nil) { [weak self] _ in
      self?.queue.async { [weak self] in self?.updateSensors() }
    }
    tuningObserver = center.addObserver(forName: GPUTuningStore.changed, object: nil, queue: nil) { [weak self] _ in
      self?.queue.async { [weak self] in self?.applyTuning() }
    }
    streamObserver = center.addObserver(forName: StreamSettings.changed, object: nil, queue: nil) { [weak self] _ in
      self?.applyStream()
    }
  }

  deinit {
    measurement?.finish()
    for observer in [sensorObserver, tuningObserver, streamObserver].compactMap({ $0 }) {
      NotificationCenter.default.removeObserver(observer)
    }
  }

  /// A Mac/Apple game or a title on a second card must never change this
  /// owner's settings or inherit its counters. Socket names are per launch.
  private var usesService: Bool {
    guard let service else { return false }
    return session == nil || session?.gpuService == service.socket
  }

  func attachService(_ file: TelemetryFile, socket: String) {
    queue.async { [self] in
      service?.file.requestSensors([])
      service = (socket, file)
      if usesService { lastSnapshot = PerformanceSnapshot() }
      lastCapabilities = GPUTuningCapabilities()
      updateSensors()
      applyTuning()
    }
  }

  /// The driver has finished discovery. Make the inventory available to
  /// the library even before a view subscribes, without a polling timer.
  func serviceReady(socket: String) {
    queue.async { [self] in
      guard service?.socket == socket, session == nil else { return }
      var snapshot = PerformanceSnapshot()
      readService(into: &snapshot, now: clock_gettime_nsec_np(CLOCK_UPTIME_RAW))
      if ProcessInfo.processInfo.environment["READY_HUD_VERIFY"] == "1", let card = snapshot.gpuProfile {
        let line = "READY_GPU_INVENTORY v1 \(card.vendor) \(card.device) \(card.driver) \(card.supported) \(card.retry)\n"
        FileHandle.standardError.write(Data(line.utf8))
      }
      rememberCapabilities(snapshot)
      lastSnapshot = snapshot
    }
  }

  private func readService(into snapshot: inout PerformanceSnapshot, now: UInt64) {
    guard let service else { return }
    snapshot.usesGPUService = true
    service.file.readGPU(into: &snapshot, now: now)
  }

  func detachService(socket: String) {
    queue.async { [self] in
      guard service?.socket == socket else { return }
      if usesService { lastSnapshot = PerformanceSnapshot() }
      service?.file.requestSensors([])
      service = nil
      lastCapabilities = GPUTuningCapabilities()
    }
  }

  /// Frame markers remain a property of the title. Hardware reads follow
  /// the first and last observer even while the library owns the driver.
  private func updateSensors() {
    var settings = overlaySettings()
    if !observers.values.contains(where: { $0.demand == .selected }) {
      settings.sensors.removeAll { $0.hasPrefix("gpu.") }
    }
    if observers.values.contains(where: { $0.demand == .summary }), !settings.sensors.contains("gpu.load") {
      settings.sensors.append("gpu.load")
    }
    if measurement != nil { settings.sensors.append(contentsOf: FrameMeasurementPlan.sensors) }
    let visible = !observers.isEmpty || measurement != nil
    session?.updateSensors(settings, visible: visible)
    service?.file.requestSensors(visible && usesService ? settings.sensors : [])
  }

  /// Called on the main queue when a session's game starts.
  func begin(_ telemetry:GameTelemetrySession, measurement plan: FrameMeasurementPlan? = nil) {
    queue.async { [self] in
      measurement?.finish()
      session=telemetry;lastCapabilities=GPUTuningCapabilities()
      service?.file.forgetReadings()
      measurement = plan.flatMap {
        FrameMeasurement(plan: $0, framesPath: telemetry.path,
                         gpuPath: usesService ? service?.file.path : nil)
      }
      if let measurement {
        measurementJobs.enter()
        measurement.start { [weak self, weak measurement, measurementJobs] in
          measurementJobs.leave()
          self?.queue.async { [weak self, weak measurement] in
            guard let self, let measurement, self.measurement === measurement else { return }
            self.measurement = nil
            self.updateSensors()
          }
        }
      }
      updateSensors()
      applyTuning()
      lastSnapshot=PerformanceSnapshot()
      if timer == nil { start() }
    }
    applyStream()
    NotificationCenter.default.post(name:Self.changed,object:self)
  }
  func applyStream() {
    let stream = StreamSettings.load()
    queue.async { [self] in session?.setStreamPolicy(stream) }
  }

  private func applyTuning() {
    guard remembersCards, service != nil || session != nil else { return }
    let store = tuningStore()
    if usesService, let session {
      service?.file.setTuning(store.profile(forGame: session.gameID).requestText)
    } else {
      service?.file.setTuning(store.libraryRequest)
      if let session { session.setTuning(store.profile(forGame: session.gameID).requestText) }
    }
  }

  /// The running game, if any (id, title).
  var currentGame:(id:String,title:String)? {
    queue.sync{session.flatMap{s in s.gameID.map{($0,s.gameTitle ?? $0)}}}
  }
  func end(_ telemetry:GameTelemetrySession) {
    queue.async { [self] in
      if session === telemetry {
        measurement?.finish()
        measurement = nil
        session=nil
        updateSensors()
        applyTuning()
        var library = PerformanceSnapshot()
        library.gpuProfile = gpuInventory?.profile
        readService(into: &library, now: clock_gettime_nsec_np(CLOCK_UPTIME_RAW))
        lastSnapshot = library
        if observers.isEmpty { timer?.cancel();timer=nil }
      }
      telemetry.close()
    }
    NotificationCenter.default.post(name:Self.changed,object:self)
  }
  var hasSession:Bool{queue.sync{session != nil}}
  /// Called at application exit only. The game and HUD never wait for disk I/O.
  @discardableResult
  func finishMeasurements(timeout: DispatchTime = .now() + 2) -> Bool {
    let done = DispatchSemaphore(value: 0)
    queue.async { [self] in
      measurement?.finish()
      measurementJobs.notify(queue: .global(qos: .utility)) { done.signal() }
    }
    return done.wait(timeout: timeout) == .success
  }
  func resetFrameStatistics(){queue.async{[self] in session?.resetStatistics()}}
  var latest:PerformanceSnapshot{queue.sync{lastSnapshot}}

  /// HANDLER runs on the main queue with every new snapshot until the token is released.
  func observe(_ demand: SensorDemand = .selected, _ handler:@escaping(PerformanceSnapshot)->Void)->PerformanceObservation {
    register(background: false, demand: demand, handler)
  }

  /// Native direct HUD only. No UI, queue.sync or calls back to this monitor
  /// are allowed during delivery on the serial telemetry queue.
  func observeNativeHUD(_ handler: @escaping @Sendable (PerformanceSnapshot) -> Void) -> PerformanceObservation {
    register(background: true, handler)
  }

  private func register(background: Bool, demand: SensorDemand = .selected,
                        _ handler: @escaping (PerformanceSnapshot) -> Void) -> PerformanceObservation {
    let id=UUID()
    queue.async{[self] in
      observers[id] = Observer(background: background, demand: demand, handler: handler)
      updateSensors()
      if timer==nil{start()}
      else if observers.count == 1 { timer?.schedule(deadline:.now(),repeating:.milliseconds(100),leeway:.milliseconds(10)) }
    }
    return PerformanceObservation{[weak self] in self?.queue.async{self?.remove(id)}}
  }
  private func remove(_ id:UUID) {
    guard observers.removeValue(forKey: id) != nil else { return }
    updateSensors()
    if observers.isEmpty {
      lastTick = nil
      if session == nil { timer?.cancel(); timer=nil }
      else { timer?.schedule(deadline:.now() + 2,repeating:.seconds(2),leeway:.milliseconds(100)) }
    }
  }
  private func start() {
    let timer=DispatchSource.makeTimerSource(queue:queue)
    if observers.isEmpty { timer.schedule(deadline:.now()+2,repeating:.seconds(2),leeway:.milliseconds(100)) }
    else { timer.schedule(deadline:.now(),repeating:.milliseconds(100),leeway:.milliseconds(10)) }
    timer.setEventHandler{[weak self] in self?.tick()}
    self.timer=timer;timer.resume()
  }
  private func rememberCapabilities(_ snapshot: PerformanceSnapshot) {
    guard remembersCards, !snapshot.tuningCapabilities.isEmpty,
          snapshot.tuningCapabilities != lastCapabilities, snapshot.hasGPU else { return }
    lastCapabilities = snapshot.tuningCapabilities
    let key = GPUTuningStore.cardKey(vendor: snapshot.gpuVendor, device: snapshot.gpuDevice)
    let text = snapshot.tuningCapabilities.values.map { "\($0.key)=\($0.value)" }.sorted().joined(separator: "\n")
    DispatchQueue.main.async { GPUTuningStore.update { $0.cards[key] = text; $0.lastCard = key } }
  }

  private func tick() {
    if observers.isEmpty { lastTick = nil; session?.collectFrames(); return }
    var snapshot=PerformanceSnapshot()
    let now=clock_gettime_nsec_np(CLOCK_UPTIME_RAW)
    // Ten turns a second. After a pause the counters on screen were frozen, whatever they showed.
    if let last = lastTick, now - last >= 1_000_000_000 {
      FileHandle.standardError.write(Data("READY_SENSORS late ms=\((now - last) / 1_000_000)\n".utf8))
    }
    lastTick = now
    if now-lastSystemTime>=1_000_000_000 {
      lastSystemTime=now
      let provider=system
      DispatchQueue.global(qos:.utility).async{[weak self] in
        let reading=provider.reading()
        self?.queue.async { [weak self] in
          guard let self else { return }
          if reading.source != self.lastSystem.source { self.systemChannels = nil }
          self.lastSystem = reading
          if !reading.values.isEmpty || !reading.texts.isEmpty {
            var channels = self.systemChannels ?? []
            channels.formUnion(reading.values.keys)
            channels.formUnion(reading.texts.keys)
            self.systemChannels = channels
          }
        }
      }
    }
    session?.update(&snapshot)
    if let gameStarted, now >= gameStarted { snapshot.sessionSeconds = (now - gameStarted) / 1_000_000_000 }
    if usesService {
      readService(into: &snapshot, now: now)
    } else if session == nil {
      snapshot.gpuProfile = gpuInventory?.profile
    } else if let profile = snapshot.gpuProfile, let current = gpuInventory,
              current.profile.vendor == profile.vendor, current.profile.device == profile.device,
              current.profile.driver == profile.driver {
      gpuInventory = (current.owner, profile)
    }
    rememberCapabilities(snapshot)
    snapshot.systemChannels = systemChannels
    snapshot.values.merge(lastSystem.values){a,_ in a}
    // ReadySystemSensors has no LauncherCore: its words (thermal state, memory pressure) are translated here.
    snapshot.texts.merge(lastSystem.texts.mapValues{loc($0)}){a,_ in a}
    lastSnapshot=snapshot
    for observer in observers.values where observer.background { observer.handler(snapshot) }
    let handlers = observers.values.filter { !$0.background }.map(\.handler)
    if !handlers.isEmpty { DispatchQueue.main.async { for handler in handlers { handler(snapshot) } } }
  }
}

final class PerformanceObservation {
  private var cancel:(()->Void)?
  init(_ cancel:@escaping()->Void){self.cancel=cancel}
  func invalidate(){cancel?();cancel=nil}
  deinit{invalidate()}
}

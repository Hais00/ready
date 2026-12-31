import AppKit
// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import LauncherCore
import ReadyHostedView
import Darwin
import CryptoKit

enum SessionStopOrigin:String {
  case cancelled,requested,gameClose,windowClose,launchCancelled,presentationFailure
  case steamInvalidated,externalGPUInvalidated,appleExternalOutputInvalidated
  case accountChanged,initializationTimeout,jobRecovery,cleanup
}

/// An internal capability created by an authenticated backend, never decoded
/// from store JSON or launch environment variables. A fixture is not a licence.
struct SteamKeeperHandoff {
  let input: FileHandle
  let didSpawn: () throws -> Void
}
protocol SteamGameSessionLease: AnyObject {
  var keepsWineResident: Bool { get }
  var sessionID: UUID { get }
  var profile: UUID { get }
  var gameID: UInt32 { get }
  var platform: GamePlatform { get }
  var isReady: Bool { get }
  var keeperArguments: [String] { get }
  var onInvalidated: (() -> Void)? { get set }
  func validatedEnvironment(game: Game, variant: GameVariant, profile: UUID) throws -> [String: String]
  func keeperInput(prefixLease: FileHandle) throws -> SteamKeeperHandoff
  func takeGameHealthReadFD() throws -> Int32
  func stop()
  func stop(completion: @escaping () -> Void)
}
extension SteamGameSessionLease {
  var keepsWineResident: Bool { false }
  // Simple fixtures/leases have no asynchronous process to reap. Real native
  // hosts override this barrier and complete only after process AND reader EOF.
  func stop(completion: @escaping () -> Void) { stop(); completion() }
}

/// Delayed preparation is deliberately separate from a verified launch lease.
@MainActor protocol SteamWineGamePreparing: AnyObject {
  nonisolated var residentEnvironment: ReadyResidentWindowsEnvironment? { get }
  var profile: UUID {get}
  var gameID: UInt32 {get}
  var platform: GamePlatform {get}
  /// Before prepareLease: the controller bus this session may read.
  func useControllerBus(_ address: String)
  func prepareLease(prefix:URL,wine:URL,wineserver:URL,profile:UUID,sessionID:UUID,
    prefixLeaseHandle:FileHandle,
    completion:@escaping @MainActor(Result<SteamGameSessionLease,Error>)->Void)
  func prepareLease(prefix:URL,wine:URL,wineserver:URL,profile:UUID,sessionID:UUID,
    prefixLeaseHandle:FileHandle,presentationReadRoots:[URL],
    completion:@escaping @MainActor(Result<SteamGameSessionLease,Error>)->Void)
  func cancel()
  func stop(completion:@escaping()->Void)
}
extension SteamWineGamePreparing {
  nonisolated var residentEnvironment: ReadyResidentWindowsEnvironment? { nil }
  func useControllerBus(_ address: String) {}
  func prepareLease(prefix:URL,wine:URL,wineserver:URL,profile:UUID,sessionID:UUID,
    prefixLeaseHandle:FileHandle,presentationReadRoots:[URL],
    completion:@escaping @MainActor(Result<SteamGameSessionLease,Error>)->Void){
    guard presentationReadRoots.isEmpty else{
      completion(.failure(LauncherError.unavailable(loc("Il componente Steam non supporta i percorsi grafici selezionati."))));return
    }
    prepareLease(prefix:prefix,wine:wine,wineserver:wineserver,profile:profile,sessionID:sessionID,
      prefixLeaseHandle:prefixLeaseHandle,completion:completion)
  }
}

/// Owns an initialized, authenticated Windows environment independently of any
/// game. Only the trusted prewarm path constructs it; no PID/socket is adopted.
final class ReadyResidentWindowsEnvironment: @unchecked Sendable {
  let profile: UUID
  let prefix: URL
  let runtimeIdentity: String
  let engine: GraphicsEngine
  let wine: URL
  let wineserver: URL
  let backend: SteamGameSessionLease
  private let graphicsFamily:String?
  private let lock = NSLock()
  private var lease: PrefixLease?
  private var stopping = false
  init(profile: UUID, prefix: URL, runtime: RuntimeConfiguration, engine: GraphicsEngine,
    lease: PrefixLease, backend: SteamGameSessionLease) throws {
    self.profile=profile;self.prefix=prefix;runtimeIdentity=runtime.runtimeIdentity;self.engine=engine
    graphicsFamily=runtime.residentGraphicsFamily
    wine=try runtime.selectedWineLoader(engine: engine)
    guard let server=runtime.engineWineServers?[engine.rawValue] ?? runtime.wineServer else { throw LauncherError.invalid(loc("Wineserver assente.")) }
    wineserver=URL(fileURLWithPath:server).resolvingSymlinksInPath()
    self.lease=lease;self.backend=backend
  }
  var isReady: Bool { lock.lock();defer{lock.unlock()};return !stopping && lease != nil && backend.isReady }
  func borrow(profile: UUID) throws -> PrefixLease {
    lock.lock();defer{lock.unlock()}
    guard self.profile==profile,!stopping,backend.isReady,let lease else { throw LauncherError.unavailable(loc("Il servizio Windows non è pronto.")) }
    return try lease.borrow()
  }
  func matches(_ plan: LaunchPlan, runtime: RuntimeConfiguration) -> Bool {
    isReady && matchesConfiguration(plan,runtime:runtime)
  }
  /// Parking changes account availability, not the installed Wine environment.
  /// Reuse selection must not tear down wineserver before requesting LogOn.
  func matchesConfiguration(_ plan: LaunchPlan, runtime: RuntimeConfiguration) -> Bool {
    guard case .local(let planEngine) = plan.graphicsExecution else { return false }
    return runtimeIdentity==runtime.runtimeIdentity
      && (engine==planEngine || (graphicsFamily=="kosmic-apple-v1" && runtime.residentGraphicsFamily==graphicsFamily && [.vulkanKosmic,.d3dMetal].contains(planEngine)))
      && (try? runtime.selectedWineLoader(engine:planEngine))==wine
      && URL(fileURLWithPath:runtime.engineWineServers?[planEngine.rawValue] ?? runtime.wineServer ?? "").resolvingSymlinksInPath()==wineserver
  }
  func stop(completion: @escaping () -> Void = {}) {
    lock.lock();stopping=true;lock.unlock()
    backend.stop { [self] in lock.lock();lease=nil;lock.unlock();completion() }
  }
}

/// Created by the launcher's explicit presentation experiment, never store JSON.
struct SessionPresentationOverlay {
  let toggle:()->Void
  let move:(Int)->Void
  let confirm:()->Void
  let resume:()->Void
}
/// Wine keeps its real driver objects. These pinned files describe the separate
/// driver bridge path; they are never interpreted as native-game DYLD injection.
struct SessionWinePresentationBinding {
  let launcher:URL
  let launcherSHA256:String
  let loader:URL
  let loaderSHA256:String
  let driver:URL
  let driverSHA256:String
  let driverPE:URL
  let driverPESHA256:String
  let windowsExecutable:URL
  let windowsExecutableSHA256:String
  var windowSessions:Bool=false
}
/// Ready's in-process engine (ReadyEngine.app) shown inside Ready's window. The engine's own Wine
/// (Engine/Wine/patches/0002-ready-hosted-presentation.patch) loads the bridge bundled in the
/// engine in the game's process and hands Ready the game's layer; no injection, no loader swap.
struct SessionEnginePresentationBinding {
  /// Canonical ReadyEngine executable: the hosted view admits only this process image.
  let engine:URL
  /// The game's Windows executable (canonical Unix path); its process is the one shown.
  let windowsExecutable:URL
  /// ReadyEngine.app/Contents/Frameworks/libReadyWineHostedBridge.dylib
  var bridge:URL {engine.deletingLastPathComponent().deletingLastPathComponent()
    .appendingPathComponent("Frameworks/libReadyWineHostedBridge.dylib")}
  var hostedPE:String {"Z:"+windowsExecutable.path.replacingOccurrences(of:"/",with:"\\")}
}
struct SessionGamePresentation {
  var nativeGPU: NativeGamePreflight?
  var nativeMetalRegistryID: UInt64?
  var enableNativeDisplay: ((UInt64) -> Bool)?
  var enableNativePyrowave: (() -> Bool)?
  var observeNativeWindow: ((GameTelemetrySession) -> Void)?
  let environment:[String:String]
  let shim:URL
  let shimSHA256:String
  let keepLauncherWindow:Bool
  let stop:()->Void // Main queue; called once after producer/Steam cleanup.
  let overlay:SessionPresentationOverlay?
  let wineBinding:SessionWinePresentationBinding?
  let engineBinding:SessionEnginePresentationBinding?
  let didSpawn:(()->Void)?
  let localFrameUploadLease:SessionLocalAppleExternalOutputLease?
  /// In-process engine (main queue): total frames its presentation layer has
  /// shown in Ready's window; returns false when no more counts are needed.
  let engineFramesShown:((UInt64)->Bool)?
  fileprivate let identity=UUID()
  init(environment:[String:String],shim:URL,shimSHA256:String,keepLauncherWindow:Bool,stop:@escaping()->Void,overlay:SessionPresentationOverlay?=nil,wineBinding:SessionWinePresentationBinding?=nil,engineBinding:SessionEnginePresentationBinding?=nil,didSpawn:(()->Void)?=nil,localFrameUploadLease:SessionLocalAppleExternalOutputLease?=nil,engineFramesShown:((UInt64)->Bool)?=nil){
    self.environment=environment;self.shim=shim;self.shimSHA256=shimSHA256;self.keepLauncherWindow=keepLauncherWindow;self.stop=stop
    self.overlay=overlay;self.wineBinding=wineBinding;self.engineBinding=engineBinding;self.didSpawn=didSpawn;self.localFrameUploadLease=localFrameUploadLease
    self.engineFramesShown=engineFramesShown
  }
}

/// A direct external-monitor output lease. It deliberately carries no
/// SessionWinePresentationBinding because that binding describes local Metal.
/// The PID callback identifies ReadySessionHost, not the Wine/Vulkan client.
/// Provider stop completion is the barrier before Ready releases the game prefix.
final class SessionExternalGPUPresentationLease {
  let mode: ExternalGPUPresentationMode
  let route: ExternalGPUExecutionRoute
  let adapterUUID: String
  let sessionID: UUID
  let connectionGeneration: UInt64
  let controlSessionID: UInt64
  let serverGeneration: UInt64
  let readRoots: [URL]
  private let stopHandler: (@escaping () -> Void) -> Void
  private let didSpawnHandler: (Int32) -> Void
  private let lock = NSLock()
  private enum StopState: Equatable { case active, stopping, stopped }
  private var stopState: StopState = .active
  private var stopCallbacks = [() -> Void]()
  private var spawnReported = false

  init(
    plan: ExternalGPULaunchPlan, readRoots: [URL],
    didSpawn: @escaping (Int32) -> Void = { _ in },
    stop: @escaping (@escaping () -> Void) -> Void
  ) {
    mode = plan.presentationMode
    route = plan.route
    adapterUUID = plan.adapter.deviceUUID
    sessionID = plan.sessionID
    connectionGeneration = plan.connectionGeneration
    controlSessionID = plan.controlSessionID
    serverGeneration = plan.serverGeneration
    self.readRoots = readRoots
    didSpawnHandler = didSpawn
    stopHandler = stop
  }

  func didSpawn(supervisorPID: Int32) {
    lock.lock()
    guard stopState == .active, !spawnReported, supervisorPID > 0 else { lock.unlock(); return }
    spawnReported = true
    let handler = didSpawnHandler
    lock.unlock()
    handler(supervisorPID)
  }

  /// Stop is idempotent and completion-based. The first call asks the output
  /// provider to drain; every caller completes only after the provider releases it.
  func stop(completion: @escaping () -> Void) {
    let beginStop: Bool
    var completeImmediately = false
    lock.lock()
    switch stopState {
    case .active:
      stopState = .stopping
      stopCallbacks.append(completion)
      beginStop = true
    case .stopping:
      stopCallbacks.append(completion)
      beginStop = false
    case .stopped:
      completeImmediately = true
      beginStop = false
    }
    lock.unlock()
    if completeImmediately { completion(); return }
    if beginStop { stopHandler { [weak self] in self?.completeStop() } }
  }

  private func completeStop() {
    let callbacks: [() -> Void]
    lock.lock()
    guard stopState == .stopping else { lock.unlock(); return }
    stopState = .stopped
    callbacks = stopCallbacks
    stopCallbacks.removeAll()
    lock.unlock()
    callbacks.forEach { $0() }
  }
}

/// A local Apple-renderer output lease. The provider waits for the first real
/// frame only after Wine has spawned, and must finish its release barrier before
/// SessionManager gives the prefix lease back.
final class SessionLocalAppleExternalOutputObservation {
  private let cancellation: () -> Void
  private let lock = NSLock()
  private var cancelled = false
  init(cancel: @escaping () -> Void) { cancellation = cancel }
  func cancel() {
    lock.lock()
    guard !cancelled else { lock.unlock(); return }
    cancelled = true
    lock.unlock()
    cancellation()
  }
  deinit { cancel() }
}

final class SessionLocalAppleExternalOutputLease {
  let admission: AppleExternalOutputAdmission?
  let readRoots: [URL]
  let isComponentDiagnostic: Bool
  /// The same callback context the hosted Wine controller registers with
  /// RHGHostEnableWineExternalFrameOutput before Wine can connect.
  let frameUploadClient: ReadyIOSurfaceUploadClient?
  private let attachHandler: (Int32, @escaping (Result<Void, Error>) -> Void) -> Void
  private let stopHandler: (@escaping () -> Void) -> Void
  /// Provider registration and teardown are serialized so stop cannot race
  /// ahead of a queued post-spawn attach registration.
  private let providerQueue = DispatchQueue(label: "ready.session.apple-external-output-provider")
  private let lock = NSLock()
  private enum State: Equatable { case prepared, waiting, attached, attachmentFailed, stopping, stopped }
  private var state: State = .prepared
  private var spawnReported = false
  private var attachmentCompletion: ((Result<Void, Error>) -> Void)?
  private var stopCompletions = [() -> Void]()

  /// `attachAfterSpawn` must register its async producer-attachment watcher and
  /// return promptly. The serial provider queue calls stop after registration.
  init(
    admission: AppleExternalOutputAdmission, readRoots: [URL],
    frameUploadClient: ReadyIOSurfaceUploadClient? = nil,
    attachAfterSpawn: @escaping (Int32, @escaping (Result<Void, Error>) -> Void) -> Void,
    stop: @escaping (@escaping () -> Void) -> Void
  ) {
    self.admission = admission
    self.readRoots = readRoots
    self.frameUploadClient = frameUploadClient
    isComponentDiagnostic = false
    attachHandler = attachAfterSpawn
    stopHandler = stop
  }

  init(
    componentDiagnosticClient: ReadyIOSurfaceUploadClient,
    attachAfterSpawn: @escaping (Int32, @escaping (Result<Void, Error>) -> Void) -> Void,
    stop: @escaping (@escaping () -> Void) -> Void
  ) {
    admission = nil
    readRoots = []
    frameUploadClient = componentDiagnosticClient
    isComponentDiagnostic = true
    attachHandler = attachAfterSpawn
    stopHandler = stop
  }

  /// `supervisorPID` belongs to ReadySessionHost. The provider must wait for
  /// the bridge's real frame-producer attachment, not treat that PID as the
  /// Wine game process or as proof that pixels exist.
  func didSpawn(
    supervisorPID: Int32, completion: @escaping (Result<Void, Error>) -> Void
  ) {
    lock.lock()
    guard state == .prepared, !spawnReported, supervisorPID > 0 else {
      lock.unlock()
      completion(.failure(LauncherError.unavailable(loc("External output lease was not ready for process attachment."))))
      return
    }
    spawnReported = true
    state = .waiting
    attachmentCompletion = completion
    lock.unlock()

    // The bridge must report a real producer attachment within this bounded
    // window. Timing out here never fabricates frame evidence or stops teardown.
    DispatchQueue.global(qos: .userInitiated).asyncAfter(deadline: .now() + 15) { [weak self] in
      self?.finishAttachment(.failure(
        LauncherError.unavailable(loc("The Apple frame producer did not attach to the selected external display."))))
    }
    providerQueue.async { [weak self] in
      guard let self, self.canBeginAttachment else { return }
      self.attachHandler(supervisorPID) { [weak self] result in self?.finishAttachment(result) }
    }
  }

  private var canBeginAttachment: Bool {
    lock.lock()
    defer { lock.unlock() }
    return state == .waiting
  }

  private func finishAttachment(_ result: Result<Void, Error>) {
    lock.lock()
    guard state == .waiting else { lock.unlock(); return }
    if case .success = result { state = .attached } else { state = .attachmentFailed }
    let callback = attachmentCompletion
    attachmentCompletion = nil
    lock.unlock()
    callback?(result)
  }

  /// Idempotent: every caller waits until the provider has stopped consuming
  /// frames and released its bridge resources.
  func stop(completion: @escaping () -> Void) {
    let beginStop: Bool
    var completeImmediately = false
    var pendingAttachment: ((Result<Void, Error>) -> Void)?
    lock.lock()
    switch state {
    case .stopping:
      stopCompletions.append(completion)
      beginStop = false
    case .stopped:
      completeImmediately = true
      beginStop = false
    case .prepared, .waiting, .attached, .attachmentFailed:
      stopCompletions.append(completion)
      pendingAttachment = attachmentCompletion
      attachmentCompletion = nil
      state = .stopping
      beginStop = true
    }
    lock.unlock()
    if completeImmediately { completion(); return }
    pendingAttachment?(.failure(LauncherError.unavailable(loc("The external output lease stopped before frame attachment completed."))))
    if beginStop {
      providerQueue.async { [weak self] in
        guard let self else { return }
        self.stopHandler { [weak self] in self?.completeStop() }
      }
    }
  }

  private func completeStop() {
    lock.lock()
    guard state == .stopping else { lock.unlock(); return }
    state = .stopped
    let callbacks = stopCompletions
    stopCompletions.removeAll()
    lock.unlock()
    callbacks.forEach { $0() }
  }
}

private final class PresentationReply {
  let signal=DispatchSemaphore(value:0)
  private let lock=NSLock()
  private var result:Result<SessionGamePresentation?,Error>?
  private var answered=false,abandoned=false,taken=false
  private var accepted:UUID?,stopped=Set<UUID>()
  func receive(_ value:Result<SessionGamePresentation?,Error>){
    lock.lock()
    if !answered && !abandoned {
      answered=true;result=value
      if case .success(let cap)=value{accepted=cap?.identity}
      lock.unlock();signal.signal();return
    }
    let late:SessionGamePresentation?
    if case .success(let cap)=value,let cap,cap.identity != accepted,stopped.insert(cap.identity).inserted{late=cap}else{late=nil}
    lock.unlock()
    if let late{DispatchQueue.main.async{late.stop()}}
  }
  func abandon(){
    lock.lock();abandoned=true
    let value:SessionGamePresentation?
    if !taken,case .success(let cap)?=result,let cap,stopped.insert(cap.identity).inserted{value=cap}else{value=nil}
    result=nil;lock.unlock()
    if let value{DispatchQueue.main.async{value.stop()}}
  }
  func take()throws->SessionGamePresentation? {
    lock.lock();defer{lock.unlock()}
    guard !abandoned,!taken,let result else{throw LauncherError.failed(loc("Presentazione del gioco annullata."))}
    taken=true;self.result=nil;return try result.get()
  }
}

/// A late capability must be stopped if cancellation won the preparation race.
private final class SteamWinePreparationReply {
  let signal=DispatchSemaphore(value:0)
  private let lock=NSLock()
  private var result:Result<SteamGameSessionLease,Error>?
  private var abandoned=false,answered=false
  private var accepted: ObjectIdentifier?
  func receive(_ value:Result<SteamGameSessionLease,Error>){
    lock.lock()
    if abandoned || answered{
      let late:SteamGameSessionLease?
      if case .success(let lease)=value,ObjectIdentifier(lease) != accepted{late=lease}else{late=nil}
      lock.unlock();if let late{DispatchQueue.main.async{late.stop()}};return
    }
    answered=true
    if case .success(let lease)=value{accepted=ObjectIdentifier(lease)}
    result=value;lock.unlock();signal.signal()
  }
  func abandon(){
    lock.lock();abandoned=true;let pending=result;result=nil;lock.unlock()
    if case .success(let lease)?=pending{DispatchQueue.main.async{lease.stop()}}
    signal.signal()
  }
  func take()throws->SteamGameSessionLease{
    lock.lock();defer{lock.unlock()}
    guard !abandoned,let value=result else{throw LauncherError.failed(loc("Preparazione Steam annullata."))}
    result=nil;return try value.get()
  }
}

/// Main-queue lifecycle + a worker for prefix initialization. Every Wine process is supervised.
final class SessionManager {
  struct LinuxPresentation {
    let sockets: URL
    let overlay: SessionPresentationOverlay
    /// Stop accepting frames on the resident renderer. The AppKit endpoint
    /// and session lease remain alive until the supervisor exits.
    let releaseResidentFrames: () -> Void
    let stop: () -> Void
    /// The first frame and its supervisor lease have both been admitted.
    var admitForeground: (() -> Void)?
    /// The WSD endpoint and every game audio peer use this title's clock.
    /// Install it before a resident or separate Wine host can open a stream.
    var prepareAudio: ((GameTelemetrySession) -> Void)?
    var installCounters: ((GameTelemetrySession, URL) -> Bool)?
    var needsDirectHUD = false
    var qtHUD: (@MainActor (Data) -> Bool)?
    var runResident: ((Data, LinuxSteamPlayLease?, @escaping (Int32) -> Void) throws -> Void)?
    var stopResident: (() -> Void)?
    /// Host-only setup for a title in its own process. Neither the owner
    /// socket nor the counters path belongs to the guest launch request.
    var gpuService: String?
    var usesNVIDIA = false
    /// What draws the title on the Mac's own GPU. Nil: a card does.
    var renderer: EngineRenderer?
    var prepareHost: (([String: String], GameTelemetrySession?) -> Void)?
    /// The process above Wine when the title does not run inside Ready.
    var supervisorPID: (() -> pid_t?)?
  }

  private enum Phase { case idle, initializing, playing, stopping }
  private final class Context {
    let id: UUID
    let game: Game
    let variant: GameVariant
    let profile: UUID
    let runtime: RuntimeConfiguration
    let prefix: URL?
    let directory: URL
    let host: URL
    var canOwnOpenPCI = false
    var nativeRoute = NativeInProcess.Route.separate
    var nativeTitleKey: String { profile.uuidString + "\n" + game.id }
    let extraArguments: [String]
    let extraEnvironment: [String: String]
    /// The player's parameters for this executable (Opzioni › Avvio); their
    /// arguments already lead `extraArguments`.
    let userLaunch: LaunchParameters?
    let linuxWine: ReadyLinuxWineProfile?
    var linuxAdmission: ReadyLinuxLaunchAdmission?
    var linuxPresentation: LinuxPresentation?
    var linuxRenderer: Process?
    // Main-thread state. No Darwin Process object belongs to a resident title.
    var linuxResidentRunning = false
    private(set) var linuxCloseRequested = false
    func requestResidentClose() {
      // Cancellation can race with admission and cleanup. Arm one deadline
      // for this guest and keep the presentation alive until its exit.
      guard linuxResidentRunning, !linuxCloseRequested, let close = linuxPresentation?.stopResident else { return }
      linuxCloseRequested = true
      close()
    }
    var linuxSteam: LinuxSteamWineSession?
    var afterLinuxExit: (() -> Void)?
    var hostedOverlay: SessionPresentationOverlay? { linuxPresentation?.overlay ?? presentation?.overlay }
    var epicOwnershipToken: Data?
    var epicTokenFile: URL?
    let externalGPURequest: ExternalGPUExecutionRequest?
    let localAppleExternalOutputRequest: AppleExternalOutputRequest?
    let localAppleExternalOutputValidator:
      ((AppleExternalOutputRequest, Game, GameVariant, RuntimeConfiguration, GraphicsEngine) throws -> AppleExternalOutputAdmission)?
    let localAppleExternalOutputRevalidator: ((AppleExternalOutputAdmission) throws -> Void)?
    let localAppleExternalOutputObserverRegistrar:
      ((AppleExternalOutputAdmission, @escaping (Error) -> Void) throws -> SessionLocalAppleExternalOutputObservation)?
    let localAppleExternalOutputPreparer:
      ((AppleExternalOutputAdmission, LaunchPlan) throws -> SessionLocalAppleExternalOutputLease)?
    var externalGPULaunchPlan: ExternalGPULaunchPlan?
    var externalGPUObservation: ExternalGPUSessionObservation?
    var externalGPUReadRoots = [URL]()
    var externalGPUPresentationPreparer:
      ((ExternalGPULaunchPlan, [URL]) throws -> SessionExternalGPUPresentationLease)?
    var externalGPUPresentation: SessionExternalGPUPresentationLease?
    var externalGPUStopStarted = false
    var localAppleExternalOutputAdmission: AppleExternalOutputAdmission?
    var localAppleExternalOutputObservation: SessionLocalAppleExternalOutputObservation?
    var localAppleExternalOutputReadRoots = [URL]()
    var localAppleExternalOutput: SessionLocalAppleExternalOutputLease?
    var localAppleExternalOutputStopStarted = false
    var steamSession: SteamGameSessionLease?
    let winePreparation: SteamWineGamePreparing?
    let residentEnvironment: ReadyResidentWindowsEnvironment?
    let prewarm: ((Result<ReadyResidentWindowsEnvironment, Error>) -> Void)?
    var steamHandoff: SteamKeeperHandoff?
    var wineJob: WineGameJobComponent?
    var wineMediaEnvironment:[String:String]=[:]
    var wineJobState: URL?
    var jobRecoveryRequested=false
    var presentation:SessionGamePresentation? // Worker publishes before spawn; Main owns cleanup.
    var nativeGPU: ReadyNativeGPUChannel?
    var nativeGPUReceipt: [String: Any]?
    var directHUDObservation: PerformanceObservation?
    var directHUDRevision: UInt64 = 0
    var directAtlas: ResidentHUDAtlas?
    var hudSettingsObservers: [NSObjectProtocol] = []
    var directHUDFile: URL { directory.appendingPathComponent("present-layers.bin") }
    var telemetry:GameTelemetrySession? // In-process engine: live GPU sensors and frame times.
    var completion: ((Result<Void, Error>) -> Void)?  // Accessed on the main queue only.
    var reportedStart = false
    var gameExitStatus:Int32?
    var pendingExit: Int32?
    var finishing = false  // Main-queue-only exit de-duplication.
    /// Darwin Wine: EAC's bootstrapper reported that its module could not load (main queue only).
    var antiCheatFailed = false
    var antiCheatWatch: DispatchSourceTimer?
    var cleaning = false, cleanupCompleted = false  // Main-queue-only barrier ownership.
    var selectedEngine: GraphicsEngine?
    /// Ready's engine on the Mac's own GPU: what draws this session. Nil when a card does.
    var renderer: EngineRenderer?
    /// What it was chosen for (Darwin Wine).
    var rendererNeeds: (apis: [String], architecture: BinaryArchitecture) = ([], .unknown)
    var logURL: URL?
    var gameLogOffset: UInt64 = 0
    var lease: PrefixLease?  // Worker owns until it publishes a result on the main queue.
    var log: FileHandle?
    private let lock = NSLock()
    private var cancelled = false
    private var cancellationMessage:String?
    private var stopOrigin:SessionStopOrigin?
    private var stopRequestedAt:UInt64?,keeperExitedAt:UInt64?
    private var child: Process?
    private var heldGLCache: NVIDIAResidentCache?
    private var cacheClosed = false

    func retainGLCache(_ cache: NVIDIAResidentCache) {
      lock.lock()
      if !cancelled && !cacheClosed && heldGLCache == nil { heldGLCache = cache }
      lock.unlock()
    }

    func retireGLCache() {
      lock.lock()
      cacheClosed = true
      let cache = heldGLCache
      heldGLCache = nil
      lock.unlock()
      if let cache {
        DispatchQueue.global(qos: .utility).async { withExtendedLifetime(cache) {} }
      }
    }

    init(
      game: Game, variant: GameVariant, profile: UUID, runtime: RuntimeConfiguration,
      paths: LauncherPaths, host: URL, arguments: [String], environment: [String: String],
      steamSession: SteamGameSessionLease?, winePreparation: SteamWineGamePreparing?,
      externalGPURequest: ExternalGPUExecutionRequest? = nil,
      localAppleExternalOutputRequest: AppleExternalOutputRequest? = nil,
      localAppleExternalOutputValidator: ((AppleExternalOutputRequest, Game, GameVariant, RuntimeConfiguration, GraphicsEngine) throws -> AppleExternalOutputAdmission)? = nil,
      localAppleExternalOutputRevalidator: ((AppleExternalOutputAdmission) throws -> Void)? = nil,
      localAppleExternalOutputObserverRegistrar: ((AppleExternalOutputAdmission, @escaping (Error) -> Void) throws -> SessionLocalAppleExternalOutputObservation)? = nil,
      localAppleExternalOutputPreparer: ((AppleExternalOutputAdmission, LaunchPlan) throws -> SessionLocalAppleExternalOutputLease)? = nil,
      epicOwnershipToken: Data? = nil,
      linuxWine: ReadyLinuxWineProfile? = nil,
      prewarm: ((Result<ReadyResidentWindowsEnvironment, Error>) -> Void)? = nil,
      completion: @escaping (Result<Void, Error>) -> Void
    ) {
      id = steamSession?.sessionID ?? UUID()
      self.game = game
      self.variant = variant
      self.profile = profile
      self.runtime = runtime
      prefix = variant.platform == .windows && linuxWine == nil ? paths.prefix(profile: profile, gameID: game.id) : nil
      directory = paths.session(id)
      self.host = host
      userLaunch = game.launchParameters(for: variant)
      extraArguments = (userLaunch?.arguments ?? []) + arguments
      extraEnvironment = environment
      self.linuxWine = linuxWine
      if let linuxWine {
        linuxAdmission = ReadyLinuxLaunchAdmission(generation: linuxWine.generation)
      }
      self.epicOwnershipToken = epicOwnershipToken
      self.externalGPURequest = externalGPURequest
      self.localAppleExternalOutputRequest = localAppleExternalOutputRequest
      self.localAppleExternalOutputValidator = localAppleExternalOutputValidator
      self.localAppleExternalOutputRevalidator = localAppleExternalOutputRevalidator
      self.localAppleExternalOutputObserverRegistrar = localAppleExternalOutputObserverRegistrar
      self.localAppleExternalOutputPreparer = localAppleExternalOutputPreparer
      externalGPULaunchPlan = nil
      externalGPUObservation = nil
      self.steamSession = steamSession
      self.winePreparation = winePreparation
      residentEnvironment = winePreparation?.residentEnvironment
      self.prewarm = prewarm
      self.completion = completion
    }
    var isCancelled: Bool {
      lock.lock()
      defer { lock.unlock() }
      return cancelled
    }
    func cancel(message:String?=nil,origin:SessionStopOrigin = .cancelled) {
      lock.lock()
      cancelled = true
      if stopOrigin==nil{stopOrigin=origin}
      if stopRequestedAt==nil{stopRequestedAt=DispatchTime.now().uptimeNanoseconds}
      if let message,cancellationMessage==nil{cancellationMessage=message}
      lock.unlock()
    }
    var cancellation: (origin: SessionStopOrigin, message: String?)? {
      lock.lock()
      defer { lock.unlock() }
      guard let stopOrigin else { return nil }
      return (stopOrigin, cancellationMessage)
    }
    func recordKeeperExit(){lock.lock();if keeperExitedAt==nil{keeperExitedAt=DispatchTime.now().uptimeNanoseconds};lock.unlock()}
    var shutdownTiming:[String:UInt64] {
      lock.lock();defer{lock.unlock()}
      guard let requested=stopRequestedAt else{return [:]}
      var value=[String:UInt64]()
      let now=DispatchTime.now().uptimeNanoseconds
      if now>=requested{value["stopRequestedToCleanupMs"]=(now-requested)/1_000_000}
      if let exited=keeperExitedAt,exited>=requested{value["stopRequestedToKeeperExitMs"]=(exited-requested)/1_000_000}
      return value
    }
    var cancellationError:Error {
      lock.lock();defer{lock.unlock()}
      return LauncherError.failed(cancellationMessage ?? loc("Avvio annullato."))
    }
    func setProcess(_ value: Process?) {
      lock.lock()
      child = value
      lock.unlock()
    }
    func currentProcess() -> Process? {
      lock.lock()
      defer { lock.unlock() }
      return child
    }
    func clearProcess(_ value: Process) {
      lock.lock()
      if child === value { child = nil }
      lock.unlock()
    }
    var controlFile: URL { directory.appendingPathComponent("control.json") }
  }
  let paths: LauncherPaths
  let project: URL
  let runtimeRoot: URL
  private let stateLock = NSLock()
  private let nativeSetbacks = NativeInProcess.Setbacks()
  private let worker = DispatchQueue(label: "ready.session.initialize", qos: .userInitiated)
  private var phase: Phase = .idle
  private var context: Context?
  private var lastSessionID = UUID()
  private var monitor: Timer?
  private var sequence = 0, selection = 0
  private var visible = false
  private var lastActionSequence = -1, lastActionPID = -1
  private var statusSnapshot: [String: Any] = [:]
  private let initializationTimeout: TimeInterval
  private let shutdownGrace: TimeInterval
  func isPreparingPresentation(sessionID:UUID)->Bool {
    guard let ctx=currentContext() else{return false}
    return ctx.id==sessionID && !ctx.isCancelled && initializing
  }
  /// `failed`: the game ended by itself for a reason that the player must read.
  enum ExitReason { case processExited, failed, pciDeviceRemoved }
  var onFinish: ((String, ExitReason) -> Void)?
  /// Main queue, synchronously before the game is spawned. Loading UI can stay alive during prefix setup.
  var onWillLaunch: (() -> Void)?
  /// Main queue: a preparation of some seconds begins, or is over (nil).
  var onPreparationStatus: ((String?) -> Void)?
  var nativeCardAvailable: (@MainActor (UInt64) -> Bool)?
  var nativeMonitorActive: (@MainActor (UInt64) -> Bool)?
  var nativeWindowRefresh: (@MainActor () -> UInt32)?
  var prepareLinuxPresentation: ((Game, ReadyLinuxWineProfile) throws -> LinuxPresentation)?
  var preparePresentation:((Game,GameVariant,UUID,@escaping(Result<SessionGamePresentation?,Error>)->Void)->Void)?
  var validateWinePresentation:((GameVariant,RuntimeConfiguration,LaunchPlan)throws->[URL])?
  var prepareWineMedia:((RuntimeConfiguration,URL)throws->(environment:[String:String],readRoots:[URL]))?
  var prepareWinePresentation:((Game,GameVariant,UUID,LaunchPlan,@escaping(Result<SessionGamePresentation?,Error>)->Void)->Void)?
  var prepareWineExternalFramePresentation:
    ((Game,GameVariant,UUID,LaunchPlan,SessionLocalAppleExternalOutputLease,@escaping(Result<SessionGamePresentation?,Error>)->Void)->Void)?
  var validateExternalGPUPresentation: ((ExternalGPULaunchPlan) throws -> [URL])?
  var prepareExternalGPUPresentation:
    ((ExternalGPULaunchPlan, [URL]) throws -> SessionExternalGPUPresentationLease)?
  var externalGPURequestResolver:
    ((ExternalGPUExecutionSelection) throws -> ExternalGPUExecutionRequest?)?
  /// Independent from remote Vulkan rendering. These hooks resolve the current
  /// local Metal device and physical external output; no default provider exists.
  var validateLocalAppleExternalOutput:
    ((AppleExternalOutputRequest, Game, GameVariant, RuntimeConfiguration, GraphicsEngine) throws -> AppleExternalOutputAdmission)?
  var revalidateLocalAppleExternalOutput: ((AppleExternalOutputAdmission) throws -> Void)?
  var observeLocalAppleExternalOutput:
    ((AppleExternalOutputAdmission, @escaping (Error) -> Void) throws -> SessionLocalAppleExternalOutputObservation)?
  var prepareLocalAppleExternalOutput:
    ((AppleExternalOutputAdmission, LaunchPlan) throws -> SessionLocalAppleExternalOutputLease)?
  var running: Bool {
    stateLock.lock()
    defer { stateLock.unlock() }
    return phase != .idle
  }
  var canReportPresentationFailure: Bool {
    stateLock.lock()
    defer { stateLock.unlock() }
    return phase == .initializing || phase == .playing
  }
  var initializing: Bool {
    stateLock.lock()
    defer { stateLock.unlock() }
    return phase == .initializing
  }
  var overlayStatus: [String: Any] {
    stateLock.lock()
    defer { stateLock.unlock() }
    return statusSnapshot
  }
  var controlFile: URL {
    stateLock.lock()
    defer { stateLock.unlock() }
    return context?.controlFile
      ?? paths.session(lastSessionID).appendingPathComponent("control.json")
  }
  var sessionProcessIdentifier: Int32? { currentContext()?.currentProcess()?.processIdentifier }
  var keepsLauncherWindow:Bool {
    guard let context = currentContext() else { return false }
    return context.presentation?.keepLauncherWindow == true || context.linuxPresentation != nil
  }
  init(
    paths: LauncherPaths, project: URL, runtimeRoot: URL? = nil, initializationTimeout: TimeInterval = 120,
    shutdownGrace: TimeInterval = 10
  ) {
    self.paths = paths
    self.project = project
    self.runtimeRoot = runtimeRoot ?? project.appendingPathComponent("Runtime")
    self.initializationTimeout = max(0.05, initializationTimeout)
    self.shutdownGrace = max(0.05, shutdownGrace)
  }
  private func onMain(_ body: @escaping () -> Void) {
    if Thread.isMainThread { body() } else { DispatchQueue.main.async(execute: body) }
  }
  private func currentContext() -> Context? {
    stateLock.lock()
    defer { stateLock.unlock() }
    return context
  }
  private func isCurrent(_ value: Context) -> Bool {
    stateLock.lock()
    defer { stateLock.unlock() }
    return context === value
  }
  private func setPhase(_ value: Phase) {
    stateLock.lock()
    phase = value
    stateLock.unlock()
  }
  private func checkCancellation(_ value: Context) throws {
    if value.isCancelled { throw value.cancellationError }
    if let request = value.externalGPURequest {
      try request.validateBinding(profile: value.profile, gameID: value.game.id)
    }
    if let launchPlan = value.externalGPULaunchPlan {
      guard let session = value.externalGPURequest?.session else {
        throw LauncherError.unavailable(loc("The external GPU live session disappeared after plan construction."))
      }
      try launchPlan.validateCurrentBindings(runtime: value.runtime, session: session)
    }
    if let admission = value.localAppleExternalOutputAdmission {
      guard let revalidate = value.localAppleExternalOutputRevalidator else {
        throw LauncherError.unavailable(loc("The live Apple external output validator disappeared during launch."))
      }
      try revalidate(admission)
    }
  }
  private func validateExternalGPUPresentationRoots(_ roots: [URL]) throws -> [URL] {
    guard Set(roots.map(\.path)).count == roots.count else {
      throw LauncherError.invalid(loc("External GPU presentation returned duplicate read roots."))
    }
    for root in roots {
      guard root.isFileURL, root.path.hasPrefix("/"),
        root.standardizedFileURL.path == root.path,
        root.resolvingSymlinksInPath().path == root.path,
        let attributes = try? FileManager.default.attributesOfItem(atPath: root.path),
        attributes[.type] as? FileAttributeType == .typeDirectory,
        FileManager.default.isReadableFile(atPath: root.path)
      else {
        throw LauncherError.invalid(loc("External GPU presentation returned an unverified read root."))
      }
    }
    return roots
  }
  private func validateLocalAppleExternalOutputRoots(_ roots: [URL]) throws -> [URL] {
    guard Set(roots.map(\.path)).count == roots.count else {
      throw LauncherError.invalid(loc("Apple external output returned duplicate read roots."))
    }
    for root in roots {
      guard root.isFileURL, root.path.hasPrefix("/"),
        root.standardizedFileURL.path == root.path,
        root.resolvingSymlinksInPath().path == root.path,
        let attributes = try? FileManager.default.attributesOfItem(atPath: root.path),
        attributes[.type] as? FileAttributeType == .typeDirectory,
        FileManager.default.isReadableFile(atPath: root.path)
      else {
        throw LauncherError.invalid(loc("Apple external output returned an unverified read root."))
      }
    }
    return roots
  }
  /// Deletes empty executables and libraries in the prefix's system directories; returns how many.
  static func removeEmptySystemBinaries(prefix: URL) -> Int {
    let fm = FileManager.default
    let extensions: Set<String> = ["dll", "exe", "drv", "sys", "ocx", "cpl", "acm", "ax", "tlb"]
    var removed = 0
    for name in ["system32", "syswow64"] {
      let directory = prefix.appendingPathComponent("drive_c/windows/" + name, isDirectory: true)
      guard let entries = try? fm.contentsOfDirectory(
        at: directory, includingPropertiesForKeys: [.fileSizeKey, .isRegularFileKey, .isSymbolicLinkKey])
      else { continue }
      for entry in entries where extensions.contains(entry.pathExtension.lowercased()) {
        guard let values = try? entry.resourceValues(forKeys: [.fileSizeKey, .isRegularFileKey, .isSymbolicLinkKey]),
          values.isRegularFile == true, values.isSymbolicLink != true, values.fileSize == 0
        else { continue }
        if (try? fm.removeItem(at: entry)) != nil {
          removed += 1
          FileHandle.standardError.write(Data("READY_PREFIX removed empty system file \(name)/\(entry.lastPathComponent)\n".utf8))
        }
      }
    }
    return removed
  }
  private static func reservedEnvironment(_ key: String) -> Bool {
    LaunchParameters.reservedEnvironment(key)
  }
  /// The player's variables for this executable, without any name Ready keeps.
  private static func userEnvironment(_ ctx: Context) -> [String: String] {
    (ctx.userLaunch?.environment ?? [:]).filter { !reservedEnvironment($0.key) }
  }
  /// Adds the player's DLL overrides for the DLLs Ready does not already set,
  /// and notes on standard error which parameters apply (names only).
  private func applyUserDLLOverrides(_ ctx: Context, environment: inout [String: String]) {
    guard let user = ctx.userLaunch else { return }
    var note = "READY_LAUNCH user parameters: arguments=\(user.arguments.count) variables=" +
      Self.userEnvironment(ctx).keys.sorted().joined(separator: ",")
    if ctx.variant.platform == .windows, !user.dllOverrides.isEmpty {
      let kept = user.ignoredDLLOverrides(given: environment["WINEDLLOVERRIDES"])
      environment["WINEDLLOVERRIDES"] = user.mergedDLLOverrides(into: environment["WINEDLLOVERRIDES"])
      note += " dll=" + user.dllOverrides + (kept.isEmpty ? "" : " kept-by-ready=" + kept.joined(separator: ","))
    }
    FileHandle.standardError.write(Data((note + "\n").utf8))
  }
  static var developmentEngineOverrides: [String: String] {
    var result: [String: String] = [:]
    for entry in (ProcessInfo.processInfo.environment["READY_ENGINE_ENV"] ?? "").split(separator: ";") {
      let pair = entry.split(separator: "=", maxSplits: 1).map(String.init)
      if pair.count == 2, !pair[0].isEmpty { result[pair[0]] = pair[1] }
    }
    return result
  }

  /// Main queue: a game session begins (before anything of it runs) or is over.
  var onControllerSession: ((ControllerService.Session?) -> Void)?

  func start(
    game: Game, variant: GameVariant, profile: UUID, launchArguments: [String] = [],
    launchEnvironment: [String: String] = [:], steamSession: SteamGameSessionLease? = nil,
    winePreparation: SteamWineGamePreparing? = nil, epicOwnershipToken: Data? = nil,
    externalGPURequest: ExternalGPUExecutionRequest? = nil,
    localAppleExternalOutputRequest: AppleExternalOutputRequest? = nil,
    linuxWine: ReadyLinuxWineProfile? = nil,
    prewarm: ((Result<ReadyResidentWindowsEnvironment, Error>) -> Void)? = nil,
    completion: @escaping (Result<Void, Error>) -> Void
  ) {
    // Development: arguments for every game (READY_GAME_EXTRA_ARGUMENTS, space-separated), e.g. a
    // built-in benchmark's switch for unattended measurements.
    let launchArguments = launchArguments + (ProcessInfo.processInfo.environment["READY_GAME_EXTRA_ARGUMENTS"]?
      .split(separator: " ").map(String.init) ?? [])
    onMain { [self] in
      let complete: (Result<Void, Error>) -> Void = { result in
        if case .failure = result { steamSession?.stop() }
        if case .failure(let error) = result { prewarm?(.failure(error)) }
        completion(result)
      }
      guard !running else {
        FileHandle.standardError.write(Data("READY_LAUNCH busy: the previous session is still running\n".utf8))
        complete(.failure(LauncherError.busy))
        return
      }
      // Pending Wine preparation is not a launch capability. It is admitted only
      // to initialize this exact prefix; a fresh verified lease is required later.
      let validSteam = MainActor.assumeIsolated { () -> Bool in
        if game.store != .steam { return steamSession == nil && winePreparation == nil }
        if variant.platform == .macOS {
          return winePreparation == nil && steamSession?.isReady == true
            && steamSession?.profile == profile && steamSession?.platform == .macOS
            && steamSession?.gameID == UInt32(game.storeID)
        }
        return steamSession == nil && winePreparation?.profile == profile
          && winePreparation?.platform == .windows && winePreparation?.gameID == UInt32(game.storeID)
      }
      guard validSteam else {
        complete(.failure(LauncherError.unavailable(
          loc("L’avvio richiede un componente Steam verificato per questo gioco, profilo e piattaforma."))))
        return
      }
      let runtime = RuntimeConfiguration.load(
        FrontendSupportPaths.configuration(paths: paths, runtimeRoot: runtimeRoot))
      if let linuxWine {
        let storeSupported = game.store == .epic || (game.store == .steam && linuxWine.runsInProcess &&
          winePreparation is SteamWineSessionPreparation && winePreparation?.residentEnvironment == nil)
        guard ReadyLinuxWineProfile.applies(to: game, variant: variant), storeSupported,
              linuxWine.protectedDigest == variant.antiCheat?.linuxX64LauncherSHA256,
              runtime.isInProcessEngine, prewarm == nil, launchEnvironment.isEmpty,
              externalGPURequest == nil, localAppleExternalOutputRequest == nil else {
          complete(.failure(LauncherError.invalid(loc("Il profilo Linux richiede una sessione compatibile e il launcher EAC originale."))))
          return
        }
      }
      if variant.platform == .windows && runtime.isInProcessEngine,
        localAppleExternalOutputRequest != nil || externalGPURequest != nil {
        complete(.failure(LauncherError.unavailable(
          loc("Il motore Ready gestisce direttamente la GPU e l’uscita video. Usa Impostazioni → Schermo → Schermo del gioco."))))
        return
      }
      let localOutputValidator = validateLocalAppleExternalOutput
      let localOutputRevalidator = revalidateLocalAppleExternalOutput
      let localOutputObserverRegistrar = observeLocalAppleExternalOutput
      let localOutputPreparer = prepareLocalAppleExternalOutput
      do {
        try AppleExternalOutputLaunchPolicy.validateNoConflictingRequests(
          localAppleExternalOutputRequest: localAppleExternalOutputRequest,
          hasExplicitExternalGPURequest: externalGPURequest != nil)
      } catch {
        complete(.failure(error))
        return
      }
      if let localAppleExternalOutputRequest {
        do {
          try localAppleExternalOutputRequest.validateBinding(
            profile: profile, gameID: game.id, platform: variant.platform)
          guard prewarm == nil else {
            throw LauncherError.unavailable(loc("External monitor output cannot use a resident prewarm session."))
          }
          guard let validator = localOutputValidator,
            let revalidator = localOutputRevalidator,
            let observerRegistrar = localOutputObserverRegistrar,
            let preparer = localOutputPreparer
          else {
            throw LauncherError.unavailable(loc("No verified Apple-to-external-display output provider is installed."))
          }
          _ = validator
          _ = revalidator
          _ = observerRegistrar
          _ = preparer
        } catch {
          complete(.failure(error))
          return
        }
      }
      var resolvedExternalGPURequest: ExternalGPUExecutionRequest?
      do {
        if !runtime.isInProcessEngine || variant.platform != .windows {
          resolvedExternalGPURequest = try AppleExternalOutputLaunchPolicy.resolveStoredExternalGPURequest(
            localAppleExternalOutputRequest: localAppleExternalOutputRequest) {
            var resolved = externalGPURequest
            if variant.platform == .windows {
              let storedSelection = try ExternalGPUSelectionStore(paths: self.paths).load(
                profile: profile, gameID: game.id)
              if let storedSelection {
                if let supplied = externalGPURequest {
                  guard supplied.selection == storedSelection else {
                    throw LauncherError.invalid(loc("La richiesta GPU esterna non corrisponde alla preferenza del profilo."))
                  }
                } else {
                  guard let resolver = self.externalGPURequestResolver else {
                    throw LauncherError.unavailable(loc("La GPU Vulkan esterna selezionata non è connessa."))
                  }
                  guard let resolvedRequest = try resolver(storedSelection) else {
                    throw LauncherError.unavailable(loc("La GPU Vulkan esterna selezionata non è verificata."))
                  }
                  guard resolvedRequest.selection == storedSelection else {
                    throw LauncherError.invalid(loc("Il servizio GPU esterna ha restituito una selezione diversa."))
                  }
                  resolved = resolvedRequest
                }
              }
            }
            return resolved
          }
        }
      } catch {
        complete(.failure(error))
        return
      }
      if let externalGPURequest = resolvedExternalGPURequest {
        do {
          try externalGPURequest.validateBinding(profile: profile, gameID: game.id)
          guard variant.platform == .windows, prewarm == nil else {
            throw LauncherError.unavailable(loc("The external GPU route requires a Windows game without resident prewarm."))
          }
        } catch {
          complete(.failure(error))
          return
        }
      }
      if let key = launchEnvironment.keys.first(where: Self.reservedEnvironment) {
        complete(
          .failure(
            LauncherError.invalid(loc("Lo store non può sovrascrivere la variabile riservata %1$@.", "\(key)"))))
        return
      }
      let host = project.appendingPathComponent("Build/ReadySessionHost")
      // Fail before any prefix, DLL, registry, or personal-data mutation.
      guard FileManager.default.isExecutableFile(atPath: host.path) else {
        complete(
          .failure(
            LauncherError.unavailable(loc("Compila il supervisore con Scripts/build_session_host.sh."))))
        return
      }
      let ctx = Context(
        game: game, variant: variant, profile: profile, runtime: runtime, paths: paths, host: host,
        arguments: launchArguments, environment: launchEnvironment, steamSession: steamSession,
        winePreparation: winePreparation, externalGPURequest: resolvedExternalGPURequest,
        localAppleExternalOutputRequest: localAppleExternalOutputRequest,
        localAppleExternalOutputValidator: localOutputValidator,
        localAppleExternalOutputRevalidator: localOutputRevalidator,
        localAppleExternalOutputObserverRegistrar: localOutputObserverRegistrar,
        localAppleExternalOutputPreparer: localOutputPreparer,
        epicOwnershipToken: game.store == .epic ? epicOwnershipToken : nil,
        linuxWine: linuxWine,
        prewarm: prewarm,
        completion: complete)
      if variant.platform == .macOS {
        ctx.nativeRoute = NativeInProcess.Route()
        if ctx.nativeRoute == .standard, nativeSetbacks.contains(ctx.nativeTitleKey) { ctx.nativeRoute = .separate }
      }
      steamSession?.onInvalidated = { [weak self, weak ctx] in
        guard let self, let ctx else { return }
        self.onMain {
          guard self.isCurrent(ctx) else { return }
          ctx.cancel(origin:.steamInvalidated); self.setPhase(.stopping); self.stopCurrent(ctx)
        }
      }
      stateLock.lock()
      context = ctx
      phase = .initializing
      lastSessionID = ctx.id
      statusSnapshot = [:]
      stateLock.unlock()
      if prewarm == nil {
        onControllerSession?(.init(key: ControllerLibrary.gameKey(profile: profile, gameID: game.id),
          usesBus: variant.platform == .windows && (runtime.supportsControllerBus || linuxWine != nil)))
      }
      if let session = resolvedExternalGPURequest?.session {
        ctx.externalGPUObservation = session.observeInvalidation { [weak self, weak ctx] reason in
          guard let self, let ctx else { return }
          self.onMain {
            guard self.isCurrent(ctx) else { return }
            ctx.cancel(message: loc("External GPU session lost: %1$@", reason),
                       origin: .externalGPUInvalidated)
            self.setPhase(.stopping)
            self.stopCurrent(ctx)
          }
        }
      }
      lastActionSequence = -1
      lastActionPID = -1
      visible = false
      selection = 0
      sequence = 0
      worker.async { [self, ctx] in
        do { try initializeAndLaunch(ctx) } catch {
          onMain { [self, ctx] in startupFailed(ctx, error: error) }
        }
      }
    }
  }
  private func initializationEnvironment(_ ctx: Context) -> [String: String] {
    var env = ReadyWineProcess.inherited
    for key in Array(env.keys)
    where Self.reservedEnvironment(key) {
      env.removeValue(forKey: key)
    }
    if let prefix = ctx.prefix { env["WINEPREFIX"] = prefix.path }
    env["WINEDEBUG"] = "-all"
    if ctx.runtime.isInProcessEngine, let server = ctx.runtime.wineServer {
      let share = URL(fileURLWithPath: server).deletingLastPathComponent().deletingLastPathComponent()
        .appendingPathComponent("share/wine")
      let mono = FileManager.default.isReadableFile(atPath: share
        .appendingPathComponent("mono/wine-mono-11.3.0/bin/libmono-2.0-arm64.dll").path)
      let gecko = ctx.variant.architecture == .x86 && FileManager.default.isReadableFile(atPath: share
        .appendingPathComponent("gecko/wine-gecko-2.47.4-x86/xul.dll").path)
      // Without appwiz.cpl, a Mono that cannot be set up is left out. With it, Wine
      // asks in a window that nobody sees, and the start waits for the answer.
      env["WINEDLLOVERRIDES"] = "mscoree=\(mono ? "b" : "d");mshtml=\(gecko ? "b" : "d");appwiz.cpl=d"
    } else {
      env["WINEDLLOVERRIDES"] = "mscoree,mshtml=d"
    }
    // The device services of this prefix can outlive the preparation and serve the game.
    env.merge(ControllerBus.environment(for: ctx.runtime)) { _, bus in bus }
    return env
  }

  private func configureHost(
    _ ctx: Context, program: String, arguments: [String], environment: [String: String],
    directory: URL? = nil, installation: String? = nil
  ) throws -> (Process, FileHandle) {
    guard let lease = ctx.lease else { throw LauncherError.failed(loc("Lock del prefix assente.")) }
    let task = Process()
    task.executableURL = ctx.host
    var hostArguments = [String]()
    if let prefix = ctx.prefix,
      let server = (ctx.selectedEngine.flatMap { ctx.runtime.engineWineServers?[$0.rawValue] }
        ?? ctx.runtime.wineServer)
    {
      guard server.hasPrefix("/"), FileManager.default.isExecutableFile(atPath: server) else {
        throw LauncherError.unavailable(loc("Wineserver non disponibile per questo runtime."))
      }
      hostArguments = ["--wine-server", server, "--prefix", prefix.path]
    }
    if let installation {
      hostArguments += [
        "--installation", installation,
        "--installation-lock-root", paths.root.appendingPathComponent("InstallLocks").path,
      ]
    }
    if let linux = ctx.linuxWine {
      hostArguments += ["--linux-guest-host-sha256", linux.hostDigest,
                        "--protected-image", linux.protectedImage.path,
                        "--protected-image-sha256", linux.protectedDigest]
    }
    if let steam = ctx.steamSession {
      hostArguments += ["--steam-bootstrap"] + steam.keeperArguments
      if ctx.runtime.isInProcessEngine && ctx.variant.platform == .windows {
        hostArguments += ["--steam-in-process"]
      }
      if steam.keepsWineResident {
        guard let job=ctx.wineJob,let state=ctx.wineJobState else{throw LauncherError.unavailable(loc("Supervisore Windows non disponibile."))}
        hostArguments += ["--resident-wine-service",
          "--wine-job",job.executable.path,"--wine-job-sha256",job.sha256,"--wine-job-state",state.path]
      }
    }
    if let presentation=ctx.presentation {
      hostArguments += ["--presentation-shim",presentation.shim.path,"--presentation-shim-sha256",presentation.shimSHA256]
      if let engine=presentation.engineBinding{hostArguments += ["--presentation-engine-pe",engine.windowsExecutable.path]}
      if let wine=presentation.wineBinding{
        hostArguments += ["--presentation-wine-launcher-sha256",wine.launcherSHA256,
          "--presentation-wine-loader",wine.loader.path,"--presentation-wine-loader-sha256",wine.loaderSHA256,
          "--presentation-wine-driver",wine.driver.path,"--presentation-wine-driver-sha256",wine.driverSHA256,
          "--presentation-wine-driver-pe",wine.driverPE.path,"--presentation-wine-driver-pe-sha256",wine.driverPESHA256,
          "--presentation-windows-executable",wine.windowsExecutable.path,
          "--presentation-windows-executable-sha256",wine.windowsExecutableSHA256]
        if wine.windowSessions,ctx.steamSession?.keepsWineResident != true {
          guard let job=ctx.wineJob,let state=ctx.wineJobState else{throw LauncherError.unavailable(loc("Supervisore della sessione Wine non disponibile."))}
          hostArguments += ["--wine-window-session","--wine-job",job.executable.path,"--wine-job-sha256",job.sha256,"--wine-job-state",state.path]
        }
      }
    }
    if let gpu = ctx.nativeGPU {
      guard ctx.variant.platform == .macOS, ctx.presentation?.nativeGPU != nil,
            installation != nil, gpu.running, gpu.hostOutput != nil
      else { throw LauncherError.unavailable(loc("Il servizio GPU esterna non è disponibile.")) }
      hostArguments.insert(gpu.title == nil ? "--native-gpu" : "--native-title", at: 0)
    }
    task.arguments = hostArguments + ["--", program] + arguments
    task.currentDirectoryURL = directory
    var env = environment
    env.removeValue(forKey: "DYLD_INSERT_LIBRARIES")
    for key in ["READY_NATIVE_PROFILE_DIR", "READY_NATIVE_RING", "READY_NATIVE_GPU_FD", "READY_NATIVE_GPU_DISPLAY", "READY_NATIVE_METAL_REGISTRY_ID", "READY_NATIVE_APPLE_METAL",
                "READY_NATIVE_GPU_PYROWAVE", "READY_NATIVE_GPU_CHROMA", "READY_NATIVE_GPU_RATE", "READY_NATIVE_GPU_HZ"] {
      env.removeValue(forKey: key)
    }
    if let gpu = ctx.nativeGPU {
      for key in [GameTelemetrySession.environmentKey, "READY_NATIVE_GPU_CACHE", "READY_ELF_CACHE_HOME", "READY_ELF_HOST_DIRS"] {
        env.removeValue(forKey: key)
      }
      if gpu.display { env["READY_NATIVE_GPU_DISPLAY"] = "1" }
      let diagnostics = ProcessInfo.processInfo.environment
      env["READY_NATIVE_PROFILE_DIR"] = diagnostics["READY_NATIVE_PROFILE_DIR"]
      if diagnostics["READY_NATIVE_RING"] == "0" { env["READY_NATIVE_RING"] = "0" }
      if let depth = diagnostics["READY_HOSTED_FRAMES_IN_FLIGHT"], ["1", "2", "3"].contains(depth) {
        env["READY_HOSTED_FRAMES_IN_FLIGHT"] = depth
      }
    }
    if let presentation = ctx.presentation, let registry = presentation.nativeMetalRegistryID {
      guard registry != 0, ctx.variant.platform == .macOS, ctx.prefix == nil, ctx.nativeGPU == nil,
            presentation.nativeGPU == nil, presentation.wineBinding == nil, presentation.engineBinding == nil,
            presentation.environment["READY_HOSTED_GAME_TRANSPORT"] == "remote-layer",
            presentation.environment["READY_NATIVE_WINDOW_SESSION"] == nil, validNativeShim(presentation)
      else { throw LauncherError.invalid(loc("Componente di presentazione non valido.")) }
      let devices = NativeMetalDevice.available(in: ExternalGPUMonitor.connectedHardware())
      guard devices.contains(where: { $0.registryID == registry }) else {
        throw LauncherError.unavailable(loc("La GPU esterna scelta per questo gioco non è collegata."))
      }
      env["READY_NATIVE_METAL_REGISTRY_ID"] = String(registry)
    } else if ctx.nativeGPU == nil, ctx.variant.platform == .macOS, ctx.prefix == nil,
              let presentation = ctx.presentation, presentation.wineBinding == nil,
              presentation.engineBinding == nil, validNativeShim(presentation) {
      // The local path, including an automatic fallback, must expose only
      // the Apple Metal device that owns the launcher surface.
      env["READY_NATIVE_APPLE_METAL"] = "1"
    }
    if ctx.variant.platform == .macOS {
      for key in ["READY_GPU_SERVICE", "READY_SHARED_OWNER", "READY_SHARED_GPU", "READY_JOIN_FDS"] {
        env.removeValue(forKey: key)
      }
    }
    if ctx.variant.platform == .windows { WineNetworkPolicyFile.shared.apply(to: &env) }
    // The session host passes its environment to the title and starts nothing else for it.
    if let gpu = ctx.nativeGPU, gpu.title != nil {
      for key in NativeInProcess.names { env.removeValue(forKey: key) }
      env.merge(gpu.titleEnvironment) { _, trusted in trusted }
    }
    task.environment = env
    let input = try lease.handleForSessionHost()
    if let steam = ctx.steamSession {
      let handoff = try steam.keeperInput(prefixLease: input)
      ctx.steamHandoff = handoff
      task.standardInput = handoff.input
    } else { task.standardInput = input }
    // The guest or its launcher may echo short-lived store arguments.
    let output = ctx.linuxWine == nil ? (ctx.log ?? FileHandle.nullDevice) : FileHandle.nullDevice
    // The keeper reserves stdout as the game's private GPU descriptor, or as the pipe for the title's
    // number, before parsing any other option. All logs (including the game's stdout) use stderr.
    task.standardOutput = ctx.nativeGPU?.hostOutput ?? output
    task.standardError = output
    return (task, input)
  }
  private func runInitializationStage(
    _ ctx: Context, name: String, program: String, arguments: [String]
  ) throws {
    try checkCancellation(ctx)
    let (task, input) = try configureHost(
      ctx, program: program, arguments: arguments, environment: initializationEnvironment(ctx))
    defer { try? input.close() }
    let ended = DispatchSemaphore(value: 0)
    task.terminationHandler = { _ in ended.signal() }
    try checkCancellation(ctx)
    try task.run()
    ctx.setProcess(task)
    ctx.lease?.markTransferredToSessionHost()
    try? input.close()
    do { try checkCancellation(ctx) }
    catch { stopCurrent(ctx); throw error }
    if ctx.isCancelled { stopCurrent(ctx) }
    if ended.wait(timeout: .now() + initializationTimeout) == .timedOut {
      ctx.cancel(origin:.initializationTimeout)
      stopCurrent(ctx)
      // The native keeper continues holding the same open-file-description even
      // if this bounded shutdown wait expires and the UI receives an error.
      _ = ended.wait(timeout: .now() + shutdownGrace)
      throw LauncherError.failed(
        loc("Timeout durante %1$@. L’ambiente rimane protetto finché i suoi processi non terminano.", name))
    }
    ctx.clearProcess(task)
    try checkCancellation(ctx)
    guard task.terminationStatus == 0 else {
      throw LauncherError.failed(loc("%1$@ non riuscito · codice %2$@.", name, "\(task.terminationStatus)"))
    }
  }

  private func launchLinuxWine(_ ctx: Context, profile: ReadyLinuxWineProfile) throws {
    guard let prepare = prepareLinuxPresentation else {
      throw LauncherError.unavailable(loc("Il renderer Linux di Ready non è disponibile."))
    }
    let surface = try DispatchQueue.main.sync {
      try checkCancellation(ctx)
      let surface = try prepare(ctx.game, profile)
      ctx.linuxPresentation = surface
      ctx.renderer = surface.renderer
      return surface
    }
    if profile.runsInProcess {
      guard let run = surface.runResident else {
        throw LauncherError.unavailable(loc("La sessione Wine Linux non è collegata al motore residente."))
      }
      let steam: LinuxSteamPlayLease?
      if ctx.game.store == .steam {
        guard let server = ctx.runtime.wineServer, ctx.lease != nil else {
          throw SteamWineSessionPreparation.Failure.invalidContext
        }
        let binding = try SteamWineHostBinding.load(stateRoot: paths.root, architecture: .x86_64,
          wine: ctx.runtime.selectedBaseWineLoader(), wineserver: URL(fileURLWithPath: server))
        let selected = try SteamWineGameSelection.inspect(game: ctx.game, variant: ctx.variant, profile: ctx.profile)
        guard selected.executable == profile.protectedImage, selected.executableSHA256 == profile.protectedDigest else {
          throw SteamWineSessionPreparation.Failure.invalidContext
        }
        let prefix = try profile.steamPrefix(paths: paths, profile: ctx.profile)
        let linux = try LinuxSteamWineSession.create(sockets: surface.sockets, prefix: prefix,
          binding: binding, selection: selected)
        ctx.linuxSteam = linux
        try checkCancellation(ctx)
        try linux.bootstrap(binding: binding, sessionID: ctx.id)
        try checkCancellation(ctx)
        try prepareSteamWineSession(ctx, plan: nil, presentationReadRoots: [])
        guard let lease = ctx.steamSession as? SteamWineGameSession else {
          throw SteamWineSessionPreparation.Failure.invalidContext
        }
        steam = try lease.takeLinuxLease(session: linux, game: ctx.game, variant: ctx.variant,
          profile: ctx.profile, id: ctx.id)
      } else {
        steam = nil
      }
      var request = try profile.residentRequest(paths: paths, profile: ctx.profile, sockets: surface.sockets,
        arguments: ctx.variant.arguments + ctx.extraArguments, ownership: ctx.epicOwnershipToken,
        vsync: ReadyWineBackendChoice.vsyncEnabled(ctx.profile, ctx.game, ctx.variant))
      ctx.epicOwnershipToken = nil
      defer { request.resetBytes(in: 0..<request.count) }
      var caches: [String: String] = [:]
      if surface.prepareHost != nil {
        try applyEngineShaderCaches(ctx, environment: &caches, nvidia: surface.usesNVIDIA)
      }
      caches.removeValue(forKey: "VKD3D_SHADER_CACHE_PATH")
      try DispatchQueue.main.sync {
        try checkCancellation(ctx)
        onWillLaunch?()
        let telemetry = surface.installCounters == nil ? nil : GameTelemetrySession(
          sessionID: ctx.id, gameID: ctx.game.id, gameTitle: ctx.game.title, gpuService: surface.gpuService)
        telemetry?.updateSensors(PerformanceOverlaySettings.load(), visible: false)
        var measurement = telemetry == nil ? nil : FrameMeasurementPlan.make(
          game: ctx.game, profile: ctx.profile, prefix: profile.prefixKind, paths: paths,
          nvidia: caches["__GL_SHADER_DISK_CACHE_PATH"])
        if surface.prepareHost != nil {
          if let telemetry, measurement != nil, let stalls = StallLogFiles(counters: telemetry.path) {
            measurement?.stalls = stalls
            caches[StallLogFiles.environmentKey] = stalls.prefix
          }
          telemetry?.setTuning(GPUTuningStore.load().profile(forGame: ctx.game.id).requestText)
          surface.prepareHost?(caches, telemetry)
        }
        if let telemetry { surface.prepareAudio?(telemetry) }
        try run(request, steam) { [weak self, ctx] status in
          guard let self, self.isCurrent(ctx) else { return }
          ctx.linuxResidentRunning = false
          ctx.recordKeeperExit()
          if let complete = ctx.afterLinuxExit {
            ctx.afterLinuxExit = nil
            complete()
          } else {
            self.gameExited(ctx, status: status)
          }
        }
        ctx.linuxResidentRunning = true
        // Bind only after the owner has admitted this generation. The guest
        // request never contains the telemetry or direct HUD file paths.
        if let install = surface.installCounters, let telemetry {
          if install(telemetry, ctx.directHUDFile) {
            ctx.telemetry = telemetry
            telemetry.attach(supervisorPID: surface.supervisorPID?() ?? getpid())
            PerformanceMonitor.shared.begin(telemetry, measurement: measurement)
            if surface.needsDirectHUD {
              MainActor.assumeIsolated { self.publishDirectHUD(for: ctx, sessionID: telemetry.sessionID, qtHUD: surface.qtHUD) }
            }
          } else {
            telemetry.close()
            measurement?.stalls?.collect(into: nil)
            FileHandle.standardError.write(Data("READY_LINUX_STATS active=0\n".utf8))
          }
        }
        observeLinuxStart(ctx, .supervisorStarted)
        if ctx.isCancelled { ctx.requestResidentClose() }
      }
      return
    }
    let renderer = profile.renderer(sockets: surface.sockets)
    renderer.terminationHandler = { [weak self] _ in
      self?.failLinuxPresentation(generation: profile.generation,
        error: LauncherError.failed(loc("Il renderer Direct3D 11 del profilo Linux si è chiuso.")))
    }
    try renderer.run()
    ctx.linuxRenderer = renderer
    let socket = surface.sockets.appendingPathComponent("vtest.sock")
    let deadline = DispatchTime.now() + 10
    var status = stat()
    while lstat(socket.path, &status) != 0 {
      try checkCancellation(ctx)
      guard renderer.isRunning, DispatchTime.now() < deadline else {
        throw LauncherError.unavailable(loc("Il renderer Direct3D 11 non ha aperto il socket di sessione."))
      }
      Thread.sleep(forTimeInterval: 0.025)
    }
    guard (status.st_mode & S_IFMT) == S_IFSOCK, status.st_uid == geteuid() else {
      throw LauncherError.invalid(loc("Socket del renderer Linux non valido."))
    }
    if ctx.epicOwnershipToken != nil {
      ctx.epicTokenFile = ctx.directory.appendingPathComponent("epic-ownership.ovt")
    }
    let launch = try profile.prepare(paths: paths, profile: ctx.profile,
      sockets: surface.sockets, session: ctx.directory, launchArguments: ctx.variant.arguments + ctx.extraArguments,
      ownership: ctx.epicOwnershipToken)
    ctx.epicOwnershipToken = nil
    var linuxEnvironment = launch.environment
    for (name, value) in Self.userEnvironment(ctx) where linuxEnvironment[name] == nil { linuxEnvironment[name] = value }
    applyUserDLLOverrides(ctx, environment: &linuxEnvironment)
    let (task, input) = try configureHost(ctx, program: launch.program.path, arguments: launch.arguments,
      environment: linuxEnvironment, installation: profile.installation.path)
    defer { try? input.close() }
    task.terminationHandler = { [weak self, ctx] exited in
      ctx.recordKeeperExit()
      self?.onMain { [weak self, ctx] in self?.gameExited(ctx, status: exited.terminationStatus) }
    }
    DispatchQueue.main.sync {
      if isCurrent(ctx), !ctx.isCancelled { onWillLaunch?() }
    }
    try checkCancellation(ctx)
    try task.run()
    ctx.setProcess(task)
    ctx.lease?.markTransferredToSessionHost()
    try? input.close()
    do { try checkCancellation(ctx) } catch { stopCurrent(ctx); throw error }
    onMain { [self, ctx, task] in
      guard isCurrent(ctx), !ctx.cleaning else { return }
      if !task.isRunning {
        observeLinuxStart(ctx, .supervisorExited(task.terminationStatus))
      }
      observeLinuxStart(ctx, .supervisorStarted)
    }
  }

  func linuxDisplayDidPresent(generation: UUID) {
    onMain { [self] in
      guard let ctx = currentContext(), ctx.linuxAdmission?.generation == generation,
            !ctx.isCancelled, !ctx.reportedStart else { return }
      if let task = ctx.currentProcess(), !task.isRunning {
        observeLinuxStart(ctx, .supervisorExited(task.terminationStatus))
        return
      }
      observeLinuxStart(ctx, .framePresented(generation))
    }
  }

  func linuxDisplayDidRenderUnconfirmed(generation: UUID) {
    onMain { [self] in
      guard let ctx = currentContext(), ctx.linuxAdmission?.generation == generation,
            !ctx.isCancelled, !ctx.reportedStart else { return }
      if let task = ctx.currentProcess(), !task.isRunning {
        observeLinuxStart(ctx, .supervisorExited(task.terminationStatus))
        return
      }
      FileHandle.standardError.write(Data("READY_LINUX_START frame=rendered_unconfirmed display=unverified\n".utf8))
      observeLinuxStart(ctx, .frameRenderedUnconfirmed(generation))
    }
  }

  func failLinuxPresentation(generation: UUID, error: Error) {
    onMain { [self] in
      guard let ctx = currentContext(), let admission = ctx.linuxAdmission,
            admission.generation == generation, !ctx.isCancelled, !ctx.cleaning else { return }
      ctx.cancel(message: locError(error), origin: .presentationFailure)
      setPhase(.stopping)
      stopCurrent(ctx)
    }
  }

  /// A presentation deadline can request a shutdown before the supervisor
  /// reports its exit. Keep both facts without attributing the timeout to it.
  /// `other`: the renderer the player can choose instead, where this one may be the reason.
  static func linuxStartupError(_ status: Int32,
                                cancellation: (origin: SessionStopOrigin, message: String?)?,
                                other: EngineRenderer? = nil) -> LauncherError {
    func failed(_ message: String) -> LauncherError {
      switch other {
      case .dxmt?: return .failed(message + " " + loc("Se usa Direct3D 10 o 11 puoi provare DXMT in Opzioni › Grafica."))
      case let other?: return .failed(message + " " + loc("Puoi provare %1$@ in Opzioni › Grafica.", other.name))
      case nil: return .failed(message)
      }
    }
    if let cancellation {
      let message = cancellation.message ?? loc("Avvio annullato.")
      guard cancellation.origin == .presentationFailure else { return .failed(message) }
      return failed(status == 0 ? message : loc("%1$@ La sessione Linux è terminata con codice %2$@.", message, "\(status)"))
    }
    switch status {
    case 53: return .failed(loc("Wine Linux è terminato prima del primo fotogramma (codice 53). Potrebbe mancare una DLL richiesta dal launcher o dal gioco."))
    case 73: return .failed(loc("Un altro processo sta aggiornando questa installazione."))
    case 76: return .failed(loc("Il launcher originale non corrisponde all’installazione verificata."))
    case 75: return .failed(loc("Il gioco si è chiuso prima di mostrare la prima immagine · codice %1$@.", "\(status)"))
    case 0: return failed(loc("Il gioco si è chiuso prima di mostrare la prima immagine."))
    default: return failed(loc("Il gioco si è chiuso prima di mostrare la prima immagine · codice %1$@.", "\(status)"))
    }
  }

  /// The other renderer of a Linux title on the Apple GPU, if this app has it. Only the player goes over to it, see
  /// EngineRenderer.resolved.
  private static func otherLinuxRenderer(_ ctx: Context) -> EngineRenderer? {
    guard ctx.linuxWine != nil, let used = ctx.renderer else { return nil }
    let other: EngineRenderer = used == .vulkan ? .dxmt : .vulkan
    return EngineRendererChoice.machine(wine: .linux, gpu: .apple).renderers.contains(other) ? other : nil
  }

  private func observeLinuxStart(_ ctx: Context, _ event: ReadyLinuxLaunchAdmission.Event) {
    guard isCurrent(ctx), !ctx.reportedStart, !ctx.cleaning, var admission = ctx.linuxAdmission else { return }
    let decision = admission.receive(event)
    ctx.linuxAdmission = admission
    switch decision {
    case .pending: break
    case .exited(let status):
      ctx.pendingExit = status
      startupFailed(ctx, error: Self.linuxStartupError(status, cancellation: ctx.cancellation, other: Self.otherLinuxRenderer(ctx)))
    case .playing:
      guard !ctx.isCancelled else {
        startupFailed(ctx, error: ctx.cancellationError)
        return
      }
      ctx.reportedStart = true
      setPhase(.playing)
      ctx.linuxPresentation?.admitForeground?()
      let callback = ctx.completion
      ctx.completion = nil
      callback?(.success(()))
    }
  }

  private func initializeAndLaunch(_ ctx: Context) throws {
    try checkCancellation(ctx)
    try paths.prepare()
    try FileManager.default.createDirectory(
      at: ctx.directory, withIntermediateDirectories: true, attributes: [.posixPermissions: 0o700])
    ctx.lease = try ctx.residentEnvironment?.borrow(profile: ctx.profile)
      ?? PrefixLease(paths: paths, profile: ctx.profile, gameID: ctx.game.id,
        usesWine: ctx.variant.platform == .windows && ctx.linuxWine == nil)
    try checkCancellation(ctx)
    let logPath = paths.logs.appendingPathComponent("session-" + ctx.id.uuidString + ".log")
    guard
      FileManager.default.createFile(
        atPath: logPath.path, contents: nil, attributes: [.posixPermissions: 0o600])
    else { throw LauncherError.failed(loc("Impossibile creare il log privato della sessione.")) }
    ctx.log = try FileHandle(forWritingTo: logPath)
    ctx.logURL = logPath
    if let linux = ctx.linuxWine {
      try launchLinuxWine(ctx, profile: linux)
      return
    }
    let overlay = project.appendingPathComponent("Build/libReadyOverlay.dylib")
    let plan = try LaunchPlan.build(
      game: ctx.game, variant: ctx.variant, runtime: ctx.runtime, paths: paths,
      profile: ctx.profile, overlay: ctx.runtime.isInProcessEngine && ctx.variant.platform == .windows ? nil : overlay,
      controlURL: ctx.controlFile,
      externalGPURequest: ctx.externalGPURequest,
      localAppleExternalOutputRequest: ctx.localAppleExternalOutputRequest)
    if case .externalGPU(let externalPlan) = plan.graphicsExecution {
      ctx.externalGPULaunchPlan = externalPlan
    }
    if let request = ctx.localAppleExternalOutputRequest {
      guard case .local(let engine) = plan.graphicsExecution,
        plan.localAppleExternalOutputSelection == request.selection,
        let validator = ctx.localAppleExternalOutputValidator,
        let revalidator = ctx.localAppleExternalOutputRevalidator,
        let observerRegistrar = ctx.localAppleExternalOutputObserverRegistrar,
        ctx.localAppleExternalOutputPreparer != nil
      else {
        throw LauncherError.unavailable(loc("The selected local Apple renderer has no verified external output provider."))
      }
      let admission = try validator(request, ctx.game, ctx.variant, ctx.runtime, engine)
      try admission.validate(
        request: request, profile: ctx.profile, gameID: ctx.game.id,
        platform: ctx.variant.platform, engine: engine)
      ctx.localAppleExternalOutputAdmission = admission
      ctx.localAppleExternalOutputReadRoots = try validateLocalAppleExternalOutputRoots(admission.readRoots)
      ctx.localAppleExternalOutputObservation = try observerRegistrar(admission) { [weak self, weak ctx] error in
        guard let self, let ctx else { return }
        self.onMain {
          guard self.isCurrent(ctx), !ctx.cleaning, !ctx.isCancelled else { return }
          ctx.cancel(message: loc("Apple external output session lost: %1$@", locError(error)),
            origin: .appleExternalOutputInvalidated)
          self.setPhase(.stopping)
          self.stopCurrent(ctx)
        }
      }
      // Validate once more immediately before any prefix initialization.
      try revalidator(admission)
    }
    try checkCancellation(ctx)
    if case .externalGPU(let externalPlan) = plan.graphicsExecution {
      switch externalPlan.presentationMode {
      case .macOSWindow:
        throw LauncherError.unavailable(
          loc("Remote Vulkan macOS-window presentation is not implemented; no image copyback is claimed."))
      case .offscreenReadback:
        throw LauncherError.unavailable(loc("Offscreen Vulkan readback is diagnostic-only and cannot launch a game."))
      case .externalMonitor:
        guard let validateExternalGPUPresentation,
          let prepareExternalGPUPresentation
        else {
          throw LauncherError.unavailable(
            loc("External-monitor output has no active external presentation provider."))
        }
        ctx.externalGPUPresentationPreparer = prepareExternalGPUPresentation
        ctx.externalGPUReadRoots = try validateExternalGPUPresentationRoots(
          validateExternalGPUPresentation(externalPlan))
      }
      try checkCancellation(ctx)
    }
    let installation = try ctx.variant.installationDirectory().path
    ctx.selectedEngine = plan.engine
    if let resident=ctx.residentEnvironment {
      guard plan.usesWine,resident.matches(plan,runtime:ctx.runtime) else {
        throw LauncherError.unavailable(loc("Il servizio Windows deve essere preparato con il percorso grafico selezionato."))
      }
    } else if plan.usesWine, let prefix = ctx.prefix {
      guard !LegacyMigration.blocksSession(paths: paths, profile: ctx.profile, gameID: ctx.game.id)
      else {
        throw LauncherError.unavailable(
          loc("Recupera la migrazione interrotta da Dati e ripristino prima di avviare il gioco."))
      }
      try checkCancellation(ctx)
      _ = try PrefixManager(paths: paths).prepare(
        profile: ctx.profile, gameID: ctx.game.id, saveRules: ctx.game.saveRules)
      try checkCancellation(ctx)
      let marker = prefix.appendingPathComponent(".ready/runtime-initialized")
      let prefixEngine: GraphicsEngine? = plan.engine.map { engine in
        ctx.runtime.residentGraphicsFamily == "kosmic-apple-v1" ? .d3dMetal : engine
      }
      let version = ctx.runtime.initializationIdentity(engine: prefixEngine)
      try EngineInstaller.prepareForRuntimeChange(version, prefix: prefix)
      // Project pure Wine PE32 builtins before wineboot. Renderer DLLs are selected
      // afterwards, so switching engines can restore the matching pure originals.
      try WindowsBuiltinBootstrap.prepare(runtime: ctx.runtime, prefix: prefix, engine: prefixEngine)
      // An update stopped mid-copy (Ready quit, a crash) can leave empty system binaries:
      // wineboot takes an empty file for a native one and never rewrites it, and every
      // Windows process then fails to start. Remove them and update the prefix again.
      let emptied = Self.removeEmptySystemBinaries(prefix: prefix)
      if ctx.runtime.isInProcessEngine, let server = ctx.runtime.wineServer {
        let modules = URL(fileURLWithPath: server).deletingLastPathComponent().deletingLastPathComponent()
          .appendingPathComponent("lib/wine/aarch64-windows")
        // What needs a 32-bit program was not set up: update the prefix again.
        if try Wow64Emulator.repair(prefix: prefix, modules: modules) { try? FileManager.default.removeItem(at: marker) }
      }
      if (try? String(contentsOf: marker, encoding: .utf8)) != version || emptied > 0 {
        try runInitializationStage(
          ctx, name: loc("Inizializzazione Wine"), program: plan.executable,
          arguments: ["wineboot", "-u"])
        _ = try PrefixManager(paths: paths).prepare(
          profile: ctx.profile, gameID: ctx.game.id, saveRules: ctx.game.saveRules)
        let registry = prefix.appendingPathComponent(".ready/folders.reg")
        let dosPath = "Z:" + registry.path.replacingOccurrences(of: "/", with: "\\")
        try runInitializationStage(
          ctx, name: loc("Configurazione cartelle Windows"), program: plan.executable,
          arguments: ["regedit", "/S", dosPath])
        try AtomicFile.writePrivate(Data(version.utf8), to: marker)
      }
      if plan.engine != nil && !ctx.runtime.isInProcessEngine,
        let registry = try WineHostedDisplayPolicy.pendingRegistry(prefix: prefix) {
        let dosPath = "Z:" + registry.path.replacingOccurrences(of: "/", with: "\\")
        try runInitializationStage(ctx, name: loc("Configurazione display Wine"), program: plan.executable,
          arguments: ["regedit", "/S", dosPath])
        try WineHostedDisplayPolicy.didImport(prefix: prefix)
      }
      try checkCancellation(ctx)
      try checkCancellation(ctx)
      switch plan.graphicsExecution {
      case .local(let engine):
        try EngineInstaller.configure(engine, runtime: ctx.runtime, paths: paths, prefix: prefix)
      case .externalGPU(let externalPlan):
        try EngineInstaller.configureExternal(externalPlan, runtime: ctx.runtime, paths: paths, prefix: prefix)
      }
    }
    try checkCancellation(ctx)
    var presentationReadRoots: [URL]
    switch plan.graphicsExecution {
    case .local:
      if plan.localAppleExternalOutputSelection != nil {
        guard let admission = ctx.localAppleExternalOutputAdmission,
          admission.selection == plan.localAppleExternalOutputSelection
        else {
          throw LauncherError.unavailable(loc("External output admission disappeared before presentation setup."))
        }
        presentationReadRoots = ctx.localAppleExternalOutputReadRoots
      } else {
        presentationReadRoots = plan.usesWine && !ctx.runtime.isInProcessEngine
          ? try validateWinePresentation?(ctx.variant,ctx.runtime,plan) ?? [] : []
      }
    case .externalGPU(let externalPlan):
      guard externalPlan.presentationMode == .externalMonitor else {
        throw LauncherError.unavailable(loc("Remote macOS-window presentation is not implemented."))
      }
      presentationReadRoots = ctx.externalGPUReadRoots
    }
    if plan.usesWine,!ctx.runtime.isInProcessEngine,let prefix=ctx.prefix,let media=try prepareWineMedia?(ctx.runtime,prefix){
      ctx.wineMediaEnvironment=media.environment
      for root in media.readRoots where !presentationReadRoots.contains(root){presentationReadRoots.append(root)}
    }
    if plan.usesWine, !ctx.runtime.isInProcessEngine {
      let job=try WineGameJobComponent.install(project:project,paths:paths)
      ctx.wineJob=job;presentationReadRoots.append(job.directory.deletingLastPathComponent())
    }
    try prepareSteamWineSession(ctx, plan: plan,presentationReadRoots:presentationReadRoots)
    try checkCancellation(ctx)
    if let prewarm=ctx.prewarm {
      guard plan.usesWine,let prefix=ctx.prefix,let lease=ctx.lease,let steam=ctx.steamSession,
        let engine = plan.engine else {
        throw LauncherError.invalid(loc("Preparazione residente incompleta."))
      }
      let resident=try ReadyResidentWindowsEnvironment(profile:ctx.profile,prefix:prefix,runtime:ctx.runtime,
        engine:engine,lease:lease,backend:steam)
      onMain { [self,ctx] in
        guard isCurrent(ctx),!ctx.isCancelled else { resident.stop();return }
        ctx.lease=nil;ctx.steamSession=nil
        try?ctx.log?.close();ctx.log=nil
        stateLock.lock();context=nil;phase = .idle;stateLock.unlock()
        let callback=ctx.completion;ctx.completion=nil
        callback?(.success(()));prewarm(.success(resident))
      }
      return
    }
    try AtomicFile.writePrivate(
      JSONSerialization.data(withJSONObject: ["visible": false, "selection": 0, "sequence": 1]),
      to: ctx.controlFile)
    var baseEnvironment = ReadyWineProcess.inherited
    for key in Array(baseEnvironment.keys) where Self.reservedEnvironment(key) {
      baseEnvironment.removeValue(forKey: key)
    }
    var gameEnvironment = baseEnvironment.merging(plan.environment) { _, new in
      new
    }
    gameEnvironment.merge(ctx.extraEnvironment) { _, new in new }
    // The player's variables (Opzioni › Avvio): over the store's, under every
    // trusted value merged below. Ready's own names were refused when saved.
    gameEnvironment.merge(Self.userEnvironment(ctx)) { _, user in user }
    gameEnvironment.merge(ctx.wineMediaEnvironment){_,trusted in trusted}
    if let steam = ctx.steamSession {
      gameEnvironment.merge(try steam.validatedEnvironment(
        game: ctx.game, variant: ctx.variant, profile: ctx.profile)) { _, trusted in trusted }
    }
    if ctx.variant.platform == .windows {
      gameEnvironment.merge(ControllerBus.environment(for: ctx.runtime)) { _, bus in bus }
    }
    // Development switches inherited by the standalone game host.
    for (key, value) in ProcessInfo.processInfo.environment
      where key.hasPrefix("READY_FEX_") || key == "READY_DRIVER_MEMLOCK" {
      gameEnvironment[key] = value
    }
    // Development: READY_ENGINE_ENV="NAME=value;NAME=value" on Ready itself sets engine diagnostics
    // (READY_GPUTIME, READY_IRQ_TRACE, ...) for the game it starts.
    gameEnvironment.merge(Self.developmentEngineOverrides) { _, override in override }
    let presentation: SessionGamePresentation?
    switch plan.graphicsExecution {
    case .local:
      if plan.localAppleExternalOutputSelection != nil {
        guard let admission = ctx.localAppleExternalOutputAdmission,
          let preparer = ctx.localAppleExternalOutputPreparer,
          let request = ctx.localAppleExternalOutputRequest
        else {
          throw LauncherError.unavailable(loc("The local Apple external output lease is unavailable."))
        }
        try checkCancellation(ctx)
        let output = try preparer(admission, plan)
        // Retain the returned resource before validation so a malformed provider
        // lease is still drained through cleanup before the prefix is released.
        ctx.localAppleExternalOutput = output
        guard output.admission == .some(admission), !output.isComponentDiagnostic,
          output.admission?.selection == request.selection,
          output.readRoots == ctx.localAppleExternalOutputReadRoots
        else {
          throw LauncherError.invalid(loc("The Apple external output lease does not match the live selection."))
        }
        guard output.frameUploadClient != nil else {
          throw LauncherError.unavailable(
            loc("The admitted output provider has no RHG_WINE_FRAME_HANDOFF callback context."))
        }
        // Create the empty external-only Wine host after the local provider is
        // ready, passing its callback context into host setup so registration
        // precedes RHGHostEnableWineWindowSession and producer connection.
        presentation = try prepareGamePresentation(
          ctx, plan: plan, frameUploadLease: output)
      } else if ctx.runtime.isInProcessEngine && ctx.variant.platform == .windows {
        applyEngineVideoOutput(environment: &gameEnvironment)
        EngineGPUChoice.load(profile: ctx.profile, gameID: ctx.game.id).apply(to: &gameEnvironment)
        ctx.canOwnOpenPCI = gameEnvironment["READY_WINE_GPU"] != "0"
        let route = ctx.canOwnOpenPCI ? ReadyWineRoute(gameEnvironment) : nil
        if let route {
          gameEnvironment.merge(route.engineEnvironment) { _, chosen in chosen }
        } else if gameEnvironment["READY_WINE_GPU"] != "1" {
          let renderer = try appleRenderer(ctx)
          ctx.renderer = renderer
          if renderer == .d3dMetal {
            // With D3DMetal there is no card to look for (see ReadyWineLauncher.m).
            gameEnvironment.merge(["READY_WINE_GPU": "0", "READY_D3DMETAL_DIR": D3DMetalToolkit.folder.path]) { set, _ in set }
            if EngineRendererChoice.metalFX(profile: ctx.profile, gameID: ctx.game.id) { gameEnvironment["READY_D3DMETAL_DLSS"] = "1" }
          }
        }
        try applyEngineShaderCaches(ctx, environment: &gameEnvironment, nvidia: route?.card?.vendorID == 0x10de)
        let streamSettings = StreamSettings.load()
        gameEnvironment["READY_PYROWAVE_MBPS"] = String(streamSettings.requestedRate)
        gameEnvironment["READY_PYROWAVE_CHROMA"] = String(streamSettings.chroma)
        // Diagnostics, bounded: hosted input on both sides, the remote layer's start.
        gameEnvironment["RWH_INPUT_TRACE"] = "1"
        setenv("RHG_INPUT_TRACE", "1", 1)
        setenv("RHG_REMOTE_TRACE", "1", 1)
        // Live counters for Ready's on-screen display and overlay widget.
        if let telemetry = GameTelemetrySession(sessionID: ctx.id,
          gameID: ctx.game.id, gameTitle: ctx.game.title, gpuService: gameEnvironment["READY_GPU_SERVICE"]) {
          ctx.telemetry = telemetry
          telemetry.updateSensors(PerformanceOverlaySettings.load(), visible: false)
          gameEnvironment[GameTelemetrySession.environmentKey] = telemetry.path
          gameEnvironment["READY_DISPLAY_LIBRARY_LAYERS_MODEL"] = ctx.directHUDFile.path
          // Card settings (Prestazioni › Performance): the game's profile, read by the engine at boot.
          let profile = GPUTuningStore.load().profile(forGame: ctx.game.id)
          telemetry.setTuning(profile.requestText)
          // A client has no backend function to read the profile at boot.
          if gameEnvironment["READY_SEPARATE_WINE"] == "1", gameEnvironment["READY_LOW_LATENCY"] == nil,
             let mode = profile.lowLatency, mode != .off {
            gameEnvironment["READY_LOW_LATENCY"] = mode.rawValue
          }
          // PyroWave bitrate (Prestazioni › Personalizza), also changed live from the overlay.
          telemetry.setStreamPolicy(streamSettings)
        }
        // Shown inside Ready's window with Ready's overlay above it, like Wine games were. Without
        // a presentation hook (or when it declines) the engine shows the game in its own window.
        presentation = try prepareGamePresentation(ctx, plan: plan)
      } else {
        presentation = try prepareGamePresentation(ctx,plan:plan)
      }
    case .externalGPU(let externalPlan):
      guard externalPlan.presentationMode == .externalMonitor,
        let prepareExternalGPUPresentation = ctx.externalGPUPresentationPreparer
      else {
        throw LauncherError.unavailable(loc("External monitor presentation was not validated before prefix setup."))
      }
      let output = try prepareExternalGPUPresentation(externalPlan, ctx.externalGPUReadRoots)
      ctx.externalGPUPresentation = output
      guard output.mode == externalPlan.presentationMode,
        output.route == externalPlan.route,
        output.adapterUUID == externalPlan.adapter.deviceUUID,
        output.sessionID == externalPlan.sessionID,
        output.connectionGeneration == externalPlan.connectionGeneration,
        output.controlSessionID == externalPlan.controlSessionID,
        output.serverGeneration == externalPlan.serverGeneration,
        output.readRoots == ctx.externalGPUReadRoots
      else {
        throw LauncherError.invalid(loc("External monitor lease does not match the validated adapter output."))
      }
      presentation = nil
    }
    ctx.presentation=presentation
    try checkCancellation(ctx)
    if let presentation, let preflight = presentation.nativeGPU {
      ctx.nativeGPU = try prepareNativeGPU(ctx, plan: plan, presentation: presentation, preflight: preflight)
      try checkCancellation(ctx)
    }
    if let presentation {
      gameEnvironment.merge(presentation.environment){_,trusted in trusted}
      if presentation.environment["READY_HOSTED_GAME_TRANSPORT"] != "remote-layer" {
        gameEnvironment["MTL_HUD_ENABLED"]="0"
        gameEnvironment.removeValue(forKey:"MTL_HUD_LOG_ENABLED")
      }
      gameEnvironment.removeValue(forKey:"READY_OVERLAY_LIBRARY")
      gameEnvironment.removeValue(forKey:"DYLD_INSERT_LIBRARIES")
      if let binding=presentation.wineBinding{gameEnvironment["WINELOADER"]=binding.loader.path}
      // The engine's wineserver reads WINEMSYNC when it starts (Steam sessions set it in their host);
      // a value from READY_ENGINE_ENV (development) wins.
      if presentation.engineBinding != nil, gameEnvironment["WINEMSYNC"] == nil {
        gameEnvironment["WINEMSYNC"] = SteamWineHostProcess.engineMSync
      }
    }
    if ctx.variant.platform == .macOS {
      // Applied last: transient/store environment cannot redirect the trusted
      // session scratch area. Wine's Windows TEMP/profile semantics are kept.
      gameEnvironment.merge(try SessionScratchDirectory.nativeEnvironment(sessionID:ctx.id)){_,trusted in trusted}
    }
    // Initialization diagnostics must not poison classification of a later DRM/game failure.
    ctx.gameLogOffset = (try? ctx.log?.seekToEnd()) ?? 0
    if plan.usesWine,ctx.wineJob != nil {
      let relative="Profiles/"+ctx.profile.uuidString+"/Windows/GameSessions/"+ctx.id.uuidString
      try SafePath.requireDirectoryChain(relative,under:paths.root)
      let state=paths.root.appendingPathComponent(relative)
      try FileManager.default.createDirectory(at:state,withIntermediateDirectories:true,attributes:[.posixPermissions:0o700])
      ctx.wineJobState=state.resolvingSymlinksInPath()
    }
    let workingDirectory = URL(fileURLWithPath: plan.currentDirectory)
    let program = presentation?.wineBinding?.launcher.path ?? plan.executable
    var gameArguments = (presentation?.wineBinding.map { [$0.windowsExecutable.path] + Array(plan.arguments.dropFirst()) }
      ?? plan.arguments) + ctx.extraArguments
    if let token = ctx.epicOwnershipToken {
      let destination = ctx.directory.appendingPathComponent("epic-ownership.ovt")
      try AtomicFile.writePrivate(token, to: destination)
      ctx.epicOwnershipToken = nil
      ctx.epicTokenFile = destination
      let path = ctx.variant.platform == .windows ? "Z:" + destination.path.replacingOccurrences(of: "/", with: "\\") : destination.path
      gameArguments.append("-epicovt=" + path)
    }
    applyUserDLLOverrides(ctx, environment: &gameEnvironment)
    let (task, input) = try configureHost(
      ctx, program: program, arguments: gameArguments,
      environment: gameEnvironment, directory: workingDirectory,
      installation: installation)
    defer { try? input.close() }
    task.terminationHandler = { [weak self, ctx] exited in
      ctx.recordKeeperExit()
      self?.onMain { [weak self, ctx] in self?.gameExited(ctx, status: exited.terminationStatus) }
    }
    try DispatchQueue.main.sync { [self, ctx] in
      guard isCurrent(ctx), !ctx.isCancelled else { return }
      onWillLaunch?()
    }
    try checkCancellation(ctx)
    if let gpu = ctx.nativeGPU, !gpu.running {
      throw LauncherError.unavailable(loc("Il servizio GPU esterna non è disponibile."))
    }
    try task.run()
    ctx.setProcess(task)
    // Before SCM_RIGHTS can duplicate the lock into the keeper, relinquish the
    // parent's right to explicitly unlock that shared open-file-description.
    ctx.lease?.markTransferredToSessionHost()
    if let handoff = ctx.steamHandoff {
      do { try handoff.didSpawn(); ctx.steamHandoff = nil }
      catch { ctx.cancel(); stopCurrent(ctx); throw error }
    }
    try? input.close()
    do { try checkCancellation(ctx) }
    catch { stopCurrent(ctx); throw error }
    if ctx.isCancelled {
      stopCurrent(ctx)
      throw ctx.cancellationError
    }
    if let gpu = ctx.nativeGPU, gpu.title != nil { try confirmTitle(ctx, gpu: gpu, task: task) }
    onMain { [self, ctx, task] in
      guard isCurrent(ctx) else { return }
      if !ctx.isCancelled {
        if let telemetry = ctx.telemetry {
          telemetry.attach(supervisorPID: task.processIdentifier)
          PerformanceMonitor.shared.begin(telemetry)
          MainActor.assumeIsolated { publishDirectHUD(for: ctx, sessionID: telemetry.sessionID) }
          if let report = ctx.presentation?.engineFramesShown {
            // Frames the engine drew into the hosted layer back up the native
            // first-presentation signal (see HostedGamePresentation).
            func poll() {
              DispatchQueue.main.asyncAfter(deadline: .now() + 0.25) { [weak ctx] in
                guard let ctx, let telemetry = ctx.telemetry, ctx.presentation != nil else { return }
                if report(telemetry.drawnFrameCount()) { poll() }
              }
            }
            poll()
          }
        }
        if let gpu = ctx.nativeGPU {
          gpu.onLoss = { [weak self, weak ctx, weak gpu] in
            guard let self, let ctx, let gpu, self.isCurrent(ctx), ctx.nativeGPU === gpu,
                  !ctx.isCancelled, !ctx.cleaning, !ctx.finishing, task.isRunning else { return }
            if let endpoint = gpu.endpoint { _ = shutdown(endpoint.fileDescriptor, SHUT_RDWR) }
            ctx.cancel(message: loc("La sessione di controllo GPU esterna è stata persa."),
                       origin: .externalGPUInvalidated)
            self.setPhase(.stopping)
            self.stopCurrent(ctx)
          }
          if !gpu.running { gpu.onLoss?() }
        }
        ctx.presentation?.didSpawn?()
        watchAntiCheat(ctx)
        ctx.externalGPUPresentation?.didSpawn(supervisorPID: task.processIdentifier)
        ctx.localAppleExternalOutput?.didSpawn(supervisorPID: task.processIdentifier) { [weak self, weak ctx] result in
          guard case .failure(let error) = result, let self, let ctx else { return }
          self.onMain {
            guard self.isCurrent(ctx), !ctx.cleaning, !ctx.isCancelled else { return }
            ctx.cancel(message: loc("External display frame attachment failed: %1$@", locError(error)),
              origin: .presentationFailure)
            self.setPhase(.stopping)
            self.stopCurrent(ctx)
          }
        }
      }
      sequence = 1
      ctx.reportedStart = true
      setPhase(ctx.isCancelled ? .stopping : .playing)
      let callback = ctx.completion
      ctx.completion = nil
      callback?(.success(()))
      monitor = Timer.scheduledTimer(withTimeInterval: 0.25, repeats: true) {
        [weak self, weak ctx] _ in if let ctx { self?.pollOverlay(ctx) }
      }
      // A quick-exiting game may finish before this main-queue callback. Deliver
      // completion first, then a single onFinish, rather than losing the exit.
      if let exit = ctx.pendingExit {
        finishGame(ctx, status: exit)
      } else if !task.isRunning {
        finishGame(ctx, status: task.terminationStatus)
      }
    }
  }
  /// Wine authentication uses the initialized game's own prefix/runtime. Grants
  /// are minted by preparation now, never before slow wineboot or DLL setup.
  private func prepareSteamWineSession(_ ctx: Context, plan: LaunchPlan?,presentationReadRoots:[URL]) throws {
    guard let preparation=ctx.winePreparation else{return}
    guard (plan?.usesWine == true && ctx.linuxSteam == nil) || (plan == nil && ctx.linuxSteam != nil),
      let prefix=ctx.linuxSteam?.prefix ?? ctx.prefix,let lease=ctx.lease,
      let server=ctx.selectedEngine.flatMap{ctx.runtime.engineWineServers?[$0.rawValue]} ?? ctx.runtime.wineServer
    else{throw LauncherError.invalid(loc("Ambiente Wine Steam incompleto."))}
    let input=try lease.handleForSessionHost()
    // A guardian may now duplicate this OFD even when wineboot was unnecessary.
    // Parent teardown must only close, never LOCK_UN a surviving guardian.
    lease.markTransferredToSessionHost()
    defer{try?input.close()}
    let selectedLoader: URL
    if let engine = ctx.selectedEngine {
      selectedLoader = try ctx.runtime.selectedWineLoader(engine: engine)
    } else {
      selectedLoader = try ctx.runtime.selectedBaseWineLoader()
    }
    let reply=SteamWinePreparationReply()
    onMain{[weak self,ctx]in
      MainActor.assumeIsolated{
        guard let self,self.isCurrent(ctx),!ctx.isCancelled else{reply.abandon();return}
        if let linux = ctx.linuxSteam {
          guard let pending = preparation as? SteamWineSessionPreparation else {
            reply.receive(.failure(SteamWineSessionPreparation.Failure.invalidContext))
            return
          }
          do { try pending.useLinux(linux) }
          catch { reply.receive(.failure(error)); return }
        }
        if ctx.runtime.supportsControllerBus, ctx.linuxSteam == nil { preparation.useControllerBus(ControllerBus.address) }
        preparation.prepareLease(prefix:prefix,wine:selectedLoader,
          wineserver:URL(fileURLWithPath:server),profile:ctx.profile,sessionID:ctx.id,
          prefixLeaseHandle:input,presentationReadRoots:presentationReadRoots){reply.receive($0)}
      }
    }
    let deadline=DispatchTime.now()+180
    while reply.signal.wait(timeout:.now()+0.05) == .timedOut{
      if ctx.isCancelled || DispatchTime.now()>=deadline{
        reply.abandon()
        onMain{MainActor.assumeIsolated{preparation.cancel()}}
        if ctx.isCancelled{throw ctx.cancellationError}
        throw LauncherError.failed(loc("Timeout durante la preparazione Steam per Wine."))
      }
    }
    if ctx.isCancelled{reply.abandon();throw ctx.cancellationError}
    let steam=try reply.take()
    guard steam.isReady,steam.sessionID==ctx.id,steam.profile==ctx.profile,
      steam.platform == .windows,steam.gameID==UInt32(ctx.game.storeID) else{
      onMain{steam.stop()};throw LauncherError.invalid(loc("Il componente Steam non corrisponde alla sessione Wine."))
    }
    ctx.steamSession=steam
    DispatchQueue.main.sync{[self,ctx]in
      steam.onInvalidated={[weak self,weak ctx]in
        guard let self,let ctx else{return}
        self.onMain{
          guard self.isCurrent(ctx),!ctx.cleaning,!ctx.finishing else{return}
          // The keeper observes Steam's health pipe. A live in-process game
          // owns the GPU and can finish draining before its backend is reaped.
          if ctx.runtime.isInProcessEngine, ctx.currentProcess()?.isRunning == true { return }
          ctx.cancel(origin:.steamInvalidated);self.setPhase(.stopping);self.stopCurrent(ctx)
        }
      }
    }
  }
  /// Shader caches of the in-process engine, per profile and game. A game
  /// can still start if any of the cache directories are unavailable.
  private func applyEngineShaderCaches(_ ctx: Context, environment: inout [String: String], nvidia: Bool) throws {
    let inherited = ctx.linuxWine == nil ? [:] : ReadyWineProcess.inherited
    let setting = NVIDIAResidentCache.setting
    let preference = environment[setting] ?? ctx.extraEnvironment[setting] ??
      Self.developmentEngineOverrides[setting] ?? ProcessInfo.processInfo.environment[setting]
    let hold = NVIDIAResidentCache.enabled(nvidia: nvidia, preference: preference)
    var ownedRoots: [URL] = []
    var caches = [("VKD3D", "VKD3D_SHADER_CACHE_PATH")]
    if nvidia { caches.append(("NVIDIA", "__GL_SHADER_DISK_CACHE_PATH")) }
    let provideLinuxCache = environment["READY_ELF_HOST_DIRS"] == nil && environment["READY_ELF_CACHE_HOME"] == nil
    if provideLinuxCache { caches.append(("Linux", "READY_ELF_CACHE_HOME")) }
    for (name, variable) in caches
    where environment[variable] == nil {
      let relative = "Caches/" + name + "/" + SafePath.key(ctx.profile.uuidString + "\n" + ctx.game.id)
      let cache = paths.root.appendingPathComponent(relative, isDirectory: true)
      if name == "Linux" && cache.path.contains(":") { continue }
      do {
        try SafePath.requireDirectoryChain(relative, under: paths.root)
        try FileManager.default.createDirectory(at: cache, withIntermediateDirectories: true,
                                                attributes: [.posixPermissions: 0o700])
      } catch { continue }
      environment[variable] = name == "VKD3D" ? "Z:" + cache.path.replacingOccurrences(of: "/", with: "\\") : cache.path
      if name == "NVIDIA" { environment["__GL_SHADER_DISK_CACHE"] = "1" }
      if hold && inherited[variable] == nil && inherited["READY_ELF_HOST_DIRS"] == nil {
        let managedHome = inherited["READY_ELF_HOME"] == nil && environment["READY_ELF_HOME"] == nil
        ownedRoots += NVIDIAResidentCache.roots(for: cache, cache: name, managedHome: managedHome)
      }
    }
    // CUDA's JIT cache (DLSS and other NGX features compile through it): one for every game.
    if environment["CUDA_CACHE_PATH"] == nil {
      let relative = "Caches/CUDA"
      let cache = paths.root.appendingPathComponent(relative, isDirectory: true)
      if (try? SafePath.requireDirectoryChain(relative, under: paths.root)) != nil,
        (try? FileManager.default.createDirectory(at: cache, withIntermediateDirectories: true,
                                                  attributes: [.posixPermissions: 0o700])) != nil {
        environment["CUDA_CACHE_PATH"] = cache.path
      }
    }
    // Export only managed directories. A caller specifying its own Linux
    // cache must also include it in its own list of allowed host paths.
    var hostDirectories = ["__GL_SHADER_DISK_CACHE_PATH", "CUDA_CACHE_PATH"].compactMap { environment[$0] }
    if provideLinuxCache, let linuxCache = environment["READY_ELF_CACHE_HOME"] {
      hostDirectories.append(linuxCache)
    }
    if !hostDirectories.isEmpty, environment["READY_ELF_HOST_DIRS"] == nil {
      environment["READY_ELF_HOST_DIRS"] = hostDirectories.joined(separator: ":")
    }
    guard !Thread.isMainThread, !ownedRoots.isEmpty else { return }
    if let cache = NVIDIAResidentCache(roots: ownedRoots, cancelled: { ctx.isCancelled }) {
      ctx.retainGLCache(cache)
      FileHandle.standardError.write(Data("READY_NVIDIA_CACHE files=\(cache.count) bytes=\(cache.reservedBytes) skipped=\(cache.skipped)\n".utf8))
    }
    try checkCancellation(ctx)
  }

  /// Without a card: the player's renderer, or the best this app has for the program that draws. Its imports say
  /// which Direct3D it can use; a launcher's say little, and every renderer serves what it was not asked for.
  private func appleRenderer(_ ctx: Context) throws -> EngineRenderer {
    let entry = URL(fileURLWithPath: ctx.variant.executable ?? "").resolvingSymlinksInPath()
    let image = PEImports.presentationImage(for: ctx.variant, entry: entry)
    let apis = (try? PEImports.graphicsAPIs(at: image)) ?? []
    let architecture = (try? ArchitectureProbe.inspect(image)) ?? .unknown
    ctx.rendererNeeds = (apis, architecture)
    guard var renderer = EngineRendererChoice.resolved(profile: ctx.profile, gameID: ctx.game.id, wine: .darwin, gpu: .apple,
                                                       apis: apis, architecture: architecture) else {
      throw LauncherError.unavailable(loc("Questa copia di Ready non può disegnare i giochi Windows sulla GPU Apple. Collega una GPU esterna o installa una versione completa."))
    }
    // A damaged copy: the other renderer, which every app with D3DMetal has.
    if renderer == .d3dMetal, !D3DMetalToolkit.verify() { renderer = .vulkan }
    FileHandle.standardError.write(Data("READY_LAUNCH renderer=\(renderer.rawValue) apis=\(apis.joined(separator: ",")) architecture=\(architecture.rawValue)\n".utf8))
    return renderer
  }

  /// A title that was to draw in its own process and ended without having got there (NativeInProcess.End).
  /// ReadyNativeLocal.dylib writes the line when the renderer is open.
  private func titleFailed(_ ctx: Context, status: Int32, log: String) -> Bool {
    guard let gpu = ctx.nativeGPU, gpu.title != nil else { return false }
    return NativeInProcess.End(started: gpu.titleStarted, admitted: gpu.titlePID != nil, status: status,
                               drewNothing: ctx.telemetry?.drewNothing,
                               opened: log.contains("READY_NATIVE_ROUTE v=1 phase=open")).failed(on: ctx.nativeRoute)
  }

  /// On the standard route the next launch of this title takes the separate renderer. Says so to the player.
  private func titleSetback(_ ctx: Context) -> String? {
    guard ctx.nativeRoute == .standard else { return nil }
    nativeSetbacks.record(ctx.nativeTitleKey)
    return loc("Il gioco non è partito sulla GPU esterna. Riprova: Ready userà un percorso più compatibile.")
  }

  /// What to say after an error before the first frame, not one of the session's own (73, 75), on the Apple GPU. In
  /// Automatic the next launch tries the next renderer. Nil when none is left to try, or the player chose this one.
  /// A Linux title that drew nothing never gets here: linuxStartupError.
  private func rendererFailure(_ ctx: Context, status: Int32) -> String? {
    guard ctx.linuxWine == nil, let renderer = ctx.renderer, ![0, 73, 75].contains(status), !ctx.isCancelled,
          ctx.telemetry?.drewNothing == true else { return nil }
    EngineRendererChoice.recordFailure(renderer, profile: ctx.profile, gameID: ctx.game.id)
    let next = EngineRendererChoice.resolved(profile: ctx.profile, gameID: ctx.game.id, wine: .darwin, gpu: .apple,
                                             apis: ctx.rendererNeeds.apis, architecture: ctx.rendererNeeds.architecture)
    FileHandle.standardError.write(Data("READY_SESSION renderer=\(renderer.rawValue) frames=0 next=\(next?.rawValue ?? "none")\n".utf8))
    guard let next, next != renderer else { return nil }
    return loc("Il gioco si è chiuso prima della prima immagine · codice %1$@. Al prossimo avvio Ready proverà %2$@.", "\(status)", next.name)
  }

  /// The engine picks the external GPU's monitor or the Mac window by itself; Impostazioni ›
  /// Schermo › Schermo del gioco can force one (READY_VULKAN_PRESENT), unless the environment already does.
  private func applyEngineVideoOutput(environment: inout [String: String]) {
    guard environment["READY_VULKAN_PRESENT"] == nil else { return }
    switch EngineVideoOutput.current {
    case .automatic: break
    case .mac: environment["READY_VULKAN_PRESENT"] = StreamSettings.load().transport.rawValue
    case .monitor: environment["READY_VULKAN_PRESENT"] = "display"
    }
  }
  private func validNativeShim(_ presentation: SessionGamePresentation) -> Bool {
    guard presentation.shim.path == project.appendingPathComponent("Build/libReadyHostedGame.dylib").path,
          let data = try? Data(contentsOf: presentation.shim, options: .mappedIfSafe) else { return false }
    return SHA256.hash(data: data).map { String(format: "%02x", $0) }.joined() == presentation.shimSHA256
  }

  /// Called only after store authorization and the native presentation preflight.
  /// Only the renderer joins the owner: the game itself, or a process of its own (nativeRoute).
  /// The game remains a native macOS process that the session host starts.
  private func prepareNativeGPU(_ ctx: Context, plan: LaunchPlan, presentation: SessionGamePresentation,
                                preflight: NativeGamePreflight) throws -> ReadyNativeGPUChannel? {
    guard ctx.variant.platform == .macOS, case .local = plan.graphicsExecution, !plan.usesWine,
          ctx.prefix == nil, ctx.linuxWine == nil, presentation.wineBinding == nil,
          presentation.engineBinding == nil, presentation.localFrameUploadLease == nil,
          presentation.environment["READY_HOSTED_GAME_TRANSPORT"] == nil,
          presentation.environment["READY_NATIVE_WINDOW_SESSION"] == nil,
          preflight.graphics.contains(.metal), preflight.architecture != .x86_64,
          presentation.nativeMetalRegistryID == nil, validNativeShim(presentation)
    else { throw LauncherError.invalid(loc("Componente di presentazione non valido.")) }
    let devices = EngineGPUChoice.supported(ExternalGPUMonitor.connectedHardware())
    let choice = NativeGPUChoice.load(profile: ctx.profile, gameID: ctx.game.id, devices: devices)
    let selected: ExternalGPUDeviceInfo?
    switch choice {
    case .apple: return nil
    case .automatic:
      selected = ReadyWineRoute.first(devices) { ReadyGPUService.socket(for: $0) != nil }
    case .external(let vendor, let registry):
      selected = devices.first { registry != 0 && $0.pciRegistryID == registry && $0.vendorID == vendor }
    }
    guard let selected else {
      if choice == .automatic { return nil }
      throw LauncherError.unavailable(loc("La GPU esterna scelta per questo gioco non è collegata."))
    }
    let card = ReadyNativeGPUChannel.Card(registry: selected.pciRegistryID, vendor: selected.vendorID,
                                          device: selected.deviceID)
    do {
      let resident = ReadyGPUService.socket(for: card.registry)
      if resident == nil {
        // A legacy library can hold a card directly, without a joinable socket.
        let free = DispatchQueue.main.sync { MainActor.assumeIsolated {
          nativeCardAvailable?(card.registry) == true && ReadyGPUService.socket(for: card.registry) == nil
        } }
        guard free else { throw ReadyNativeGPUChannel.Failure.owner }
      }
      let binaries = try ReadyNativeGPUChannel.Binaries(contents: Bundle.main.bundleURL.appendingPathComponent("Contents"))
      let monitorAvailable = resident != nil && ProcessInfo.processInfo.environment["READY_WINE_GPU"] != "0"
        && Self.developmentEngineOverrides["READY_WINE_GPU"] != "0"
        && DispatchQueue.main.sync { MainActor.assumeIsolated { nativeMonitorActive?(card.registry) == true } }
      let settings = StreamSettings.load()
      // The library may stay on the GPU monitor while the game streams back
      // to the Mac. Use the same game destination and transport as Settings.
      let route = ResidentVideoRoute(library: .library, game: .current, stream: settings.transport)
      let destination = PresentationSettings.Output(route: route, monitorAvailable: monitorAvailable)
      let display = destination == .monitor
      var output = ReadyNativeGPUChannel.Output.display
      var policy = [String: String]()
      if !display {
        let pyrowave = destination == .pyrowave
        policy = PresentationSettings.load(for: destination).environment
        let hz = DispatchQueue.main.sync { MainActor.assumeIsolated { nativeWindowRefresh?() ?? 60 } }
        // Dimensions come from the actual drawable. Auto is resolved by the
        // encoder from its coded extent, including every resize.
        output = pyrowave ? .pyrowave(rate: settings.requestedRate, chroma: UInt32(settings.chroma), hz: hz) : .framebuffer
      }
      // Start with the same policy the renderer will read from its environment.
      // PerformanceMonitor.begin updates this mapping on StreamSettings.changed.
      let telemetry = GameTelemetrySession(sessionID: ctx.id, gameID: ctx.game.id,
                                           gameTitle: ctx.game.title, gpuService: resident, nativeWindow: !display)
      telemetry?.updateSensors(PerformanceOverlaySettings.load(), visible: false)
      telemetry?.setStreamPolicy(settings)
      let files = ReadyNativeGPUChannel.RendererFiles.prepare(
        card: card, gameKey: SafePath.key(ctx.nativeTitleKey),
        root: paths.root, session: ctx.directory, telemetry: telemetry?.path)
      let check = { [self] in
        try checkCancellation(ctx)
        if let steam = ctx.steamSession, !steam.isReady { throw ReadyNativeGPUChannel.Failure.lost }
      }
      func connect(_ title: NativeInProcess.Title?) throws -> ReadyNativeGPUChannel {
        try ReadyNativeGPUChannel.connect(card: card, resident: resident, binaries: binaries,
                                          output: output, policy: policy, files: files, title: title, check: check)
      }
      let driverKey = "driver\n" + String(card.vendor)
      if ctx.nativeRoute == .standard, nativeSetbacks.contains(driverKey) { ctx.nativeRoute = .separate }
      let channel = try ctx.nativeRoute.open(
        inTitle: {
          let title: NativeInProcess.Title
          do { title = try prepareTitle(ctx, plan: plan, preflight: preflight, card: card, check: check) }
          catch let error as NativeInProcess.Failure {
            // The same driver would fail again, after as long, for every title.
            switch error { case .translation, .timeout: nativeSetbacks.record(driverKey); default: break }
            throw error
          }
          return try connect(title)
        },
        separate: { try connect(nil) }, check: check)
      if output != .framebuffer {
        let admitted = DispatchQueue.main.sync { MainActor.assumeIsolated {
          guard isCurrent(ctx), !ctx.isCancelled, channel.running else { return false }
          if display {
            return !ResidentVideoRoute.current.macGame && ReadyGPUService.socket(for: card.registry) == resident &&
              nativeMonitorActive?(card.registry) == true &&
              presentation.enableNativeDisplay?(card.registry) == true
          }
          return presentation.enableNativePyrowave?() == true
        } }
        if !admitted {
          _ = channel.stop()
          throw ReadyNativeGPUChannel.Failure.lost
        }
      }
      if !display, let telemetry {
        DispatchQueue.main.sync { presentation.observeNativeWindow?(telemetry) }
      }
      ctx.nativeGPUReceipt = ["metalExecution": channel.title == nil ? "renderer-process" : "in-process",
                              "metalImageABI": preflight.nativeMetalABI.rawValue]
      ctx.telemetry = telemetry
      return channel
    } catch {
      try checkCancellation(ctx)
      if let steam = ctx.steamSession, !steam.isReady {
        throw LauncherError.unavailable(loc("La sessione Steam non è più disponibile. Il gioco è stato chiuso."))
      }
      // What was asked for by name does not turn into something else.
      if ctx.nativeRoute == .required {
        NativeInProcess.log("failed=\(error)")
        throw error is NativeInProcess.Failure ? error : LauncherError.unavailable(loc("Il servizio GPU esterna non è disponibile."))
      }
      if choice == .automatic {
        ctx.nativeGPUReceipt = ["appleFallback": true, "registry": card.registry, "vendor": card.vendor]
        return nil
      }
      throw LauncherError.unavailable(loc("Il servizio GPU esterna non è disponibile."))
    }
  }

  /// The first start with a new driver translates it, which takes some seconds.
  private func prepareTitle(_ ctx: Context, plan: LaunchPlan, preflight: NativeGamePreflight, card: ReadyNativeGPUChannel.Card,
                            check: () throws -> Void) throws -> NativeInProcess.Title {
    onMain { [self, ctx] in if isCurrent(ctx) { onPreparationStatus?(loc("Preparazione della GPU esterna.")) } }
    defer { onMain { [self, ctx] in if isCurrent(ctx) { onPreparationStatus?(nil) } } }
    return try NativeInProcess.Title(
      executable: URL(fileURLWithPath: plan.executable), abi: preflight.nativeMetalABI, vendor: card.vendor,
      contents: Bundle.main.bundleURL.appendingPathComponent("Contents"), roots: [paths.root, ctx.directory], check: check)
  }

  /// The title is running. The session begins when the owner has let in that very process.
  private func confirmTitle(_ ctx: Context, gpu: ReadyNativeGPUChannel, task: Process) throws {
    do {
      guard let pid = try gpu.confirmTitle(supervisor: { task.isRunning }, check: { [self] in try checkCancellation(ctx) }) else { return }
      ctx.nativeGPUReceipt?["titlePID"] = pid
      NativeInProcess.log("confirmed pid=\(pid) card=\(String(format: "%04x:%04x", gpu.card.vendor, gpu.card.device))")
    } catch {
      NativeInProcess.log("failed=\(error)")
      stopCurrent(ctx)
      try checkCancellation(ctx)
      if NativeInProcess.concernsTitle(error), let text = titleSetback(ctx) { throw LauncherError.unavailable(text) }
      throw error is NativeInProcess.Failure ? error : LauncherError.unavailable(loc("La sessione di controllo GPU esterna è stata persa."))
    }
  }

  private func prepareGamePresentation(
    _ ctx: Context, plan: LaunchPlan,
    frameUploadLease: SessionLocalAppleExternalOutputLease? = nil
  ) throws -> SessionGamePresentation? {
    let reply=PresentationReply()
    onMain{[weak self,ctx]in
      guard let self,self.isCurrent(ctx),!ctx.isCancelled else{reply.abandon();reply.signal.signal();return}
      if ctx.variant.platform == .windows {
        if let frameUploadLease, frameUploadLease.frameUploadClient != nil {
          guard let hook = self.prepareWineExternalFramePresentation else {
            reply.receive(.failure(LauncherError.unavailable(
              loc("The external-output Wine host factory is not installed."))))
            return
          }
          hook(ctx.game,ctx.variant,ctx.id,plan,frameUploadLease){reply.receive($0)}
        } else {
          guard let hook=self.prepareWinePresentation else{reply.receive(.success(nil));return}
          hook(ctx.game,ctx.variant,ctx.id,plan){reply.receive($0)}
        }
      }else{
        guard let hook=self.preparePresentation else{reply.receive(.success(nil));return}
        hook(ctx.game,ctx.variant,ctx.id){reply.receive($0)}
      }
    }
    let deadline=DispatchTime.now()+15
    while reply.signal.wait(timeout:.now()+0.05) == .timedOut {
      if ctx.isCancelled{reply.abandon();throw ctx.cancellationError}
      if DispatchTime.now()>=deadline{reply.abandon();throw LauncherError.failed(loc("Timeout durante la preparazione della finestra del gioco."))}
    }
    if ctx.isCancelled{reply.abandon();throw ctx.cancellationError}
    let presentation=try reply.take()
    if let diagnosticLease = presentation?.localFrameUploadLease,
      diagnosticLease.isComponentDiagnostic {
      guard ctx.localAppleExternalOutput == nil else {
        throw LauncherError.invalid(loc("Only one local frame-upload lease may own a session."))
      }
      ctx.localAppleExternalOutput = diagnosticLease
    }
    if let presentation {
      do {
        guard let path=ctx.variant.executable else{throw LauncherError.invalid(loc("Eseguibile del gioco assente."))}
        let target=URL(fileURLWithPath:path)
        let nativeWindows=presentation.environment["READY_NATIVE_WINDOW_SESSION"] != nil
        if nativeWindows {
          guard ctx.variant.platform == .macOS,presentation.wineBinding==nil,
            presentation.environment["READY_NATIVE_WINDOW_SESSION"]=="1",
            presentation.environment["READY_HOSTED_GAME_TRANSPORT"]=="remote-layer"
          else{throw LauncherError.invalid(loc("Capacità delle finestre native non valida."))}
        }
        if ctx.variant.platform == .macOS {
          guard presentation.wineBinding==nil else{throw LauncherError.invalid(loc("Binding Wine associato a un gioco nativo."))}
          let executable=target.pathExtension.lowercased()=="app" ? try NativeBinaryProbe.applicationExecutable(target):target
          let architecture=try NativeBinaryProbe.inspect(executable)
          // The original Metal producer is ARM-only. The separate AppKit/GL
          // producer also supports Intel guests under Rosetta; check its actual
          // Mach-O slices rather than the launcher's or catalog's architecture.
          guard architecture != .x86_64 || nativeWindows else{throw LauncherError.invalid(loc("La presentazione Intel richiede il componente finestre AppKit."))}
          let shimArchitecture=try NativeBinaryProbe.inspectLibrary(presentation.shim)
          let requiredArchitecture:BinaryArchitecture=architecture == .x86_64 ? .x86_64:.arm64
          guard shimArchitecture == requiredArchitecture || shimArchitecture == .universal
          else{throw LauncherError.invalid(loc("Il componente di presentazione non supporta l’architettura del gioco."))}
        }else if let engine=presentation.engineBinding{
          var info=stat()
          guard plan.usesWine,ctx.runtime.isInProcessEngine,presentation.wineBinding==nil,
            engine.windowsExecutable == PEImports.presentationImage(for: ctx.variant, entry: target.resolvingSymlinksInPath()),
            engine.engine.path.hasPrefix("/"),engine.engine.resolvingSymlinksInPath()==engine.engine,
            lstat(engine.engine.path,&info)==0,info.st_mode&S_IFMT==S_IFREG,info.st_uid==getuid(),info.st_mode&0o022==0,
            presentation.shim==engine.bridge,
            presentation.environment["READY_WINE_HOSTED"]=="1",
            presentation.environment["READY_WINE_HOSTED_BRIDGE"]==presentation.shim.path,
            presentation.environment["READY_WINE_HOSTED_PE"]==engine.hostedPE
          else{throw LauncherError.invalid(loc("Binding della finestra del motore Ready non valido."))}
        }else{
          guard plan.usesWine,let binding=presentation.wineBinding,
            binding.windowsExecutable==target.resolvingSymlinksInPath(),
            presentation.environment["READY_WINE_HOSTED"]=="1",
            presentation.environment["READY_WINE_HOSTED_BRIDGE"]==presentation.shim.path,
            presentation.environment["READY_WINE_HOSTED_PE"]=="Z:"+binding.windowsExecutable.path.replacingOccurrences(of:"/",with:"\\")
          else{throw LauncherError.invalid(loc("Binding della finestra Wine non valido."))}
          guard !binding.windowSessions || presentation.environment["READY_WINE_HOSTED_WINDOWS"]=="1" else{throw LauncherError.invalid(loc("Capacità della sessione finestre Wine mancante."))}
          for (file,digest) in [(binding.launcher,binding.launcherSHA256),(binding.loader,binding.loaderSHA256),(binding.driver,binding.driverSHA256),(binding.driverPE,binding.driverPESHA256),(binding.windowsExecutable,binding.windowsExecutableSHA256)]{
            var info=stat()
            guard file.path.hasPrefix("/"),file.resolvingSymlinksInPath().path==file.path,
              lstat(file.path,&info)==0,info.st_mode&S_IFMT==S_IFREG,info.st_uid==getuid(),info.st_mode&0o022==0,
              digest.utf8.count==64,digest.utf8.allSatisfy({(48...57).contains($0)||(97...102).contains($0)})
            else{throw LauncherError.invalid(loc("Componente della finestra Wine non valido."))}
          }
        }
        let shim=presentation.shim
        var info=stat()
        guard shim.isFileURL,shim.path.hasPrefix("/"),shim.standardizedFileURL.path==shim.path,shim.resolvingSymlinksInPath().path==shim.path,
          lstat(shim.path,&info)==0,info.st_mode&S_IFMT==S_IFREG,info.st_uid==getuid(),info.st_mode&0o022==0,
          presentation.shimSHA256.utf8.count==64,presentation.shimSHA256.utf8.allSatisfy({(48...57).contains($0)||(97...102).contains($0)}) else{throw LauncherError.invalid(loc("Componente di presentazione non valido."))}
        var keys:Set<String>=["READY_HOSTED_GAME_SERVICE","READY_HOSTED_GAME_NONCE","MTL_HUD_ENABLED","READY_HOSTED_GAME_TRANSPORT","MTL_HUD_LOG_ENABLED","MTL_HUD_DISABLE_MENU_BAR","READY_METRICS_MODE","READY_METRICS_OUTPUT","READY_METRICS_OUTPUT_FD","READY_METRICS_RECORDING","READY_METRICS_RECORDING_PATH"]
        if nativeWindows{keys.formUnion(["READY_NATIVE_WINDOW_SESSION","READY_NATIVE_WINDOW_TRACE"])}
        if presentation.wineBinding != nil || presentation.engineBinding != nil{keys.formUnion(["READY_WINE_HOSTED","READY_WINE_HOSTED_PE","READY_WINE_HOSTED_BRIDGE"])}
        if presentation.wineBinding?.windowSessions==true{keys.insert("READY_WINE_HOSTED_WINDOWS")}
        let recordingPath = paths.logs.appendingPathComponent("ready-metrics-\(ctx.id.uuidString.lowercased()).jsonl").path
        guard Set(presentation.environment.keys).isSubset(of:keys),
          presentation.environment["READY_METRICS_RECORDING_PATH"].map({$0==recordingPath}) ?? true,
          presentation.environment["READY_NATIVE_WINDOW_TRACE"].map({$0=="1"}) ?? true,
          presentation.environment["READY_HOSTED_GAME_TRANSPORT"].map({$0=="remote-layer"}) ?? true,
          presentation.environment["MTL_HUD_ENABLED"].map({["0","1"].contains($0)}) ?? true,
          presentation.environment["MTL_HUD_LOG_ENABLED"].map({$0=="0"}) ?? true,
          presentation.environment["MTL_HUD_DISABLE_MENU_BAR"].map({$0=="1"}) ?? true,
          presentation.environment["READY_METRICS_MODE"].map({["0","1","2","3","disabled","passive","hud","diagnostics"].contains($0)}) ?? true,
          presentation.environment["READY_HOSTED_GAME_SERVICE"].map({!$0.isEmpty && $0.utf8.count<=256 && !$0.utf8.contains(0)})==true,
          presentation.environment["READY_HOSTED_GAME_NONCE"].map({!$0.isEmpty && $0.utf8.count<=256 && !$0.utf8.contains(0)})==true else{throw LauncherError.invalid(loc("Metadati di presentazione non validi."))}
      } catch {onMain{presentation.stop()};throw error}
    }
    return presentation
  }
  private func gameExited(_ ctx: Context, status: Int32) {
    guard isCurrent(ctx) else { return }
    if !ctx.reportedStart {
      if ctx.linuxAdmission != nil {
        observeLinuxStart(ctx, .supervisorExited(status))
        return
      }
      ctx.pendingExit = status
      return
    }
    finishGame(ctx, status: status)
  }
  private func finishGame(_ ctx: Context, status: Int32) {
    guard isCurrent(ctx), !ctx.finishing else { return }
    ctx.finishing = true
    ctx.gameExitStatus=status
    if let gpu = ctx.nativeGPU, ctx.cancellation?.origin == .externalGPUInvalidated ||
       (!ctx.isCancelled && !gpu.running) {
      finish(ctx, loc("La sessione di controllo GPU esterna è stata persa."), reason: .failed)
      return
    }
    let interruptedDuringClose = ctx.linuxCloseRequested && status == 137
    // Reserved by pci_removed in ready_openpci.c. Only a separate OpenPCI
    // owner can report removal to this process. A resident Linux owner stops with Ready.
    if ctx.canOwnOpenPCI && status == 173 {
      finish(ctx, loc("GPU esterna scollegata. Gioco interrotto senza sincronizzare i salvataggi."),
             reason: .pciDeviceRemoved)
      return
    }
    // At most 1 MiB is read, off the UI thread. Never persist log contents or command lines.
    worker.async { [self, ctx] in
      var diagnostic = ""
      if let file = ctx.logURL {
        if let handle = try? FileHandle(forReadingFrom: file) {
          defer { try? handle.close() }
          if let end = try? handle.seekToEnd() {
            let tailStart = end > 1_048_576 ? end - 1_048_576 : 0
            try? handle.seek(toOffset: min(end, max(tailStart, ctx.gameLogOffset)))
            if let bytes = try? handle.read(upToCount: 1_048_576) {
              diagnostic = String(decoding: bytes, as: UTF8.self)
            }
          }
        }
      }
      if ctx.prefix != nil, !ctx.isCancelled, let engine = ctx.selectedEngine, engine != .automatic {
        if RendererFailureLedger.graphicsInitializationFailed(
          exitCode: status, userRequestedStop: ctx.isCancelled, diagnostic: diagnostic)
        {
          try? RendererFailureLedger(paths: paths).record(
            profile: ctx.profile, gameID: ctx.game.id, wineVersion: ctx.runtime.runtimeIdentity,
            engine: engine)
        }
      }
      let requested = ctx.isCancelled && !ctx.antiCheatFailed
      let failure: String? =
        interruptedDuringClose
        ? nil
        : status == 75 && ctx.steamSession != nil
        ? loc("La sessione Steam non è più disponibile. Il gioco è stato chiuso.")
        : status == 73 && diagnostic.contains("ReadySessionHost: installation lease busy")
        ? loc("Installazione in aggiornamento. Attendi il termine del download o aggiornamento e riprova.")
        : ctx.antiCheatFailed
        ? loc("%1$@ usa Easy Anti-Cheat, che su Wine ARM64 · Darwin non riesce a caricare il suo modulo: il gioco è stato chiuso. Scegli Wine Linux x64 · EAC v1 dalle opzioni del gioco.", ctx.game.title)
        : Self.antiCheatStopped(ctx, status: status)
        ? loc("%1$@ usa Easy Anti-Cheat, che su Wine ARM64 · Darwin non può avviarsi: il launcher si è chiuso prima del gioco · codice %2$@. Scegli Wine Linux x64 · EAC v1 dalle opzioni del gioco.", ctx.game.title, "\(status)")
        : !requested && titleFailed(ctx, status: status, log: diagnostic)
        ? titleSetback(ctx) ?? loc("Questo gioco non può usare il percorso Metal sulla GPU esterna.")
        : rendererFailure(ctx, status: status) ?? (Self.crashed(status) && !requested
        ? loc("Il gioco si è chiuso all’improvviso per un errore · codice %1$@.", "\(status)")
        : nil)
      let message = failure ?? (interruptedDuringClose
        ? loc("Il processo Linux è stato interrotto durante la chiusura · codice 137")
        : loc("Sessione terminata · codice %1$@", "\(status)"))
      // What the player reads in the library afterwards, for logs and checks without a screen.
      FileHandle.standardError.write(Data("READY_SESSION ended status=\(status) message=\(message)\n".utf8))
      onMain { [self, ctx] in finish(ctx, message, reason: failure == nil ? .processExited : .failed) }
    }
  }
  /// The statuses of SIGILL, SIGTRAP, SIGABRT, SIGFPE, SIGBUS and SIGSEGV. A
  /// Windows program can end with any other number without anything being wrong.
  static func crashed(_ status: Int32) -> Bool { [132, 133, 134, 136, 138, 139].contains(status) }
  /// An EAC title on Wine ARM whose launcher ended with an error before the game drew:
  /// EAC under Wine needs its Linux module, which only Wine Linux x64 can load.
  /// Darwin Wine cannot load EAC's module. Its bootstrapper then waits on an error window that the
  /// hosted presentation never shows, so the player would look at a black window. The bootstrapper's
  /// log says so: the session closes the title (as a stop does) and finishGame explains why.
  private func watchAntiCheat(_ ctx: Context) {
    guard ctx.linuxWine == nil, ctx.variant.platform == .windows,
          ctx.variant.antiCheat?.providers.contains(.easyAntiCheat) == true, ctx.antiCheatWatch == nil else { return }
    let root = paths.windowsData(ctx.profile).appendingPathComponent("AppData/Roaming/EasyAntiCheat", isDirectory: true)
    // What the logs held before this session does not count; a replaced log starts again from 0.
    var seen = [String: (file: UInt64, offset: UInt64)]()
    for log in Self.antiCheatLogs(root) { seen[log.path] = Self.antiCheatLogPosition(log) }
    let timer = DispatchSource.makeTimerSource(queue: worker)
    timer.schedule(deadline: .now() + 1, repeating: 1)
    timer.setEventHandler { [weak self, weak ctx] in
      guard let self, let ctx else { return }
      for log in Self.antiCheatLogs(root) {
        let now = Self.antiCheatLogPosition(log)
        var start = seen[log.path].map { $0.file == now.file && $0.offset <= now.offset ? $0.offset : 0 } ?? 0
        guard now.offset > start, let handle = try? FileHandle(forReadingFrom: log) else { continue }
        defer { try? handle.close() }
        try? handle.seek(toOffset: start)
        let data = (try? handle.read(upToCount: Int(min(now.offset - start, 1 << 20)))) ?? Data()
        start += UInt64(data.count)
        seen[log.path] = (now.file, start)
        guard Self.antiCheatLogFailed(String(decoding: data, as: UTF8.self)) else { continue }
        ctx.antiCheatWatch?.cancel()
        self.onMain { [weak self, ctx] in
          guard let self, self.isCurrent(ctx), !ctx.finishing, !ctx.isCancelled else { return }
          ctx.antiCheatFailed = true
          ctx.cancel(origin: .requested)
          self.setPhase(.stopping)
          try? self.writeControl(ctx, visible: false)
          self.stopCurrent(ctx)
        }
        return
      }
    }
    ctx.antiCheatWatch = timer
    timer.resume()
  }
  private static func antiCheatLogs(_ root: URL) -> [URL] {
    let files = FileManager.default
    var logs = [URL]()
    for product in (try? files.contentsOfDirectory(at: root, includingPropertiesForKeys: nil)) ?? [] {
      for sandbox in (try? files.contentsOfDirectory(at: product, includingPropertiesForKeys: nil)) ?? [] {
        let log = sandbox.appendingPathComponent("anticheatlauncher.log")
        if files.isReadableFile(atPath: log.path) { logs.append(log) }
      }
    }
    return logs
  }
  private static func antiCheatLogPosition(_ log: URL) -> (file: UInt64, offset: UInt64) {
    let attributes = (try? FileManager.default.attributesOfItem(atPath: log.path)) ?? [:]
    return ((attributes[.systemFileNumber] as? NSNumber)?.uint64Value ?? 0, (attributes[.size] as? NSNumber)?.uint64Value ?? 0)
  }
  /// An error line of the bootstrapper, or a launcher result other than 301 ("Easy Anti-Cheat
  /// successfully loaded in-game", also with the null client).
  static func antiCheatLogFailed(_ text: String) -> Bool {
    for line in text.split(separator: "\n") where line.contains("[EAC Bootstrapper]") {
      if line.contains("[Err!]") { return true }
      if let found = line.range(of: "Launcher finished with: "),
         let code = Int(line[found.upperBound...].prefix(while: { $0.isNumber })), code != 301 { return true }
    }
    return false
  }
  private static func antiCheatStopped(_ ctx: Context, status: Int32) -> Bool {
    status != 0 && ctx.linuxWine == nil && ctx.variant.platform == .windows &&
      ctx.variant.antiCheat?.providers.contains(.easyAntiCheat) == true &&
      (ctx.telemetry?.drawnFrameCount() ?? 0) == 0
  }
  private func startupFailed(_ ctx: Context, error: Error) {
    guard isCurrent(ctx), !ctx.cleaning else { return }
    let callback = ctx.completion
    ctx.completion = nil
    cleanup(ctx) { callback?(.failure(error)) }
  }
  @MainActor private func publishDirectHUD(for ctx: Context, sessionID: UUID,
                                           qtHUD: (@MainActor (Data) -> Bool)? = nil) {
    let publisher = PresentLayerPublisher(file: ctx.directHUDFile)
    let prepare = DispatchQueue(label: "app.ready.hud.prepare", qos: .userInitiated)
    let choice = ProcessInfo.processInfo.environment["READY_QT_HUD"]
    let useAtlas = ResidentHUDAtlas.enabled(resident: ctx.linuxResidentRunning, choice: choice)
    var preparing = false
    let refresh: @MainActor () -> Void = { [weak ctx] in
      guard let ctx, !ctx.cleaning else { return }
      ctx.directHUDObservation?.invalidate()
      ctx.directHUDObservation = nil
      ctx.directAtlas?.close()
      ctx.directAtlas = nil
      ctx.directHUDRevision &+= 1
      let revision = ctx.directHUDRevision
      // Discard the previous presentation even when the new selection has
      // no counters available on this output.
      _ = qtHUD?(Data())
      try? publisher.invalidate()
      let settings = PerformanceOverlaySettings.load()
      guard settings.showOnGame, !settings.sensors.isEmpty else { return }
      // A game can use another mode than the library on the same monitor.
      let interface = InterfaceScaleSettings.load()
      let scale: @Sendable (PerformanceSnapshot) -> Double = {
        interface.scale(width: Int($0.streamInfo.outputWidth), height: Int($0.streamInfo.outputHeight)).effective
      }
      if useAtlas, let atlas = ResidentHUDAtlas(file: ctx.directHUDFile) {
        ctx.directAtlas = atlas
        let fallback: @MainActor @Sendable (PerformanceSnapshot) -> Void = { [weak ctx] snapshot in
          guard let ctx, !ctx.cleaning, ctx.directHUDRevision == revision else { return }
          let width = Int(snapshot.streamInfo.outputWidth), height = Int(snapshot.streamInfo.outputHeight)
          let layer = PerformanceOSDLayout(snapshot, settings: settings).presentLayer(
            snapshot, outputWidth: width, outputHeight: height, scale: scale(snapshot))
          do { try publisher.publish(layer.map { [$0] } ?? [], width: width, height: height) }
          catch { try? publisher.invalidate() }
        }
        ctx.directHUDObservation = PerformanceMonitor.shared.observeNativeHUD { snapshot in
          guard snapshot.sessionID == sessionID, snapshot.streamInfo.transport == .display else { return }
          if !atlas.publish(snapshot, settings: settings, scale: scale(snapshot)) {
            DispatchQueue.main.async { fallback(snapshot) }
          }
        }
        return
      }
      ctx.directHUDObservation = PerformanceMonitor.shared.observe { [weak ctx] snapshot in
        MainActor.assumeIsolated {
          guard let ctx, !ctx.cleaning, ctx.directHUDObservation != nil, snapshot.sessionID == sessionID,
                snapshot.streamInfo.transport == .display else { return }
          let width = Int(snapshot.streamInfo.outputWidth), height = Int(snapshot.streamInfo.outputHeight)
          guard width > 0, height > 0 else { return }
          guard ctx.directHUDRevision == revision else { return }
          let fallback: @MainActor () -> Void = {
            let layer = PerformanceOSDLayout(snapshot, settings: settings).presentLayer(
              snapshot, outputWidth: width, outputHeight: height, scale: scale(snapshot))
            do { try publisher.publish(layer.map { [$0] } ?? [], width: width, height: height) }
            catch { try? publisher.invalidate() }
          }
          guard let qtHUD else { fallback(); return }
          // Formatting, graph decimation and serialization can take longer
          // than a game frame. Queue at most one immutable snapshot.
          guard !preparing else { return }
          preparing = true
          let deliver: @MainActor @Sendable (Data?) -> Void = { [weak ctx] bytes in
            preparing = false
            guard let ctx, !ctx.cleaning, ctx.directHUDRevision == revision,
                  ctx.directHUDObservation != nil else { return }
            if let bytes, qtHUD(bytes) { return }
            fallback()
          }
          prepare.async {
            let bytes = autoreleasepool {
              let model = DisplayPerformanceContent(snapshot, settings: settings, widgetWidth: nil, hudScale: scale(snapshot))
              return model.osd == nil ? Data() : try? JSONEncoder().encode(model)
            }
            DispatchQueue.main.async { deliver(bytes) }
          }
        }
      }
    }
    ctx.hudSettingsObservers = [PerformanceOverlaySettings.changed, InterfaceScaleSettings.changed].map {
      NotificationCenter.default.addObserver(forName: $0, object: nil, queue: .main) { _ in
        MainActor.assumeIsolated { refresh() }
      }
    }
    refresh()
  }

  private func cleanup(_ ctx: Context, completion: @escaping () -> Void) {
    guard isCurrent(ctx), !ctx.cleaning else { return }
    ctx.cleaning = true
    ctx.antiCheatWatch?.cancel()
    ctx.antiCheatWatch = nil
    setPhase(.stopping)
    ctx.hudSettingsObservers.forEach { NotificationCenter.default.removeObserver($0) }
    ctx.hudSettingsObservers.removeAll()
    ctx.directHUDObservation?.invalidate()
    ctx.directHUDObservation = nil
    ctx.directAtlas?.close()
    ctx.directAtlas = nil
    try? FileManager.default.removeItem(at: ctx.directHUDFile)
    if ctx.nativeGPU == nil, let telemetry = ctx.telemetry {
      PerformanceMonitor.shared.end(telemetry)
      ctx.telemetry = nil
    }
    ctx.externalGPUObservation?.cancel()
    ctx.externalGPUObservation = nil
    ctx.localAppleExternalOutputObservation?.cancel()
    ctx.localAppleExternalOutputObservation = nil
    let hadExternalGPUOutput = ctx.externalGPUPresentation != nil
    let hadLocalAppleExternalOutput = ctx.localAppleExternalOutput?.isComponentDiagnostic == false
    let hadLocalFrameUploadDiagnostic = ctx.localAppleExternalOutput?.isComponentDiagnostic == true
    monitor?.invalidate()
    monitor = nil
    try? ctx.log?.close()
    ctx.log = nil
    ctx.steamSession?.onInvalidated = nil
    let stopped = { [self, ctx] in
      onMain { [self, ctx] in
        guard isCurrent(ctx), ctx.cleaning, !ctx.cleanupCompleted else { return }
        ctx.cleanupCompleted = true
        if let file = ctx.epicTokenFile { try? FileManager.default.removeItem(at: file) }
        ctx.epicOwnershipToken = nil
        let supervisorExited=ctx.currentProcess().map{!$0.isRunning} ?? true
        let hadPresentation = ctx.presentation != nil || ctx.linuxPresentation != nil
        ctx.steamHandoff = nil
        if let presentation=ctx.presentation{ctx.presentation=nil;presentation.stop()}
        if let presentation = ctx.linuxPresentation { ctx.linuxPresentation = nil; presentation.stop() }
        ctx.linuxSteam?.remove()
        ctx.linuxSteam = nil
        // Break Context -> Process -> terminationHandler -> Context retention after exit.
        // A timed-out native keeper is independent and keeps its own inherited lease.
        if let task = ctx.currentProcess(), !task.isRunning { task.terminationHandler = nil }
        ctx.setProcess(nil)
        // Retain the parent lease and stopping context through native host reap.
        // A handed-off lease only closes; it never unlocks a surviving keeper.
        ctx.lease = nil
        ctx.retireGLCache()
        stateLock.lock()
        if context === ctx { context = nil; phase = .idle }
        FileHandle.standardError.write(Data("READY_LAUNCH session idle\n".utf8))
        stateLock.unlock()
        if ctx.prewarm == nil { onControllerSession?(nil) }
        // Fixed lifecycle facts only: no command, environment, credential or
        // game log is copied into this private diagnostic receipt.
        var result:[String:Any]=["schema":1,"contextReleased":true,
          "gameStarted":ctx.reportedStart,"supervisorExited":supervisorExited,"hosted":hadPresentation,
          "stopOrigin":ctx.cancellation?.origin.rawValue ?? "processExited"]
        result["externalGPUOutput"]=hadExternalGPUOutput
        result["nativeGPU"] = ctx.nativeGPUReceipt
        result["localAppleExternalOutput"]=hadLocalAppleExternalOutput
        result["localAppleFrameUploadDiagnostic"]=hadLocalFrameUploadDiagnostic
        if let linux = ctx.linuxWine {
          result["linuxFirstFrame"] = ctx.reportedStart
          result["linuxResidentOutput"] = linux.displayMode != nil
          result["linuxInProcess"] = linux.runsInProcess
          if linux.runsInProcess { result["linuxCloseRequested"] = ctx.linuxCloseRequested }
          result["linuxRenderer"] = linux.usesResidentVulkan ? "vulkan" : "dxmt"
        }
        if let renderer = ctx.renderer { result["appleRenderer"] = renderer.rawValue }
        if let status=ctx.gameExitStatus ?? ctx.pendingExit{result["exitStatus"]=status}
        for (key,value) in ctx.shutdownTiming{result[key]=value}
        result["recordedAtUnixMs"]=Int64(Date().timeIntervalSince1970*1000)
        if let bytes=try?JSONSerialization.data(withJSONObject:result,options:[.sortedKeys]){
          try?AtomicFile.writePrivate(bytes,to:ctx.directory.appendingPathComponent("session-result.json"))
        }
        completion()
      }
    }
    func stopDependenciesAfterProducer() {
      guard isCurrent(ctx),ctx.cleaning,!ctx.cleanupCompleted else{return}
      if ctx.linuxResidentRunning {
        ctx.afterLinuxExit = stopDependenciesAfterProducer
        ctx.requestResidentClose()
        return
      }
      if (ctx.presentation != nil || ctx.linuxPresentation != nil || (ctx.runtime.isInProcessEngine && ctx.steamSession != nil)),
        let task = ctx.currentProcess(), task.isRunning {
        // A startup admission error may precede keeper exit. Never tear the
        // shared drawable server down while a producer/group is still live.
        DispatchQueue.main.asyncAfter(deadline:.now()+0.05){stopDependenciesAfterProducer()}
        return
      }
      if let gpu = ctx.nativeGPU {
        ctx.nativeGPU = nil
        gpu.onLoss = nil
        worker.async {
          let receipt = gpu.stop()
          DispatchQueue.main.async {
            ctx.nativeGPUReceipt = receipt.merging(ctx.nativeGPUReceipt ?? [:]) { value, _ in value }
            // The mapping stays valid through the renderer's last write.
            if let telemetry = ctx.telemetry {
              PerformanceMonitor.shared.end(telemetry)
              ctx.telemetry = nil
            }
            stopDependenciesAfterProducer()
          }
        }
        return
      }
      if let renderer = ctx.linuxRenderer {
        ctx.linuxRenderer = nil
        renderer.terminationHandler = nil
        if renderer.isRunning {
          renderer.terminate()
          worker.async {
            renderer.waitUntilExit()
            DispatchQueue.main.async { stopDependenciesAfterProducer() }
          }
          return
        }
      }
      if let localOutput = ctx.localAppleExternalOutput {
        if let task = ctx.currentProcess(), task.isRunning {
          DispatchQueue.main.asyncAfter(deadline: .now() + 0.05) {
            stopDependenciesAfterProducer()
          }
          return
        }
        if !ctx.localAppleExternalOutputStopStarted {
          ctx.localAppleExternalOutputStopStarted = true
          localOutput.stop { [weak self, weak ctx] in
            guard let self, let ctx else { return }
            self.onMain {
              guard self.isCurrent(ctx), ctx.cleaning, !ctx.cleanupCompleted else { return }
              ctx.localAppleExternalOutput = nil
              stopDependenciesAfterProducer()
            }
          }
        }
        return
      }
      if let externalOutput = ctx.externalGPUPresentation {
        if let task = ctx.currentProcess(), task.isRunning {
          DispatchQueue.main.asyncAfter(deadline: .now() + 0.05) {
            stopDependenciesAfterProducer()
          }
          return
        }
        if !ctx.externalGPUStopStarted {
          ctx.externalGPUStopStarted = true
          externalOutput.stop { [weak self, weak ctx] in
            guard let self, let ctx else { return }
            self.onMain {
              guard self.isCurrent(ctx), ctx.cleaning, !ctx.cleanupCompleted else { return }
              ctx.externalGPUPresentation = nil
              stopDependenciesAfterProducer()
            }
          }
        }
        return
      }
      if let steam=ctx.steamSession,steam.keepsWineResident,ctx.currentProcess() != nil,let resident=ctx.residentEnvironment,!jobCompleted(ctx) {
        resident.stop{steam.stop(completion:stopped)}
      }
      else if let steam=ctx.steamSession{steam.stop(completion:stopped)}
      else if let pending=ctx.winePreparation{MainActor.assumeIsolated{pending.stop(completion:stopped)}}
      else{stopped()}
    }
    if (ctx.presentation != nil || ctx.linuxPresentation != nil || ctx.externalGPUPresentation != nil || ctx.localAppleExternalOutput != nil),
      ctx.currentProcess()?.isRunning==true{ctx.cancel(origin:.cleanup);stopCurrent(ctx)}
    stopDependenciesAfterProducer()
  }
  private func finish(_ ctx: Context, _ message: String, reason: ExitReason = .processExited) {
    guard isCurrent(ctx), !ctx.cleaning else { return }
    cleanup(ctx) { [self] in onFinish?(message, reason) }
  }
  private func stopCurrent(_ ctx: Context) {
    if ctx.linuxWine?.runsInProcess == true {
      onMain { [weak self, ctx] in
        guard self?.isCurrent(ctx) == true, ctx.linuxResidentRunning else { return }
        ctx.requestResidentClose()
      }
      return
    }
    guard let process = ctx.currentProcess() else { return }
    if ctx.linuxWine != nil {
      onMain { [self, ctx] in
        guard isCurrent(ctx) else { return }
        ctx.linuxPresentation?.releaseResidentFrames()
      }
    }
    let host = process.isRunning ? process.processIdentifier : 0
    if host > 0 { process.terminate() }
    // Scope shutdown to this context's exact prefix. No global killall/default prefix.
    // The session host closes a Darwin title the way Windows does first (ReadyEngine
    // --wine-title-root: WM_CLOSE, then TerminateProcess), so wineserver -k runs after it
    // has ended, or after 20 s, and only takes what is left.
    if (!ctx.runtime.isInProcessEngine || ctx.steamSession == nil),
      ctx.residentEnvironment == nil, ctx.steamSession?.keepsWineResident != true, let prefix = ctx.prefix,
      let server = (ctx.selectedEngine.flatMap { ctx.runtime.engineWineServers?[$0.rawValue] }
        ?? ctx.runtime.wineServer),
      FileManager.default.isExecutableFile(atPath: server)
    {
      let stop = Process()
      stop.executableURL = URL(fileURLWithPath: server)
      stop.arguments = ["-k"]
      var env = initializationEnvironment(ctx)
      env["WINEPREFIX"] = prefix.path
      env.removeValue(forKey: "WINEDLLOVERRIDES")
      stop.environment = env
      stop.standardOutput = FileHandle.nullDevice
      stop.standardError = FileHandle.nullDevice
      DispatchQueue.global(qos: .utility).async {
        let deadline = Date().addingTimeInterval(20)
        while host > 0, kill(host, 0) == 0, Date() < deadline { usleep(100_000) }
        try? stop.run()
      }
    }
  }
  /// A revoked central account also invalidates its separately authenticated
  /// Wine provider. Keep shutdown owned by this context and its prefix barrier.
  func stopSteamWineForAccountChange(profile:UUID,message:String?=nil){
    onMain{[self]in
      guard let ctx=currentContext(),ctx.profile==profile,ctx.game.store == .steam,
        ctx.variant.platform == .windows,!ctx.cleaning else{return}
      ctx.cancel(message:message,origin:.accountChanged);setPhase(.stopping);stopCurrent(ctx)
    }
  }
  func quit(origin:SessionStopOrigin = .requested) {
    onMain { [self] in
      guard let ctx = currentContext() else { return }
      ctx.cancel(origin:origin)
      setPhase(.stopping)
      try? writeControl(ctx, visible: false)
      stopCurrent(ctx)
    }
  }
  func overlayToggle() {
    onMain { [self] in
      guard let ctx = currentContext(), ctx.reportedStart else { return }
      if let overlay=ctx.hostedOverlay{overlay.toggle();return}
      try? writeControl(ctx, visible: !visible)
    }
  }
  func overlayMove(_ delta: Int) {
    onMain { [self] in
      guard let ctx = currentContext(), ctx.reportedStart else { return }
      if let overlay=ctx.hostedOverlay{overlay.move(delta);return}
      guard visible else{return}
      selection = (selection + delta + 2) % 2
      try? writeControl(ctx, visible: true)
    }
  }
  func overlayConfirm() {
    onMain { [self] in
      guard let ctx = currentContext(), ctx.reportedStart else { return }
      if let overlay=ctx.hostedOverlay{overlay.confirm();return}
      guard visible else{return}
      if selection == 1 { quit() } else { try? writeControl(ctx, visible: false) }
    }
  }
  func resume() {
    onMain { [self] in if let ctx = currentContext() {
      if let overlay=ctx.hostedOverlay{overlay.resume();return}
      try? writeControl(ctx, visible: false)
    } }
  }
  #if DEBUG
  /// Drive the real session commands with a local Wine presentation fixture.
  @MainActor func exerciseLinuxPresentationControls(_ presentation: LinuxPresentation,
                                                     _ exercise: () -> Void) {
    guard !running else { return }
    let variant = GameVariant(id: "fixture", platform: .windows)
    let game = Game(id: "linux-view-fixture", store: .local, storeID: "", title: "Linux view fixture", variants: [variant])
    let runtime = RuntimeConfiguration.load(FrontendSupportPaths.configuration(paths: paths, runtimeRoot: runtimeRoot))
    let ctx = Context(game: game, variant: variant, profile: UUID(), runtime: runtime,
      paths: paths, host: project, arguments: [], environment: [:], steamSession: nil,
      winePreparation: nil, completion: { _ in })
    ctx.linuxPresentation = presentation
    ctx.reportedStart = true
    stateLock.lock()
    context = ctx
    phase = .playing
    stateLock.unlock()
    defer {
      stateLock.lock()
      context = nil
      phase = .idle
      stateLock.unlock()
    }
    exercise()
  }
  #endif
  private func writeControl(_ ctx: Context, visible: Bool) throws {
    self.visible = visible
    sequence += 1
    try AtomicFile.writePrivate(
      JSONSerialization.data(withJSONObject: [
        "visible": visible, "selection": selection, "sequence": sequence,
      ]), to: ctx.controlFile)
  }
  private func pollOverlay(_ ctx: Context) {
    if isCurrent(ctx),!ctx.jobRecoveryRequested,let state=ctx.wineJobState,
      FileManager.default.fileExists(atPath:state.appendingPathComponent("unverified").path) {
      ctx.jobRecoveryRequested=true;ctx.cancel(message:loc("Ripristino del servizio Windows dopo un arresto non verificato."),origin:.jobRecovery)
      setPhase(.stopping);ctx.residentEnvironment?.stop()
    }
    guard isCurrent(ctx),
      let bytes = try? Data(
        contentsOf: ctx.directory.appendingPathComponent("overlay-status.json")),
      let status = (try? JSONSerialization.jsonObject(with: bytes)) as? [String: Any],
      (status["frameCount"] as? Int ?? 0) > 0
    else { return }
    stateLock.lock()
    statusSnapshot = status
    stateLock.unlock()
    if (status["controlSequence"] as? Int ?? -1) >= sequence {
      if let shown = status["visible"] as? Bool { visible = shown }
      if let current = status["selection"] as? Int { selection = max(0, min(current, 1)) }
    }
    let actionSequence = status["actionSequence"] as? Int ?? -1
    let actionPID = status["pid"] as? Int ?? -1
    if actionPID != lastActionPID || actionSequence != lastActionSequence,
      let action = status["requestedAction"] as? String
    {
      lastActionSequence = actionSequence
      lastActionPID = actionPID
      if action == "quit" { quit() } else if action == "resume" { resume() }
    }
  }
  private func jobCompleted(_ ctx:Context)->Bool {
    guard let file=ctx.wineJobState?.appendingPathComponent("done") else{return false}
    var info=stat()
    return lstat(file.path,&info)==0 && info.st_mode&S_IFMT==S_IFREG && info.st_uid==getuid()
      && info.st_nlink==1 && info.st_size==1 && (try?Data(contentsOf:file))==Data("1".utf8)
  }
}

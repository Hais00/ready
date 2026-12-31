// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import CoreFoundation
import Darwin
import LauncherCore

/// Created only after genuine provider authentication and SDK admission.
/// The synchronous resident entry point duplicates both endpoints before
/// returning. A launch plan or an installation record carries neither.
final class LinuxSteamPlayLease: Sendable {
  let payload: Data
  let health, lifetime: FileHandle
  fileprivate init(payload: Data, health: FileHandle, lifetime: FileHandle) {
    self.payload = payload
    self.health = health
    self.lifetime = lifetime
  }
}

/// A pending preparation is deliberately NOT a SteamGameSessionLease. The
/// SessionManager must initialize/lock the prefix before requesting a fresh grant.
@MainActor
final class SteamWineSessionPreparation:SteamWineGamePreparing {
  nonisolated let residentEnvironment: ReadyResidentWindowsEnvironment?
  typealias FreshGrant=(@escaping (Result<SteamGameAuthorizationGrant,Error>)->Void)->Void
  typealias Completion=@MainActor(Result<SteamWineGameSession,Error>)->Void
  let profile:UUID
  let gameID:UInt32
  let platform:GamePlatform = .windows
  var onDiagnostic:(([String:Any])->Void)?
  private let binding:SteamWineHostBinding
  private let game:Game
  private let variant:GameVariant
  private let stateRoot:URL
  private let freshGrant:FreshGrant
  private let cancelGrant:()->Void
  private let cachedLoginCandidate:Bool
  private let serviceOnly:Bool
  private var presentationReadRoots=[URL]()
  private let gameReadRoots:[URL]
  private var generation=UUID(),started=false,cancelled=false
  private var session:SteamWineGameSession?
  private var linux: LinuxSteamWineSession?
  private var completion:Completion?
  enum Failure:Error,LocalizedError {
    case cancelled,invalidContext,alreadyUsed,grantUnavailable,hostFailed,peerFailed,deadline,authenticationRejected,credentialCacheUnavailable
    var errorDescription:String? {
      switch self {
      case .cancelled:return loc("Preparazione Steam per Windows annullata.")
      case .invalidContext:return loc("Il componente Steam non corrisponde al gioco, al profilo o al runtime Wine selezionato.")
      case .alreadyUsed:return loc("Questa preparazione Steam è già stata utilizzata. Avvia nuovamente il gioco.")
      case .grantUnavailable:return loc("La verifica locale della licenza non è più valida. L’accesso salvato è stato conservato.")
      case .hostFailed:return loc("Il backend Steam del gioco Windows non ha completato l’avvio. L’accesso salvato di Ready è stato conservato.")
      case .peerFailed:return loc("L’SDK Steam originale del gioco non ha completato il collegamento al backend.")
      case .deadline:return loc("La preparazione Steam per Windows ha superato il tempo previsto. L’accesso salvato è stato conservato.")
      case .authenticationRejected:return loc("Steam ha rifiutato l’accesso del backend del gioco. L’accesso salvato di Ready è stato conservato.")
      case .credentialCacheUnavailable:return loc("Impossibile conservare il riferimento all’accesso Steam nel prefix del gioco. L’avvio è stato interrotto.")
      }
    }
  }
  init(binding:SteamWineHostBinding,game:Game,variant:GameVariant,profile:UUID,stateRoot:URL,cachedLoginCandidate:Bool=false,serviceOnly:Bool=false,gameReadRoots:[URL]=[],residentEnvironment:ReadyResidentWindowsEnvironment?=nil,freshGrant:@escaping FreshGrant,cancelGrant:@escaping()->Void={}) {
    self.binding=binding;self.game=game;self.variant=variant;self.profile=profile;self.stateRoot=stateRoot;self.freshGrant=freshGrant;self.cancelGrant=cancelGrant
    gameID=UInt32(game.storeID) ?? 0
    self.cachedLoginCandidate=cachedLoginCandidate;self.serviceOnly=serviceOnly
    self.gameReadRoots=gameReadRoots;self.residentEnvironment=residentEnvironment
  }
  private var controllerBus = ""
  func useControllerBus(_ address: String) { controllerBus = address }
  func useLinux(_ session: LinuxSteamWineSession) throws {
    guard !started, !cancelled, linux == nil, !serviceOnly, residentEnvironment == nil,
      binding.usesInProcessEngine, binding.sessionBindingDigest == session.manifestDigest,
      binding.architecture == .x86_64, session.imageDigest == variant.antiCheat?.linuxX64LauncherSHA256,
      ReadyLinuxWineProfile.applies(to: game, variant: variant) else { throw Failure.invalidContext }
    let relative = LinuxWinePrefix.home(profile: profile, store: .steam, appID: game.storeID)
    try SafePath.requireDirectoryChain(relative, under: stateRoot)
    guard session.home.path == stateRoot.appendingPathComponent(relative).resolvingSymlinksInPath().path else {
      throw Failure.invalidContext
    }
    linux = session
  }
  func prepareLease(prefix:URL,wine:URL,wineserver:URL,profile:UUID,sessionID:UUID,prefixLeaseHandle:FileHandle,
      completion:@escaping @MainActor(Result<SteamGameSessionLease,Error>)->Void) {
    prepare(prefix:prefix,wine:wine,wineserver:wineserver,profile:profile,sessionID:sessionID,prefixLeaseHandle:prefixLeaseHandle) {
      completion($0.map{$0 as SteamGameSessionLease})
    }
  }
  func prepareLease(prefix:URL,wine:URL,wineserver:URL,profile:UUID,sessionID:UUID,
      prefixLeaseHandle:FileHandle,presentationReadRoots:[URL],
      completion:@escaping @MainActor(Result<SteamGameSessionLease,Error>)->Void){
    guard !started,!cancelled else{completion(.failure(Failure.alreadyUsed));return}
    self.presentationReadRoots=presentationReadRoots
    prepareLease(prefix:prefix,wine:wine,wineserver:wineserver,profile:profile,sessionID:sessionID,
      prefixLeaseHandle:prefixLeaseHandle,completion:completion)
  }
  /// Caller already holds PrefixLease. Never obtains a second lock. This exact
  /// Wine binary, server and prefix must also be used to spawn the actual game.
  func prepare(prefix:URL,wine:URL,wineserver:URL,profile:UUID,sessionID:UUID,prefixLeaseHandle:FileHandle,completion:@escaping Completion) {
    guard !started,!cancelled else{completion(.failure(Failure.alreadyUsed));return}
    started=true;self.completion=completion;let epoch=generation
    let expectedPrefix = linux?.prefix ?? LauncherPaths(root:stateRoot).prefix(profile:profile,gameID:game.id).resolvingSymlinksInPath()
    guard self.profile==profile,gameID>0,gameID != UInt32.max,prefix==expectedPrefix else{finish(.failure(Failure.invalidContext));return}
    let launchBinding=binding,selectedGame=game,selectedVariant=variant,selectedStateRoot=stateRoot,selfCandidate=cachedLoginCandidate && linux == nil,diagnostics=onDiagnostic
    let linuxSession = linux
    Task { @MainActor [weak self] in
      let checked=await Task.detached(priority:.userInitiated){Result{()->(SteamWineHostBinding,SteamWineGameSelection) in
        let selectedBinding=try launchBinding.reloaded(stateRoot:selectedStateRoot,wine:wine,wineserver:wineserver)
        guard !selfCandidate || selectedBinding.supportsCachedLoginCandidate else{throw Failure.invalidContext}
        try SteamWineHostBinding.directory(prefix)
        let selection=try SteamWineGameSelection.inspect(game:selectedGame,variant:selectedVariant,profile:profile)
        if let linuxSession, !linuxSession.matches(selectedBinding, selection) { throw Failure.invalidContext }
        guard selection.architecture==selectedBinding.architecture else{throw Failure.invalidContext};return (selectedBinding,selection)
      }}.value
      guard let self,self.generation==epoch,!self.cancelled else{return}
      switch checked {
      case .failure(let error):self.finish(.failure(error))
      case .success(let (selectedBinding,selection)):
        self.freshGrant { [weak self] result in
          guard let self,self.generation==epoch,!self.cancelled else{return}
          guard case .success(let grant)=result,grant.profile==profile,grant.gameID==self.gameID else{self.finish(.failure(Failure.grantUnavailable));return}
          if let resident=self.residentEnvironment {
            guard let backend=resident.backend as? SteamWineGameSession,resident.isReady else{self.finish(.failure(Failure.hostFailed));return}
            let session=SteamWineGameSession.borrow(backend:backend,binding:selectedBinding,selection:selection,
              game:self.game,variant:self.variant,grant:grant,sessionID:sessionID,diagnostic:diagnostics) { [weak self] result in self?.finish(result) }
            self.session=session;return
          }
          let paths=LauncherPaths(root:self.stateRoot),personal=paths.profile(profile)
          // The Wine server brokers file access for the profile-wide Windows
          // environment. Permit this profile's persistent Windows/game data only.
          let requestedRoots: [URL] = linuxSession != nil ? [] :
            ["Documents","Saved Games","Desktop","Downloads","Music","Pictures","Videos"].map{personal.appendingPathComponent($0)}
              + [paths.windowsData(profile), personal.appendingPathComponent("Games")]
          do { for root in requestedRoots { try FileManager.default.createDirectory(at: root, withIntermediateDirectories: true, attributes: [.posixPermissions: 0o700]) } }
          catch { self.finish(.failure(error)); return }
          let personalRoots:[URL]
          do{personalRoots=try requestedRoots.map{try SteamWineHostBinding.resolvedSessionDirectory($0)}}
          catch{self.finish(.failure(error));return}
          let context=SteamWineHostProcess.Context(prefix:prefix,wine:wine.resolvingSymlinksInPath(),wineserver:wineserver.resolvingSymlinksInPath(),sessionID:sessionID,nonce:UUID().uuidString.replacingOccurrences(of:"-",with:"").lowercased(),personalDataRoots:personalRoots,presentationReadRoots:self.presentationReadRoots,gameReadRoots:self.gameReadRoots,cachedLoginCandidate:selfCandidate,linux:linuxSession,controllerBus:self.controllerBus)
          let session=SteamWineGameSession(binding:selectedBinding,context:context,selection:selection,game:self.game,variant:self.variant,profile:profile,steamID:grant.steamID,diagnostic:diagnostics)
          self.session=session
          session.start(grant:grant,prefixLease:prefixLeaseHandle,serviceOnly:self.serviceOnly){[weak self]result in
            guard let self,self.generation==epoch,!self.cancelled else{if case .success(let ready)=result{ready.stop()};return}
            self.finish(result)
          }
        }
      }
    }
  }
  func cancel() {
    guard !cancelled else{return};cancelled=true;generation=UUID();cancelGrant();session?.stop()
    finish(.failure(Failure.cancelled))
  }
  func stop(completion:@escaping()->Void) {cancel();if let session{session.stop(completion:completion)}else{completion()}}
  private func finish(_ result:Result<SteamWineGameSession,Error>) {let callback=completion;completion=nil;callback?(result)}
}

/// A profile service verifies genuine login/identity/ownership without starting
/// an SDK. A borrowed game capability additionally verifies the exact original
/// SDK's Init, subscription and AppID before it can reach the game keeper.
final class SteamWineGameSession:SteamGameSessionLease,@unchecked Sendable {
  var residentBinding:SteamWineHostBinding {binding}
  var residentProcessID:Int32? {host?.processID}
  func canServe(variant:GameVariant,presentationReadRoots:[URL]=[])->Bool {
    guard let installation=try?variant.installationDirectory() else{return false}
    let path=installation.resolvingSymlinksInPath().path
    return context.gameReadRoots.contains{path==$0.path || path.hasPrefix($0.path+"/")}
      && presentationReadRoots.allSatisfy{needed in context.presentationReadRoots.contains{needed.path==$0.path || needed.path.hasPrefix($0.path+"/")}}
  }
  private var owner:SteamWineGameSession?
  private final class WeakSession {weak var value:SteamWineGameSession?;init(_ value:SteamWineGameSession){self.value=value}}
  private var dependents=[WeakSession]()
  var keepsWineResident:Bool {owner != nil}
  let sessionID:UUID
  let profile:UUID
  let gameID:UInt32
  let platform:GamePlatform = .windows
  private let binding:SteamWineHostBinding
  private let context:SteamWineHostProcess.Context
  private let selection:SteamWineGameSelection
  private let game:Game
  private let variant:GameVariant
  private let steamID:String
  private let diagnostic:(@MainActor([String:Any])->Void)?
  private let lock=NSLock()
  private var host:SteamWineHostProcess?
  private var peer:Process?
  private var ready=false,wasReady=false,stopped=false,handedOff=false,online=true
  private var connectionWaiters=[UUID:@MainActor(Result<Void,Error>)->Void]()
  private var parkWaiters=[UUID:@MainActor(Result<Void,Error>)->Void]()
  var onConnectionChanged:(@MainActor(Bool)->Void)?
  private var invalidation:(()->Void)?,notified=false
  private var startup:(@MainActor(Result<SteamWineGameSession,Error>)->Void)?
  private var peerStarted=false,peerAttempts=0,serviceOnly=false
  private var reconnectRequestInFlight=false
  private var peerStartedAt:TimeInterval?
  private var credentialRevision:SteamNativeCacheRevision.Selection?
  private var nativeHostPID:UInt32?
  private struct Admission:Hashable {
    let app:UInt32,executable:String,sdk:String,executablePath:String,sdkPath:String,installation:String,architecture:String
  }
  private var admissions=Set<Admission>()
  private var admission:Admission {Admission(app:gameID,executable:selection.executableSHA256,sdk:selection.sdkSHA256,
    executablePath:selection.executable.path,sdkPath:selection.sdk.path,installation:selection.installation.path,architecture:selection.architecture.rawValue)}
  var isReady:Bool {lock.lock();let local=ready && online && !stopped;lock.unlock();return local && (owner?.isReady ?? true)}
  var isResidentAlive:Bool {lock.lock();defer{lock.unlock()};return owner==nil && wasReady && !stopped}
  @MainActor func awaitConnection(_ completion:@escaping @MainActor(Result<Void,Error>)->Void) {
    if isReady{completion(.success(()));return}
    guard isResidentAlive else{completion(.failure(SteamWineSessionPreparation.Failure.hostFailed));return}
    let id=UUID();connectionWaiters[id]=completion
    requestResidentActivation()
    DispatchQueue.main.asyncAfter(deadline:.now()+95){[weak self]in
      self?.connectionWaiters.removeValue(forKey:id)?(.failure(SteamWineSessionPreparation.Failure.deadline))
    }
  }
  @MainActor func parkForOtherPlatform(_ completion:@escaping @MainActor(Result<Void,Error>)->Void) {
    guard isResidentAlive else{completion(.success(()));return}
    let id=UUID();parkWaiters[id]=completion
    requestResidentActivation(park:true)
    DispatchQueue.main.asyncAfter(deadline:.now()+15){[weak self]in
      self?.parkWaiters.removeValue(forKey:id)?(.failure(SteamWineSessionPreparation.Failure.deadline))
    }
  }
  @MainActor private func requestResidentActivation(park:Bool=false) {
    if reconnectRequestInFlight {
      DispatchQueue.main.asyncAfter(deadline:.now()+0.05){[weak self]in
        guard let self,!(park ? self.parkWaiters.isEmpty:self.connectionWaiters.isEmpty)else{return}
        self.requestResidentActivation(park:park)
      };return
    }
    guard !reconnectRequestInFlight,let host,let expected=UInt64(steamID),isResidentAlive else{return}
    reconnectRequestInFlight=true
    let process=Process(),input=Pipe(),output=Pipe(),state=host.policyURL.deletingLastPathComponent()
    process.executableURL=URL(fileURLWithPath:"/usr/bin/sandbox-exec")
    process.arguments = ["-f", host.policyURL.path, context.wine.path] + binding.wineWorkerArguments
      + [park ? "--wine-resident-park" : "--wine-resident-reconnect"]
    var env=SteamWineHostProcess.environment(binding:binding,context:context,state:state)
    env["DYLD_LIBRARY_PATH"]=env["READY_WINDOWS_DEPENDENCY_PATH"];env["DYLD_FALLBACK_LIBRARY_PATH"]=env["READY_WINDOWS_DEPENDENCY_PATH"]
    process.environment=env;process.currentDirectoryURL=state;process.standardInput=input;process.standardOutput=output;process.standardError=FileHandle.nullDevice
    do{try binding.revalidateNativeWorker();try process.run()}catch{reconnectRequestInFlight=false;finishConnectionWaiters(.failure(SteamWineSessionPreparation.Failure.hostFailed));finishParkWaiters(.failure(SteamWineSessionPreparation.Failure.hostFailed));return}
    try?input.fileHandleForReading.close();try?output.fileHandleForWriting.close()
    var bytes=Data();for shift in stride(from:56,through:0,by:-8){bytes.append(UInt8(truncatingIfNeeded:expected>>shift))}
    try?input.fileHandleForWriting.write(contentsOf:bytes);try?input.fileHandleForWriting.close();bytes.resetBytes(in:0..<bytes.count)
    DispatchQueue(label:"ready.steam.resident.activation").async{[weak self]in
      var bytes=Data();while let chunk=try?output.fileHandleForReading.read(upToCount:4096),!chunk.isEmpty {
        bytes.append(chunk);if bytes.count>32768{process.terminate();break}
      }
      try?output.fileHandleForReading.close();process.waitUntilExit()
      let accepted=bytes.split(separator:10).contains{line in
        guard let item=try?JSONSerialization.jsonObject(with:Data(line))as?[String:Any]else{return false}
        return item["stage"]as?String=="resident_activation_requested" && item["accepted"]as?Bool==true
      }
      let success=accepted && process.terminationReason == .exit && process.terminationStatus==0
      DispatchQueue.main.async{guard let self else{return};self.reconnectRequestInFlight=false
        if !success{self.finishConnectionWaiters(.failure(SteamWineSessionPreparation.Failure.hostFailed));self.finishParkWaiters(.failure(SteamWineSessionPreparation.Failure.hostFailed))}}
    }
    DispatchQueue.main.asyncAfter(deadline:.now()+15){[weak process]in if process?.isRunning==true{process?.terminate()}}
  }
  @MainActor private func finishParkWaiters(_ result:Result<Void,Error>) {
    let waiters=parkWaiters;parkWaiters.removeAll();for waiter in waiters.values{waiter(result)}
  }
  @MainActor private func finishConnectionWaiters(_ result:Result<Void,Error>) {
    let waiters=connectionWaiters;connectionWaiters.removeAll();for waiter in waiters.values{waiter(result)}
  }
  @MainActor private func connectionChanged(_ connected:Bool) {
    lock.lock();let changed=online != connected;online=connected;lock.unlock()
    // Stable DLL hashes do not prove SDK discovery after another native LogOn.
    // Keep byte validation shared, but re-admit the SDK on the next Play.
    if !connected{admissions.removeAll()}
    if changed{onConnectionChanged?(connected)}
    if connected{finishConnectionWaiters(.success(()))}
  }
  var onInvalidated:(()->Void)? {
    get{lock.lock();defer{lock.unlock()};return invalidation}
    set{lock.lock();invalidation=newValue;let notify=wasReady&&stopped && !notified&&newValue != nil;if notify{notified=true};lock.unlock();if notify,let newValue{DispatchQueue.main.async(execute:newValue)}}
  }
  var keeperArguments:[String] {
    ["--steam-windows-executable",selection.executable.path,"--steam-executable-sha256",selection.executableSHA256,
      "--steam-sdk",selection.sdk.path,"--steam-sdk-sha256",selection.sdkSHA256]
  }
  fileprivate init(binding:SteamWineHostBinding,context:SteamWineHostProcess.Context,selection:SteamWineGameSelection,game:Game,variant:GameVariant,profile:UUID,steamID:String,diagnostic:(@MainActor([String:Any])->Void)?=nil) {
    self.binding=binding;self.context=context;self.selection=selection;self.game=game;self.variant=variant;self.profile=profile;self.steamID=steamID;self.diagnostic=diagnostic
    sessionID=context.sessionID;gameID=UInt32(game.storeID)!
  }
  @MainActor fileprivate func start(grant:SteamGameAuthorizationGrant,prefixLease:FileHandle,serviceOnly:Bool=false,completion:@escaping @MainActor(Result<SteamWineGameSession,Error>)->Void) {
    startup=completion;self.serviceOnly=serviceOnly
    grant.consume{[weak self]result in
      guard let self else{return}
      guard case .success(var packet)=result else{self.fail(SteamWineSessionPreparation.Failure.grantUnavailable);return}
      defer{packet.resetBytes(in:0..<packet.count);packet.removeAll(keepingCapacity:false)}
      guard !self.stopped else{return}
      do {
        let revision=self.context.cachedLoginCandidate ? try SteamNativeCacheRevision.select(packet:packet,root:self.context.prefix):nil
        self.credentialRevision=revision
        let nativeContext=SteamWineHostProcess.Context(prefix:self.context.prefix,wine:self.context.wine,wineserver:self.context.wineserver,
          sessionID:self.context.sessionID,nonce:self.context.nonce,personalDataRoots:self.context.personalDataRoots,
          presentationReadRoots:self.context.presentationReadRoots,gameReadRoots:self.context.gameReadRoots,cachedLoginCandidate:self.context.cachedLoginCandidate,
          cachedFreshCredential:revision?.mode == .fresh,linux:self.context.linux,controllerBus:self.context.controllerBus)
        let host=try SteamWineHostProcess.spawn(binding:self.binding,context:nativeContext,selection:self.selection,packet:&packet,prefixLease:prefixLease,
          onEvent:{[weak self]in self?.event($0)},onExit:{[weak self]in self?.fail(SteamWineSessionPreparation.Failure.hostFailed)})
        self.lock.lock();self.host=host;self.lock.unlock()
      }catch{self.fail(error)}
    }
  }
  @MainActor private func event(_ value:[String:Any]) {
    diagnostic?(value)
    guard !stopped,let stage=value["stage"]as?String else{return}
    if stage=="authentication_result",let logged=value["nativeLoggedOn"]as?NSNumber,
      CFGetTypeID(logged)==CFBooleanGetTypeID(),!logged.boolValue,
      let code=value["connectionResult"]as?NSNumber,CFGetTypeID(code) != CFBooleanGetTypeID(),code.intValue==15 {
      fail(SteamWineSessionPreparation.Failure.authenticationRejected);return
    }
    if stage=="native_host_authenticated" {
      guard !peerStarted,truth(value["authenticated"]),truth(value["ownershipTicketReceived"]),
        let number=value["hostPID"]as?NSNumber,CFGetTypeID(number) != CFBooleanGetTypeID(),let hostPID=UInt32(number.stringValue),hostPID>0 else{fail(SteamWineSessionPreparation.Failure.hostFailed);return}
      peerStarted=true;nativeHostPID=hostPID
      if serviceOnly{admit()}else{peerStartedAt=ProcessInfo.processInfo.systemUptime;startPeer(hostPID:hostPID)}
    }else if stage=="native_host_health" {
      if truth(value["authenticated"]){connectionChanged(true)}
      else if truth(value["reconnecting"]){
        connectionChanged(false)
        if value["nativeLoggedOn"]as?Bool==false{finishParkWaiters(.success(()))}
      }
      else{fail(SteamWineSessionPreparation.Failure.hostFailed)}
    }else if stage=="native_host_lifetime_end" || stage=="preparation_deadline" {
      // A completed service may intentionally be offline/parked. Availability
      // cannot turn its one-time startup deadline into a lifetime deadline.
      if stage=="preparation_deadline" {
        lock.lock();let completed=wasReady;lock.unlock();if completed{return}
      }
      fail(SteamWineSessionPreparation.Failure.hostFailed)
    }
  }
  @MainActor private func startPeer(hostPID:UInt32) {
    diagnostic?(["stage":"sdk_peer_begin","attempt":peerAttempts+1])
    guard let host,let expected=UInt64(steamID),expected>0 else{fail(SteamWineSessionPreparation.Failure.invalidContext);return}
    peerAttempts+=1
    let process=Process(),input=Pipe(),output=Pipe();process.executableURL=URL(fileURLWithPath:"/usr/bin/sandbox-exec")
    let root=binding.path("client").deletingLastPathComponent()
    if context.linux != nil {
      process.arguments = ["-f", host.policyURL.path, context.wine.path, "--ready-linux-store", "--native-sdk-peer"]
    } else {
      process.arguments = ["-f", host.policyURL.path, context.wine.path] + binding.wineWorkerArguments
        + ["--native-sdk-peer", SteamWineHostBinding.windows(root), SteamWineHostBinding.windows(selection.sdk)]
    }
    let state=host.policyURL.deletingLastPathComponent();process.currentDirectoryURL=state
    var env=SteamWineHostProcess.environment(binding:binding,context:context,state:state)
    // Guardian sets these only for itself/host. Peer shares exact runtime paths
    // but never inherits game-only DYLD injection or parent account credentials.
    env["DYLD_LIBRARY_PATH"]=env["READY_WINDOWS_DEPENDENCY_PATH"];env["DYLD_FALLBACK_LIBRARY_PATH"]=env["READY_WINDOWS_DEPENDENCY_PATH"]
    env["READY_STEAM_SDK_SHA256"]=selection.sdkSHA256
    process.environment=env;process.standardInput=input;process.standardOutput=output;process.standardError=FileHandle.nullDevice
    lock.lock();peer=process;lock.unlock()
    do {try binding.revalidateNativeWorker();try process.run()}catch{fail(error);return}
    try? input.fileHandleForReading.close();try? output.fileHandleForWriting.close()
    var frame=Data();for (value,count) in [(expected,8),(UInt64(gameID),4),(UInt64(hostPID),4)] {for shift in stride(from:(count-1)*8,through:0,by:-8){frame.append(UInt8(truncatingIfNeeded:value>>shift))}}
    try? input.fileHandleForWriting.write(contentsOf:frame);try? input.fileHandleForWriting.close();frame.resetBytes(in:0..<frame.count)
    let attemptNumber=peerAttempts
    DispatchQueue(label:"ready.steam.wine.sdk-peer").async{[weak self]in
      // Reader remains active while child exits to avoid a full-pipe deadlock.
      var bytes=Data();var invalid=false
      while true {do{let chunk=try output.fileHandleForReading.read(upToCount:4096) ?? Data();if chunk.isEmpty{break};if bytes.count+chunk.count>256*1024{invalid=true;process.terminate();break};bytes.append(chunk)}catch{invalid=true;break}}
      try? output.fileHandleForReading.close();process.waitUntilExit()
      let records=bytes.split(separator:10).compactMap{try? JSONSerialization.jsonObject(with:Data($0))as?[String:Any]}
      let ready=records.contains{record in record["stage"]as?String=="native_sdk_peer" && ["initialized","providerMatches","loggedOn","identityMatchesExpected","publicAppSubscribed","appMatches","privateRegistry","privateNamespace"].allSatisfy{key in (record[key]as?NSNumber).map{CFGetTypeID($0)==CFBooleanGetTypeID()&&$0.boolValue} ?? false} && record["providerPreloaded"]as?Bool==false}
      let accepted = !invalid && process.terminationReason == .exit && process.terminationStatus==0 && ready
      let observation=records.last{$0["stage"]as?String=="native_sdk_peer"}
      func has(_ key:String)->Bool {(observation?[key]as?NSNumber).map{CFGetTypeID($0)==CFBooleanGetTypeID()&&$0.boolValue} ?? false}
      let detailed=(observation?["initResult"]as?NSNumber)?.intValue==1 && observation?["reasons"]as?[String]==["ConnectToGlobalUser failed"]
      let legacy=observation?["initApi"]as?String=="SteamAPI_Init" && observation?["legacyInitResult"]as?Bool==false
      let retryable = !invalid && process.terminationReason == .exit && process.terminationStatus != 0 && !has("initialized") && has("running") && has("pipeClosed") && !has("factoryConnected") && (detailed || legacy)
      let failure=records.last{$0["stage"]as?String=="native_sdk_peer_failure"}
      var detail:[String:Any]=["stage":"sdk_peer_result","attempt":attemptNumber,"accepted":accepted,"exitCode":Int(process.terminationStatus)]
      for key in ["initialized","providerMatches","loggedOn","identityMatchesExpected","publicAppSubscribed","appMatches","factoryConnected","pipeClosed","running","initResult","nativeCode"]{if let value=observation?[key]{detail[key]=value}}
      if let phase=failure?["phase"]as?String{detail["phase"]=phase}
      if let code=failure?["nativeCode"]as?NSNumber{detail["nativeCode"]=code}
      DispatchQueue.main.async{guard let self else{return};self.lock.lock();self.peer=nil;let stopped=self.stopped;self.lock.unlock();guard !stopped else{return};self.diagnostic?(detail);self.diagnostic?(["stage":"sdk_peer_attempt","attempt":self.peerAttempts,"accepted":accepted,"retryable":retryable])
        if accepted{self.admit()}
        else if retryable,self.peerAttempts<32,let start=self.peerStartedAt,ProcessInfo.processInfo.systemUptime-start<87 {
          DispatchQueue.main.asyncAfter(deadline:.now()+3){[weak self]in guard let self,!self.stopped else{return};self.startPeer(hostPID:hostPID)}
        }else{self.fail(SteamWineSessionPreparation.Failure.peerFailed)}}
    }
    DispatchQueue.main.asyncAfter(deadline:.now()+25){[weak self,weak process]in
      guard let self,let process,process.isRunning else{return};process.terminate();self.fail(SteamWineSessionPreparation.Failure.deadline)
    }
  }
  @MainActor private func admit() {
    lock.lock();guard !stopped,!ready,host != nil else{lock.unlock();return}
    do{try credentialRevision?.recordReady()}catch{lock.unlock();fail(SteamWineSessionPreparation.Failure.credentialCacheUnavailable);return}
    ready=true;wasReady=true;let callback=startup;startup=nil;lock.unlock()
    if owner==nil{host?.completePreparation()}
    if !serviceOnly{(owner ?? self).admissions.insert(admission)}
    callback?(.success(self))
  }
  @MainActor private func fail(_ error:Error) {
    lock.lock();let callback=startup;startup=nil;ready=false;stopped=true
    let notify=wasReady && !notified ? invalidation:nil;if notify != nil{notified=true};let host=host,peer=peer;lock.unlock()
    finishConnectionWaiters(.failure(error));finishParkWaiters(.failure(error))
    if peer?.isRunning==true{peer?.terminate()}
    if owner==nil {
      for dependent in dependents {dependent.value?.fail(error)};dependents.removeAll()
      if let host{host.stop{callback?(.failure(error))}}else{callback?(.failure(error))}
    } else {callback?(.failure(error))}
    notify?()
  }
  func stop(){stop(completion:{})}
  func stop(completion:@escaping()->Void) {
    lock.lock();ready=false;stopped=true;let host=host,peer=peer;let startup=startup;self.startup=nil;lock.unlock()
    DispatchQueue.main.async{self.finishConnectionWaiters(.failure(SteamWineSessionPreparation.Failure.cancelled));self.finishParkWaiters(.failure(SteamWineSessionPreparation.Failure.cancelled))}
    if peer?.isRunning==true{peer?.terminate()}
    if let startup{DispatchQueue.main.async{startup(.failure(SteamWineSessionPreparation.Failure.cancelled))}}
    if owner==nil {
      DispatchQueue.main.async{[self]in for dependent in dependents {dependent.value?.fail(SteamWineSessionPreparation.Failure.cancelled)};dependents.removeAll()}
      if let host{host.stop(completion:completion)}else{DispatchQueue.main.async(execute:completion)}
    }else{DispatchQueue.main.async(execute:completion)}
  }
  func validatedEnvironment(game:Game,variant:GameVariant,profile:UUID)throws->[String:String] {
    guard isReady,self.game==game,self.variant==variant,self.profile==profile,
      try SteamWineGameSelection.inspect(game:game,variant:variant,profile:profile)==selection else{throw SteamWineSessionPreparation.Failure.invalidContext}
    guard isReady else{throw SteamWineSessionPreparation.Failure.cancelled}
    var env = ["SteamAppId":String(gameID),"SteamGameId":String(gameID),"SteamClientLaunch":"1","STEAMID":steamID,
      "steam_master_ipc_name_override":context.namespace]
    if binding.usesInProcessEngine {
      env["WINEMSYNC"] = SteamWineHostProcess.engineMSync
      env["WINEDLLOVERRIDES"] = "steamclient,steamclient64=n"
    }
    return env
  }
  func takeGameHealthReadFD()throws->Int32 {guard isReady,let host else{throw SteamWineHostProcess.Failure.unavailable};return try keepsWineResident ? host.duplicateGameHealthReadFD():host.takeGameHealthReadFD()}
  func takeLinuxLease(session: LinuxSteamWineSession, game: Game, variant: GameVariant,
                      profile: UUID, id: UUID) throws -> LinuxSteamPlayLease {
    guard let linux = context.linux, linux.directory == session.directory,
      sessionID == id, linux.matches(binding, selection), !serviceOnly, !keepsWineResident else {
      throw SteamWineSessionPreparation.Failure.invalidContext
    }
    let env = try validatedEnvironment(game: game, variant: variant, profile: profile)
    try binding.revalidate()
    let input: [String: String] = [
      "family": linux.family.path, "prefix": linux.prefix.path, "sockets": linux.sockets.path,
      "image": selection.executable.path, "imageSHA256": selection.executableSHA256,
      "sdk": selection.sdk.path, "sdkSHA256": selection.sdkSHA256,
      "client": binding.path("client").deletingLastPathComponent().path,
      "dotnet": binding.reservedMount,
      "worker": binding.workerPath.deletingLastPathComponent().path,
      "SteamAppId": env["SteamAppId"] ?? "", "SteamGameId": env["SteamGameId"] ?? "",
      "SteamClientLaunch": env["SteamClientLaunch"] ?? "", "STEAMID": env["STEAMID"] ?? "",
      "steam_master_ipc_name_override": env["steam_master_ipc_name_override"] ?? "",
    ]
    let payload = try JSONSerialization.data(withJSONObject: input)
    lock.lock()
    guard let host, ready, online, !stopped, !handedOff else {
      lock.unlock()
      throw SteamWineHostProcess.Failure.unavailable
    }
    handedOff = true
    lock.unlock()
    let health = FileHandle(fileDescriptor: try host.takeGameHealthReadFD(), closeOnDealloc: true)
    let lifetime = FileHandle(fileDescriptor: try host.takeGameLifetimeWriteFD(), closeOnDealloc: true)
    guard isReady else { throw SteamWineHostProcess.Failure.unavailable }
    return LinuxSteamPlayLease(payload: payload, health: health, lifetime: lifetime)
  }
  @MainActor static func borrow(backend:SteamWineGameSession,binding:SteamWineHostBinding,selection:SteamWineGameSelection,
    game:Game,variant:GameVariant,grant:SteamGameAuthorizationGrant,sessionID:UUID,
    diagnostic:(@MainActor([String:Any])->Void)?,completion:@escaping @MainActor(Result<SteamWineGameSession,Error>)->Void)->SteamWineGameSession {
    let base=backend.context
    let context=SteamWineHostProcess.Context(prefix:base.prefix,wine:base.wine,wineserver:base.wineserver,sessionID:sessionID,
      nonce:base.nonce,personalDataRoots:base.personalDataRoots,presentationReadRoots:base.presentationReadRoots,
      gameReadRoots:base.gameReadRoots,sharedNamespace:base.namespace,cachedLoginCandidate:true,controllerBus:base.controllerBus)
    let session=SteamWineGameSession(binding:binding,context:context,selection:selection,game:game,variant:variant,
      profile:grant.profile,steamID:grant.steamID,diagnostic:diagnostic)
    session.owner=backend;session.startup=completion
    backend.dependents=backend.dependents.filter{$0.value != nil};backend.dependents.append(WeakSession(session))
    grant.consume { [weak session,weak backend] result in
      guard let session,let backend else{return}
      guard case .success(var packet)=result else{session.fail(SteamWineSessionPreparation.Failure.grantUnavailable);return}
      defer{packet.resetBytes(in:0..<packet.count)}
      guard backend.isReady,backend.profile==grant.profile,backend.steamID==grant.steamID,
        backend.binding.sessionBindingDigest==binding.sessionBindingDigest,let host=backend.host,let pid=backend.nativeHostPID,
        base.gameReadRoots.contains(where:{selection.installation.path==$0.path || selection.installation.path.hasPrefix($0.path+"/")})
      else{session.fail(SteamWineSessionPreparation.Failure.invalidContext);return}
      session.host=host;session.nativeHostPID=pid;session.peerStarted=true;session.peerStartedAt=ProcessInfo.processInfo.systemUptime
      diagnostic?(["stage":"resident_native_host_reused"])
      if backend.admissions.contains(session.admission) {
        // RAM-only proof for this live backend generation and exact installed
        // EXE/SDK hashes. Fresh broker ownership is still required above; the
        // keeper rehashes both files after acquiring the installation lease,
        // and the game's unmodified SDK still performs its own genuine Init.
        diagnostic?(["stage":"resident_sdk_admission_reused"]);session.admit()
      }else{session.startPeer(hostPID:pid)}
    }
    return session
  }
  func keeperInput(prefixLease:FileHandle)throws->SteamKeeperHandoff {
    lock.lock();guard ready,!stopped,!handedOff else{lock.unlock();throw SteamWineHostProcess.Failure.unavailable};handedOff=true;lock.unlock()
    let transport=try SteamSessionLeaseTransport()
    return SteamKeeperHandoff(input:transport.childInput,didSpawn:{[self,transport]in
      transport.childDidSpawn()
      do {
        let health = try takeGameHealthReadFD()
        let gameLifetime: Int32?
        do {
          if binding.usesInProcessEngine {
            guard let host else { throw SteamWineHostProcess.Failure.unavailable }
            gameLifetime = try host.takeGameLifetimeWriteFD()
          } else {
            gameLifetime = nil
          }
        } catch {
          close(health)
          throw error
        }
        try transport.transfer(prefixLease: prefixLease, healthReadFD: health,
                               gameLifetimeWriteFD: gameLifetime)
      } catch {
        stop()
        throw error
      }
    })
  }
  private func truth(_ value:Any?)->Bool {(value as?NSNumber).map{CFGetTypeID($0)==CFBooleanGetTypeID()&&$0.boolValue} ?? false}
}

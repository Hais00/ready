// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import LauncherCore

/// Seam separating `ReadyDownloads` queue ownership from Steam-specific
/// protocol operations (install planning, content authorization, launch
/// metadata, and queue job execution).
@MainActor
protocol ReadyDownloadSteamProvider: AnyObject {
  func requestList(profile: UUID, event: @escaping ([String: Any]) -> Void)
  func requestPrepare(profile: UUID, options: [String: Any], event: @escaping ([String: Any]) -> Void)
  func requestControl(profile: UUID, options: [String: Any], event: @escaping ([String: Any]) -> Void)
  func requestStatus(profile: UUID, options: [String: Any], event: @escaping ([String: Any]) -> Void)
  @discardableResult
  func requestRun(profile: UUID, options: [String: Any], event: @escaping ([String: Any]) -> Void) -> UUID
  func resolveLaunch(profile: UUID, options: [String: Any], event: @escaping ([String: Any]) -> Void)
  func cancel(_ id: UUID)
}

struct ReadyDownloadJob: Identifiable {
  let id: String
  let gameID: String
  let store:Store
  let platform: String
  var state: String
  var phase: String
  var completed: Int64?
  var total: Int64?
  var fraction: Double?
  var error: String?
  var retryable: Bool
  var sequence: UInt64
  var raw: [String: Any]
  var hasInstalledVariant:Bool{raw["installedVariant"]as?[String:Any] != nil}
  var needsLaunchResolution:Bool{state=="completed" && !hasInstalledVariant && raw["launchSelectionRequired"]as?Bool==true}
  var networkBytes:Int64?{(raw["networkBytesReceived"]as?NSNumber)?.int64Value}
  /// An update of an installed edition: most of its bytes are copied from the installed files.
  var isUpdate:Bool{raw["updateBuildVersion"] != nil}
  /// What the job really takes from the network, when the store says so.
  var downloadTotal:Int64?{(raw["downloadTotal"]as?NSNumber)?.int64Value}
  /// How far the check of the installed files has gone before an update, while it runs.
  var verifyFraction:Double?{
    guard state=="verifying",let done=(raw["verifyCompleted"]as?NSNumber)?.doubleValue,
      let total=(raw["verifyTotal"]as?NSNumber)?.doubleValue,total>0 else{return nil}
    return min(1,max(0,done/total))
  }
  /// Bytes verified so far and in all, for the status line.
  var verifyBytes:(done:Int64,total:Int64)?{
    guard state=="verifying",let done=(raw["verifyCompleted"]as?NSNumber)?.int64Value,
      let total=(raw["verifyTotal"]as?NSNumber)?.int64Value,total>0 else{return nil}
    return (done,total)
  }
  var pauseReason:String?{raw["pauseReason"]as?String}
  var automaticPause:Bool{["paused","pausing","interrupted"].contains(state) && raw["autoResume"]as?Bool==true && ["game","app_exit","policy"].contains(pauseReason ?? "")}
  var workerActive:Bool{["running","preparing","downloading","verifying","pausing","cancelling"].contains(state)}
  var automaticResumeCandidate:Bool{
    guard !["completed","cancelled","failed"].contains(state)else{return false}
    return automaticPause || (["interrupted","authorization_required"].contains(state) && (raw["desiredState"]as?String ?? "run")=="run")
  }
  var createdAt:Double{(raw["createdAt"]as?NSNumber)?.doubleValue ?? 0}
  var updatedAt:Double{(raw["updatedAt"]as?NSNumber)?.doubleValue ?? createdAt}
  init?(_ value: [String: Any]) {
    guard let id=value["jobID"]as?String, UUID(uuidString:id) != nil,
      let game=value["gameID"]as?String, let platform=value["platform"]as?String,
      ["macOS","windows"].contains(platform),let state=value["state"]as?String,let store=Store(rawValue:value["store"]as?String ?? "steam") else{return nil}
    self.id=id;gameID=game;self.store=store;self.platform=platform;self.state=state;phase=value["phase"]as?String ?? state
    completed=(value["bytesCompleted"]as?NSNumber)?.int64Value;total=(value["bytesTotal"]as?NSNumber)?.int64Value
    if let number=value["fraction"]as?Double,number.isFinite,(0...1).contains(number){fraction=number}else{fraction=nil}
    error=value["errorCode"]as?String;retryable=value["retryable"]as?Bool ?? false
    sequence=(value["sequence"]as?NSNumber)?.uint64Value ?? 0;raw=value
  }
}

struct ReadyDownloadSpeedSample:Equatable{let time:Double;let bytesPerSecond:Double}

@MainActor
final class ReadyDownloads {
  let profile: UUID
  let stores:[Store]
  private let client: StoreClient
  private let steamProvider: any ReadyDownloadSteamProvider
  private(set) var jobs=[String:ReadyDownloadJob]()
  var onChange: (([ReadyDownloadJob])->Void)?
  var onInstalled: ((ReadyDownloadJob)->Bool)?
  var onError: ((String)->Void)?
  var registerPrepared:((ReadyDownloadJob,@escaping(Error?)->Void)->Void)?
  var reconcileRestored:(([ReadyDownloadJob],@escaping()->Void)->Void)?
  var automaticEpicUpdateAllowed: ((ReadyDownloadJob) -> Bool)?
  var automaticSteamUpdateAllowed: ((ReadyDownloadJob) -> Bool)?
  var nativeSteamJobAllowed: ((ReadyDownloadJob) -> Bool)?
  var canResolveLaunchMetadata:(()->Bool)?
  var fetchLaunchMetadata:((ReadyDownloadJob,@escaping([[String:Any]]?)->Void)->Void)?
  private var launchResolutionAttempted=Set<String>(),resolvingLaunch=Set<String>()
  private var preparingKeys=Set<String>()
  private var active: (String,UUID)?
  private var generation=UUID()
  private var poll:Timer?
  private var attempts=[String:Int]()
  private var retriesScheduled=Set<String>()
  private var delivered=Set<String>()
  private var pendingCompletionSounds = Set<String>()
  private var stopped=false
  private var changeRequest:UUID?
  private var restoringStores=Set<Store>(), restoredStores=Set<Store>()
  private var restoring=false,restoreID=UUID()
  private var authorizationPaused=Set<Store>()
  private var gameplayActive=false,pauseForGameplay=true
  private var automaticRecovering=Set<String>(),gameSuspending=Set<String>()
  private var speedBaseline=[String:(time:Double,bytes:Int64,attempt:Int)]()
  private(set) var speedHistory=[String:[ReadyDownloadSpeedSample]]()
  var canCheckEpicUpdates: Bool { !stopped && !restoring && restoredStores.contains(.epic) && !gameplayActive }
  var canCheckSteamUpdates: Bool { !stopped && !restoring && restoredStores.contains(.steam) && !gameplayActive }
  private func allowsAutomaticUpdate(_ job: ReadyDownloadJob) -> Bool {
    if job.store == .steam, job.raw["nativeSteam"] as? Bool == true, nativeSteamJobAllowed?(job) != true { return false }
    guard job.raw["updateAccountDigest"] != nil else { return true }
    let permits = job.store == .steam ? automaticSteamUpdateAllowed : automaticEpicUpdateAllowed
    return !gameplayActive && permits?(job) == true
  }
  func reconsiderEpicUpdates() { reconsiderNativeJobs() }
  func reconsiderNativeJobs() {
    for job in snapshot where (job.raw["updateAccountDigest"] != nil || job.raw["nativeSteam"] as? Bool == true)
      && (job.workerActive || active?.0 == job.id) {
      if !allowsAutomaticUpdate(job), gameSuspending.insert(job.id).inserted {
        control(job.id,action:"pause",reason:gameplayActive ? "game" : "policy")
      }
    }
    recoverAutomaticPauses()
    next()
  }
  var pausedForGame:Bool{gameplayActive && pauseForGameplay}
  init(profile:UUID,client:StoreClient,stores:[Store]=[.steam],steamProvider:any ReadyDownloadSteamProvider){
    self.profile=profile;self.client=client;self.stores=stores
    self.steamProvider=steamProvider
  }
  var switchingProviderBlocked: Bool {
    restoring || active != nil || !preparingKeys.isEmpty || !resolvingLaunch.isEmpty ||
      jobs.values.contains(where: \.workerActive)
  }

  var snapshot:[ReadyDownloadJob]{jobs.values.sorted{$0.createdAt == $1.createdAt ? $0.id<$1.id:$0.createdAt<$1.createdAt}}
  func setGameplayActive(_ active:Bool,pauseDownloads:Bool=true){
    gameplayActive=active;pauseForGameplay=pauseDownloads
    if pausedForGame{suspendForGame()}
    reconsiderEpicUpdates()
    changed()
  }
  func reloadEpicBackend() { reloadBackend(.epic) }
  func reloadSteamBackend() { reloadBackend(.steam) }

  private func reloadBackend(_ store: Store) {
    guard stores.contains(store), !switchingProviderBlocked, !stopped else { return }
    // Fence stale callbacks. Keep the other store's completed work and reservations.
    generation = UUID()
    let previous = Set(jobs.values.filter { $0.store == store }.map(\.id))
    for id in previous {
      jobs.removeValue(forKey: id)
      attempts.removeValue(forKey: id)
      speedBaseline.removeValue(forKey: id)
      speedHistory.removeValue(forKey: id)
    }
    retriesScheduled.removeAll()
    delivered.subtract(previous)
    pendingCompletionSounds.subtract(previous)
    launchResolutionAttempted.subtract(previous)
    automaticRecovering.subtract(previous)
    gameSuspending.subtract(previous)
    authorizationPaused.remove(store)
    restore(only: [store])
  }

  func restore() {
    restore(only: Set(stores))
  }

  private func restore(only selectedStores: Set<Store>) {
    stopped=false;restoring=true;let restore=UUID();restoreID=restore;let epoch=generation
    restoringStores=selectedStores;restoredStores.subtract(selectedStores)
    for store in stores where selectedStores.contains(store) {
      let handleEvent:([String:Any])->Void={[weak self]event in
      MainActor.assumeIsolated {
        guard let self,self.generation==epoch,self.restoreID==restore,!self.stopped else{return}
        if let values=event["jobs"]as?[[String:Any]], event["type"] as? String == "result" {
          self.restoredStores.insert(store)
          for value in values { self.accept(value) }
        }
        guard ["result","error"].contains(event["type"]as?String ?? "") else{return}
        self.restoringStores.remove(store);guard self.restoringStores.isEmpty else{return}
        for job in self.snapshot where job.state=="retry_wait"&&job.retryable{self.retry(job)}
        let resume={ [weak self] in guard let self,self.generation==epoch,self.restoreID==restore,!self.stopped else{return};self.restoring=false;if self.pausedForGame{self.suspendForGame()}else{self.recoverAutomaticPauses()};self.changed();self.next() }
        if self.restoredStores == Set(self.stores),let reconcile=self.reconcileRestored{reconcile(self.snapshot,resume)}else{resume()}
      }
    }
      if store == .steam { steamProvider.requestList(profile: profile, event: handleEvent) }
      else { client.request(operation:"download_list",store:store,profile:profile,event:handleEvent) }
    }
    poll?.invalidate();poll=Timer.scheduledTimer(withTimeInterval:2,repeats:true){[weak self]_ in
      MainActor.assumeIsolated {self?.refreshActive()}
    }
  }
  func enqueue(game:Game,variant:GameVariant,installation:URL,reservationID:UUID?=nil,installPlan:[String:JSONValue]?=nil,previousVersion:String?=nil,manualUpdate:Bool=false,completion:((Result<ReadyDownloadJob,Error>)->Void)?=nil) {
    guard stores.contains(game.store)else{let error=LauncherError.unavailable(loc("Il motore download di questo store non è ancora collegato."));if let completion{completion(.failure(error))}else{onError?(locError(error))};return}
    // Installation authority is an immutable request result, never catalog
    // metadata that a concurrent size preview/library refresh may replace.
    if reservationID != nil && (installPlan?["verified"] != .bool(true) || installPlan?["platform"] != .string(variant.platform.rawValue)){
      let error=LauncherError.failed(loc("Il piano %1$@ non è più disponibile. Riapri l’installazione per verificarlo nuovamente.", "\(game.store.title)"))
      if let completion{completion(.failure(error))}else{onError?(locError(error))};return
    }
    let epoch=generation,key=game.store.rawValue+"|"+game.storeID+"|"+variant.platform.rawValue
    guard preparingKeys.insert(key).inserted else {
      completion?(.failure(StorageLibraryFailure.busy))
      return
    }
    var options:[String:Any]=["gameID":game.storeID,"platform":variant.platform.rawValue,"variantID":variant.id,"installDir":installation.path,"metadata":game.metadata?.mapValues{$0.foundation} ?? [:]]
    if installPlan?["launchMetadataSource"] == .string("steam_pics"),case .array(let launch)=installPlan?["launch"],!launch.isEmpty{
      var metadata=options["metadata"]as? [String:Any] ?? [:];metadata["launch"]=launch.map{$0.foundation};options["metadata"]=metadata
    }
    if let reservationID{options["storageReservationID"]=reservationID.uuidString}
    if let previousVersion{
      options["previousVersion"]=previousVersion
      if game.store == .steam { options["manualUpdate"] = manualUpdate }
    }
    if let installPlan{options["expectedInstallPlan"]=installPlan.mapValues{$0.foundation}}
    let prepareEvent:([String:Any])->Void={[weak self]event in
      MainActor.assumeIsolated {
        guard let self,self.generation==epoch,!self.stopped else{
          completion?(.failure(CancellationError()))
          return
        }
        if event["type"] as? String == "result", let raw=event["job"]as?[String:Any],let job=ReadyDownloadJob(raw),
           job.store == game.store, job.gameID == game.storeID, job.platform == variant.platform.rawValue,
           (raw["profileID"] as? String).flatMap(UUID.init(uuidString:)) == self.profile {
          let ready:(Error?)->Void={ [weak self] error in
            guard let self,self.generation==epoch,!self.stopped else {
              // If the binding was published, restoration owns the job. A
              // cancelled view must not release another session's reservation.
              if let error { completion?(.failure(error)) }
              else { completion?(.success(job)) }
              return
            }
            self.preparingKeys.remove(key)
            if let error{
              if job.store == .steam { self.steamProvider.requestControl(profile:self.profile,options:["jobID":job.id,"action":"cancel"]){_ in} }
              else { self.client.request(operation:"download_control",store:job.store,profile:self.profile,options:["jobID":job.id,"action":"cancel"]){_ in} }
              if let completion{completion(.failure(error))}else{self.onError?(locError(error))};return
            }
            // A cached install can be complete in the very first reply.
            if !self.delivered.contains(job.id) { self.pendingCompletionSounds.insert(job.id) }
            self.accept(raw);completion?(.success(job));self.changed();self.next()
          }
          if let register=self.registerPrepared{register(job,ready)}else{ready(nil)}
        }else if ["result","error"].contains(event["type"]as?String ?? ""){
          self.preparingKeys.remove(key);let error=LauncherError.failed(event["message"]as?String ?? loc("Preparazione download non riuscita."));if let completion{completion(.failure(error))}else{self.onError?(locError(error))}
        }
      }
    }
    if game.store == .steam { steamProvider.requestPrepare(profile:profile,options:options,event:prepareEvent) }
    else { client.request(operation:"download_prepare",store:game.store,profile:profile,options:options,event:prepareEvent) }
  }
  func control(_ id:String,action:String,resetRetryBudget:Bool=true,reason:String="manual") {
    guard jobs[id] != nil,["pause","resume","cancel","retry"].contains(action)else{return}
    let epoch=generation
    let store=jobs[id]!.store
    let controlEvent:([String:Any])->Void={[weak self]event in
      MainActor.assumeIsolated {
        guard let self,self.generation==epoch,!self.stopped else{return}
        self.automaticRecovering.remove(id);self.gameSuspending.remove(id)
        if let job=event["job"]as?[String:Any]{self.accept(job)}
        // The backend's durable control record owns the engine stop, not just
        // cancellation of this frontend request. Wait for its terminal event.
        if resetRetryBudget&&(action=="resume"||action=="retry"){self.attempts[id]=0}
        self.changed();self.next()
      }
    }
    if store == .steam { steamProvider.requestControl(profile:profile,options:["jobID":id,"action":action,"reason":reason],event:controlEvent) }
    else { client.request(operation:"download_control",store:store,profile:profile,options:["jobID":id,"action":action,"reason":reason],event:controlEvent) }
  }
  func blockForStorage(_ ids:[String]){
    for id in ids{if var job=jobs[id]{job.state="paused";job.phase="storage_check";job.error="storage_reservation_invalid";job.retryable=false;jobs[id]=job}}
  }
  private func refreshActive() {
    guard !stopped else{return}
    sampleSpeed()
    let ids=Set(snapshot.filter{$0.workerActive || (!pausedForGame && $0.automaticResumeCandidate)}.map(\.id)).union(active.map{[$0.0]} ?? [])
    let epoch=generation
    for id in ids{guard let store=jobs[id]?.store else{continue}
      let statusEvent:([String:Any])->Void={[weak self]event in
      MainActor.assumeIsolated {
        guard let self,self.generation==epoch,!self.stopped else{return}
        if let job=event["job"]as?[String:Any]{self.accept(job);self.changed();if self.pausedForGame{self.suspendForGame()}else{self.recoverAutomaticPauses()};self.next()}
      }
    }
      if store == .steam { steamProvider.requestStatus(profile:profile,options:["jobID":id],event:statusEvent) }
      else { client.request(operation:"download_status",store:store,profile:profile,options:["jobID":id],event:statusEvent) }
    }
  }
  private func suspendForGame(){
    guard !stopped,pausedForGame else{return}
    for job in snapshot where (job.workerActive || active?.0==job.id) && !job.automaticPause && (job.raw["desiredState"]as?String ?? "run")=="run" {
      if gameSuspending.insert(job.id).inserted{control(job.id,action:"pause",reason:"game")}
    }
  }
  private func recoverAutomaticPauses(){
    guard !stopped,!restoring,!pausedForGame else{return}
    for job in snapshot where job.automaticResumeCandidate && !authorizationPaused.contains(job.store)
      && allowsAutomaticUpdate(job) && active?.0 != job.id && !preparingKeys.contains(job.store.rawValue+"|"+job.gameID+"|"+job.platform){
      if automaticRecovering.insert(job.id).inserted{control(job.id,action:"resume",reason:"automatic")}
    }
  }
  private func sampleSpeed(){
    let now=ProcessInfo.processInfo.systemUptime
    var updated=false
    for job in snapshot{
      // An update advances at the pace its files are written; a download at the network pace.
      guard ["running","preparing","downloading","verifying"].contains(job.state),let bytes=job.isUpdate ? job.completed:job.networkBytes,bytes>=0 else{speedBaseline.removeValue(forKey:job.id);continue}
      let attempt=(job.raw["attempts"]as?NSNumber)?.intValue ?? 0
      if let previous=speedBaseline[job.id],attempt==previous.attempt,bytes>=previous.bytes,now>previous.time{
        let sample=ReadyDownloadSpeedSample(time:now,bytesPerSecond:Double(bytes-previous.bytes)/(now-previous.time))
        var history=speedHistory[job.id] ?? [];history.append(sample);history=Array(history.filter{now-$0.time<=240}.suffix(120));speedHistory[job.id]=history
        updated=true
      }
      speedBaseline[job.id]=(now,bytes,attempt)
    }
    if updated{changed()}
  }
  private func next() {
    guard !stopped,!restoring,!pausedForGame,active==nil,!snapshot.contains(where:{$0.workerActive}),let job=snapshot.first(where:{
      $0.state=="queued" && allowsAutomaticUpdate($0) && !authorizationPaused.contains($0.store) && !preparingKeys.contains($0.store.rawValue+"|"+$0.gameID+"|"+$0.platform)
    })else{return}
    let epoch=generation
    // Reserve synchronously before StoreClient schedules any callbacks.
    if poll==nil{poll=Timer.scheduledTimer(withTimeInterval:2,repeats:true){[weak self]_ in MainActor.assumeIsolated{self?.refreshActive()}}}
    active=(job.id,UUID())
    let runEvent:([String:Any])->Void={[weak self]event in
      MainActor.assumeIsolated {
        guard let self,self.generation==epoch,!self.stopped,self.active?.0==job.id else{return}
        if let value=event["job"]as?[String:Any]{
          self.accept(value)
          if self.jobs[job.id]?.state=="authorization_required"{self.authorizationPaused.insert(job.store)}
        }
        else if event["type"]as?String=="error",var failed=self.jobs[job.id] {
          let code=event["code"]as?String ?? "download_failed"
          let auth=["authentication_required","auth_required","credentials_changed","steam_login_failed"].contains(code)
          failed.state=auth ? "authorization_required":"failed";failed.error=code;failed.retryable=false
          self.jobs[job.id]=failed
          if auth{self.authorizationPaused.insert(job.store)}
        }
        self.changed()
        if ["result","error"].contains(event["type"]as?String ?? "") {
          self.active=nil
          if let finished = self.jobs[job.id] { self.resolveLaunchIfNeeded(finished) }
          if let failed=self.jobs[job.id],failed.retryable,["failed","retry_wait"].contains(failed.state){self.retry(failed)}
          self.recoverAutomaticPauses()
          self.next()
        }
      }
    }
    let request = job.store == .steam
      ? steamProvider.requestRun(profile:profile,options:["jobID":job.id],event:runEvent)
      : client.request(operation:"download_run",store:job.store,profile:profile,options:["jobID":job.id],event:runEvent)
    active=(job.id,request)
  }
  private func retry(_ job:ReadyDownloadJob) {
    guard retriesScheduled.insert(job.id).inserted else{return}
    let count=(attempts[job.id] ?? 0)+1;attempts[job.id]=count
    guard count<=5 else{retriesScheduled.remove(job.id);return}
    let epoch=generation
    DispatchQueue.main.asyncAfter(deadline:.now()+min(60,pow(2,Double(count)))){[weak self]in
      guard let self,self.generation==epoch else{return}
      self.retriesScheduled.remove(job.id)
      guard !self.stopped,
        let current=self.jobs[job.id],["failed","retry_wait"].contains(current.state),current.retryable else{return}
      self.control(job.id,action:"retry",resetRetryBudget:false)
    }
  }
  private func accept(_ value:[String:Any]) {
    guard let job=ReadyDownloadJob(value),UUID(uuidString:value["profileID"]as?String ?? "")==profile,
      jobs[job.id].map({job.sequence >= $0.sequence}) ?? true else{return}
    if job.state != "completed" && !delivered.contains(job.id) {
      pendingCompletionSounds.insert(job.id)
    }
    jobs[job.id]=job
    deliverInstalled(job)
    resolveLaunchIfNeeded(job)
  }
  private func deliverInstalled(_ job: ReadyDownloadJob) {
    guard job.state == "completed", job.hasInstalledVariant,
          !delivered.contains(job.id), onInstalled?(job) == true else { return }
    delivered.insert(job.id)
    let observedBeforeCompletion = pendingCompletionSounds.remove(job.id) != nil
    if observedBeforeCompletion && !restoring { ReadyInterfaceSounds.play(.installationComplete) }
  }
  func repairPendingLaunches(){for job in snapshot{deliverInstalled(job);resolveLaunchIfNeeded(job)}}
  private func resolveLaunchIfNeeded(_ job:ReadyDownloadJob){
    guard job.needsLaunchResolution, active?.0 != job.id,
      job.store == .epic || (canResolveLaunchMetadata?() == true && fetchLaunchMetadata != nil),
      launchResolutionAttempted.insert(job.id).inserted else { return }
    resolvingLaunch.insert(job.id)
    let epoch = generation
    let nativeSteam = job.store == .steam && job.raw["nativeSteam"] as? Bool == true
    let resolve: ([[String: Any]]?) -> Void = { [weak self] launch in
      guard let self, self.generation == epoch, !self.stopped else { return }
      if job.store == .steam, !nativeSteam, launch?.isEmpty != false {
        self.resolvingLaunch.remove(job.id); self.changed(); return
      }
      var options: [String: Any] = ["jobID": job.id]
      if let launch { options["metadata"] = ["launch": launch] }
      let resolveEvent:([String:Any])->Void={ [weak self] event in
        MainActor.assumeIsolated {
          guard let self, self.generation == epoch, !self.stopped else { return }
          self.resolvingLaunch.remove(job.id)
          if let raw = event["job"] as? [String: Any] { self.accept(raw) }
          self.changed()
        }
      }
      if job.store == .steam {
        self.steamProvider.resolveLaunch(profile: self.profile, options: options, event: resolveEvent)
      } else {
        self.client.request(operation: "download_resolve_launch", store: job.store, profile: self.profile, options: options, event: resolveEvent)
      }
    }
    if job.store == .epic || nativeSteam { resolve(nil) }
    else { fetchLaunchMetadata?(job, resolve) }
  }
  private func changed(){
    guard changeRequest==nil,!stopped else{return};let request=UUID();changeRequest=request
    DispatchQueue.main.asyncAfter(deadline:.now()+0.1){[weak self]in
      guard let self,self.changeRequest==request else{return};self.changeRequest=nil
      if !self.stopped{self.onChange?(self.snapshot)}
    }
  }
  func resumeAfterAuthorization(store: Store){
    authorizationPaused.remove(store)
    for job in snapshot where job.store == store && !resolvingLaunch.contains(job.id) {
      launchResolutionAttempted.remove(job.id)
    }
    repairPendingLaunches();recoverAutomaticPauses();next()
  }
  func stop() {
    stopped=true;restoring=false;restoreID=UUID();generation=UUID();poll?.invalidate();poll=nil
    changeRequest=nil
    if let current=active {
      // Automatic suspension preserves run intent; explicit manual pauses win
      // in the durable backend even if these requests arrive out of order.
      let currentStore = jobs[current.0]?.store ?? .steam
      let pauseOptions: [String: Any] = ["jobID":current.0,"action":"pause","reason":"app_exit","expectedAttempt":(jobs[current.0]?.raw["attempts"]as?NSNumber)?.intValue ?? 0]
      if currentStore == .steam {
        steamProvider.requestControl(profile:profile,options:pauseOptions){_ in}
        steamProvider.cancel(current.1)
      } else {
        client.request(operation:"download_control",store:currentStore,profile:profile,options:pauseOptions){_ in}
        client.cancel(current.1)
      }
    }
    active=nil
    retriesScheduled.removeAll();preparingKeys.removeAll()
    automaticRecovering.removeAll();gameSuspending.removeAll();speedBaseline.removeAll()
  }
}

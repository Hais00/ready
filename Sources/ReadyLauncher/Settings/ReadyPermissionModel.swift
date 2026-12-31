// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import LauncherCore

enum ReadyPermission:String,CaseIterable {
  case localNetwork,wifiLocation,bluetooth,microphone,camera,documents,accessibility,screenCapture,systemAudio,inputMonitoring
  static let startup = allCases.filter { $0 != .wifiLocation }
  var title:String{switch self{
  case .wifiLocation:return loc("Localizzazione Wi-Fi (facoltativa)")
  case .bluetooth:return loc("Bluetooth")
  case .localNetwork:return loc("Rete locale")
  case .microphone:return loc("Microfono")
  case .camera:return loc("Fotocamera")
  case .documents:return loc("Documenti e salvataggi")
  case .accessibility:return loc("Accessibilità")
  case .screenCapture:return loc("Schermo e audio di sistema")
  case .systemAudio:return loc("Audio di giochi e app web")
  case .inputMonitoring:return loc("Monitoraggio input")
  }}
  var explanation:String{switch self{
  case .wifiLocation:return loc("Mostra la rete attiva e i nomi delle reti vicine. Ready non richiede coordinate.")
  case .bluetooth:return loc("Collega e scollega controller, cuffie, tastiere e mouse dal pannello Bluetooth. Ready cerca i dispositivi solo con il pannello aperto.")
  case .localNetwork:return loc("Partite LAN e dispositivi sulla rete. La verifica non invia dati.")
  case .microphone:return loc("Chat vocale e funzioni audio dei giochi. La richiesta non apre il microfono.")
  case .camera:return loc("Funzioni fotocamera dei giochi. La richiesta non apre la fotocamera.")
  case .documents:return loc("Configurazioni e salvataggi. Viene aperta solo la cartella, senza leggerne i file.")
  case .accessibility:return loc("Funzioni di controllo che lo richiedono. Il consenso si completa nelle impostazioni di macOS.")
  case .screenCapture:return loc("Funzioni di acquisizione che lo richiedono. La richiesta non avvia una registrazione.")
  case .systemAudio:return loc("Suono dei giochi e delle app web nelle registrazioni di Ready. La richiesta non avvia una registrazione.")
  case .inputMonitoring:return loc("Ascolto degli eventi di input quando necessario. La richiesta non crea un monitor.")
  }}
}
enum ReadyPermissionState:String {
  case unknown,authorized,denied,restricted,waiting,unavailable
  var title:String{switch self{
  case .unknown:return loc("Da verificare")
  case .authorized:return loc("Autorizzato")
  case .denied:return loc("Negato · modificabile in macOS")
  case .restricted:return loc("Limitato da macOS")
  case .waiting:return loc("Da completare nel dialogo o nelle impostazioni di macOS")
  case .unavailable:return loc("Non verificabile ora")
  }}
}
@MainActor protocol ReadyPermissionBackend:AnyObject {
  var changed:(()->Void)?{get set}
  var requiredPermissions: [ReadyPermission] { get }
  var locationServicesOff: Bool { get }
  /// Resources without a passive preflight API. Probe only during a check,
  /// never while laying out the UI or polling the other permission states.
  var resourcesToCheck: [ReadyPermission] { get }
  func state(_ permission:ReadyPermission)->ReadyPermissionState
  func request(_ permission:ReadyPermission,completion:@escaping(ReadyPermissionState)->Void)
  func openSettings(_ permission:ReadyPermission)
}
extension ReadyPermissionBackend {
  var locationServicesOff: Bool { false }
  var requiredPermissions: [ReadyPermission] { ReadyPermission.startup }
  var resourcesToCheck: [ReadyPermission] { [] }
  var startupRequirements: [ReadyPermission] {
    requiredPermissions.filter { ReadyPermission.startup.contains($0) }
  }
}

/// Only macOS can grant access. A completed onboarding is never evidence
/// that a particular permission is still granted.
@MainActor final class ReadyPermissionCoordinator {
  let backend:ReadyPermissionBackend
  var changed:(()->Void)?
  private(set)var states=[ReadyPermission:ReadyPermissionState]()
  private(set)var requesting:ReadyPermission?
  private(set)var awaiting:ReadyPermission?
  private(set)var sequenceActive=false
  private(set) var requiredPermissions: [ReadyPermission]
  var requirementsMet: Bool {
    requesting == nil && !sequenceActive && requiredPermissions.allSatisfy { states[$0] == .authorized }
  }
  var setupGuidance: String? {
    if states[.inputMonitoring] == .denied || states[.inputMonitoring] == .waiting {
      return loc("In Monitoraggio input, usa il pulsante + se Ready non è nell’elenco. Se richiesto, riapri Ready.")
    }
    if states[.localNetwork] == .waiting || states[.localNetwork] == .denied {
      return loc("In Privacy e sicurezza → Rete locale, abilita Ready. Al ritorno verificheremo di nuovo la connessione.")
    }
    return nil
  }

  // Only the explicit Privacy page displays the optional location row.
  var includeOptional = false
  private var pending=[ReadyPermission]()
  private var automatic = false
  private var nextPromptAt = 0.0
  private var generation=UUID()
  init(backend:ReadyPermissionBackend){
    self.backend=backend
    requiredPermissions = backend.startupRequirements
    backend.changed={[weak self]in self?.refresh()}
    refresh()
  }
  func refresh(){
    for permission in ReadyPermission.allCases {
      if permission == .wifiLocation && !includeOptional && awaiting != permission && requesting != permission { continue }
      let value=backend.state(permission)
      // Preserve a pending dialog only while the API still reports unknown.
      if states[permission] != .waiting || value != .unknown { states[permission] = value }
    }
    if let awaiting,states[awaiting] == .authorized || states[awaiting] == .denied || states[awaiting] == .restricted{self.awaiting=nil;if sequenceActive && !automatic {advance();return}}
    changed?()
  }
  /// Both first run and later starts revalidate resource-backed grants,
  /// including after a trip to System Settings. Ignore late replies if a
  /// new flow replaces this one.
  func checkRequirements(completion: @escaping (Bool) -> Void) {
    guard requesting == nil, !sequenceActive else { completion(false); return }
    generation = UUID()
    let token = generation
    requiredPermissions = backend.startupRequirements
    let checks = backend.resourcesToCheck.filter { requiredPermissions.contains($0) }
    func next(_ remaining: ArraySlice<ReadyPermission>) {
      guard generation == token else { return }
      guard let permission = remaining.first else {
        requesting = nil
        refresh()
        if generation == token { completion(requirementsMet) }
        return
      }
      requesting = permission
      changed?()
      backend.request(permission) { [weak self] value in
        guard let self, self.generation == token else { return }
        self.states[permission] = value
        next(remaining.dropFirst())
      }
    }
    next(checks[...])
  }

  /// A completed NWConnection is a snapshot. Recheck on foreground and
  /// while a blocked LAN row is visible, without reopening other prompts.
  func recheckNetwork() {
    guard !sequenceActive, requesting == nil, backend.resourcesToCheck.contains(.localNetwork),
          backend.requiredPermissions.contains(.localNetwork) else { return }
    generation = UUID()
    request(.localNetwork)
  }

  func resolve(_ permission: ReadyPermission) {
    guard requesting == nil else { return }
    if sequenceActive {
      if automatic && awaiting == permission { backend.openSettings(permission) }
      return
    }
    switch states[permission] ?? .unknown {
    case .authorized: refresh()
    case .denied, .waiting, .restricted: backend.openSettings(permission)
    case .unknown, .unavailable: requestOne(permission)
    }
  }

  /// Documents and LAN were already verified by checkRequirements. Ask
  /// for callback-based grants before the three System Settings prompts.
  /// Only the foreground onboarding timer may start the next dialog.
  func queueStartupPrompts() {
    guard !sequenceActive, requesting == nil else { return }
    let order: [ReadyPermission] = [.microphone,.camera,.bluetooth,.systemAudio,
                                    .screenCapture,.inputMonitoring,.accessibility]
    pending = order.filter { requiredPermissions.contains($0) && states[$0] == .unknown }
    guard !pending.isEmpty else { return }
    generation = UUID()
    awaiting = nil
    automatic = true
    sequenceActive = true
    nextPromptAt = 0
    changed?()
  }

  func presentNextStartupPrompt(foreground: Bool, now: TimeInterval) {
    guard automatic, sequenceActive, requesting == nil, foreground, now >= nextPromptAt else { return }
    if let awaiting {
      // Core Bluetooth notifies us when a choice is made.
      // The privacy panes have no completion callback on a refusal. Leave
      // their rows unresolved and actionable once Ready has focus again.
      guard [.accessibility,.screenCapture,.inputMonitoring].contains(awaiting) else { return }
      self.awaiting = nil
    }
    nextPromptAt = now + 1.5
    advance()
  }

  func startSequence(){
    guard requesting==nil,!sequenceActive else{return}
    generation=UUID();awaiting=nil;sequenceActive=true;pending=backend.startupRequirements
    refresh();advance()
  }
  func requestOne(_ permission:ReadyPermission){
    guard requesting==nil,!sequenceActive else{return}
    let state = backend.state(permission)
    guard state != .authorized, state != .restricted, state != .denied, awaiting != permission else {
      refresh()
      return
    }
    generation=UUID();awaiting=nil;request(permission)
  }
  func skipWaiting(){guard awaiting != nil else{return};awaiting=nil;if sequenceActive && !automatic {advance()}else{changed?()}}
  func cancel(){generation=UUID();automatic=false;pending=[];sequenceActive=false;awaiting=nil;requesting=nil;changed?()}
  private func advance(){
    guard requesting==nil,awaiting==nil else{return}
    while !pending.isEmpty{
      let permission=pending.removeFirst(),state=backend.state(permission);states[permission]=state
      // A prior denial is not a reason to open Settings repeatedly at startup.
      if state == .authorized || state == .denied || state == .restricted || state == .unavailable{continue}
      request(permission);return
    }
    automatic=false;sequenceActive=false;changed?()
  }
  private func request(_ permission:ReadyPermission){
    let token=generation;requesting=permission;changed?()
    backend.request(permission){[weak self]value in
      guard let self,self.generation==token,self.requesting==permission else{return}
      self.requesting=nil;self.states[permission]=value
      if value == .waiting{self.awaiting=permission;self.changed?()}
      else if self.sequenceActive && !self.automatic {self.advance()}
      else{self.changed?()}
    }
  }
}

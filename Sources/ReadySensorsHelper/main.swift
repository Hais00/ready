// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import CoreWLAN
import SystemConfiguration
import ReadySystemSensors

/// Ready's sensors helper. As a launchd daemon it samples once a second while
/// Ready asks for readings and stops after half a minute without requests.
/// `--dump [seconds]` prints readings as JSON (for checking a Mac's sensors).

final class Sampler:@unchecked Sendable {
  private let queue=DispatchQueue(label:"app.ready.sensors.sampler",qos:.utility)
  private var sampler:SystemSensorSampler?
  private var latest=Data()
  private var timer:DispatchSourceTimer?
  private var lastRequest=Date.distantPast

  func latestReading(reply:@escaping(Data?)->Void) {
    queue.async{[self] in
      lastRequest=Date()
      if timer==nil{start()}
      reply(latest.isEmpty ? nil:latest)
    }
  }
  private func start() {
    if sampler==nil{sampler=SystemSensorSampler()}
    _=sampler?.sample()
    let timer=DispatchSource.makeTimerSource(queue:queue)
    timer.schedule(deadline:.now()+1,repeating:1,leeway:.milliseconds(50))
    timer.setEventHandler{[self] in
      if Date().timeIntervalSince(lastRequest)>30{self.timer?.cancel();self.timer=nil;return}
      guard var reading=sampler?.sample() else{return}
      reading.source="helper"
      latest=(try? JSONEncoder().encode(reading)) ?? Data()
    }
    self.timer=timer;timer.resume()
  }
}

final class Service:NSObject,NSXPCListenerDelegate {
  let sampler=Sampler()
  let pads=PadCaptures()
  let requirement:String?
  init(team:String?) {
    requirement=team.map{ReadySensorsHelperService.clientRequirement(team:$0)}
  }
  func listener(_ listener:NSXPCListener,shouldAcceptNewConnection connection:NSXPCConnection)->Bool {
    // Without a team signature there is no way to tell Ready from anything else.
    guard let requirement else{return false}
    connection.setCodeSigningRequirement(requirement)
    // One session per connection: the pads it captured are let go when it goes away
    // (Ready quit or crashed).
    let pads=pads,id=pads.connect()
    let session=Session(service:self,id:id)
    connection.invalidationHandler={pads.disconnected(id)}
    connection.interruptionHandler={pads.disconnected(id)}
    connection.exportedInterface=NSXPCInterface(with:ReadySensorsHelperProtocol.self)
    connection.exportedObject=session
    connection.resume()
    return true
  }
  private let commands = DispatchQueue(label: "app.ready.sensors.controls", qos: .userInitiated)

  // Recheck the console user after queueing as a fast user switch can happen mid-request.
  static func active(_ uid: uid_t) -> Bool {
    var console: uid_t = 0
    return uid != 0 && SCDynamicStoreCopyConsoleUser(nil, &console, nil) != nil && uid == console
  }

  func control(_ request: Data, reply: @escaping (Data?, String?) -> Void) {
    guard let uid = NSXPCConnection.current()?.effectiveUserIdentifier, request.count <= 4096,
      let command = try? JSONDecoder().decode(ReadySystemCommand.self, from: request)
      else { reply(nil, ReadyControlError.invalid.rawValue); return }
    commands.async {
      guard Self.active(uid) else { reply(nil, ReadyControlError.restricted.rawValue); return }
      do {
        let state = try ReadySystemControls.perform(command)
        reply(try state.map { try JSONEncoder().encode($0) }, nil)
      } catch {
        reply(nil, (error as? ReadyControlError ?? .unavailable).rawValue)
      }
    }
  }

  func join(_ network: CWNetwork, password: String?, reply: @escaping (String?) -> Void) {
    guard let uid = NSXPCConnection.current()?.effectiveUserIdentifier,
      (password?.utf8.count ?? 0) <= 64 else { reply(ReadyControlError.invalid.rawValue); return }
    commands.async {
      guard Self.active(uid) else { reply(ReadyControlError.restricted.rawValue); return }
      do {
        try ReadySystemControls.associate(network, password: password)
        reply(nil)
      } catch {
        reply((error as? ReadyControlError ?? .unavailable).rawValue)
      }
    }
  }
}

/// The exported object of one connection.
final class Session:NSObject,ReadySensorsHelperProtocol {
  let service:Service
  let id:UInt64
  init(service:Service,id:UInt64){self.service=service;self.id=id}

  func readSensors(reply:@escaping(Data?)->Void){service.sampler.latestReading(reply:reply)}
  func version(reply:@escaping(String)->Void){reply(ReadySensorsHelperService.version)}
  func control(_ request:Data,reply:@escaping(Data?,String?)->Void){service.control(request,reply:reply)}
  func join(_ network:CWNetwork,password:String?,reply:@escaping(String?)->Void){service.join(network,password:password,reply:reply)}

  func capturePad(_ locationID:UInt32,reply:@escaping(FileHandle?,FileHandle?,FileHandle?,String?)->Void) {
    guard let uid=NSXPCConnection.current()?.effectiveUserIdentifier else{reply(nil,nil,nil,"no connection");return}
    service.pads.capture(locationID,owner:id,uid:uid,reply:reply)
  }
  func releasePad(_ locationID:UInt32,reply:@escaping(String?)->Void) {
    service.pads.release(locationID,owner:id,reply:reply)
  }
  func padControl(_ locationID:UInt32,request:Data,reply:@escaping(Data?,String?)->Void) {
    service.pads.control(locationID,owner:id,request:request,reply:reply)
  }
}

/// Which connection holds which pad: one pad, one connection.
final class PadCaptures:@unchecked Sendable {
  private let queue=DispatchQueue(label:"app.ready.sensors.pads",qos:.userInitiated)
  private var connections=Set<UInt64>()
  private var lastConnection:UInt64=0
  private var captures:[UInt32:(owner:UInt64,capture:AnyObject)]=[:]
  private static let maxPerConnection=8

  /// A new connection's id (never reused).
  func connect()->UInt64 {
    queue.sync{
      lastConnection+=1
      connections.insert(lastConnection)
      return lastConnection
    }
  }

  func disconnected(_ owner:UInt64) {
    queue.async{[self] in
      guard connections.remove(owner) != nil else{return}
      guard #available(macOS 15,*) else{return}
      for (_,entry) in captures where entry.owner==owner {(entry.capture as? PadCapture)?.release()}
    }
  }

  func capture(_ location:UInt32,owner:UInt64,uid:uid_t,reply:@escaping(FileHandle?,FileHandle?,FileHandle?,String?)->Void) {
    queue.async{[self] in
      guard #available(macOS 15,*) else{reply(nil,nil,nil,"needs macOS 15");return}
      guard Service.active(uid) else{reply(nil,nil,nil,ReadyControlError.restricted.rawValue);return}
      guard connections.contains(owner) else{reply(nil,nil,nil,"connection closed");return}
      if let entry=captures[location] {
        reply(nil,nil,nil,entry.owner==owner ? "already captured":"captured by another connection");return
      }
      guard captures.values.filter({$0.owner==owner}).count<Self.maxPerConnection else{reply(nil,nil,nil,"too many pads");return}
      do {
        let (capture,handles)=try PadCapture.open(locationID:location){[weak self] capture in
          self?.queue.async{
            if let entry=self?.captures[capture.locationID],entry.capture===capture{self?.captures[capture.locationID]=nil}
          }
        }
        captures[location]=(owner,capture)
        reply(FileHandle(fileDescriptor:handles.memory,closeOnDealloc:true),
          FileHandle(fileDescriptor:handles.readyWakes,closeOnDealloc:true),
          FileHandle(fileDescriptor:handles.helperWakes,closeOnDealloc:true),nil)
      } catch {
        reply(nil,nil,nil,"\(error)")
      }
    }
  }

  func release(_ location:UInt32,owner:UInt64,reply:@escaping(String?)->Void) {
    queue.async{[self] in
      guard #available(macOS 15,*) else{reply("needs macOS 15");return}
      guard let entry=captures[location],entry.owner==owner,let capture=entry.capture as? PadCapture
      else{reply("not captured");return}
      capture.release()
      reply(nil)
    }
  }

  func control(_ location:UInt32,owner:UInt64,request:Data,reply:@escaping(Data?,String?)->Void) {
    guard request.count<=8+PadControlRequest.maxLength else{reply(nil,"control request size \(request.count)");return}
    queue.async{[self] in
      guard #available(macOS 15,*) else{reply(nil,"needs macOS 15");return}
      guard let entry=captures[location],entry.owner==owner,let capture=entry.capture as? PadCapture
      else{reply(nil,"not captured");return}
      capture.controlTransfer(request,reply:reply)
    }
  }

  /// Helper exit: every pad back to macOS before the process goes.
  func releaseEverything() {
    let all=queue.sync{captures.values.map(\.capture)}
    guard #available(macOS 15,*) else{return}
    for capture in all {(capture as? PadCapture)?.releaseAndWait()}
  }
}

let arguments=CommandLine.arguments
if arguments.count>=2,arguments[1]=="--dump" {
  let seconds=arguments.count>=3 ? max(1,Int(arguments[2]) ?? 3):3
  let sampler=SystemSensorSampler()
  _=sampler.sample()
  let encoder=JSONEncoder();encoder.outputFormatting=[.prettyPrinted,.sortedKeys]
  for _ in 0..<seconds {
    Thread.sleep(forTimeInterval:1)
    let reading=sampler.sample()
    FileHandle.standardOutput.write((try? encoder.encode(reading)) ?? Data())
    FileHandle.standardOutput.write(Data("\n".utf8))
  }
  FileHandle.standardOutput.write((try? encoder.encode(sampler.rawChannels)) ?? Data())
  exit(0)
}

// A pad's wake pipe can lose its reader at any time (F_SETNOSIGPIPE too).
signal(SIGPIPE,SIG_IGN)
let service=Service(team:ReadySensorsHelperService.ownTeamIdentifier())
// launchd stops the helper with SIGTERM: give captured pads back first.
signal(SIGTERM,SIG_IGN)
let terminate=DispatchSource.makeSignalSource(signal:SIGTERM,queue:.main)
terminate.setEventHandler{
  service.pads.releaseEverything()
  exit(0)
}
terminate.resume()
let listener=NSXPCListener(machServiceName:ReadySensorsHelperService.machServiceName)
listener.delegate=service
listener.resume()
dispatchMain()

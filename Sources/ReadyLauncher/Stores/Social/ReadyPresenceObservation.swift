// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import CoreFoundation

/// Bounded read-only samples after account/playing-session changes. Never
/// publishes activity, changes visibility, or polls the game/rendering loop.
@MainActor final class ReadyPresenceObservation {
  typealias Event = [String:Any]
  typealias Request = (@escaping (Event)->Void)->String
  private struct Context:Equatable {
    let account:String, generation:UUID, online:Bool, persona:String
    let blocked:Bool?, app:UInt32?
  }
  private let request:Request, cancel:(String)->Void, record:(Event)->Void
  private let delays:[TimeInterval]
  private var context:Context?, revision=0
  private var scheduled=[DispatchWorkItem](), pending=[Int:String](), observations=[Event]()
  init(delays:[TimeInterval]=[0,3,10],request:@escaping Request,cancel:@escaping(String)->Void,record:@escaping(Event)->Void) {
    self.delays=Array(delays.prefix(3));self.request=request;self.cancel=cancel;self.record=record
  }
  func observe(account:String,generation:UUID,online:Bool,persona:String,blocked:Bool?,app:UInt32?) {
    let next=Context(account:account,generation:generation,online:online,persona:persona,blocked:blocked,app:app)
    guard context != next else{return}
    let accountChanged=context?.account != account || context?.generation != generation
    stop();context=next
    if accountChanged{observations.removeAll()}
    guard online,UInt64(account) != nil else {publish(current:false);return}
    let epoch=revision
    for (sample,delay) in delays.enumerated() {
      let work=DispatchWorkItem{[weak self]in
        guard let self,self.revision==epoch else{return}
        self.sample(sample,epoch:epoch)
      }
      scheduled.append(work);DispatchQueue.main.asyncAfter(deadline:.now()+max(0,delay),execute:work)
    }
  }
  func stop() {
    revision+=1
    scheduled.forEach{$0.cancel()};scheduled.removeAll()
    let ids=Array(pending.values);pending.removeAll();ids.forEach(cancel)
  }
  private func sample(_ sample:Int,epoch:Int) {
    guard let context else{return}
    var completedSynchronously=false
    let id=request{[weak self]event in
      completedSynchronously=true
      guard let self,self.revision==epoch else{return}
      self.pending.removeValue(forKey:sample)
      var value:Event=["sample":sample,"observedAt":Date().timeIntervalSince1970,
        "ownershipKnown":context.blocked != nil,"playingBlocked":context.blocked as Any? ?? NSNull(),
        "playingAppID":context.app as Any? ?? NSNull()]
      if event["type"] as? String == "result" {
        value["querySucceeded"]=true
        for key in ["privateDataAvailable","gameIsPrivate","gameNamePresent","richPresencePresent"] {
          if let number=event[key] as? NSNumber,CFGetTypeID(number)==CFBooleanGetTypeID(){value[key]=number.boolValue}
        }
        for key in ["personaState","personaStateFlags","gameOSType"] {
          if let number=event[key] as? NSNumber,CFGetTypeID(number) != CFBooleanGetTypeID(),Int64(number.stringValue) != nil{value[key]=number}
        }
        if let game=event["gameID"] as? String,UInt64(game) != nil{value["gameID"]=game}
      } else {
        value["querySucceeded"]=false
        let code=event["code"] as? String ?? "unknown"
        value["error"]=["presence_unavailable","presence_account_mismatch","not_online","service_unavailable","timeout","cancelled"].contains(code) ? code:"unavailable"
      }
      self.observations.append(value)
      if self.observations.count>12{self.observations.removeFirst(self.observations.count-12)}
      self.publish(current:true)
    }
    if !completedSynchronously{pending[sample]=id}
  }
  private func publish(current:Bool) {
    record(["schema":1,"source":"Steam Player.GetPlayerLinkDetails (self)","readOnly":true,
      "current":current,"friendsVisibilityVerified":false,"containsAccountIDs":false,"containsMessageContent":false,
      "observations":current ? observations:[]])
  }
}

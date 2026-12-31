// SPDX-License-Identifier: GPL-3.0-only
import Foundation

/// A bounded public-title lookup over the existing authenticated service.
/// Cancellation releases both the continuation and its exact request slot.
@MainActor final class ReadySocialTitleRequest {
  private weak var network: (any ReadySteamSessionHandling)?
  private var continuation:CheckedContinuation<String?,Never>?
  private var requestID:String?,finished=false
  init(network: any ReadySteamSessionHandling){self.network=network}
  static func load(app:UInt32,network: any ReadySteamSessionHandling)async->String?{
    let query=ReadySocialTitleRequest(network:network)
    return await withTaskCancellationHandler(operation:{
      await withCheckedContinuation{query.start(app:app,continuation:$0)}
    },onCancel:{Task{@MainActor in query.finish(nil,cancel:true)}})
  }
  private func start(app:UInt32,continuation:CheckedContinuation<String?,Never>){
    guard !finished,app>0,let network,network.state.online else{continuation.resume(returning:nil);return}
    self.continuation=continuation
    let generation=network.generation,account=network.state.steamID
    let id=network.request("catalog_metadata",options:["gameID":String(app),"language":"italian","refresh":false]){[weak self,weak network]event in
      guard let self,["result","error"].contains(event["type"]as?String ?? "")else{return}
      var title:String?
      if let network,network.state.online,network.generation==generation,network.state.steamID==account,
        event["type"]as?String=="result",String(describing:event["appID"] ?? "")==String(app),
        let metadata=event["metadata"]as?[String:Any],let value=metadata["title"]as?String{
        let clean=String(value.unicodeScalars.filter{!CharacterSet.controlCharacters.contains($0)}).trimmingCharacters(in:.whitespacesAndNewlines)
        if !clean.isEmpty,clean.count<=256{title=clean}
      }
      self.finish(title,cancel:false)
    }
    if !finished{requestID=id}else{network.cancel(id)}
    DispatchQueue.main.asyncAfter(deadline:.now()+20){[weak self]in self?.finish(nil,cancel:true)}
  }
  private func finish(_ value:String?,cancel:Bool){
    guard !finished else{return};finished=true
    let id=requestID;requestID=nil
    let callback=continuation;continuation=nil;callback?.resume(returning:value)
    if cancel,let id{network?.cancel(id)}
  }
}

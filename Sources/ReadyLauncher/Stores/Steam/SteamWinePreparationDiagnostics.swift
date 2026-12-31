// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import CoreFoundation
import Darwin

/// Sparse preparation facts only. Never serialize the worker's whole event,
/// credentials, identities, paths, callback payloads or arbitrary error strings.
@MainActor final class SteamWinePreparationDiagnostics {
  private let output:FileHandle
  private let started=ProcessInfo.processInfo.systemUptime
  private static let stages:Set<String>=["token_dispatch_entered","owned_credential_buffers_released",
    "authentication_result","native_host_authenticated","native_host_lifetime_end","native_host_health",
    "preparation_deadline","cached_login_selection","worker_setup_failure","worker_starting",
    "message_loop_initialized","native_factory_entered","preload","credential","supervisor_exit","logon_instance_policy","sdk_peer_result"]
  private static let booleans:Set<String>=["authenticationAttempted","cleared","nativeLoggedOn",
    "identityMatchesExpected","identityReturnGuards","publicAppSubscribed","internalAppSubscribed",
    "candidateReady","callbackGuards","ownershipRequested","ownershipDispatched","ownershipReceived",
    "appInfoRequested","appInfoDispatched","appInfoAvailable","authenticated","ownershipTicketReceived",
    "cachedCredentialsAvailable","cachedAccountSelected","credentialSettersCalled","candidateOnly","availableAndSelected","cachedSelected","accepted","freshCredentialRevision","distinctLogonInstance","parentClosed","reconnecting","initialized","providerMatches","loggedOn","publicAppSubscribed","appMatches","factoryConnected","pipeClosed","running"]
  private static let integers:Set<String>=["connectionResult","dispatchResult","ownershipResult",
    "callbackCount","callbackFreeCount","pumpMilliseconds","engineFrames","exitCode","signal","disconnectResult","lifetimeStopReasonCode","attempt","initResult"]
  init?(root:URL){
    let logs=root.appendingPathComponent("Logs")
    guard (try?FileManager.default.createDirectory(at:logs,withIntermediateDirectories:true,
      attributes:[.posixPermissions:0o700])) != nil else{return nil}
    let path=logs.appendingPathComponent("steam-wine-preparation-"+UUID().uuidString+".jsonl")
    let fd=open(path.path,O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0o600)
    guard fd>=0 else{return nil}
    output=FileHandle(fileDescriptor:fd,closeOnDealloc:true)
  }
  static func sanitized(_ event:[String:Any],elapsed:Double)->[String:Any]?{
    guard let stage=event["stage"]as?String,stages.contains(stage),elapsed.isFinite,elapsed>=0 else{return nil}
    var result:[String:Any]=["schema":1,"stage":stage,"elapsedMilliseconds":Int(min(elapsed*1000,86_400_000))]
    for key in booleans {
      guard let value=event[key]as?NSNumber,CFGetTypeID(value)==CFBooleanGetTypeID() else{continue}
      result[key]=value.boolValue
    }
    for key in integers {
      guard let value=event[key]as?NSNumber,CFGetTypeID(value) != CFBooleanGetTypeID(),
        value.doubleValue.isFinite,value.doubleValue.rounded()==value.doubleValue,
        value.doubleValue>=(-1),value.doubleValue<=600_000 else{continue}
      result[key]=value.intValue
    }
    for (key,allowed) in ["phase":Set(["boundary","lifeline","status","credential","apartment","factory","native_action","peer_input","private_registry","sdk_load","sdk_initialize","sdk_accessors"]),
      "errorKind":Set(["io","abi","com","unsupported","other"])] {
      if let value=event[key]as?String,allowed.contains(value){result[key]=value}
    }
    if let value=event["nativeCode"]as?NSNumber,CFGetTypeID(value) != CFBooleanGetTypeID(),
      value.doubleValue.isFinite,value.doubleValue.rounded()==value.doubleValue,
      value.doubleValue>=Double(Int32.min),value.doubleValue<=Double(Int32.max){result["nativeCode"]=value.int64Value}
    return result
  }
  func record(_ event:[String:Any]){
    guard let facts=Self.sanitized(event,elapsed:ProcessInfo.processInfo.systemUptime-started),
      var bytes=try?JSONSerialization.data(withJSONObject:facts,options:[.sortedKeys]) else{return}
    bytes.append(10);try?output.write(contentsOf:bytes)
  }
}

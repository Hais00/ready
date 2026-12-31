// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import CryptoKit
import Darwin
import LauncherCore

/// Achievement metadata only. No images, views, account identifiers or credentials
/// are retained on disk; account identity participates only in the hashed key.
actor ReadyAchievementCache {
  // ReadyAchievement currently contains immutable value fields only.
  struct Snapshot:Codable,@unchecked Sendable {
    let items:[ReadyAchievement]
    let total:Int,unlocked:Int
    let schemaHash:UInt32,schemaVersion:Int
    let personalStateComplete:Bool,hasMore:Bool
    /// Counts all loaded schema entries, including hidden achievements.
    let loadedCount:Int
    let fetchedAt:Date
  }
  private struct Envelope:Codable {
    let version:Int,keyHash:String,app:UInt32,language:String
    let savedAt:Date,payloadSHA256:String,payload:Data
  }
  private struct Key {let hash:String,app:UInt32,language:String;var name:String{hash+".snapshot"}}
  private let directory:URL,now:@Sendable()->Date,maximumAge:TimeInterval
  private static let maximumFileBytes=2*1024*1024,maximumEntries=128,maximumDirectoryBytes=16*1024*1024

  init(directory:URL,now:@escaping @Sendable()->Date={Date()},maximumAge:TimeInterval=30*24*60*60) {
    self.directory=directory;self.now=now
    self.maximumAge=maximumAge.isFinite && maximumAge>0 && maximumAge<=90*24*60*60 ? maximumAge:30*24*60*60
  }
  func load(profile:UUID,account:String,app:UInt32,language:String)->Snapshot? {
    guard let key=Self.key(profile:profile,account:account,app:app,language:language),let fd=openDirectory()else{return nil}
    defer{close(fd)}
    guard let bytes=Self.read(key.name,directory:fd),let envelope=try?JSONDecoder().decode(Envelope.self,from:bytes),
      envelope.version==1,envelope.keyHash==key.hash,envelope.app==key.app,envelope.language==key.language,
      envelope.payload.count<=Self.maximumFileBytes,Self.hash(envelope.payload)==envelope.payloadSHA256,
      let snapshot=try?JSONDecoder().decode(Snapshot.self,from:envelope.payload)else{return nil}
    let date=now()
    guard Self.validDate(envelope.savedAt,now:date,maximumAge:maximumAge),
      envelope.savedAt>=snapshot.fetchedAt,Self.valid(snapshot,now:date,maximumAge:maximumAge)else{return nil}
    return snapshot
  }
  @discardableResult func save(_ snapshot:Snapshot,profile:UUID,account:String,app:UInt32,language:String)->Bool {
    let date=now()
    guard let key=Self.key(profile:profile,account:account,app:app,language:language),
      Self.valid(snapshot,now:date,maximumAge:maximumAge),let fd=openDirectory()else{return false}
    defer{close(fd)}
    let encoder=JSONEncoder();encoder.outputFormatting=[.sortedKeys]
    guard let payload=try?encoder.encode(snapshot),payload.count<=Self.maximumFileBytes,
      let bytes=try?encoder.encode(Envelope(version:1,keyHash:key.hash,app:app,language:key.language,savedAt:date,payloadSHA256:Self.hash(payload),payload:payload)),
      bytes.count<=Self.maximumFileBytes,Self.directoryMatches(fd,url:directory)else{return false}
    do {try AtomicFile.writePrivate(bytes,to:directory.appendingPathComponent(key.name))}catch{return false}
    Self.trim(directory:fd,url:directory)
    return true
  }
  private static func key(profile:UUID,account:String,app:UInt32,language:String)->Key? {
    guard app>0,app<UInt32.max,!account.isEmpty,account.utf8.count<=64,
      account.utf8.allSatisfy({(48...57).contains($0)||(65...90).contains($0)||(97...122).contains($0)||$0==45||$0==95}),
      !language.isEmpty,language.utf8.count<=32,language.utf8.allSatisfy({(65...90).contains($0)||(97...122).contains($0)||(48...57).contains($0)||$0==45||$0==95})else{return nil}
    let language=language.lowercased()
    let material="ready-achievements-v1\u{0}"+profile.uuidString.lowercased()+"\u{0}"+account+"\u{0}"+String(app)+"\u{0}"+language
    return Key(hash:hash(Data(material.utf8)),app:app,language:language)
  }
  private static func hash(_ bytes:Data)->String {SHA256.hash(data:bytes).map{String(format:"%02x",$0)}.joined()}
  private static func validDate(_ date:Date,now:Date,maximumAge:TimeInterval)->Bool {
    let value=date.timeIntervalSince1970,current=now.timeIntervalSince1970
    return value.isFinite && current.isFinite && value>0 && value<=current && current-value<=maximumAge
  }
  private static func valid(_ snapshot:Snapshot,now:Date,maximumAge:TimeInterval)->Bool {
    guard validDate(snapshot.fetchedAt,now:now,maximumAge:maximumAge),snapshot.total>=0,snapshot.total<=20000,
      snapshot.unlocked>=0,snapshot.unlocked<=snapshot.total,snapshot.schemaVersion>=0,snapshot.schemaVersion<=Int(Int32.max),
      snapshot.loadedCount==snapshot.items.count,snapshot.loadedCount<=snapshot.total,
      snapshot.hasMore==(snapshot.loadedCount<snapshot.total),!snapshot.hasMore || snapshot.loadedCount>0,
      Set(snapshot.items.map(\.key)).count==snapshot.items.count else{return false}
    return snapshot.items.allSatisfy{item in
      item.internalName.utf8.count<=1024 && item.name.utf8.count<=1024 && item.description.utf8.count<=4096 &&
      (item.icon?.utf8.count ?? 0)<=2048 && (item.lockedIcon?.utf8.count ?? 0)<=2048 &&
      (item.progress.map{$0.isFinite && (0...1).contains($0)} ?? true) &&
      (!item.unlocked || item.stateKnown) && (item.unlockedAt==nil || item.unlocked) &&
      (item.unlockedAt.map{Double($0)<=now.timeIntervalSince1970} ?? true) &&
      (!item.hidden || item.unlocked || item.description.isEmpty)
    }
  }
  private func openDirectory()->Int32? {
    guard directory.isFileURL,directory.path.hasPrefix("/"),directory.path != "/",directory.standardizedFileURL==directory,
      directory.resolvingSymlinksInPath()==directory else{return nil}
    do{try FileManager.default.createDirectory(at:directory,withIntermediateDirectories:true,attributes:[.posixPermissions:0o700])}catch{return nil}
    // Walk every component without following symbolic links, including parents.
    var fd=open("/",O_RDONLY|O_DIRECTORY|O_CLOEXEC);guard fd>=0 else{return nil}
    for component in directory.path.split(separator:"/") {
      let child=openat(fd,String(component),O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);close(fd)
      guard child>=0 else{return nil};fd=child
    }
    var info=stat()
    guard fstat(fd,&info)==0,info.st_mode&S_IFMT==S_IFDIR,info.st_uid==getuid(),info.st_mode&0o7777==0o700 else{close(fd);return nil}
    return fd
  }
  private static func directoryMatches(_ fd:Int32,url:URL)->Bool {
    var held=stat(),named=stat()
    return fstat(fd,&held)==0 && lstat(url.path,&named)==0 && named.st_mode&S_IFMT==S_IFDIR && held.st_dev==named.st_dev && held.st_ino==named.st_ino
  }
  private static func read(_ name:String,directory:Int32)->Data? {
    let fd=openat(directory,name,O_RDONLY|O_NOFOLLOW|O_CLOEXEC);guard fd>=0 else{return nil};defer{close(fd)}
    var before=stat(),after=stat()
    guard fstat(fd,&before)==0,before.st_mode&S_IFMT==S_IFREG,before.st_uid==getuid(),before.st_mode&0o7777==0o600,
      before.st_nlink==1,before.st_size>0,before.st_size<=maximumFileBytes else{return nil}
    var bytes=Data(count:Int(before.st_size)),offset=0
    bytes.withUnsafeMutableBytes{buffer in
      while offset<buffer.count{let n=Darwin.read(fd,buffer.baseAddress!.advanced(by:offset),buffer.count-offset);if n<0&&errno==EINTR{continue};if n<=0{break};offset+=n}
    }
    guard offset==bytes.count,fstat(fd,&after)==0,before.st_size==after.st_size,before.st_mtimespec.tv_sec==after.st_mtimespec.tv_sec,
      before.st_mtimespec.tv_nsec==after.st_mtimespec.tv_nsec,before.st_ctimespec.tv_sec==after.st_ctimespec.tv_sec,before.st_ctimespec.tv_nsec==after.st_ctimespec.tv_nsec else{return nil}
    return bytes
  }
  private static func trim(directory fd:Int32,url:URL) {
    let names=(try?FileManager.default.contentsOfDirectory(atPath:url.path)) ?? []
    let files=names.compactMap{name->(String,Int,TimeInterval)? in
      guard name.hasSuffix(".snapshot"),name.utf8.count==73,name.dropLast(9).utf8.allSatisfy({(48...57).contains($0)||(97...102).contains($0)})else{return nil}
      var info=stat();guard fstatat(fd,name,&info,AT_SYMLINK_NOFOLLOW)==0,info.st_mode&S_IFMT==S_IFREG,info.st_uid==getuid()else{return nil}
      return(name,Int(info.st_size),Double(info.st_mtimespec.tv_sec)+Double(info.st_mtimespec.tv_nsec)/1_000_000_000)
    }.sorted{$0.2>$1.2}
    var size=0
    for(index,file)in files.enumerated(){size+=file.1;if index>=maximumEntries||size>maximumDirectoryBytes{_=unlinkat(fd,file.0,0)}}
  }
}

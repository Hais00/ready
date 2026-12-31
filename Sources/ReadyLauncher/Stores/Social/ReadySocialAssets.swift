// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import Foundation
import ImageIO
import Darwin

/// Public presentation assets. Only visible-row lookups enqueue work.
@MainActor final class ReadySocialAssets {
  typealias TitleResolver = @MainActor (UInt32) async -> String?
  typealias AvatarLoader = @Sendable (URL) async throws -> Data
  var onChange:(() -> Void)?
  private let images=NSCache<NSString,NSImage>()
  private let resolver:TitleResolver
  private let avatarLoader:AvatarLoader
  private let transport:ReadySocialPublicTransport?
  private var disk:ReadySocialAssetDisk
  private var active=false,stopped=false,titlesLoaded=false,epoch=UUID()
  private var avatarQueue=[String](),titleQueue=[UInt32]()
  private var avatarTasks=[String:Task<Void,Never>](),titleTasks=[UInt32:Task<Void,Never>]()
  private var avatarInFlight=0,titleInFlight=0
  private var wantedAvatars=Set<String>(),wantedTitles=Set<UInt32>()
  private var titles=[UInt32:String](),avatarRetry=[String:Retry](),titleRetry=[UInt32:Retry]()
  private var loadingTitles:Task<Void,Never>?,notification:Task<Void,Never>?
  private struct Retry {let attempts:Int;let after:Date}
  nonisolated private static let maximumBytes=256*1024

  init(cacheDirectory:URL,titleResolver:@escaping TitleResolver,avatarLoader:AvatarLoader?=nil) {
    resolver=titleResolver;disk=ReadySocialAssetDisk(root:cacheDirectory)
    if let avatarLoader {self.avatarLoader=avatarLoader;transport=nil}
    else {let publicTransport=ReadySocialPublicTransport();transport=publicTransport;self.avatarLoader={try await publicTransport.load($0)}}
    images.countLimit=128;images.totalCostLimit=4*1024*1024
    loadTitles()
  }
  func setActive(_ value:Bool) {
    guard !stopped,active != value else{return}
    active=value
    if value {loadTitles();drain()} else {cancelWork();images.removeAllObjects()}
  }
  /// Account changes invalidate every pending completion and select a new public cache.
  func reset(cacheDirectory:URL?=nil) {
    guard !stopped else{return}
    cancelWork();images.removeAllObjects();titles.removeAll();avatarRetry.removeAll();titleRetry.removeAll()
    titlesLoaded=false
    if let cacheDirectory {disk=ReadySocialAssetDisk(root:cacheDirectory)}
    loadTitles();changed()
  }
  func stop() {
    guard !stopped else{return}
    active=false;stopped=true;cancelWork();images.removeAllObjects();titles.removeAll()
    avatarRetry.removeAll();titleRetry.removeAll();onChange=nil;transport?.stop()
  }
  func avatar(for friend:SteamFriendState)->NSImage? {
    guard active,!stopped,let hash=Self.avatarHash(friend.avatarHash) else{return nil}
    if let image=images.object(forKey:hash as NSString){return image}
    if wantedAvatars.count<256,!wantedAvatars.contains(hash),Self.canRetry(avatarRetry[hash]) {
      wantedAvatars.insert(hash);avatarQueue.append(hash);drain()
    }
    return nil
  }
  func title(for app:UInt32)->String? {
    guard app>0,app != UInt32.max,!stopped else{return nil}
    if let title=titles[app]{return title}
    if active,wantedTitles.count<256,!wantedTitles.contains(app),Self.canRetry(titleRetry[app]) {
      wantedTitles.insert(app);titleQueue.append(app);drain()
    }
    return nil
  }
  private func cancelWork() {
    epoch=UUID();avatarTasks.values.forEach{$0.cancel()};titleTasks.values.forEach{$0.cancel()}
    avatarTasks.removeAll();titleTasks.removeAll();avatarQueue.removeAll();titleQueue.removeAll()
    wantedAvatars.removeAll();wantedTitles.removeAll();loadingTitles?.cancel();loadingTitles=nil
    notification?.cancel();notification=nil
  }
  private func loadTitles() {
    guard !stopped,!titlesLoaded,loadingTitles==nil else{return}
    let generation=epoch,store=disk
    loadingTitles=Task{[weak self] in
      let cached=await store.readTitles()
      guard let self,!Task.isCancelled,self.epoch==generation,!self.stopped else{return}
      self.loadingTitles=nil;self.titlesLoaded=true
      for (app,title) in cached where self.titles[app]==nil {self.titles[app]=title}
      if !cached.isEmpty{self.changed()}
      self.drain()
    }
  }
  private func drain() {
    guard active,!stopped else{return}
    while avatarInFlight<4,!avatarQueue.isEmpty {
      let hash=avatarQueue.removeFirst(),generation=epoch,store=disk,loader=avatarLoader
      avatarInFlight+=1
      avatarTasks[hash]=Task{[weak self] in
        defer{self?.avatarSlotReleased()}
        var data=await store.readAvatar(hash)
        var fetched=false
        if data==nil,!Task.isCancelled {
          do {data=try await loader(Self.avatarURL(hash));fetched=true}catch{}
        }
        guard !Task.isCancelled,let data,data.count<=Self.maximumBytes else {
          self?.finishAvatar(hash,generation:generation,image:nil);return
        }
        let decoded=await Task.detached(priority:.utility){Self.decode(data)}.value
        guard let self,!Task.isCancelled,self.epoch==generation,self.active,!self.stopped else{return}
        if let decoded {
          let image=NSImage(cgImage:decoded.image,size:NSSize(width:decoded.image.width,height:decoded.image.height))
          self.finishAvatar(hash,generation:generation,image:image)
          if fetched {await store.writeAvatar(data,hash:hash)}
        }else {await store.removeAvatar(hash);self.finishAvatar(hash,generation:generation,image:nil)}
      }
    }
    while titlesLoaded,titleInFlight<2,!titleQueue.isEmpty {
      let app=titleQueue.removeFirst(),generation=epoch,resolve=resolver
      if titles[app] != nil {wantedTitles.remove(app);continue}
      titleInFlight+=1
      titleTasks[app]=Task{[weak self] in
        defer{self?.titleSlotReleased()}
        let result=await resolve(app)
        guard let self,!Task.isCancelled,self.epoch==generation,self.active,!self.stopped else{return}
        self.titleTasks.removeValue(forKey:app);self.wantedTitles.remove(app)
        if let title=Self.cleanTitle(result,app:app) {
          self.titles[app]=title;self.titleRetry.removeValue(forKey:app)
          if self.titles.count>256,let oldest=self.titles.keys.sorted().first(where:{$0 != app}){self.titles.removeValue(forKey:oldest)}
          let snapshot=self.titles,store=self.disk
          await store.writeTitles(snapshot)
          guard !Task.isCancelled,self.epoch==generation,self.active,!self.stopped else{return}
          self.changed()
        } else {self.titleRetry[app]=Self.failed(self.titleRetry[app]);if self.titleRetry.count>512{self.titleRetry.removeAll()}}
        self.drain()
      }
    }
  }
  private func avatarSlotReleased(){avatarInFlight=max(0,avatarInFlight-1);drain()}
  private func titleSlotReleased(){titleInFlight=max(0,titleInFlight-1);drain()}
  private func finishAvatar(_ hash:String,generation:UUID,image:NSImage?) {
    guard epoch==generation,active,!stopped else{return}
    avatarTasks.removeValue(forKey:hash);wantedAvatars.remove(hash)
    if let image {
      images.setObject(image,forKey:hash as NSString,cost:Int(image.size.width*image.size.height)*4)
      avatarRetry.removeValue(forKey:hash);changed()
    }else {avatarRetry[hash]=Self.failed(avatarRetry[hash])}
    if avatarRetry.count>512{avatarRetry.removeAll()}
    drain()
  }
  private func changed() {
    guard !stopped,notification==nil else{return}
    notification=Task{[weak self] in
      try? await Task.sleep(nanoseconds:30_000_000)
      guard !Task.isCancelled,let self,!self.stopped else{return}
      self.notification=nil
      if self.active{self.onChange?()}
    }
  }
  private static func canRetry(_ retry:Retry?)->Bool {retry.map{$0.after<=Date()} ?? true}
  private static func failed(_ retry:Retry?)->Retry {
    let attempts=min(6,(retry?.attempts ?? 0)+1)
    return Retry(attempts:attempts,after:Date().addingTimeInterval(min(300,5*pow(2,Double(attempts-1)))))
  }
  nonisolated static func avatarHash(_ raw:String?)->String? {
    guard let hash=raw?.lowercased(),hash.utf8.count==40,hash.utf8.allSatisfy({(48...57).contains($0)||(97...102).contains($0)}),hash.contains(where:{$0 != "0"}) else{return nil}
    return hash
  }
  nonisolated private static func avatarURL(_ hash:String)->URL {URL(string:"https://avatars.steamstatic.com/"+hash+"_medium.jpg")!}
  nonisolated static func cleanTitle(_ raw:String?,app:UInt32)->String? {
    guard let raw,raw.utf8.count<=1024 else{return nil}
    let text=raw.unicodeScalars.filter{!CharacterSet.controlCharacters.contains($0)}.map(String.init).joined()
      .split(whereSeparator:{$0.isWhitespace}).joined(separator:" ")
    guard !text.isEmpty,text.count<=192,text.unicodeScalars.contains(where:CharacterSet.alphanumerics.contains) else{return nil}
    let compact=text.lowercased().filter{$0.isLetter||$0.isNumber}
    guard ![String(app),"app"+String(app),"appid"+String(app),"steam"+String(app),"steamapp"+String(app),"steamappid"+String(app),"game"+String(app),"gameid"+String(app)].contains(compact) else{return nil}
    return text
  }
  private struct Decoded:@unchecked Sendable {let image:CGImage}
  nonisolated private static func decode(_ data:Data)->Decoded? {
    guard !data.isEmpty,data.count<=maximumBytes,let source=CGImageSourceCreateWithData(data as CFData,[kCGImageSourceShouldCache:false]as CFDictionary),
      CGImageSourceGetCount(source)==1,let properties=CGImageSourceCopyPropertiesAtIndex(source,0,nil)as?[CFString:Any],
      let width=properties[kCGImagePropertyPixelWidth]as?NSNumber,let height=properties[kCGImagePropertyPixelHeight]as?NSNumber,
      width.intValue>0,height.intValue>0,width.intValue<=8192,height.intValue<=8192,width.intValue*height.intValue<=16_777_216,
      let image=CGImageSourceCreateThumbnailAtIndex(source,0,[kCGImageSourceCreateThumbnailFromImageAlways:true,kCGImageSourceThumbnailMaxPixelSize:96,
        kCGImageSourceCreateThumbnailWithTransform:true,kCGImageSourceShouldCacheImmediately:true]as CFDictionary),image.width<=96,image.height<=96 else{return nil}
    return Decoded(image:image)
  }
  deinit {avatarTasks.values.forEach{$0.cancel()};titleTasks.values.forEach{$0.cancel()};loadingTitles?.cancel();notification?.cancel();transport?.stop()}
}

private final class ReadySocialPublicTransport:NSObject,URLSessionTaskDelegate,@unchecked Sendable {
  private let lock=NSLock()
  private var session:URLSession?
  override init() {
    super.init()
    let config=URLSessionConfiguration.ephemeral
    config.httpCookieStorage=nil;config.httpShouldSetCookies=false;config.urlCredentialStorage=nil;config.urlCache=nil
    config.requestCachePolicy = .reloadIgnoringLocalCacheData;config.httpMaximumConnectionsPerHost=4
    config.timeoutIntervalForRequest=8;config.timeoutIntervalForResource=15
    session=URLSession(configuration:config,delegate:self,delegateQueue:nil)
  }
  func stop(){lock.lock();let previous=session;session=nil;lock.unlock();previous?.invalidateAndCancel()}
  private func current()->URLSession?{lock.lock();defer{lock.unlock()};return session}
  func load(_ url:URL) async throws -> Data {
    guard let session=current(),url.scheme=="https",url.host=="avatars.steamstatic.com",url.user==nil,url.password==nil else{throw URLError(.badURL)}
    var request=URLRequest(url:url);request.setValue("image/jpeg,image/png",forHTTPHeaderField:"Accept")
    let (bytes,response)=try await session.bytes(for:request)
    defer{bytes.task.cancel()}
    guard let http=response as?HTTPURLResponse,http.statusCode==200,http.url==url,
      ["image/jpeg","image/png"].contains(http.mimeType?.lowercased() ?? ""),response.expectedContentLength<=256*1024 else{throw URLError(.badServerResponse)}
    var data=Data();data.reserveCapacity(32*1024)
    for try await byte in bytes {
      try Task.checkCancellation();guard data.count<256*1024 else{throw URLError(.dataLengthExceedsMaximum)};data.append(byte)
    }
    return data
  }
  func urlSession(_ session:URLSession,task:URLSessionTask,willPerformHTTPRedirection response:HTTPURLResponse,newRequest request:URLRequest,completionHandler:@escaping(URLRequest?)->Void){completionHandler(nil)}
}

private actor ReadySocialAssetDisk {
  private let root:URL
  init(root:URL){self.root=root.appendingPathComponent("social-assets-v1",isDirectory:true)}
  private func directory()->URL? {
    guard root.isFileURL,root.path.hasPrefix("/"),root.standardizedFileURL==root,root.resolvingSymlinksInPath()==root else{return nil}
    do {try FileManager.default.createDirectory(at:root,withIntermediateDirectories:true,attributes:[.posixPermissions:0o700])}catch{return nil}
    var info=stat();guard lstat(root.path,&info)==0,info.st_mode&S_IFMT==S_IFDIR,info.st_uid==getuid(),info.st_mode&0o777==0o700 else{return nil}
    return root
  }
  private func read(_ file:URL,limit:Int)->Data? {
    let fd=open(file.path,O_RDONLY|O_CLOEXEC|O_NOFOLLOW);guard fd>=0 else{return nil};defer{close(fd)}
    var info=stat();guard fstat(fd,&info)==0,info.st_mode&S_IFMT==S_IFREG,info.st_uid==getuid(),info.st_mode&0o077==0,info.st_nlink==1,info.st_size>0,info.st_size<=limit else{return nil}
    var data=Data(count:Int(info.st_size)),offset=0
    data.withUnsafeMutableBytes{bytes in
      while offset<bytes.count {let n=Darwin.read(fd,bytes.baseAddress!.advanced(by:offset),bytes.count-offset);if n<0&&errno==EINTR{continue};if n<=0{break};offset+=n}
    }
    return offset==data.count ? data:nil
  }
  private func write(_ data:Data,to file:URL) {
    let temporary=file.deletingLastPathComponent().appendingPathComponent(".asset-"+UUID().uuidString)
    let fd=open(temporary.path,O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC|O_NOFOLLOW,0o600);guard fd>=0 else{return}
    var written=0
    data.withUnsafeBytes {bytes in
      while written<data.count {let n=Darwin.write(fd,bytes.baseAddress!.advanced(by:written),data.count-written);if n<0&&errno==EINTR{continue};if n<=0{break};written+=n}
    }
    close(fd)
    if written==data.count{_ = rename(temporary.path,file.path)}
    _ = unlink(temporary.path)
  }
  func readAvatar(_ hash:String)->Data? {guard let directory=directory()else{return nil};return read(directory.appendingPathComponent(hash+".avatar"),limit:256*1024)}
  func removeAvatar(_ hash:String){guard let directory=directory()else{return};_ = unlink(directory.appendingPathComponent(hash+".avatar").path)}
  func writeAvatar(_ data:Data,hash:String) {
    guard data.count<=256*1024,let directory=directory()else{return}
    write(data,to:directory.appendingPathComponent(hash+".avatar"))
    let files=(try?FileManager.default.contentsOfDirectory(at:directory,includingPropertiesForKeys:[.fileSizeKey,.contentModificationDateKey,.isRegularFileKey],options:[.skipsHiddenFiles])) ?? []
    let avatars=files.filter{$0.pathExtension=="avatar"}.compactMap{url->(URL,Int,Date)? in
      guard let values=try?url.resourceValues(forKeys:[.fileSizeKey,.contentModificationDateKey,.isRegularFileKey]),values.isRegularFile==true else{return nil}
      return(url,values.fileSize ?? 0,values.contentModificationDate ?? .distantPast)
    }.sorted{$0.2>$1.2}
    var bytes=0
    for (index,file) in avatars.enumerated(){bytes+=file.1;if index>=128||bytes>16*1024*1024{_ = unlink(file.0.path)}}
  }
  func readTitles()->[UInt32:String] {
    guard let directory=directory(),let data=read(directory.appendingPathComponent("titles.json"),limit:128*1024),
      let values=try?JSONDecoder().decode([String:String].self,from:data),values.count<=256 else{return[:]}
    var result=[UInt32:String]()
    for (key,value) in values {if let app=UInt32(key),app>0,app != UInt32.max,let title=ReadySocialAssets.cleanTitle(value,app:app){result[app]=title}}
    return result
  }
  func writeTitles(_ titles:[UInt32:String]) {
    guard titles.count<=256,let directory=directory(),let data=try?JSONEncoder().encode(Dictionary(uniqueKeysWithValues:titles.map{(String($0.key),$0.value)})),data.count<=128*1024 else{return}
    write(data,to:directory.appendingPathComponent("titles.json"))
  }
}

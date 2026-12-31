// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import CryptoKit
import ImageIO
import LauncherCore
import Darwin

private final class ReadyAchievementImageRedirects:NSObject,URLSessionTaskDelegate,@unchecked Sendable {
  func urlSession(_ session:URLSession,task:URLSessionTask,willPerformHTTPRedirection response:HTTPURLResponse,newRequest request:URLRequest,completionHandler:@escaping(URLRequest?)->Void){
    guard ReadyAchievementIcons.url(request.url?.absoluteString) != nil else{completionHandler(nil);return}
    var clean=request;clean.httpShouldHandleCookies=false;clean.setValue(nil,forHTTPHeaderField:"Cookie");clean.setValue(nil,forHTTPHeaderField:"Authorization");completionHandler(clean)
  }
}

/// Small public achievement images, loaded only for requested table cells.
@MainActor final class ReadyAchievementIcons {
  private struct Decoded:@unchecked Sendable {let image:CGImage}
  private let images=NSCache<NSString,NSImage>(),session:URLSession,directory:URL?
  private var jobs=[String:Task<Void,Never>](),queue=[URL](),wanted=Set<String>(),failed=Set<String>()
  private var epoch=UUID(),stopped=false,online=true
  var onChange:(()->Void)?
  init(directory:URL?=nil){
    self.directory=directory
    images.countLimit=96;images.totalCostLimit=4*1024*1024
    let config=URLSessionConfiguration.ephemeral
    config.httpCookieStorage=nil;config.httpShouldSetCookies=false;config.urlCredentialStorage=nil;config.urlCache=nil
    config.timeoutIntervalForRequest=8;config.timeoutIntervalForResource=12;config.httpMaximumConnectionsPerHost=4
    session=URLSession(configuration:config,delegate:ReadyAchievementImageRedirects(),delegateQueue:nil)
  }
  nonisolated static func url(_ text:String?)->URL?{
    guard let text,text.utf8.count<=2048,let url=URL(string:text),url.scheme=="https",url.user==nil,url.password==nil,url.port==nil||url.port==443,
      let host=url.host?.lowercased(),
      host=="steamstatic.com"||host.hasSuffix(".steamstatic.com")||host.hasSuffix(".steamusercontent.com")||host.hasSuffix(".steampowered.com")||host=="steamcdn-a.akamaihd.net"||host=="epicgames.com"||host.hasSuffix(".epicgames.com")||host.hasSuffix(".epicgames.dev")||host.hasSuffix(".cloudfront.net")||host.hasSuffix(".akamaihd.net")else{return nil}
    return url
  }
  func image(for text:String?)->NSImage?{
    guard !stopped,let url=Self.url(text)else{return nil};let key=url.absoluteString
    if let image=images.object(forKey:key as NSString){return image}
    if wanted.count<128,!failed.contains(key),wanted.insert(key).inserted{queue.append(url);drain()}
    return nil
  }
  func setOnline(_ value:Bool){
    guard online != value else{return};online=value
    if !value{cancelJobs()}else{failed.removeAll()}
  }
  func reset(){cancelJobs();images.removeAllObjects();failed.removeAll()}
  func stop(){guard !stopped else{return};stopped=true;reset();onChange=nil;session.invalidateAndCancel()}
  private func cancelJobs(){epoch=UUID();jobs.values.forEach{$0.cancel()};jobs.removeAll();queue.removeAll();wanted.removeAll()}
  private func drain(){
    guard !stopped else{return}
    while jobs.count<4,!queue.isEmpty{
      let url=queue.removeFirst(),key=url.absoluteString,generation=epoch,session=session,directory=directory,network=online
      jobs[key]=Task{[weak self]in
        let work=Task.detached(priority:.utility){await Self.load(url,directory:directory,session:session,network:network)}
        let result=await withTaskCancellationHandler(operation:{await work.value},onCancel:{work.cancel()})
        guard let self,!Task.isCancelled,self.epoch==generation,!self.stopped else{return}
        self.jobs.removeValue(forKey:key);self.wanted.remove(key)
        if let result{self.images.setObject(NSImage(cgImage:result.image,size:NSSize(width:result.image.width,height:result.image.height)),forKey:key as NSString,cost:result.image.bytesPerRow*result.image.height)}
        else{self.failed.insert(key)}
        self.onChange?();self.drain()
      }
    }
  }
  nonisolated private static func load(_ url:URL,directory:URL?,session:URLSession,network:Bool)async->Decoded?{
    let folder=directory.flatMap{path->URL? in
      guard path.isFileURL,path.standardizedFileURL==path,path.resolvingSymlinksInPath()==path else{return nil}
      do{try FileManager.default.createDirectory(at:path,withIntermediateDirectories:true,attributes:[.posixPermissions:0o700])}catch{return nil}
      return path
    }
    let key=SHA256.hash(data:Data(url.absoluteString.utf8)).map{String(format:"%02x",$0)}.joined()
    let file=folder?.appendingPathComponent(key+".icon")
    if let file,let data=read(file),let decoded=decode(data){return decoded}
    guard network,!Task.isCancelled else{return nil}
    do{
      let (bytes,response)=try await session.bytes(for:URLRequest(url:url));defer{bytes.task.cancel()}
      guard let response=response as?HTTPURLResponse,response.statusCode==200,Self.url(response.url?.absoluteString) != nil,response.expectedContentLength<=256*1024,
        ["image/png","image/jpeg","image/webp"].contains(response.mimeType?.lowercased() ?? "")else{return nil}
      var data=Data()
      for try await byte in bytes{try Task.checkCancellation();guard data.count<256*1024 else{return nil};data.append(byte)}
      guard !Task.isCancelled,let decoded=decode(data)else{return nil}
      if let file{try?AtomicFile.writePrivate(data,to:file);if let folder{trim(folder)}}
      return decoded
    }catch{return nil}
  }
  nonisolated private static func read(_ file:URL)->Data?{
    let fd=open(file.path,O_RDONLY|O_CLOEXEC|O_NOFOLLOW);guard fd>=0 else{return nil};defer{close(fd)}
    var info=stat();guard fstat(fd,&info)==0,info.st_mode&S_IFMT==S_IFREG,info.st_uid==getuid(),info.st_mode&0o077==0,info.st_nlink==1,info.st_size>0,info.st_size<=256*1024 else{return nil}
    var data=Data(count:Int(info.st_size));let count=data.withUnsafeMutableBytes{Darwin.read(fd,$0.baseAddress!,Int(info.st_size))}
    return count==info.st_size ? data:nil
  }
  nonisolated private static func trim(_ folder:URL){
    let files=((try?FileManager.default.contentsOfDirectory(at:folder,includingPropertiesForKeys:[.contentModificationDateKey,.fileSizeKey],options:[.skipsHiddenFiles])) ?? []).filter{$0.pathExtension=="icon"}.sorted{((try?$0.resourceValues(forKeys:[.contentModificationDateKey]).contentModificationDate) ?? .distantPast)>((try?$1.resourceValues(forKeys:[.contentModificationDateKey]).contentModificationDate) ?? .distantPast)}
    var bytes=0
    for(index,file)in files.enumerated(){bytes+=(try?file.resourceValues(forKeys:[.fileSizeKey]).fileSize) ?? 0;if index>=128||bytes>8*1024*1024{try?FileManager.default.removeItem(at:file)}}
  }
  nonisolated private static func decode(_ data:Data)->Decoded?{
    guard let source=CGImageSourceCreateWithData(data as CFData,[kCGImageSourceShouldCache:false]as CFDictionary),CGImageSourceGetCount(source)==1,
      let facts=CGImageSourceCopyPropertiesAtIndex(source,0,nil)as?[CFString:Any],let width=facts[kCGImagePropertyPixelWidth]as?Int,let height=facts[kCGImagePropertyPixelHeight]as?Int,
      width>0,height>0,width<=8192,height<=8192,width*height<=16_777_216,
      let image=CGImageSourceCreateThumbnailAtIndex(source,0,[kCGImageSourceCreateThumbnailFromImageAlways:true,kCGImageSourceCreateThumbnailWithTransform:true,kCGImageSourceThumbnailMaxPixelSize:96,kCGImageSourceShouldCacheImmediately:true]as CFDictionary)else{return nil}
    return Decoded(image:image)
  }
  deinit{jobs.values.forEach{$0.cancel()};session.invalidateAndCancel()}
}

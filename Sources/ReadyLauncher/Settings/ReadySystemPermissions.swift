// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import AVFoundation
import ApplicationServices
import Network
import CoreLocation
import IOKit.hid
import LauncherCore
import Darwin

/// Permission APIs only. No capture session, recording, event tap or injection.
@MainActor final class ReadySystemPermissions:NSObject,ReadyPermissionBackend,CLLocationManagerDelegate {
  private lazy var location: CLLocationManager = {
    let manager = CLLocationManager()
    manager.delegate = self
    return manager
  }()
  private(set) var locationServicesOff = false
  private var checkingLocationSwitch = false
  private var lastSwitchCheck: TimeInterval = -.infinity

  nonisolated func locationManagerDidChangeAuthorization(_ manager: CLLocationManager) {
    DispatchQueue.main.async {
      self.checkLocationSwitch(force:true)
      self.changed?()
    }
  }

  // .denied can mean the system-wide switch is off. Query that switch
  // outside the UI thread, without requesting any coordinates.
  private func checkLocationSwitch(force: Bool = false) {
    let now = ProcessInfo.processInfo.systemUptime
    guard !checkingLocationSwitch, force || now-lastSwitchCheck > 2 else { return }
    lastSwitchCheck = now
    checkingLocationSwitch = true
    Task { [weak self] in
      let off = await Task.detached(priority:.utility) { !CLLocationManager.locationServicesEnabled() }.value
      guard let self else { return }
      self.checkingLocationSwitch = false
      guard self.locationServicesOff != off else { return }
      self.locationServicesOff = off
      self.changed?()
    }
  }

  static func inputState(_ value: IOHIDAccessType) -> ReadyPermissionState {
    switch value {
    case kIOHIDAccessTypeGranted: return .authorized
    case kIOHIDAccessTypeDenied: return .denied
    case kIOHIDAccessTypeUnknown: return .unknown
    default: return .unavailable
    }
  }
  static func selfResponsible()->Bool?{
    guard let library=dlopen("/usr/lib/system/libquarantine.dylib",RTLD_LAZY),
      let symbol=dlsym(library,"responsibility_get_pid_responsible_for_pid")else{return nil}
    defer{dlclose(library)}
    typealias Query=@convention(c)(pid_t)->pid_t
    let value=unsafeBitCast(symbol,to:Query.self)(getpid())
    return value>0 ? value==getpid():nil
  }
  var requiredPermissions: [ReadyPermission] {
    ReadyPermission.startup.filter { permission in
      switch permission {
      case .localNetwork:
        // Local Network privacy was introduced in macOS 15. An offline
        // machine may have no LAN interface on which to test permission.
        guard #available(macOS 15, *) else { return false }
        return localEndpoint() != nil
      case .systemAudio:
        guard #available(macOS 14.2, *) else { return false }
        return ReadySystemAudioAccess.available
      default: return true
      }
    }
  }
  var resourcesToCheck: [ReadyPermission] {
    Self.selfResponsible() == false ? [] : [.documents, .localNetwork]
  }
  var changed:(()->Void)?
  private var network:NWConnection?
  private var networkState:ReadyPermissionState = .unknown
  private var documentsState:ReadyPermissionState = .unknown
  func state(_ permission:ReadyPermission)->ReadyPermissionState{
    switch permission{
    case .wifiLocation:
      checkLocationSwitch()
      if locationServicesOff { return .denied }
      switch location.authorizationStatus {
      case .authorizedAlways, .authorizedWhenInUse: return .authorized
      case .denied: return .denied
      case .restricted: return .restricted
      case .notDetermined: return .unknown
      @unknown default: return .unavailable
      }
    case .bluetooth:return MacBluetoothAccess.consent
    case .microphone:return mediaState(.audio)
    case .camera:return mediaState(.video)
    case .accessibility:return AXIsProcessTrusted() ? .authorized:.unknown
    case .screenCapture:return CGPreflightScreenCaptureAccess() ? .authorized:.unknown
    case .systemAudio:
      guard #available(macOS 14.2, *) else { return .unavailable }
      switch ReadySystemAudioAccess.state {
      case .granted: return .authorized
      case .denied: return .denied
      case .unknown: return .unknown
      }
    case .inputMonitoring:
      // Match the exact HID privilege used by ReadyInput/ready_devices.c.
      return Self.inputState(IOHIDCheckAccess(kIOHIDRequestTypeListenEvent))
    case .localNetwork:return networkState
    case .documents:return documentsState
    }
  }
  private func mediaState(_ type:AVMediaType)->ReadyPermissionState{
    switch AVCaptureDevice.authorizationStatus(for:type){
    case .authorized:return .authorized
    case .denied:return .denied
    case .restricted:return .restricted
    case .notDetermined:return .unknown
    @unknown default:return .unavailable
    }
  }
  func request(_ permission:ReadyPermission,completion:@escaping(ReadyPermissionState)->Void){
    switch permission{
    case .wifiLocation:
      guard state(permission) == .unknown else { completion(state(permission)); return }
      guard Bundle.main.object(forInfoDictionaryKey: "NSLocationUsageDescription") != nil else {
        completion(.unavailable)
        return
      }
      location.requestWhenInUseAuthorization()
      completion(.waiting)
    case .bluetooth:
      guard state(permission) == .unknown else { completion(state(permission)); return }
      MacBluetoothAccess.shared.onConsent = { [weak self] in self?.changed?() }
      MacBluetoothAccess.shared.open()
      completion(.waiting)
    case .microphone,.camera:
      let type:AVMediaType=permission == .microphone ? .audio:.video
      guard mediaState(type) == .unknown else{completion(mediaState(type));return}
      AVCaptureDevice.requestAccess(for:type){[weak self]_ in
        DispatchQueue.main.async{MainActor.assumeIsolated{completion(self?.mediaState(type) ?? .unavailable)}}
      }
    case .accessibility:
      let value=AXIsProcessTrustedWithOptions([kAXTrustedCheckOptionPrompt.takeUnretainedValue() as String:true]as CFDictionary)
      completion(value ? .authorized:.waiting)
    case .screenCapture:completion(CGRequestScreenCaptureAccess() ? .authorized:.waiting)
    case .systemAudio:
      guard state(permission) == .unknown, ReadySystemAudioAccess.canAsk else { completion(.unavailable); return }
      ReadySystemAudioAccess.request { completion($0 ? .authorized : .denied) }
    case .inputMonitoring:
      guard state(permission) == .unknown else { completion(state(permission)); return }
      let granted = IOHIDRequestAccess(kIOHIDRequestTypeListenEvent)
      let current = state(permission)
      completion(granted ? .authorized : current == .unknown ? .waiting : current)
    case .localNetwork:requestNetwork(completion)
    case .documents:
      let directory=FileManager.default.urls(for:.documentDirectory,in:.userDomainMask).first
      guard let directory else{completion(.unavailable);return}
      DispatchQueue.global(qos:.userInitiated).async{[weak self]in
        let fd=Darwin.open(directory.path,O_RDONLY|O_DIRECTORY|O_CLOEXEC)
        let error=fd<0 ? errno:0
        if fd>=0{Darwin.close(fd)} // No enumeration, file read or write.
        let value:ReadyPermissionState=fd>=0 ? .authorized:([EPERM,EACCES].contains(error) ? .denied:.unavailable)
        DispatchQueue.main.async{MainActor.assumeIsolated{self?.documentsState=value;completion(value)}}
      }
    }
  }
  func openSettings(_ permission:ReadyPermission){
    let pane:String
    switch permission{
    case .wifiLocation:pane="Privacy_LocationServices"
    case .bluetooth:pane="Privacy_Bluetooth"
    case .localNetwork:pane="Privacy_LocalNetwork"
    case .microphone:pane="Privacy_Microphone"
    case .camera:pane="Privacy_Camera"
    case .documents:pane="Privacy_FilesAndFolders"
    case .accessibility:pane="Privacy_Accessibility"
    case .screenCapture:pane="Privacy_ScreenCapture"
    case .systemAudio:pane="Privacy_ScreenCapture"
    case .inputMonitoring:pane="Privacy_ListenEvent"
    }
    let identifier = permission == .localNetwork ? "com.apple.settings.PrivacySecurity.extension" : "com.apple.preference.security"
    if let url=URL(string:"x-apple.systempreferences:"+identifier+"?"+pane){NSWorkspace.shared.open(url)}
  }
  private func requestNetwork(_ completion:@escaping(ReadyPermissionState)->Void){
    network?.cancel();network=nil
    guard let host=localEndpoint()else{networkState = .unavailable;completion(.unavailable);return}
    networkState = .unknown
    let connection=NWConnection(host:NWEndpoint.Host(host),port:9,using:.udp)
    network=connection;var replied=false
    connection.stateUpdateHandler={[weak self,weak connection]state in
      MainActor.assumeIsolated{
        guard let self,let connection,self.network===connection else{return}
        let value:ReadyPermissionState?
        switch state{
        case .ready:value = .authorized
        case .waiting:
          value=connection.currentPath?.unsatisfiedReason == .localNetworkDenied ? .waiting:nil
        case .failed:
          value = connection.currentPath?.unsatisfiedReason == .localNetworkDenied ? .denied : .unavailable
        default:value=nil
        }
        guard let value else{return};self.networkState=value
        if !replied{replied=true;completion(value)}else{self.changed?()}
        if value != .waiting { self.network=nil;connection.cancel() }
      }
    }
    // A connected UDP path asks for consent without sending application data.
    connection.start(queue:.main)
    DispatchQueue.main.asyncAfter(deadline:.now()+20){[weak self,weak connection]in
      MainActor.assumeIsolated{
        guard let self,let connection,self.network===connection else{return}
        self.network=nil
        connection.cancel()
        if replied {
          self.networkState = .denied
          self.changed?()
        } else {
          replied=true
          self.networkState = .unavailable
          completion(.unavailable)
        }
      }
    }
  }
  private func localEndpoint()->String?{
    var all:UnsafeMutablePointer<ifaddrs>?
    guard getifaddrs(&all)==0,let first=all else{return nil};defer{freeifaddrs(first)}
    // A link-local IPv6 address often precedes the configured IPv4 LAN
    // in getifaddrs. Keep it only as a fallback for IPv6-only networks.
    var ipv6: String?
    var entry:UnsafeMutablePointer<ifaddrs>?=first
    while let item=entry{
      defer{entry=item.pointee.ifa_next}
      let flags=Int32(item.pointee.ifa_flags),name=String(cString:item.pointee.ifa_name)
      guard name.hasPrefix("en"),flags&IFF_UP != 0,flags&IFF_RUNNING != 0,flags&IFF_LOOPBACK==0,
        let address=item.pointee.ifa_addr else{continue}
      if address.pointee.sa_family == UInt8(AF_INET), let mask = item.pointee.ifa_netmask {
        let own = UnsafeRawPointer(address).assumingMemoryBound(to: sockaddr_in.self).pointee.sin_addr.s_addr.bigEndian
        let netmask = UnsafeRawPointer(mask).assumingMemoryBound(to: sockaddr_in.self).pointee.sin_addr.s_addr.bigEndian
        guard netmask != 0, ~netmask >= 3, own != 0 else { continue }
        // An on-link unicast address distinct from our own. NWConnection
        // checks the path only. No datagram is ever submitted.
        let peer = (own & netmask) | ((own & ~netmask) == 1 ? 2 : 1)
        var v = in_addr(s_addr: peer.bigEndian)
        var text = [CChar](repeating: 0, count: Int(INET_ADDRSTRLEN))
        if inet_ntop(AF_INET, &v, &text, socklen_t(text.count)) != nil { return String(cString: text) }
        continue
      }
      guard address.pointee.sa_family == UInt8(AF_INET6) else { continue }
      var v=UnsafeRawPointer(address).assumingMemoryBound(to:sockaddr_in6.self).pointee.sin6_addr
      let linkLocal=withUnsafeBytes(of:v){$0.count==16 && $0[0]==0xfe && ($0[1]&0xc0)==0x80}
      guard linkLocal else{continue}
      withUnsafeMutableBytes(of:&v){$0[15] ^= 0x5a}
      var text=[CChar](repeating:0,count:Int(INET6_ADDRSTRLEN))
      guard inet_ntop(AF_INET6,&v,&text,socklen_t(text.count)) != nil else{continue}
      if ipv6 == nil { ipv6 = String(cString:text)+"%"+name }
    }
    return ipv6
  }
}

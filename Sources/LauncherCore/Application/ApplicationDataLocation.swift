// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import Darwin

/// An explicit saved location never falls back to another disk when unavailable.
/// Resolving it is read-only; it cannot recreate an unmounted volume internally.
public enum ApplicationDataLocation {
  public static let preferenceKey="ready.applicationDataRoot"
  public static let credentialOriginPreferenceKey="ready.applicationDataCredentialOrigin"
  public enum Failure:Error,LocalizedError {
    case invalid,unavailable,permissions
    public var errorDescription:String? {
      switch self {
      case .invalid:return loc("La cartella configurata per i dati di Ready non è valida.")
      case .unavailable:return loc("Il disco con i dati di Ready non è disponibile. Collegalo e riapri Ready.")
      case .permissions:return loc("La cartella dei dati di Ready deve essere privata e appartenere a questo utente.")
      }
    }
  }
  public static func resolve(savedPath:String?)throws->URL? {
    guard let savedPath else{return nil}
    guard savedPath.hasPrefix("/"),savedPath != "/",!savedPath.utf8.contains(0),savedPath.utf8.count<4096 else{throw Failure.invalid}
    let root=URL(fileURLWithPath:savedPath)
    guard root.standardizedFileURL.path==savedPath,root.resolvingSymlinksInPath().path==savedPath else{throw Failure.invalid}
    var info=stat()
    guard lstat(savedPath,&info)==0 else{throw Failure.unavailable}
    guard info.st_mode&S_IFMT==S_IFDIR else{throw Failure.invalid}
    guard info.st_uid==getuid(),info.st_mode&0o077==0 else{throw Failure.permissions}
    return root
  }
}

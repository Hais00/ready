// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import LauncherCore

/// Presentation never turns an opaque package entitlement into a named game.
/// Non-game records and installation data remain in the repository; the unified
/// games view excludes them without deleting entitlement or storage data.
enum LibraryEntryPresentation {
  static func lastActivity(_ game:Game,profile:UUID)->Date?{
    let now=Date().timeIntervalSince1970
    func date(_ value:JSONValue?)->Date?{
      guard let seconds=(value?.foundation as?NSNumber)?.doubleValue,seconds.isFinite,seconds>=1041379200,seconds<=now+300 else{return nil}
      return Date(timeIntervalSince1970:seconds)
    }
    let local:Date?
    if case .object(let values)=game.metadata?["readyLastPlayedByProfile"]{local=date(values[profile.uuidString])}else{local=game.lastPlayed}
    var steam:Date?
    if case .object(let values)=game.metadata?["steamActivityByProfile"],case .object(let value)=values[profile.uuidString],
      case .string(let owner)=value["account"],case .object(let owners)=game.metadata?["readySteamCatalogOwners"],owners[profile.uuidString] == .string(owner){steam=date(value["lastPlayedUnix"])}
    return [local,steam].compactMap{$0}.max()
  }

  static func kind(_ game:Game)->String? {
    if game.metadata?["isDLC"]?.foundation as? Bool == true { return "dlc" }
    for key in ["libraryKind","contentType"] {
      guard let raw=game.metadata?[key]?.foundation as?String else{continue}
      let value=raw.trimmingCharacters(in:.whitespacesAndNewlines).lowercased()
      if ["game","demo","application","dlc","tool","runtime","support","music","video","config","unknown"].contains(value){return value}
      if value=="software"{return "application"};if value=="mod"{return "game"}
    }
    return nil
  }
  static func isOtherContent(_ game:Game)->Bool {
    if let kind=kind(game){return !["game","demo","application"].contains(kind)}
    if game.metadata?["isDLC"]?.foundation as? Bool == true { return true }
    if let parentID = game.metadata?["parentCatalogItemId"]?.foundation as? String, !parentID.isEmpty { return true }
    if let parentGID = game.metadata?["parentGameID"]?.foundation as? String, !parentGID.isEmpty { return true }
    guard game.store == .steam else{return false}
    // Preserve named legacy games until an authoritative classification arrives.
    let title=game.title.trimmingCharacters(in:.whitespacesAndNewlines)
    return (title.isEmpty || title==game.storeID || title=="Contenuto Steam · informazioni non disponibili" || title=="Contenuto Steam non identificato" || title=="Gioco Steam · informazioni non disponibili") || game.metadata?["contentInfoUnavailable"] == .bool(true)
  }
  static func title(_ game:Game)->String {
    let value=game.title.trimmingCharacters(in:.whitespacesAndNewlines)
    if value.isEmpty || (game.store == .steam && value==game.storeID){return loc("Contenuto Steam non identificato")}
    return value
  }
  static func unavailableDescription(_ game:Game)->String {
    if isOtherContent(game){return loc("Questo elemento appartiene ai contenuti aggiuntivi o licenze dello store. Le informazioni di un gioco autonomo non sono disponibili; i dati e le eventuali installazioni sono conservati.")}
    return loc("Descrizione non disponibile nelle informazioni ricevute dallo store. I dati già presenti sono conservati.")
  }
}

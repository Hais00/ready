// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import LauncherCore

struct SteamFriendState: Identifiable, Equatable {
  let id: String
  var displayName: String
  var presence: String
  var gameID: String?
  var gameName: String?
  var relationship = "Friend"
  var avatarHash:String?=nil
  var store: Store = .steam
}
struct SteamClientState {
  var connection = "offline"
  var reason = ""
  var steamResult: String?
  var connectionResultContext: String?
  var accountName = ""
  var displayName = ""
  var steamID = ""
  var presence = "offline"
  var friends = [SteamFriendState]()
  var retryAfter: Double?
  var warning = ""
  var playingBlockedByOtherClient:Bool?
  var otherClientPlayingAppID:UInt32?
  var online: Bool { connection == "online" }
}

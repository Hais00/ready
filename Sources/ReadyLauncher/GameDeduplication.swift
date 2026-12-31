// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import LauncherCore

public enum GameDeduplication {
  /// Normalize game title for cross-store matching.
  public static func normalizeTitle(_ raw: String) -> String {
    var title = raw.lowercased()
    if title.contains("®") || title.contains("™") || title.contains("©") || title.contains("*") || title.contains("~") {
      let strippedChars = ["®", "™", "©", "*", "~"]
      for char in strippedChars {
        title = title.replacingOccurrences(of: char, with: "")
      }
    }

    if title.contains("edition") || title.contains("cut") {
      let editionPhrases = [
        " - digital deluxe edition",
        ": digital deluxe edition",
        " digital deluxe edition",
        " - standard edition",
        ": standard edition",
        " standard edition",
        " - game of the year edition",
        ": game of the year edition",
        " game of the year edition",
        " - goty edition",
        ": goty edition",
        " goty edition",
        " - director's cut",
        ": director's cut",
        " - directors cut",
        ": directors cut",
        " director's cut",
        " directors cut",
        " - complete edition",
        ": complete edition",
        " complete edition",
        " - definitive edition",
        ": definitive edition",
        " definitive edition",
        " - special edition",
        ": special edition",
        " special edition",
        " - enhanced edition",
        ": enhanced edition",
        " enhanced edition",
        " - anniversary edition",
        ": anniversary edition",
        " anniversary edition"
      ]
      for phrase in editionPhrases {
        if let range = title.range(of: phrase) {
          title.removeSubrange(range)
        }
      }
    }

    let punct = CharacterSet.punctuationCharacters.union(.symbols)
    let parts = title.components(separatedBy: punct)
    let cleaned = parts.joined(separator: " ")
    let tokens = cleaned.components(separatedBy: .whitespacesAndNewlines).filter { !$0.isEmpty }
    return tokens.joined(separator: " ")
  }

  /// Check whether two game entries correspond to the same underlying game.
  public static func areMatching(_ gameA: Game, _ gameB: Game) -> Bool {
    if gameA.id == gameB.id { return true }
    let titleA = normalizeTitle(gameA.title)
    let titleB = normalizeTitle(gameB.title)
    guard !titleA.isEmpty, !titleB.isEmpty else { return false }
    return titleA == titleB
  }

  /// Stores providing this game.
  public static func stores(for game: Game) -> [Store] {
    if case .array(let list) = game.metadata?["stores"] {
      let result = list.compactMap { item -> Store? in
        guard case .string(let raw) = item else { return nil }
        return Store(rawValue: raw)
      }
      if !result.isEmpty { return result }
    }
    return [game.store]
  }

  /// Human-readable platforms/stores description: "Steam", "Epic Games", or "Entrambe (Steam, Epic Games)".
  public static func platformsDescription(for game: Game) -> String {
    let list = stores(for: game)
    if list.contains(.steam) && list.contains(.epic) {
      return loc("Entrambe (Steam, Epic Games)")
    } else if list.contains(.steam) {
      return "Steam"
    } else if list.contains(.epic) {
      return "Epic Games"
    } else if let first = list.first {
      return first.title
    }
    return game.store.title
  }

  /// Combine two games from different stores into a unified presentation game.
  public static func merge(primary: Game, secondary: Game) -> Game {
    let aInstalled = primary.variants.contains { $0.installed }
    let bInstalled = secondary.variants.contains { $0.installed }

    let base: Game
    let other: Game
    if !aInstalled && bInstalled {
      base = secondary
      other = primary
    } else if aInstalled && !bInstalled {
      base = primary
      other = secondary
    } else if primary.store == .steam {
      base = primary
      other = secondary
    } else {
      base = secondary
      other = primary
    }

    var merged = base
    var meta = merged.metadata ?? [:]

    var storeSet = Set<String>()
    if case .array(let existing) = meta["stores"] {
      for case .string(let s) in existing { storeSet.insert(s) }
    } else {
      storeSet.insert(base.store.rawValue)
    }
    storeSet.insert(other.store.rawValue)
    meta["stores"] = .array(storeSet.sorted().map { .string($0) })

    meta[base.store.rawValue + "GameID"] = .string(base.id)
    meta[base.store.rawValue + "StoreID"] = .string(base.storeID)
    meta[other.store.rawValue + "GameID"] = .string(other.id)
    meta[other.store.rawValue + "StoreID"] = .string(other.storeID)

    if (merged.artworkURL == nil || merged.artworkURL?.isEmpty == true), let art = other.artworkURL, !art.isEmpty {
      merged.artworkURL = art
    }
    if let otherMeta = other.metadata {
      for key in ["shortDescription", "description", "releaseDate", "developers", "publishers", "genres", "achievementsCount", "categories", "supportedLanguages", "capsuleURL", "bannerURL", "heroURL", "iconURL", "logoURL", "storeURL"] {
        if meta[key] == nil, let val = otherMeta[key] {
          meta[key] = val
        }
      }
    }
    merged.metadata = meta

    var combinedVariants = [GameVariant]()
    for v in base.variants {
      var variant = v
      if !variant.id.contains(":") {
        variant.id = base.store.rawValue + ":" + v.id
      }
      combinedVariants.append(variant)
    }
    for v in other.variants {
      var variant = v
      if !variant.id.contains(":") {
        variant.id = other.store.rawValue + ":" + v.id
      }
      combinedVariants.append(variant)
    }
    merged.variants = combinedVariants
    if let installed = combinedVariants.first(where: { $0.installed }) {
      merged.selectedVariant = installed.id
    } else {
      merged.selectedVariant = combinedVariants.first?.id
    }

    if let lastPlayedA = primary.lastPlayed, let lastPlayedB = secondary.lastPlayed {
      merged.lastPlayed = max(lastPlayedA, lastPlayedB)
    } else {
      merged.lastPlayed = primary.lastPlayed ?? secondary.lastPlayed
    }
    let pA = primary.profileIDs ?? []
    let pB = secondary.profileIDs ?? []
    let unionProfiles = Array(Set(pA + pB))
    if !unionProfiles.isEmpty {
      merged.profileIDs = unionProfiles
    }

    return merged
  }

  /// Deduplicate an array of games across stores.
  public static func deduplicate(_ games: [Game]) -> [Game] {
    var result = [Game]()
    var normMap = [String: Int]()
    normMap.reserveCapacity(games.count)
    result.reserveCapacity(games.count)

    for game in games {
      let norm = normalizeTitle(game.title)
      if !norm.isEmpty, let index = normMap[norm] {
        result[index] = merge(primary: result[index], secondary: game)
      } else {
        if !norm.isEmpty {
          normMap[norm] = result.count
        }
        result.append(game)
      }
    }
    return result
  }

  /// Returns the merged game representation for a given game in the current list of games.
  public static func mergedGame(for game: Game, in allGames: [Game]) -> Game {
    let norm = normalizeTitle(game.title)
    var merged: Game
    if norm.isEmpty {
      merged = game
    } else {
      let matches = allGames.filter { $0.id == game.id || (!norm.isEmpty && normalizeTitle($0.title) == norm) }
      if matches.count <= 1 {
        merged = game
      } else {
        merged = matches[0]
        for m in matches.dropFirst() {
          merged = merge(primary: merged, secondary: m)
        }
      }
    }

    // Attach owned DLCs/content to the merged game
    let attachedDLCs = dlcs(for: merged, in: allGames)
    if !attachedDLCs.isEmpty {
      var meta = merged.metadata ?? [:]
      meta["dlcTitles"] = .array(attachedDLCs.map { .string($0.title) })
      let dlcObjects: [JSONValue] = attachedDLCs.map { dlc in
        .object([
          "id": .string(dlc.id),
          "title": .string(dlc.title),
          "store": .string(dlc.store.rawValue),
          "installed": .bool(dlc.variants.contains { $0.installed })
        ])
      }
      meta["dlcs"] = .array(dlcObjects)
      merged.metadata = meta
    }

    return merged
  }

  /// Check whether an item is considered a DLC or extra content.
  public static func isDLCItem(_ item: Game) -> Bool {
    if item.metadata?["isDLC"]?.foundation as? Bool == true { return true }
    if let kind = LibraryEntryPresentation.kind(item), kind == "dlc" { return true }
    if let parentID = item.metadata?["parentCatalogItemId"]?.foundation as? String, !parentID.isEmpty { return true }
    if let parentGID = item.metadata?["parentGameID"]?.foundation as? String, !parentGID.isEmpty { return true }
    let title = item.title.lowercased()
    let dlcKeywords = [
      " content", " dlc", " expansion pack", " soundtrack", " art book", " artbook",
      " wallpaper", " pack", " outfit", " scenario pack", " season pass", " digital extras"
    ]
    if dlcKeywords.contains(where: { title.contains($0) }) { return true }
    if title.contains("save the world") || title.contains("lego") { return true }
    return false
  }

  /// Finds all owned DLCs or extra content belonging to a parent game.
  public static func dlcs(for game: Game, in allGames: [Game]) -> [Game] {
    let parentNorm = normalizeTitle(game.title)
    guard !parentNorm.isEmpty else { return [] }

    let gameCID = game.metadata?["catalogItemId"]?.foundation as? String
    let gameNamespace = game.metadata?["namespace"]?.foundation as? String ?? game.metadata?["epicNamespace"]?.foundation as? String
    let dlcItemIDs = (game.metadata?["dlcItemIDs"]?.foundation as? [String]) ?? []

    var matched = [Game]()
    var seenIDs = Set<String>()

    for item in allGames {
      guard item.id != game.id && !seenIDs.contains(item.id) else { continue }

      var isMatch = false

      // 1. Authoritative Epic parentCatalogItemId
      if let itemParentCID = item.metadata?["parentCatalogItemId"]?.foundation as? String,
         !itemParentCID.isEmpty,
         let gameCID,
         itemParentCID == gameCID {
        isMatch = true
      }

      // 2. Authoritative parentGameID
      if !isMatch, let parentGID = item.metadata?["parentGameID"]?.foundation as? String, !parentGID.isEmpty {
        if parentGID == game.id || parentGID == game.storeID || parentGID == "epic:" + game.storeID {
          isMatch = true
        }
      }

      // 3. Parent game dlcItemIDs list contains item catalogItemId
      if !isMatch, let itemCID = item.metadata?["catalogItemId"]?.foundation as? String, !itemCID.isEmpty {
        if dlcItemIDs.contains(itemCID) {
          isMatch = true
        }
      }

      // 4. Parent title metadata match
      if !isMatch, let parentTitle = item.metadata?["parentTitle"]?.foundation as? String, !parentTitle.isEmpty {
        if normalizeTitle(parentTitle) == parentNorm {
          isMatch = true
        }
      }

      // 5. Heuristic matching for DLC items
      if !isMatch && isDLCItem(item) {
        let itemNorm = normalizeTitle(item.title)
        let itemTitleLower = item.title.lowercased()
        let gameTitleLower = game.title.lowercased()

        // Same Epic namespace (e.g. fn for Fortnite)
        if let itemNS = item.metadata?["namespace"]?.foundation as? String ?? item.metadata?["epicNamespace"]?.foundation as? String,
           let gameNamespace,
           !gameNamespace.isEmpty,
           itemNS == gameNamespace,
           item.id != game.id {
          isMatch = true
        } else if gameTitleLower.contains("fortnite") && (itemTitleLower.contains("fortnite") || itemTitleLower.contains("save the world") || itemTitleLower.contains("lego")) {
          isMatch = true
        } else if !itemNorm.isEmpty && (itemNorm.hasPrefix(parentNorm) || itemNorm.contains(parentNorm)) {
          isMatch = true
        }
      }

      if isMatch {
        seenIDs.insert(item.id)
        matched.append(item)
      }
    }

    return matched.sorted { $0.title.localizedCaseInsensitiveCompare($1.title) == .orderedAscending }
  }

  /// Resolves the actual store Game and underlying GameVariant for an action (launch or install).
  public static func resolveLaunchTarget(
    for gameID: String,
    variant: GameVariant,
    in allGames: [Game]
  ) -> (Game?, GameVariant?) {
    let baseGame = allGames.first(where: { $0.id == gameID })
    let norm = baseGame.map { normalizeTitle($0.title) } ?? ""

    if variant.id.hasPrefix("epic:") {
      let rawID = String(variant.id.dropFirst("epic:".count))
      if let epicGame = allGames.first(where: { $0.store == .epic && ($0.id == gameID || (!norm.isEmpty && normalizeTitle($0.title) == norm)) }) {
        var v = epicGame.variants.first(where: { $0.id == rawID || $0.platform == variant.platform }) ?? variant
        v.id = rawID
        return (epicGame, v)
      }
    } else if variant.id.hasPrefix("steam:") {
      let rawID = String(variant.id.dropFirst("steam:".count))
      if let steamGame = allGames.first(where: { $0.store == .steam && ($0.id == gameID || (!norm.isEmpty && normalizeTitle($0.title) == norm)) }) {
        var v = steamGame.variants.first(where: { $0.id == rawID || $0.platform == variant.platform }) ?? variant
        v.id = rawID
        return (steamGame, v)
      }
    }

    if let direct = baseGame {
      let v = direct.variants.first(where: { $0.id == variant.id || $0.platform == variant.platform }) ?? variant
      return (direct, v)
    }

    return (nil, nil)
  }
}

// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import LauncherCore

// MARK: - Generic Marketplace Models (Prepared for unified Store UI)

public struct MarketplacePrice: Codable, Equatable {
  public var originalPrice: Int
  public var discountPrice: Int
  public var currencyCode: String
  public var formattedOriginalPrice: String?
  public var formattedDiscountPrice: String?
  public var discountPercentage: Int
  public var isFree: Bool

  public init(
    originalPrice: Int,
    discountPrice: Int,
    currencyCode: String,
    formattedOriginalPrice: String? = nil,
    formattedDiscountPrice: String? = nil,
    discountPercentage: Int = 0,
    isFree: Bool = false
  ) {
    self.originalPrice = originalPrice
    self.discountPrice = discountPrice
    self.currencyCode = currencyCode
    self.formattedOriginalPrice = formattedOriginalPrice
    self.formattedDiscountPrice = formattedDiscountPrice
    self.discountPercentage = discountPercentage
    self.isFree = isFree
  }
}

public struct MarketplaceItem: Codable, Identifiable, Equatable {
  public var id: String
  public var store: Store
  public var storeID: String
  public var title: String
  public var shortDescription: String
  public var description: String
  public var developer: String?
  public var publisher: String?
  public var releaseDate: String?
  public var coverURL: String?
  public var bannerURL: String?
  public var iconURL: String?
  public var logoURL: String?
  public var screenshotURLs: [String]
  public var genres: [String]
  public var features: [String]
  public var supportedLanguages: [String]
  public var price: MarketplacePrice?
  public var storeURL: String?
  public var namespace: String?
  public var productSlug: String?

  public var isFree: Bool {
    price?.isFree == true || price?.discountPrice == 0
  }

  public init(
    id: String,
    store: Store,
    storeID: String,
    title: String,
    shortDescription: String = "",
    description: String = "",
    developer: String? = nil,
    publisher: String? = nil,
    releaseDate: String? = nil,
    coverURL: String? = nil,
    bannerURL: String? = nil,
    iconURL: String? = nil,
    logoURL: String? = nil,
    screenshotURLs: [String] = [],
    genres: [String] = [],
    features: [String] = [],
    supportedLanguages: [String] = [],
    price: MarketplacePrice? = nil,
    storeURL: String? = nil,
    namespace: String? = nil,
    productSlug: String? = nil
  ) {
    self.id = id
    self.store = store
    self.storeID = storeID
    self.title = title
    self.shortDescription = shortDescription
    self.description = description
    self.developer = developer
    self.publisher = publisher
    self.releaseDate = releaseDate
    self.coverURL = coverURL
    self.bannerURL = bannerURL
    self.iconURL = iconURL
    self.logoURL = logoURL
    self.screenshotURLs = screenshotURLs
    self.genres = genres
    self.features = features
    self.supportedLanguages = supportedLanguages
    self.price = price
    self.storeURL = storeURL
    self.namespace = namespace
    self.productSlug = productSlug
  }
}

public protocol MarketplaceStoreEngine {
  var store: Store { get }
  func search(query: String, locale: String, country: String, count: Int, completion: @escaping (Result<[MarketplaceItem], Error>) -> Void)
  func fetchFeatured(locale: String, country: String, count: Int, completion: @escaping (Result<[MarketplaceItem], Error>) -> Void)
  func fetchFreeGames(locale: String, country: String, completion: @escaping (Result<[MarketplaceItem], Error>) -> Void)
}

// MARK: - Epic Games Marketplace Engine

public final class EpicMarketplaceEngine: MarketplaceStoreEngine {
  public static let shared = EpicMarketplaceEngine()

  public var store: Store { .epic }

  private let graphQLEndpoint = URL(string: "https://store.epicgames.com/graphql")!
  private let contentBaseURL = "https://store-content.ak.epicgames.com/api"
  private let userAgent = "Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36"

  private let session: URLSession

  public init(configuration: URLSessionConfiguration = .default) {
    configuration.timeoutIntervalForRequest = 15.0
    configuration.timeoutIntervalForResource = 30.0
    self.session = URLSession(configuration: configuration)
  }

  // MARK: - Storefront Query Methods

  public func search(
    query: String,
    locale: String = "it",
    country: String = "IT",
    count: Int = 25,
    completion: @escaping (Result<[MarketplaceItem], Error>) -> Void
  ) {
    let cleanKw = query.replacingOccurrences(of: "™", with: "").replacingOccurrences(of: "®", with: "").trimmingCharacters(in: .whitespacesAndNewlines)
    let variables: [String: Any] = [
      "keywords": cleanKw,
      "locale": locale,
      "country": country,
      "count": count
    ]
    executeStoreSearch(variables: variables, locale: locale) { result in
      completion(result)
    }
  }

  public func fetchFeatured(
    locale: String = "it",
    country: String = "IT",
    count: Int = 25,
    completion: @escaping (Result<[MarketplaceItem], Error>) -> Void
  ) {
    let variables: [String: Any] = [
      "category": "games",
      "locale": locale,
      "country": country,
      "count": count,
      "sortBy": "relevancy",
      "sortDir": "DESC"
    ]
    executeStoreSearch(variables: variables, locale: locale, completion: completion)
  }

  public func fetchFreeGames(
    locale: String = "it",
    country: String = "IT",
    completion: @escaping (Result<[MarketplaceItem], Error>) -> Void
  ) {
    let variables: [String: Any] = [
      "locale": locale,
      "country": country,
      "count": 30,
      "freeGame": true
    ]
    executeStoreSearch(variables: variables, locale: locale) { result in
      switch result {
      case .success(let items):
        let freeItems = items.filter { $0.isFree }
        completion(.success(freeItems))
      case .failure(let error):
        completion(.failure(error))
      }
    }
  }

  // MARK: - Product Content / Extended Metadata

  public struct EpicProductContent {
    public var languages: [String]
    public var aboutDescription: String?
    public var systemRequirements: [[String: Any]]
    public var galleryImages: [String]
  }

  public func fetchContentDetails(
    slug: String,
    locale: String = "it",
    completion: @escaping (EpicProductContent?) -> Void
  ) {
    let cleanSlug = slug.components(separatedBy: "/").first ?? slug
    guard !cleanSlug.isEmpty,
          let url = URL(string: "\(contentBaseURL)/\(locale)/content/products/\(cleanSlug)") else {
      completion(nil)
      return
    }

    var request = URLRequest(url: url)
    request.setValue(userAgent, forHTTPHeaderField: "User-Agent")
    request.httpMethod = "GET"

    session.dataTask(with: request) { data, _, _ in
      guard let data,
            let json = try? JSONSerialization.jsonObject(with: data) as? [String: Any],
            let pages = json["pages"] as? [[String: Any]],
            let firstPage = pages.first,
            let pageData = firstPage["data"] as? [String: Any] else {
        completion(nil)
        return
      }

      var langs = [String]()
      var sysReqs = [[String: Any]]()
      if let requirements = pageData["requirements"] as? [String: Any] {
        if let rawLangs = requirements["languages"] as? [String] {
          langs = rawLangs
        }
        if let rawSys = requirements["systems"] as? [[String: Any]] {
          sysReqs = rawSys
        }
      }

      var about: String?
      if let aboutObj = pageData["about"] as? [String: Any] {
        about = aboutObj["description"] as? String
      }

      var gallery = [String]()
      if let galObj = pageData["gallery"] as? [String: Any],
         let galleryList = galObj["galleryImages"] as? [[String: Any]] {
        gallery = galleryList.compactMap { $0["src"] as? String }
      }

      let content = EpicProductContent(
        languages: langs,
        aboutDescription: about,
        systemRequirements: sysReqs,
        galleryImages: gallery
      )
      completion(content)
    }.resume()
  }

  // MARK: - Owned Game Metadata Extraction & Linking

  public func fetchMetadata(
    for game: Game,
    locale: String = "it",
    country: String = "IT",
    completion: @escaping ([String: JSONValue]?) -> Void
  ) {
    let rawNamespace = (game.metadata?["namespace"]?.foundation as? String) ?? ""
    let cleanTitle = game.title
      .replacingOccurrences(of: "™", with: "")
      .replacingOccurrences(of: "®", with: "")
      .replacingOccurrences(of: "©", with: "")
      .replacingOccurrences(of: "Game of the Year Edition", with: "")
      .replacingOccurrences(of: "Director's Cut", with: "")
      .trimmingCharacters(in: .whitespacesAndNewlines)

    func runQuery(namespace: String?, keywords: String?, onComplete: @escaping ([MarketplaceItem]) -> Void) {
      var variables: [String: Any] = [
        "locale": locale,
        "country": country,
        "count": 5
      ]
      if let kw = keywords, !kw.isEmpty {
        variables["keywords"] = kw
      }
      if let ns = namespace, !ns.isEmpty, ns != "fn" {
        variables["namespace"] = ns
      }
      self.executeStoreSearch(variables: variables, locale: locale) { res in
        if case .success(let items) = res {
          onComplete(items)
        } else {
          onComplete([])
        }
      }
    }

    // Step 1: Query with namespace if available, or title
    let initialNamespace = (!rawNamespace.isEmpty && rawNamespace != "fn") ? rawNamespace : nil
    runQuery(namespace: initialNamespace, keywords: cleanTitle) { [weak self] items in
      guard let self else { completion(nil); return }

      if items.isEmpty && initialNamespace != nil {
        // Fallback: search by title only
        runQuery(namespace: nil, keywords: cleanTitle) { fallbackItems in
          self.processMatchingItems(fallbackItems, for: game, locale: locale, completion: completion)
        }
      } else {
        self.processMatchingItems(items, for: game, locale: locale, completion: completion)
      }
    }
  }

  private func processMatchingItems(
    _ items: [MarketplaceItem],
    for game: Game,
    locale: String,
    completion: @escaping ([String: JSONValue]?) -> Void
  ) {
    guard !items.isEmpty else {
      completion(nil)
      return
    }

    // Best candidate selection:
    // 1. Matches storeID (appName or urlSlug)
    // 2. Matches namespace
    // 3. Normalized title similarity
    let lowerStoreID = game.storeID.lowercased()
    let rawNamespace = (game.metadata?["namespace"]?.foundation as? String)?.lowercased() ?? ""
    let normGameTitle = GameDeduplication.normalizeTitle(game.title)

    let candidate = items.first { item in
      if item.storeID.lowercased() == lowerStoreID { return true }
      if let slug = item.productSlug?.lowercased(), slug.contains(lowerStoreID) { return true }
      return false
    } ?? items.first { item in
      if !rawNamespace.isEmpty, let itemNs = item.namespace?.lowercased(), itemNs == rawNamespace { return true }
      return false
    } ?? items.first { item in
      let normItemTitle = GameDeduplication.normalizeTitle(item.title)
      return normItemTitle == normGameTitle || normItemTitle.contains(normGameTitle) || normGameTitle.contains(normItemTitle)
    } ?? items[0]

    // Convert candidate to Ready JSONValue dictionary
    var metadata: [String: JSONValue] = [:]

    let shortDesc = Self.cleanDescription(candidate.shortDescription)
    let fullDesc = Self.cleanDescription(candidate.description)
    metadata["shortDescription"] = .string(!shortDesc.isEmpty ? shortDesc : fullDesc)
    metadata["description"] = .string(!fullDesc.isEmpty ? fullDesc : shortDesc)

    if let dev = candidate.developer, !dev.isEmpty {
      metadata["developers"] = .array([.string(dev)])
    }
    if let pub = candidate.publisher, !pub.isEmpty {
      metadata["publishers"] = .array([.string(pub)])
    }
    if !candidate.genres.isEmpty {
      metadata["genres"] = .array(candidate.genres.map { .string($0) })
    }
    if !candidate.features.isEmpty {
      metadata["categories"] = .array(candidate.features.map { .string($0) })
    }
    if let rel = candidate.releaseDate, !rel.isEmpty {
      metadata["releaseDate"] = .string(String(rel.prefix(10)))
    }
    if let cover = candidate.coverURL, !cover.isEmpty {
      metadata["capsuleURL"] = .string(cover)
    }
    if let banner = candidate.bannerURL, !banner.isEmpty {
      metadata["bannerURL"] = .string(banner)
      metadata["heroURL"] = .string(banner)
    }
    if let icon = candidate.iconURL, !icon.isEmpty {
      metadata["iconURL"] = .string(icon)
    }
    if let logo = candidate.logoURL, !logo.isEmpty {
      metadata["logoURL"] = .string(logo)
    }
    if let storeURL = candidate.storeURL, !storeURL.isEmpty {
      metadata["storeURL"] = .string(storeURL)
    }
    if let ns = candidate.namespace, !ns.isEmpty {
      metadata["epicNamespace"] = .string(ns)
    }
    metadata["epicOfferID"] = .string(candidate.id)
    if let slug = candidate.productSlug, !slug.isEmpty {
      metadata["epicProductSlug"] = .string(slug)
    }
    metadata["metadataComplete"] = .bool(true)

    // Check if we can enrich with languages and system requirements from content API
    let slugToFetch = candidate.productSlug?.components(separatedBy: "/").first ?? ""
    if !slugToFetch.isEmpty {
      fetchContentDetails(slug: slugToFetch, locale: locale) { content in
        if let content {
          if !content.languages.isEmpty {
            metadata["supportedLanguages"] = .string(content.languages.joined(separator: ", "))
            metadata["languages"] = .array(content.languages.map { .string($0) })
          }
          if let about = content.aboutDescription, !about.isEmpty {
            let cleanedAbout = Self.cleanDescription(about)
            if !cleanedAbout.isEmpty {
              metadata["description"] = .string(cleanedAbout)
            }
          }
        }
        completion(metadata)
      }
    } else {
      completion(metadata)
    }
  }

  // MARK: - Internal GraphQL Execution

  private func executeStoreSearch(
    variables: [String: Any],
    locale: String,
    completion: @escaping (Result<[MarketplaceItem], Error>) -> Void
  ) {
    let query = """
    query SearchStoreQuery(
      $keywords: String,
      $namespace: String,
      $category: String,
      $locale: String,
      $country: String!,
      $count: Int,
      $freeGame: Boolean,
      $sortBy: String,
      $sortDir: String
    ) {
      Catalog {
        searchStore(
          keywords: $keywords,
          namespace: $namespace,
          category: $category,
          locale: $locale,
          country: $country,
          count: $count,
          freeGame: $freeGame,
          sortBy: $sortBy,
          sortDir: $sortDir
        ) {
          elements {
            id
            namespace
            title
            description
            longDescription
            developerDisplayName
            publisherDisplayName
            releaseDate
            effectiveDate
            pcReleaseDate
            productSlug
            urlSlug
            customAttributes {
              key
              value
            }
            categories {
              path
            }
            tags {
              id
              name
              groupName
            }
            keyImages {
              type
              url
              width
              height
            }
            seller {
              name
            }
            price(country: $country) {
              totalPrice {
                discountPrice
                originalPrice
                voucherDiscount
                discount
                currencyCode
                fmtPrice {
                  originalPrice
                  discountPrice
                  intermediatePrice
                }
              }
            }
          }
        }
      }
    }
    """

    let payload: [String: Any] = [
      "query": query,
      "variables": variables
    ]

    guard let body = try? JSONSerialization.data(withJSONObject: payload) else {
      completion(.failure(LauncherError.failed(loc("Impossibile serializzare la richiesta Epic Store."))))
      return
    }

    var request = URLRequest(url: graphQLEndpoint)
    request.httpMethod = "POST"
    request.setValue("application/json", forHTTPHeaderField: "Content-Type")
    request.setValue(userAgent, forHTTPHeaderField: "User-Agent")
    request.httpBody = body

    session.dataTask(with: request) { [weak self] data, response, error in
      guard let self else { return }
      if let error {
        completion(.failure(error))
        return
      }
      guard let data else {
        completion(.failure(LauncherError.failed(loc("Risposta vuota da Epic Store."))))
        return
      }

      do {
        guard let json = try JSONSerialization.jsonObject(with: data) as? [String: Any],
              let dataObj = json["data"] as? [String: Any],
              let catalog = dataObj["Catalog"] as? [String: Any],
              let searchStore = catalog["searchStore"] as? [String: Any],
              let elements = searchStore["elements"] as? [[String: Any]] else {
          completion(.success([]))
          return
        }

        let items = elements.compactMap { self.parseMarketplaceItem($0, locale: locale) }
        completion(.success(items))
      } catch {
        completion(.failure(error))
      }
    }.resume()
  }

  private func parseMarketplaceItem(_ dict: [String: Any], locale: String) -> MarketplaceItem? {
    guard let id = dict["id"] as? String,
          let title = dict["title"] as? String else {
      return nil
    }

    let namespace = dict["namespace"] as? String
    let desc = dict["description"] as? String ?? ""
    let longDesc = dict["longDescription"] as? String ?? desc

    var attributes = [String: String]()
    if let attrs = dict["customAttributes"] as? [[String: Any]] {
      for a in attrs {
        if let k = a["key"] as? String, let v = a["value"] as? String {
          attributes[k] = v
        }
      }
    }

    let dev = (dict["developerDisplayName"] as? String) ?? attributes["developerName"]
    let pub = (dict["publisherDisplayName"] as? String) ?? attributes["publisherName"] ?? ((dict["seller"] as? [String: Any])?["name"] as? String)
    let relDate = (dict["releaseDate"] as? String) ?? (dict["effectiveDate"] as? String)

    var genres = [String]()
    var features = [String]()
    if let tags = dict["tags"] as? [[String: Any]] {
      for tag in tags {
        guard let name = tag["name"] as? String else { continue }
        let group = tag["groupName"] as? String
        if group == "genre" {
          genres.append(name)
        } else if group == "feature" || group == "epicfeature" {
          features.append(name)
        }
      }
    }

    var images = [String: String]()
    var screenshots = [String]()
    if let keyImages = dict["keyImages"] as? [[String: Any]] {
      for img in keyImages {
        guard let type = img["type"] as? String, let url = img["url"] as? String, !url.isEmpty else { continue }
        if images[type] == nil {
          images[type] = url
        }
        if type == "Screenshot" || type == "featuredMedia" {
          screenshots.append(url)
        }
      }
    }

    let cover = images["OfferImageTall"] ?? images["Thumbnail"]
    let banner = images["OfferImageWide"] ?? images["featuredMedia"]
    let icon = images["Thumbnail"] ?? images["DieselGameBoxLogo"]
    let logo = images["ProductLogo"]

    let rawSlug = (dict["productSlug"] as? String) ?? attributes["com.epicgames.app.productSlug"] ?? (dict["urlSlug"] as? String)
    let cleanSlug = rawSlug?.components(separatedBy: "/").first
    let storeURL = cleanSlug != nil ? "https://store.epicgames.com/\(locale)/p/\(cleanSlug!)" : nil

    // Price parsing
    var price: MarketplacePrice?
    if let priceObj = dict["price"] as? [String: Any],
       let total = priceObj["totalPrice"] as? [String: Any] {
      let orig = total["originalPrice"] as? Int ?? 0
      let disc = total["discountPrice"] as? Int ?? 0
      let cur = total["currencyCode"] as? String ?? "EUR"
      var fmtOrig: String?
      var fmtDisc: String?
      if let fmt = total["fmtPrice"] as? [String: Any] {
        fmtOrig = fmt["originalPrice"] as? String
        fmtDisc = fmt["discountPrice"] as? String
      }
      let pct = orig > 0 ? Int(round(Double(orig - disc) / Double(orig) * 100.0)) : 0
      let isFree = (disc == 0)
      price = MarketplacePrice(
        originalPrice: orig,
        discountPrice: disc,
        currencyCode: cur,
        formattedOriginalPrice: fmtOrig,
        formattedDiscountPrice: fmtDisc,
        discountPercentage: pct,
        isFree: isFree
      )
    }

    return MarketplaceItem(
      id: id,
      store: .epic,
      storeID: cleanSlug ?? id,
      title: title,
      shortDescription: desc,
      description: longDesc,
      developer: dev,
      publisher: pub,
      releaseDate: relDate,
      coverURL: cover,
      bannerURL: banner,
      iconURL: icon,
      logoURL: logo,
      screenshotURLs: screenshots,
      genres: genres,
      features: features,
      supportedLanguages: [],
      price: price,
      storeURL: storeURL,
      namespace: namespace,
      productSlug: cleanSlug
    )
  }

  // MARK: - HTML/Markup Cleaning

  public static func cleanDescription(_ raw: String) -> String {
    guard !raw.isEmpty else { return "" }
    var text = raw

    // Remove <!--textBlock--> and similar markers
    if let regex = try? NSRegularExpression(pattern: "<!--.*?-->", options: [.dotMatchesLineSeparators]) {
      text = regex.stringByReplacingMatches(in: text, options: [], range: NSRange(location: 0, length: text.utf16.count), withTemplate: "")
    }

    // Convert breaks and paragraph tags to newlines
    if let regex = try? NSRegularExpression(pattern: "(?i)<(?:br\\s*/?|/p|/div)>", options: []) {
      text = regex.stringByReplacingMatches(in: text, options: [], range: NSRange(location: 0, length: text.utf16.count), withTemplate: "\n")
    }

    // Strip remaining HTML tags
    if let regex = try? NSRegularExpression(pattern: "<[^>]*>", options: []) {
      text = regex.stringByReplacingMatches(in: text, options: [], range: NSRange(location: 0, length: text.utf16.count), withTemplate: "")
    }

    // Replace common HTML entities
    let entities: [(String, String)] = [
      ("&amp;", "&"),
      ("&quot;", "\""),
      ("&#39;", "’"),
      ("&lt;", "<"),
      ("&gt;", ">"),
      ("&nbsp;", " ")
    ]
    for (entity, replacement) in entities {
      text = text.replacingOccurrences(of: entity, with: replacement)
    }

    // Clean multiple newlines and whitespace
    let lines = text.components(separatedBy: .newlines).map { $0.trimmingCharacters(in: .whitespaces) }
    var cleanedLines = [String]()
    var lastWasEmpty = false
    for line in lines {
      if line.isEmpty {
        if !lastWasEmpty {
          cleanedLines.append("")
          lastWasEmpty = true
        }
      } else {
        cleanedLines.append(line)
        lastWasEmpty = false
      }
    }
    return cleanedLines.joined(separator: "\n").trimmingCharacters(in: .whitespacesAndNewlines)
  }
}

// MARK: - Epic Library Enrichment Helper

public enum EpicLibraryMerge {
  private static let catalogKeys: Set<String> = [
    "shortDescription", "description", "releaseDate", "storeURL", "iconURL",
    "capsuleURL", "heroURL", "bannerURL", "logoURL", "developers", "publishers",
    "genres", "categories", "supportedLanguages", "languages", "supported_languages",
    "metadataComplete", "title", "epicNamespace", "epicOfferID", "epicProductSlug"
  ]

  public static func needsEnrichment(_ game: Game) -> Bool {
    guard game.store == .epic else { return false }
    let meta = game.metadata ?? [:]
    if meta["metadataComplete"] == .bool(true) { return false }
    if meta["isDLC"] == .bool(true) || meta["libraryKind"] == .string("dlc") || meta["libraryKind"] == .string("tool") { return false }
    if GameDeduplication.isDLCItem(game) { return false }
    let hasDesc = (meta["description"]?.foundation as? String)?.isEmpty == false || (meta["shortDescription"]?.foundation as? String)?.isEmpty == false
    let hasBanner = (meta["bannerURL"]?.foundation as? String)?.isEmpty == false || (meta["heroURL"]?.foundation as? String)?.isEmpty == false
    return !hasDesc || !hasBanner
  }

  public static func enrich(_ metadata: [String: JSONValue], gameID: String, in state: inout LibraryState) {
    guard let index = state.games.firstIndex(where: { $0.store == .epic && ($0.storeID == gameID || $0.id == gameID) }) else { return }
    var combined = state.games[index].metadata ?? [:]
    for (key, value) in metadata where catalogKeys.contains(key) {
      combined[key] = value
    }
    state.games[index].metadata = combined

    // Update capsule artwork if available and valid https
    if case .string(let image) = metadata["capsuleURL"], let url = URL(string: image), url.scheme == "https" {
      state.games[index].artworkURL = image
    }

    // Update title if placeholder or missing
    if let titleVal = metadata["title"]?.foundation as? String, !titleVal.isEmpty {
      let curTitle = state.games[index].title.trimmingCharacters(in: .whitespacesAndNewlines)
      if curTitle.isEmpty || curTitle == gameID {
        state.games[index].title = titleVal
      }
    }
  }
}

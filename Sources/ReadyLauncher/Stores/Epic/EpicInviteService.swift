// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import LauncherCore

enum EpicInviteKind: String, Codable, Sendable {
  case lobby, session, custom

  var title: String {
    switch self {
    case .lobby: return loc("Invito a una lobby Epic")
    case .session: return loc("Invito a una partita Epic")
    case .custom: return loc("Invito personalizzato Epic")
    }
  }
}

struct EpicInviteEvent: Decodable, Sendable {
  enum State: String, Decodable, Sendable {
    case idle, connecting, live, configuration, loginRequired, needsUser, wrongAccount, unavailable, invite
  }
  let state: State
  let kind: EpicInviteKind?
  let key: String?
  let sender: String?

  var notification: [String:Any]? {
    guard state == .invite, let kind, let key, Self.isHex(key, length:64) else { return nil }
    var event:[String:Any] = ["kind":kind.rawValue, "key":key]
    if let sender, Self.isHex(sender, length:32) { event["sender"] = sender }
    return event
  }

  static func isHex(_ value:String, length:Int) -> Bool {
    value.utf8.count == length && value.utf8.allSatisfy { (48...57).contains($0) || (97...102).contains($0) }
  }
}

/// The signed bundle provides the routing table. A worker cannot supply or
/// change another product's display name, deployment or installation priority.
struct EpicInviteProduct: Decodable, Equatable {
  let deployment: String
  let title: String
  let artifacts: [String]

  static let standard = EpicInviteProduct(deployment:"", title:"Epic Games", artifacts:[])

  static func packaged(in bundle: Bundle = .main) -> [EpicInviteProduct] {
    guard let url = bundle.url(forResource:"ReadyEpicInviteProducts", withExtension:"json") else { return [.standard] }
    guard let data = try? Data(contentsOf:url) else { return [] }
    return read(data)
  }

  static func read(_ data: Data) -> [EpicInviteProduct] {
    guard data.count <= 256 * 1024,
          let products = try? JSONDecoder().decode([EpicInviteProduct].self, from:data),
          !products.isEmpty else { return [] }
    var seen = Set<String>()
    for item in products {
      guard !item.deployment.isEmpty, item.deployment.utf8.count <= 64,
            item.deployment.utf8.allSatisfy({ (65...90).contains($0) || (97...122).contains($0) ||
              (48...57).contains($0) || $0 == 45 || $0 == 95 }),
            seen.insert(item.deployment).inserted, !item.title.trimmingCharacters(in:.whitespacesAndNewlines).isEmpty,
            item.title.utf8.count <= 160, item.title.rangeOfCharacter(from:.controlCharacters) == nil,
            item.artifacts.allSatisfy({ !$0.isEmpty && $0.utf8.count <= 256 }) else { return [] }
    }
    return products
  }

  func installedTitle(in games: [Game], profile: UUID) -> String? {
    for name in artifacts {
      if let game = games.first(where:{ $0.store == .epic && $0.storeID == name &&
          ($0.profileIDs?.contains(profile) ?? true) && $0.variants.contains(where:{ $0.installed }) }),
          !game.title.isEmpty { return game.title }
    }
    return nil
  }
}

/// One independent EOS session per authorized deployment. Keep the consent
/// action scoped to the game the user chose, even when other workers reconnect.
@MainActor final class EpicInviteService {
  let products: [EpicInviteProduct]
  private let workers: [EpicInviteWorker]
  var onInvite: (([String:Any]) -> Void)?
  var onChange: (() -> Void)?
  var installedTitle: ((EpicInviteProduct) -> String?)?
  var available: Bool { workers.first?.available == true }
  var state: EpicInviteEvent.State { workers.first?.state ?? .configuration }

  init(executable: URL = Bundle.main.bundleURL.appendingPathComponent("Contents/MacOS/ReadyEpicInvites"),
       products: [EpicInviteProduct] = EpicInviteProduct.packaged()) {
    self.products = products
    self.workers = products.map { EpicInviteWorker(executable:executable, deployment:$0.deployment) }
    for (product,worker) in zip(products,workers) {
      worker.onChange = { [weak self] in self?.onChange?() }
      worker.onInvite = { [weak self] event in
        guard let self else { return }
        var notification = event
        if !product.deployment.isEmpty {
          notification["deployment"] = product.deployment
          notification["title"] = self.installedTitle?(product) ?? product.title
        }
        self.onInvite?(notification)
      }
    }
  }

  func status(at index: Int) -> EpicInviteEvent.State {
    workers.indices.contains(index) ? workers[index].state : .configuration
  }

  func stop() { workers.forEach { $0.stop() } }

  func connect(account: String, interactive: Bool, createUser: Bool = false, index: Int = 0) {
    if interactive {
      guard workers.indices.contains(index) else { return }
      workers[index].connect(account:account, interactive:true, createUser:createUser)
    } else {
      for worker in workers { worker.connect(account:account, interactive:false) }
    }
  }
}

/// One private pipe per worker. No store credentials, client secrets or
/// account identifiers in process arguments, the environment or logs.
@MainActor private final class EpicInviteWorker {
  private let deployment: String
  private let executable: URL
  private var worker: Process?
  private var input: Pipe?
  private var epoch = UUID()
  private var owner: String?
  private(set) var state: EpicInviteEvent.State = .idle
  var onInvite: (([String:Any]) -> Void)?
  var onChange: (() -> Void)?

  init(executable: URL, deployment: String) {
    self.deployment = deployment
    self.executable = executable
  }

  var available: Bool { FileManager.default.isExecutableFile(atPath: executable.path) }

  func stop() {
    epoch = UUID()
    owner = nil
    try? input?.fileHandleForWriting.close()
    input = nil
    worker = nil
    state = .idle
  }

  deinit { try? input?.fileHandleForWriting.close() }

  func connect(account: String, interactive: Bool, createUser: Bool = false) {
    let id = account.lowercased()
    guard available, EpicInviteEvent.isHex(id, length:32),
          interactive || owner != id else { return }
    let allowCreation = createUser && interactive && state == .needsUser && owner == id
    stop()
    owner = id
    let generation = epoch
    let process = Process(), request = Pipe(), response = Pipe()
    process.executableURL = executable
    process.standardInput = request
    process.standardOutput = response
    process.standardError = FileHandle.nullDevice
    process.environment = ["HOME":NSHomeDirectory(), "TMPDIR":NSTemporaryDirectory(), "PATH":"/usr/bin:/bin"]
    do {
      var data = try JSONSerialization.data(withJSONObject:["account":id, "interactive":interactive, "createUser":allowCreation, "deployment":deployment])
      data.append(10)
      // Write before launch. The request fits in an empty pipe even when
      // the worker cannot be started, and cannot race an early process exit.
      try request.fileHandleForWriting.write(contentsOf:data)
      try process.run()
    } catch {
      state = .unavailable
      onChange?()
      return
    }
    input = request
    worker = process
    state = .connecting
    onChange?()
    DispatchQueue.global(qos:.utility).async { [weak self] in
      let stream = response.fileHandleForReading
      defer {
        try? stream.close()
        DispatchQueue.main.async { [weak self] in
          guard let self, self.epoch == generation else { return }
          self.worker = nil
          self.input = nil
          if [.live,.connecting].contains(self.state) {
            self.state = .unavailable
            self.onChange?()
          }
        }
      }
      var buffer = Data()
      while true {
        let chunk = stream.availableData
        guard !chunk.isEmpty else { return }
        buffer.append(chunk)
        guard buffer.count <= 65536 else { return }
        while let end = buffer.firstIndex(of:10) {
          let line = buffer[..<end]
          guard let next = try? JSONDecoder().decode(EpicInviteEvent.self, from:line) else { return }
          buffer.removeSubrange(...end)
          DispatchQueue.main.async { [weak self] in
            guard let self, self.epoch == generation else { return }
            if next.state == .invite {
              if self.state == .live, let event = next.notification { self.onInvite?(event) }
            } else if self.state != next.state {
              self.state = next.state
              self.onChange?()
            }
          }
        }
      }
    }
  }
}

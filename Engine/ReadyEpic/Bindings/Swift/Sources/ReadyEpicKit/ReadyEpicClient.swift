// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import ReadyEpic

public struct ReadyEpicError: Error, LocalizedError, Sendable {
  public let code: String
  public let message: String
  public let status: Int?

  public var errorDescription: String? { message }
}

/// All requests are independent. Use a background task to avoid blocking UI.
public final class ReadyEpicClient: Sendable {
  private final class Callbacks {
    let cancelled: (@Sendable () -> Bool)?
    let progress: (@Sendable (UInt64, UInt64, UInt64) -> Void)?

    init(cancelled: (@Sendable () -> Bool)?, progress: (@Sendable (UInt64, UInt64, UInt64) -> Void)?) {
      self.cancelled = cancelled
      self.progress = progress
    }
  }

  public init() throws {
    guard ready_epic_abi_version() == READY_EPIC_ABI_VERSION else {
      throw ReadyEpicError(code: "abi_mismatch", message: "ReadyEpic ABI version mismatch", status: nil)
    }
  }

  /// Keep credentials and launch responses within the profile's private data
  /// path. The returned envelope is the same JSON shape as StoreClient results.
  public func request(
    _ operation: String, credentials: Data?, options: Data, oauthConfiguration: Data? = nil,
    cancelled: (@Sendable () -> Bool)? = nil,
    progress: (@Sendable (UInt64, UInt64, UInt64) -> Void)? = nil
  ) throws -> Data {
    guard !operation.isEmpty, operation.utf8.count <= 64, !operation.utf8.contains(0) else {
      throw ReadyEpicError(code: "invalid_request", message: "Invalid ReadyEpic operation", status: nil)
    }

    let credentialData = credentials ?? Data()
    let configurationData = oauthConfiguration ?? Data()
    let callbacks = Callbacks(cancelled: cancelled, progress: progress)
    let context = Unmanaged.passRetained(callbacks)
    defer { context.release() }
    var result: UnsafeMutablePointer<UInt8>?
    var resultSize = 0
    let status = operation.withCString { name in
      credentialData.withUnsafeBytes { account in
        options.withUnsafeBytes { arguments in
          configurationData.withUnsafeBytes { configuration in
            ready_epic_execute_controlled(
              name, credentials == nil ? nil : account.bindMemory(to: UInt8.self).baseAddress, account.count,
              arguments.bindMemory(to: UInt8.self).baseAddress, arguments.count,
              oauthConfiguration == nil ? nil : configuration.bindMemory(to: UInt8.self).baseAddress,
              configuration.count,
              { context in
                guard let context else { return 1 }
                let callback = Unmanaged<Callbacks>.fromOpaque(context).takeUnretainedValue().cancelled
                return callback?() == true ? 1 : 0
              },
              { context, written, total, network in
                guard let context else { return }
                let callback = Unmanaged<Callbacks>.fromOpaque(context).takeUnretainedValue().progress
                callback?(written, total, network)
              },
              context.toOpaque(), &result, &resultSize)
          }
        }
      }
    }
    guard status == 0, let result else {
      throw ReadyEpicError(code: "internal_error", message: "ReadyEpic did not provide a response", status: nil)
    }
    defer { ready_epic_free(result, resultSize) }

    let data = Data(bytes: result, count: resultSize)
    guard let envelope = try? JSONSerialization.jsonObject(with: data) as? [String: Any],
          let type = envelope["type"] as? String else {
      throw ReadyEpicError(code: "invalid_response", message: "Invalid ReadyEpic response", status: nil)
    }
    if type == "error" {
      throw ReadyEpicError(code: envelope["code"] as? String ?? "internal_error",
                           message: envelope["message"] as? String ?? "The Epic operation failed",
                           status: envelope["status"] as? Int)
    }
    return data
  }
}

// SPDX-License-Identifier: GPL-3.0-only

import Foundation
import ReadySteam

/// Typed error code corresponding to `rs_error_t` in `ReadySteamTypes.h`.
public enum ReadySteamErrorCode: Sendable, Equatable, Hashable {
    case invalidArg
    case abiMismatch
    case notInitialized
    case busy
    case cancelled
    case timeout
    case network
    case disconnected
    case notOnline
    case rateLimited
    case authRequired
    case authFailed
    case invalidGuardCode
    case credentialsRejected
    case remoteKick
    case notAuthorized
    case accountMismatch
    case profileIsolation
    case protocolError
    case cloudConflict
    case cloudVersionChanged
    case cloudIntegrity
    case cloudTooLarge
    case io
    case internalError
    case notImplemented
    case notFound
    case alreadyExists
    case notAFriend
    case requestNoLongerPending
    case inviteExpired
    case gameJoinNotPublished
    case achievementSchemaChanged
    case chatSendRejected
    case unknown(Int32)

    public init(rawValue: Int32) {
        switch rawValue {
        case RS_ERR_INVALID_ARG: self = .invalidArg
        case RS_ERR_ABI_MISMATCH: self = .abiMismatch
        case RS_ERR_NOT_INITIALIZED: self = .notInitialized
        case RS_ERR_BUSY: self = .busy
        case RS_ERR_CANCELLED: self = .cancelled
        case RS_ERR_TIMEOUT: self = .timeout
        case RS_ERR_NETWORK: self = .network
        case RS_ERR_DISCONNECTED: self = .disconnected
        case RS_ERR_NOT_ONLINE: self = .notOnline
        case RS_ERR_RATE_LIMITED: self = .rateLimited
        case RS_ERR_AUTH_REQUIRED: self = .authRequired
        case RS_ERR_AUTH_FAILED: self = .authFailed
        case RS_ERR_INVALID_GUARD_CODE: self = .invalidGuardCode
        case RS_ERR_CREDENTIALS_REJECTED: self = .credentialsRejected
        case RS_ERR_REMOTE_KICK: self = .remoteKick
        case RS_ERR_NOT_AUTHORIZED: self = .notAuthorized
        case RS_ERR_ACCOUNT_MISMATCH: self = .accountMismatch
        case RS_ERR_PROFILE_ISOLATION: self = .profileIsolation
        case RS_ERR_PROTOCOL: self = .protocolError
        case RS_ERR_CLOUD_CONFLICT: self = .cloudConflict
        case RS_ERR_CLOUD_VERSION_CHANGED: self = .cloudVersionChanged
        case RS_ERR_CLOUD_INTEGRITY: self = .cloudIntegrity
        case RS_ERR_CLOUD_TOO_LARGE: self = .cloudTooLarge
        case RS_ERR_IO: self = .io
        case RS_ERR_INTERNAL: self = .internalError
        case RS_ERR_NOT_IMPLEMENTED: self = .notImplemented
        case RS_ERR_NOT_FOUND: self = .notFound
        case RS_ERR_ALREADY_EXISTS: self = .alreadyExists
        case RS_ERR_NOT_A_FRIEND: self = .notAFriend
        case RS_ERR_REQUEST_NO_LONGER_PENDING: self = .requestNoLongerPending
        case RS_ERR_INVITE_EXPIRED: self = .inviteExpired
        case RS_ERR_GAME_JOIN_NOT_PUBLISHED: self = .gameJoinNotPublished
        case RS_ERR_ACHIEVEMENT_SCHEMA_CHANGED: self = .achievementSchemaChanged
        case RS_ERR_CHAT_SEND_REJECTED: self = .chatSendRejected
        default: self = .unknown(rawValue)
        }
    }

    public var rawValue: Int32 {
        switch self {
        case .invalidArg: return RS_ERR_INVALID_ARG
        case .abiMismatch: return RS_ERR_ABI_MISMATCH
        case .notInitialized: return RS_ERR_NOT_INITIALIZED
        case .busy: return RS_ERR_BUSY
        case .cancelled: return RS_ERR_CANCELLED
        case .timeout: return RS_ERR_TIMEOUT
        case .network: return RS_ERR_NETWORK
        case .disconnected: return RS_ERR_DISCONNECTED
        case .notOnline: return RS_ERR_NOT_ONLINE
        case .rateLimited: return RS_ERR_RATE_LIMITED
        case .authRequired: return RS_ERR_AUTH_REQUIRED
        case .authFailed: return RS_ERR_AUTH_FAILED
        case .invalidGuardCode: return RS_ERR_INVALID_GUARD_CODE
        case .credentialsRejected: return RS_ERR_CREDENTIALS_REJECTED
        case .remoteKick: return RS_ERR_REMOTE_KICK
        case .notAuthorized: return RS_ERR_NOT_AUTHORIZED
        case .accountMismatch: return RS_ERR_ACCOUNT_MISMATCH
        case .profileIsolation: return RS_ERR_PROFILE_ISOLATION
        case .protocolError: return RS_ERR_PROTOCOL
        case .cloudConflict: return RS_ERR_CLOUD_CONFLICT
        case .cloudVersionChanged: return RS_ERR_CLOUD_VERSION_CHANGED
        case .cloudIntegrity: return RS_ERR_CLOUD_INTEGRITY
        case .cloudTooLarge: return RS_ERR_CLOUD_TOO_LARGE
        case .io: return RS_ERR_IO
        case .internalError: return RS_ERR_INTERNAL
        case .notImplemented: return RS_ERR_NOT_IMPLEMENTED
        case .notFound: return RS_ERR_NOT_FOUND
        case .alreadyExists: return RS_ERR_ALREADY_EXISTS
        case .notAFriend: return RS_ERR_NOT_A_FRIEND
        case .requestNoLongerPending: return RS_ERR_REQUEST_NO_LONGER_PENDING
        case .inviteExpired: return RS_ERR_INVITE_EXPIRED
        case .gameJoinNotPublished: return RS_ERR_GAME_JOIN_NOT_PUBLISHED
        case .achievementSchemaChanged: return RS_ERR_ACHIEVEMENT_SCHEMA_CHANGED
        case .chatSendRejected: return RS_ERR_CHAT_SEND_REJECTED
        case .unknown(let code): return code
        }
    }
}

/// Failure sub-reason corresponding to `rs_failure_reason_t`.
public enum ReadySteamFailureReason: Sendable, Equatable, Hashable {
    case none
    case umResult
    case umJobFailed
    case umTimeout
    case umJobCancelled
    case unknown(UInt32)

    public init(rawValue: UInt32) {
        switch rawValue {
        case RS_FAIL_REASON_NONE: self = .none
        case RS_FAIL_REASON_UM_RESULT: self = .umResult
        case RS_FAIL_REASON_UM_JOB_FAILED: self = .umJobFailed
        case RS_FAIL_REASON_UM_TIMEOUT: self = .umTimeout
        case RS_FAIL_REASON_UM_JOB_CANCELLED: self = .umJobCancelled
        default: self = .unknown(rawValue)
        }
    }

    public var rawValue: UInt32 {
        switch self {
        case .none: return RS_FAIL_REASON_NONE
        case .umResult: return RS_FAIL_REASON_UM_RESULT
        case .umJobFailed: return RS_FAIL_REASON_UM_JOB_FAILED
        case .umTimeout: return RS_FAIL_REASON_UM_TIMEOUT
        case .umJobCancelled: return RS_FAIL_REASON_UM_JOB_CANCELLED
        case .unknown(let value): return value
        }
    }
}

/// Rich error mapped from `rs_error_t` and `rs_result_info_t`.
public struct ReadySteamError: Error, Sendable, Equatable, LocalizedError {
    public let code: ReadySteamErrorCode
    public let rawCode: Int32
    public let steamEResult: UInt32
    public let failureReason: ReadySteamFailureReason
    public let detailCode: String
    public let retryAfterSec: UInt32

    public init(
        code: ReadySteamErrorCode,
        steamEResult: UInt32 = 0,
        failureReason: ReadySteamFailureReason = .none,
        detailCode: String = "",
        retryAfterSec: UInt32 = 0
    ) {
        self.code = code
        self.rawCode = code.rawValue
        self.steamEResult = steamEResult
        self.failureReason = failureReason
        self.detailCode = detailCode
        self.retryAfterSec = retryAfterSec
    }

    public init(rawError: rs_error_t, detailCode: String = "") {
        self.init(
            code: ReadySteamErrorCode(rawValue: rawError),
            detailCode: detailCode
        )
    }

    internal init(resultInfo: rs_result_info_t) {
        let detail = decodeFixedCString(resultInfo.detail_code)
        self.init(
            code: ReadySteamErrorCode(rawValue: resultInfo.error),
            steamEResult: resultInfo.steam_eresult,
            failureReason: ReadySteamFailureReason(rawValue: resultInfo.reason_enum),
            detailCode: detail,
            retryAfterSec: resultInfo.retry_after_sec
        )
    }

    public var errorDescription: String? {
        var parts = ["ReadySteamError(\(code), raw=\(rawCode)"]
        if steamEResult != 0 {
            parts.append("eresult=\(steamEResult)")
        }
        if failureReason != .none {
            parts.append("reason=\(failureReason)")
        }
        if retryAfterSec != 0 {
            parts.append("retryAfter=\(retryAfterSec)s")
        }
        if !detailCode.isEmpty {
            parts.append("detail=\(detailCode)")
        }
        return parts.joined(separator: ", ") + ")"
    }
}

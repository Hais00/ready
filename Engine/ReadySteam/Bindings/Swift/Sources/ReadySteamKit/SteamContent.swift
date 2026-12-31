// SPDX-License-Identifier: GPL-3.0-only

import Foundation

public enum SteamContentMode: UInt32, Sendable {
    case install = 0
    case update = 1
    case verify = 2
    case importInstallation = 3
    case resolveLaunch = 4
    case inspectUpdate = 5
}

public struct SteamContentIdentity: Sendable {
    public let device: UInt64
    public let inode: UInt64
    public let volumeUUID: String?

    public init(device: UInt64, inode: UInt64, volumeUUID: String? = nil) {
        self.device = device
        self.inode = inode
        self.volumeUUID = volumeUUID
    }
}

public struct SteamContentRequest: Sendable {
    public let plan: InstallPlanRequest
    public let expectedPlanFingerprint: String
    public let steamID: UInt64
    public let target: URL
    public let stateRoot: URL
    public let jobID: UUID
    public let variantID: String?
    public let mode: SteamContentMode
    public let reservedBytes: UInt64?
    public let targetIdentity: SteamContentIdentity?
    public let previousPlanFingerprint: String?

    public init(plan: InstallPlanRequest, expectedPlanFingerprint: String, steamID: UInt64, target: URL,
                stateRoot: URL, jobID: UUID, variantID: String? = nil, mode: SteamContentMode = .install,
                reservedBytes: UInt64? = nil, targetIdentity: SteamContentIdentity? = nil,
                previousPlanFingerprint: String? = nil) {
        self.plan = plan
        self.expectedPlanFingerprint = expectedPlanFingerprint
        self.steamID = steamID
        self.target = target
        self.stateRoot = stateRoot
        self.jobID = jobID
        self.variantID = variantID
        self.mode = mode
        self.reservedBytes = reservedBytes
        self.targetIdentity = targetIdentity
        self.previousPlanFingerprint = previousPlanFingerprint
    }
}

public struct SteamContentProgress: Sendable {
    public let phase: String
    public let bytesCompleted: UInt64
    public let bytesTotal: UInt64
    public let networkBytesReceived: UInt64
}

public struct SteamContentResult: Sendable {
    /// JSON with verified manifest IDs and resolved launch variants.
    public let data: Data
}

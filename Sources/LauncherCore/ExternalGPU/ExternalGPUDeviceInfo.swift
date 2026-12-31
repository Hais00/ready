// SPDX-License-Identifier: GPL-3.0-only
import Foundation

/// Immutable hardware identity of an external GPU.
public struct ExternalGPUDeviceInfo: Equatable, Codable, Sendable {
    public let vendorID: UInt32
    public let deviceID: UInt32
    public let pciRegistryID: UInt64
    public let pciBus: UInt32
    public let pciSlot: String
    public let isTunnelled: Bool

    public init(
        vendorID: UInt32,
        deviceID: UInt32,
        pciRegistryID: UInt64,
        pciBus: UInt32,
        pciSlot: String,
        isTunnelled: Bool
    ) {
        self.vendorID = vendorID
        self.deviceID = deviceID
        self.pciRegistryID = pciRegistryID
        self.pciBus = pciBus
        self.pciSlot = pciSlot
        self.isTunnelled = isTunnelled
    }

    public var pciID: String {
        String(format: "%04x:%04x", vendorID, deviceID)
    }

}

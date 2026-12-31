// SPDX-License-Identifier: GPL-3.0-only
import Foundation

/// Protocol abstracting external GPU hardware monitoring for dependency injection and mocking.
public protocol ExternalGPUMonitoring: AnyObject {
    var delegate: ExternalGPULifecycleDelegate? { get set }
    var isConnected: Bool { get }
    var connectedDevice: ExternalGPUDeviceInfo? { get }
    func supports(_ device: ExternalGPUDeviceInfo) -> Bool
    func startMonitoring() throws
    func stopMonitoring()
}

public extension ExternalGPUMonitoring {
    func supports(_ device: ExternalGPUDeviceInfo) -> Bool {
        device.isTunnelled
    }
}

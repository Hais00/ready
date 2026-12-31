// SPDX-License-Identifier: GPL-3.0-only
import Foundation

/// Lifecycle delegate notifying listeners of external GPU hardware connection, departure,
/// and fallback snapshot preparation.
public protocol ExternalGPULifecycleDelegate: AnyObject {
    func externalGPUDidConnect(device: ExternalGPUDeviceInfo)
    func externalGPUDidDisconnect(device: ExternalGPUDeviceInfo)
    func externalGPUWillFallback(snapshot: ReadyShellSnapshot)
}

/// Interface for UI hosts capable of providing and restoring high-level shell state snapshots.
public protocol UIStateSnapshotProviding: AnyObject {
    func captureSnapshot() -> ReadyShellSnapshot
    func restoreSnapshot(_ snapshot: ReadyShellSnapshot)
}

/// Interface for the Vulkan UI engine hosted on external GPU hardware.
public protocol VulkanUIHosting: UIStateSnapshotProviding {
    var isReadyToPresent: Bool { get }
    func prepareSurface(for device: ExternalGPUDeviceInfo, completion: @escaping (Result<Void, Error>) -> Void)
    func teardownSurface(completion: (() -> Void)?)
}

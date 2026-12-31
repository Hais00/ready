// SPDX-License-Identifier: GPL-3.0-only
import Foundation

/// Delegate protocol receiving state change and fallback notifications from the coordinator.
public protocol ExternalGPUCoordinatorDelegate: AnyObject {
    func coordinatorStateDidChange(from oldState: ExternalGPUCoordinatorState, to newState: ExternalGPUCoordinatorState)
    func coordinatorWillFallbackToNative(snapshot: ReadyShellSnapshot)
    func coordinatorDidFallbackToNative()
    func coordinatorDidActivateVulkan()
}

/// Production Dual-UI coordinator managing state transitions, snapshot capture/restoration,
/// and non-blocking zero-deadlock fallback between native Metal/AppKit and external eGPU Vulkan.
public final class ExternalGPUCoordinator: ExternalGPULifecycleDelegate {
    private let stateLock = NSLock()
    private let executionQueue: DispatchQueue
    private let mainQueue: DispatchQueue

    public let monitor: ExternalGPUMonitoring
    public weak var nativeUI: UIStateSnapshotProviding?
    public weak var vulkanUI: VulkanUIHosting?
    public weak var delegate: ExternalGPUCoordinatorDelegate?

    private var _state: ExternalGPUCoordinatorState = .nativeMetalOnly
    private var _activeDevice: ExternalGPUDeviceInfo?
    private var _latestSnapshot: ReadyShellSnapshot = .default()
    private var transitionGeneration: UInt64 = 0

    public var currentState: ExternalGPUCoordinatorState {
        stateLock.lock()
        defer { stateLock.unlock() }
        return _state
    }

    public var activeDevice: ExternalGPUDeviceInfo? {
        stateLock.lock()
        defer { stateLock.unlock() }
        return _activeDevice
    }

    public var latestSnapshot: ReadyShellSnapshot {
        stateLock.lock()
        defer { stateLock.unlock() }
        return _latestSnapshot
    }

    public var isVulkanActive: Bool {
        currentState == .vulkanActive
    }

    public init(
        monitor: ExternalGPUMonitoring,
        nativeUI: UIStateSnapshotProviding? = nil,
        vulkanUI: VulkanUIHosting? = nil,
        executionQueue: DispatchQueue = DispatchQueue(label: "ready.launcher.egpu.coordinator", qos: .userInitiated),
        mainQueue: DispatchQueue = .main
    ) {
        self.monitor = monitor
        self.nativeUI = nativeUI
        self.vulkanUI = vulkanUI
        self.executionQueue = executionQueue
        self.mainQueue = mainQueue

        self.monitor.delegate = self
    }

    public func start() throws {
        try monitor.startMonitoring()
    }

    public func stop() {
        monitor.stopMonitoring()
        forceFallbackToNative(reason: "Coordinator stopped")
    }

    // MARK: - ExternalGPULifecycleDelegate Implementation

    public func externalGPUDidConnect(device: ExternalGPUDeviceInfo) {
        executionQueue.async { [weak self] in
            guard let self = self else { return }
            guard device.isTunnelled, self.monitor.supports(device) else {
                // Reject non-matching or non-tunnelled GPUs
                return
            }

            self.stateLock.lock()
            guard self._state == .nativeMetalOnly || self._state == .fallingBackToNative else {
                self.stateLock.unlock()
                return
            }

            self.transitionGeneration += 1
            let generation = self.transitionGeneration
            self._activeDevice = device

            // Capture initial snapshot from Native UI
            if let native = self.nativeUI {
                self._latestSnapshot = native.captureSnapshot()
            }
            let snapshot = self._latestSnapshot

            let oldState = self._state
            self._state = .transitioningToVulkan
            self.stateLock.unlock()

            self.notifyStateChange(from: oldState, to: .transitioningToVulkan)

            // Trigger asynchronous Vulkan preparation
            if let vulkan = self.vulkanUI {
                vulkan.prepareSurface(for: device) { [weak self] result in
                    guard let self = self else { return }
                    self.executionQueue.async {
                        self.stateLock.lock()
                        guard self.transitionGeneration == generation,
                              self._state == .transitioningToVulkan else {
                            self.stateLock.unlock()
                            return
                        }
                        self.stateLock.unlock()

                        switch result {
                        case .success:
                            self.vulkanEngineDidBecomeReady(snapshot: snapshot)
                        case .failure(let error):
                            self.vulkanEngineDidFail(error: error)
                        }
                    }
                }
            }
        }
    }

    public func externalGPUDidDisconnect(device: ExternalGPUDeviceInfo) {
        executionQueue.async { [weak self] in
            self?.executeInstantFallback(reason: "eGPU disconnected: \(device.deviceID)")
        }
    }

    public func externalGPUWillFallback(snapshot: ReadyShellSnapshot) {
        // Dispatched during fallback execution
    }

    // MARK: - Vulkan Engine Callbacks

    public func vulkanEngineDidBecomeReady(snapshot: ReadyShellSnapshot) {
        executionQueue.async { [weak self] in
            guard let self = self else { return }
            self.stateLock.lock()
            guard self._state == .transitioningToVulkan else {
                self.stateLock.unlock()
                return
            }

            // Restore snapshot to Vulkan UI
            self.vulkanUI?.restoreSnapshot(snapshot)

            let oldState = self._state
            self._state = .vulkanActive
            self.stateLock.unlock()

            self.notifyStateChange(from: oldState, to: .vulkanActive)
            self.mainQueue.async {
                self.delegate?.coordinatorDidActivateVulkan()
            }
        }
    }

    public func vulkanEngineDidFail(error: Error) {
        executionQueue.async { [weak self] in
            self?.executeInstantFallback(reason: "Vulkan engine initialization failed: \(error.localizedDescription)")
        }
    }

    public func vulkanEngineDidLoseDevice(reason: String) {
        executionQueue.async { [weak self] in
            self?.executeInstantFallback(reason: "Vulkan device lost: \(reason)")
        }
    }

    public func forceFallbackToNative(reason: String) {
        executionQueue.async { [weak self] in
            self?.executeInstantFallback(reason: reason)
        }
    }

    // MARK: - Private Fallback & Teardown Execution

    private func executeInstantFallback(reason: String) {
        stateLock.lock()
        guard _state == .vulkanActive || _state == .transitioningToVulkan else {
            stateLock.unlock()
            return
        }

        self.transitionGeneration += 1
        _activeDevice = nil

        // Step 1: Capture latest snapshot from Vulkan UI (or use cached snapshot)
        if let vulkan = self.vulkanUI {
            _latestSnapshot = vulkan.captureSnapshot()
        }
        let fallbackSnapshot = _latestSnapshot

        let oldState = _state
        _state = .fallingBackToNative
        stateLock.unlock()

        notifyStateChange(from: oldState, to: .fallingBackToNative)

        // Step 2: Immediate fallback on Main Queue for AppKit
        mainQueue.async { [weak self] in
            guard let self = self else { return }
            self.delegate?.coordinatorWillFallbackToNative(snapshot: fallbackSnapshot)
            self.nativeUI?.restoreSnapshot(fallbackSnapshot)

            self.stateLock.lock()
            let prior = self._state
            self._state = .nativeMetalOnly
            self.stateLock.unlock()

            self.delegate?.coordinatorStateDidChange(from: prior, to: .nativeMetalOnly)
            self.delegate?.coordinatorDidFallbackToNative()
        }

        // Step 3: Asynchronously tear down Vulkan resources in background without blocking Main Thread.
        // Never call vkDeviceWaitIdle or block synchronously on disconnected hardware!
        DispatchQueue.global(qos: .utility).async { [weak self] in
            self?.vulkanUI?.teardownSurface(completion: nil)
        }
    }

    private func notifyStateChange(from oldState: ExternalGPUCoordinatorState, to newState: ExternalGPUCoordinatorState) {
        mainQueue.async { [weak self] in
            self?.delegate?.coordinatorStateDidChange(from: oldState, to: newState)
        }
    }
}

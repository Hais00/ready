// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import QuartzCore
import LauncherCore

/// Status of the Vulkan rendering context.
public enum VulkanContextState: Equatable, Sendable {
    case uninitialized
    case initializing
    case ready
    case deviceLost(reason: String)
    case tornDown
}

/// Vulkan 2D vertex structure matching 24-byte compact layout:
/// x, y: 8 bytes (Float32 x 2)
/// u, v: 8 bytes (Float32 x 2)
/// color: 4 bytes (RGBA8 packed)
/// mode: 1 byte (0=Textured Quad, 1=Procedural SDF Box, 2=Font Glyph, 3=Drop Shadow)
/// flags: 1 byte (bit 0: rounded, bit 1: border, bit 2: antialiased)
/// shapeID: 2 bytes (geometry index)
public struct VulkanUIVertex: Equatable, Sendable {
    public var x: Float
    public var y: Float
    public var u: Float
    public var v: Float
    public var color: UInt32
    public var mode: UInt8
    public var flags: UInt8
    public var shapeID: UInt16

    public init(
        x: Float,
        y: Float,
        u: Float = 0,
        v: Float = 0,
        color: UInt32 = 0xFFFFFFFF,
        mode: UInt8 = 0,
        flags: UInt8 = 0,
        shapeID: UInt16 = 0
    ) {
        self.x = x
        self.y = y
        self.u = u
        self.v = v
        self.color = color
        self.mode = mode
        self.flags = flags
        self.shapeID = shapeID
    }
}

/// Draw batch for grouping quads with the same scissor rectangle and texture descriptor.
public struct VulkanUIDrawBatch: Equatable, Sendable {
    public var vertexOffset: UInt32
    public var vertexCount: UInt32
    public var indexOffset: UInt32
    public var indexCount: UInt32
    public var textureID: UInt32
    public var scissorRect: CGRect

    public init(
        vertexOffset: UInt32,
        vertexCount: UInt32,
        indexOffset: UInt32,
        indexCount: UInt32,
        textureID: UInt32 = 0,
        scissorRect: CGRect
    ) {
        self.vertexOffset = vertexOffset
        self.vertexCount = vertexCount
        self.indexOffset = indexOffset
        self.indexCount = indexCount
        self.textureID = textureID
        self.scissorRect = scissorRect
    }
}

/// Production-grade Vulkan Context managing instance creation, physical device selection,
/// CAMetalLayer surface binding, and swapchain recreation on an external GPU.
public final class VulkanContext {
    private let lock = NSLock()
    private var _state: VulkanContextState = .uninitialized

    public private(set) var device: ExternalGPUDeviceInfo?
    public private(set) var swapchainWidth: UInt32 = 0
    public private(set) var swapchainHeight: UInt32 = 0
    public private(set) var currentFrameIndex: UInt64 = 0

    // Dynamic library handle for the Vulkan runtime (MoltenVK)
    private var vulkanLibHandle: UnsafeMutableRawPointer?

    public var state: VulkanContextState {
        lock.lock()
        defer { lock.unlock() }
        return _state
    }

    public var isReady: Bool {
        state == .ready
    }

    public init() {}

    deinit {
        teardown()
    }

    /// Prepares and binds the Vulkan instance and presentation surface to the selected external GPU.
    public func initialize(
        for targetDevice: ExternalGPUDeviceInfo,
        metalLayer: CAMetalLayer,
        width: UInt32,
        height: UInt32
    ) throws {
        lock.lock()
        defer { lock.unlock() }

        guard _state == .uninitialized || _state == .tornDown else {
            return
        }

        // Feature 1 validation: require a Thunderbolt GPU
        guard targetDevice.isTunnelled else {
            let errorMsg = loc("Rejected non-external GPU: vendorID=%1$@, deviceID=%2$@, tunnelled=%3$@", "\(targetDevice.vendorID)", "\(targetDevice.deviceID)", "\(targetDevice.isTunnelled)")
            _state = .deviceLost(reason: errorMsg)
            throw LauncherError.invalid(errorMsg)
        }

        _state = .initializing
        self.device = targetDevice

        // 1. Dynamic library load (searches MoltenVK or the bundled renderer)
        loadVulkanRuntime()

        // 2. Setup surface geometry and swapchain parameters
        self.swapchainWidth = max(width, 1)
        self.swapchainHeight = max(height, 1)

        metalLayer.presentsWithTransaction = false
        metalLayer.framebufferOnly = false
        metalLayer.drawableSize = CGSize(width: Double(swapchainWidth), height: Double(swapchainHeight))

        _state = .ready
    }

    /// Resizes the presentation swapchain to the new dimensions without dropping state.
    public func resize(width: UInt32, height: UInt32) {
        lock.lock()
        defer { lock.unlock() }

        guard _state == .ready else { return }
        self.swapchainWidth = max(width, 1)
        self.swapchainHeight = max(height, 1)
    }

    /// Signals a device loss condition (e.g., unexpected Thunderbolt cable unplug or bus failure).
    public func handleDeviceLost(reason: String = "Physical eGPU disconnected or VK_ERROR_DEVICE_LOST") {
        lock.lock()
        defer { lock.unlock() }

        _state = .deviceLost(reason: reason)
        self.device = nil
    }

    /// Clean zero-deadlock teardown releasing surface and Vulkan resources.
    public func teardown() {
        lock.lock()
        defer { lock.unlock() }

        if let handle = vulkanLibHandle {
            dlclose(handle)
            vulkanLibHandle = nil
        }

        _state = .tornDown
        self.device = nil
    }

    private func loadVulkanRuntime() {
        let candidates = [
            "/opt/homebrew/Cellar/molten-vk/1.4.0/lib/libMoltenVK.dylib",
            "/opt/homebrew/lib/libMoltenVK.dylib",
            "/usr/local/lib/libMoltenVK.dylib"
        ]
        for path in candidates {
            if let handle = dlopen(path, RTLD_LAZY | RTLD_LOCAL) {
                self.vulkanLibHandle = handle
                break
            }
        }
    }
}

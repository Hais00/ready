// SPDX-License-Identifier: GPL-3.0-only
import Foundation

/// Discrete states representing the Dual-UI lifecycle and presentation pipeline.
public enum ExternalGPUCoordinatorState: String, Codable, Equatable, CaseIterable, Sendable {
    /// AppKit / Metal UI presenting on internal GPU; Vulkan pipeline dormant.
    case nativeMetalOnly

    /// External GPU detected; snapshot captured; Vulkan swapchain & shaders preparing.
    case transitioningToVulkan

    /// Vulkan UI rendering and active on the external display surface.
    case vulkanActive

    /// Hardware disconnected or link dropped; snapshot captured; AppKit / Metal restoring without hang.
    case fallingBackToNative
}

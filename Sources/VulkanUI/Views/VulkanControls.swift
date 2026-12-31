// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import CoreGraphics

/// Reusable UI widget builders replicating Ready-macOS custom control styles 1:1.
public struct VulkanControls {

    // Color tokens matching ReadyShellStyle / MetalCanvas
    public static let backgroundDark: UInt32 = 0xFF141414
    public static let dockBackground: UInt32 = 0xE61B2226 // 0x1b2226 with 90% alpha
    public static let accentActive: UInt32 = 0xFF2A443B   // Emerald active tint
    public static let accentGreen: UInt32 = 0xFF98F5B9    // Light green highlight
    public static let buttonNeutral: UInt32 = 0xFF24292B
    public static let textPrimary: UInt32 = 0xFFE9F3EE
    public static let textSecondary: UInt32 = 0xFF96ABA5
    public static let borderSubtle: UInt32 = 0xFF2C3B38

    /// Creates a styled push button node.
    public static func makeButton(
        id: String,
        frame: CGRect,
        title: String? = nil,
        symbol: String? = nil,
        isActive: Bool = false,
        action: VulkanUIAction? = nil
    ) -> VulkanNode {
        let bg = isActive ? accentActive : buttonNeutral
        let textColor = isActive ? accentGreen : textPrimary
        let button = VulkanNode(
            id: id,
            frame: frame,
            cornerRadius: 12,
            backgroundColor: bg,
            borderColor: isActive ? accentGreen : borderSubtle,
            borderWidth: isActive ? 1.5 : 1.0,
            text: title,
            fontSize: 14,
            isBoldText: true,
            textColor: textColor,
            isInteractive: true,
            action: action
        )
        return button
    }

    /// Creates a toggle switch replicating `MetalToggleSwitch` (46x26 pt).
    public static func makeToggle(
        id: String,
        origin: CGPoint,
        isOn: Bool,
        action: VulkanUIAction? = nil
    ) -> VulkanNode {
        let toggleRect = CGRect(origin: origin, size: CGSize(width: 46, height: 26))
        let trackColor = isOn ? accentActive : 0xFF1F2628
        let toggle = VulkanNode(
            id: id,
            frame: toggleRect,
            cornerRadius: 13,
            backgroundColor: trackColor,
            borderColor: borderSubtle,
            borderWidth: 1.0,
            isInteractive: true,
            action: action
        )

        // Thumb knob (20x20 pt)
        let thumbX = isOn ? 22.0 : 3.0
        let thumbRect = CGRect(x: thumbX, y: 3.0, width: 20, height: 20)
        let thumb = VulkanNode(
            id: "\(id).thumb",
            frame: thumbRect,
            cornerRadius: 10,
            backgroundColor: textPrimary,
            shadowColor: 0x66000000,
            shadowBlur: 3.0,
            shadowOffset: CGSize(width: 0, height: 1)
        )
        toggle.addChild(thumb)
        return toggle
    }

    /// Creates a progress bar (height 6 pt).
    public static func makeProgressBar(
        id: String,
        frame: CGRect,
        progress: Double
    ) -> VulkanNode {
        let bar = VulkanNode(
            id: id,
            frame: frame,
            cornerRadius: 3,
            backgroundColor: 0xFF1B2226
        )

        let clamped = max(0.0, min(progress, 1.0))
        let fillW = max(frame.width * CGFloat(clamped), 6.0)
        let fill = VulkanNode(
            id: "\(id).fill",
            frame: CGRect(x: 0, y: 0, width: fillW, height: frame.height),
            cornerRadius: 3,
            backgroundColor: accentGreen
        )
        bar.addChild(fill)
        return bar
    }

    /// Creates a badge for platform tags (e.g. macOS / Windows).
    public static func makeBadge(
        id: String,
        origin: CGPoint,
        text: String
    ) -> VulkanNode {
        let paddingH: CGFloat = 8
        let height: CGFloat = 20
        let estWidth: CGFloat = CGFloat(text.count * 8) + paddingH * 2

        return VulkanNode(
            id: id,
            frame: CGRect(origin: origin, size: CGSize(width: estWidth, height: height)),
            cornerRadius: 6,
            backgroundColor: 0x991B2226,
            borderColor: borderSubtle,
            borderWidth: 1.0,
            text: text,
            fontSize: 11,
            isBoldText: true,
            textColor: textSecondary
        )
    }

    /// Creates a styled container card.
    public static func makeCard(
        id: String,
        frame: CGRect,
        isInteractive: Bool = false,
        action: VulkanUIAction? = nil
    ) -> VulkanNode {
        VulkanNode(
            id: id,
            frame: frame,
            cornerRadius: 14,
            backgroundColor: 0xFF1E2827,
            borderColor: borderSubtle,
            borderWidth: 1.0,
            shadowColor: 0x40000000,
            shadowBlur: 8,
            shadowOffset: CGSize(width: 0, height: 4),
            isInteractive: isInteractive,
            action: action
        )
    }
}

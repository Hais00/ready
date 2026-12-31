// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import CoreGraphics
import LauncherCore

/// Replicates Ready-macOS's 84pt top header bar in the Vulkan UI Scene Graph.
public final class VulkanHeaderView {
    public static let headerHeight: CGFloat = 84

    /// Builds the top header node hierarchy.
    public static func build(
        width: CGFloat,
        title: String,
        profileName: String = loc("Giocatore"),
        searchQuery: String = "",
        currentTimeText: String? = nil
    ) -> VulkanNode {
        let headerWidth = max(0, width - VulkanDockView.dockWidth)
        let header = VulkanNode(
            id: "header.container",
            frame: CGRect(x: VulkanDockView.dockWidth, y: 0, width: headerWidth, height: headerHeight),
            backgroundColor: 0xCC141414,
            borderColor: VulkanControls.borderSubtle,
            borderWidth: 0.5
        )

        let contentLeft: CGFloat = 40 // 112 - 72pt dock
        let contentWidth = max(0, headerWidth - contentLeft - 36)

        // 1. Title
        let titleNode = VulkanNode(
            id: "header.title",
            frame: CGRect(x: contentLeft, y: 25, width: max(0, contentWidth - 345), height: 34),
            text: title,
            fontSize: 23,
            isBoldText: true,
            textColor: VulkanControls.textPrimary
        )
        header.addChild(titleNode)

        // 2. Profile Name
        let profileNode = VulkanNode(
            id: "header.profile",
            frame: CGRect(x: max(0, headerWidth - 330), y: 29, width: 180, height: 27),
            text: profileName,
            fontSize: 14,
            isBoldText: true,
            textColor: VulkanControls.textPrimary
        )
        header.addChild(profileNode)

        // 3. Real-time Clock
        let timeString: String
        if let explicitTime = currentTimeText {
            timeString = explicitTime
        } else {
            let fmt = DateFormatter()
            fmt.dateFormat = "HH:mm"
            timeString = fmt.string(from: Date())
        }

        let clockNode = VulkanNode(
            id: "header.clock",
            frame: CGRect(x: max(0, headerWidth - 98), y: 28, width: 64, height: 25),
            text: timeString,
            fontSize: 16,
            isBoldText: true,
            textColor: VulkanControls.textPrimary
        )
        header.addChild(clockNode)

        // 4. Search query notification/subtitle if query active
        if !searchQuery.isEmpty {
            let searchLabel = VulkanNode(
                id: "header.searchSubtitle",
                frame: CGRect(x: contentLeft, y: 60, width: contentWidth, height: 20),
                text: loc("Risultati per “%1$@”", "\(searchQuery)"),
                fontSize: 13,
                isBoldText: false,
                textColor: VulkanControls.accentGreen
            )
            header.addChild(searchLabel)
        }

        return header
    }
}

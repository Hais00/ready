// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import CoreGraphics

/// Replicates Ready-macOS's 72pt persistent left dock in the Vulkan UI Scene Graph.
public final class VulkanDockView {
    public struct RunningGameItem: Equatable, Sendable {
        public let id: String
        public let title: String
        public let iconTextureID: UInt32?

        public init(id: String, title: String, iconTextureID: UInt32? = nil) {
            self.id = id
            self.title = title
            self.iconTextureID = iconTextureID
        }
    }

    public static let dockWidth: CGFloat = 72

    /// Builds the dock node hierarchy for a given viewport height.
    public static func build(
        height: CGFloat,
        activeSection: String,
        currentGameID: String? = nil,
        runningGames: [RunningGameItem] = [],
        socialUnreadCount: Int = 0
    ) -> VulkanNode {
        let dock = VulkanNode(
            id: "dock.container",
            frame: CGRect(x: 0, y: 0, width: dockWidth, height: height),
            backgroundColor: VulkanControls.dockBackground,
            borderColor: VulkanControls.borderSubtle,
            borderWidth: 0.5
        )

        // 1. Library button (top, y=20)
        let isLibraryActive = activeSection == "library"
        let libraryBtn = VulkanControls.makeButton(
            id: "nav.library",
            frame: CGRect(x: 13, y: 20, width: 46, height: 46),
            title: "LIB",
            symbol: "square.stack",
            isActive: isLibraryActive,
            action: .navigate(section: "library")
        )
        dock.addChild(libraryBtn)

        // 2. Running games list (y = 80 + index * 57)
        let dockBottom = height - 232
        for (index, game) in runningGames.enumerated() {
            let y = 80 + CGFloat(index) * 57
            guard y + 46 < dockBottom else { break }

            let isCurrent = (activeSection == "game" && currentGameID == game.id)
            let gameRect = CGRect(x: 13, y: y, width: 46, height: 46)
            let gameBtn = VulkanNode(
                id: "nav.running.\(game.id)",
                frame: gameRect,
                cornerRadius: 12,
                backgroundColor: isCurrent ? VulkanControls.accentActive : 0xFF20302C,
                borderColor: isCurrent ? VulkanControls.accentGreen : VulkanControls.borderSubtle,
                borderWidth: isCurrent ? 1.5 : 1.0,
                text: String(game.title.prefix(2)).uppercased(),
                fontSize: 13,
                isBoldText: true,
                textColor: isCurrent ? VulkanControls.accentGreen : VulkanControls.textPrimary,
                textureID: game.iconTextureID,
                isInteractive: true,
                action: .launchGame(gameID: game.id)
            )
            dock.addChild(gameBtn)
        }

        // 3. Social / Friends button (y = height - 232)
        let isSocialActive = activeSection == "social" || activeSection == "steamAccount"
        let friendsBtn = VulkanControls.makeButton(
            id: "nav.friends",
            frame: CGRect(x: 13, y: height - 232, width: 46, height: 46),
            title: "SOC",
            symbol: "person.2",
            isActive: isSocialActive,
            action: .navigate(section: "social")
        )
        dock.addChild(friendsBtn)

        // Social unread badge
        if socialUnreadCount > 0 {
            let badgeRect = CGRect(x: 42, y: height - 236, width: 24, height: 20)
            let badgeText = socialUnreadCount > 99 ? "99+" : "\(socialUnreadCount)"
            let badge = VulkanNode(
                id: "nav.friends.badge",
                frame: badgeRect,
                cornerRadius: 10,
                backgroundColor: 0xFFE0E0E0,
                text: badgeText,
                fontSize: 10,
                isBoldText: true,
                textColor: 0xFF000000
            )
            dock.addChild(badge)
        }

        // 4. Downloads button (y = height - 174)
        let isDownloadsActive = activeSection == "downloads"
        let downloadsBtn = VulkanControls.makeButton(
            id: "nav.downloads",
            frame: CGRect(x: 13, y: height - 174, width: 46, height: 46),
            title: "DWN",
            symbol: "arrow.down.circle",
            isActive: isDownloadsActive,
            action: .navigate(section: "downloads")
        )
        dock.addChild(downloadsBtn)

        // 5. Import button (y = height - 116)
        let importBtn = VulkanControls.makeButton(
            id: "nav.import",
            frame: CGRect(x: 13, y: height - 116, width: 46, height: 46),
            title: "+",
            symbol: "plus",
            isActive: false,
            action: .navigate(section: "import")
        )
        dock.addChild(importBtn)

        // 6. Settings button (y = height - 58)
        let isSettingsActive = activeSection == "settings"
        let settingsBtn = VulkanControls.makeButton(
            id: "nav.settings",
            frame: CGRect(x: 13, y: height - 58, width: 46, height: 46),
            title: "CFG",
            symbol: "gearshape",
            isActive: isSettingsActive,
            action: .navigate(section: "settings")
        )
        dock.addChild(settingsBtn)

        return dock
    }
}

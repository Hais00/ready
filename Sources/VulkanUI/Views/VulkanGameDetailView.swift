// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import CoreGraphics
import LauncherCore

/// Replicates Ready-macOS's Game Detail view in the Vulkan UI Scene Graph.
public final class VulkanGameDetailView {

    public struct DetailModel: Equatable, Sendable {
        public let id: String
        public let title: String
        public let developer: String
        public let publisher: String
        public let aboutText: String
        public let isInstalled: Bool
        public let isLaunching: Bool
        public let heroTextureID: UInt32?
        public let storageInstalledText: String
        public let storageRequiredText: String
        public let graphicsEngineText: String

        public init(
            id: String,
            title: String,
            developer: String = loc("Sviluppatore"),
            publisher: String = loc("Editore"),
            aboutText: String = loc("Nessuna descrizione disponibile."),
            isInstalled: Bool = true,
            isLaunching: Bool = false,
            heroTextureID: UInt32? = nil,
            storageInstalledText: String = "45.2 GB",
            storageRequiredText: String = "50.0 GB",
            graphicsEngineText: String = "Vulkan 1.3 / MoltenVK"
        ) {
            self.id = id
            self.title = title
            self.developer = developer
            self.publisher = publisher
            self.aboutText = aboutText
            self.isInstalled = isInstalled
            self.isLaunching = isLaunching
            self.heroTextureID = heroTextureID
            self.storageInstalledText = storageInstalledText
            self.storageRequiredText = storageRequiredText
            self.graphicsEngineText = graphicsEngineText
        }
    }

    /// Builds the game detail node hierarchy for the specified viewport size.
    public static func build(
        viewportSize: CGSize,
        game: DetailModel,
        scrollY: CGFloat = 0
    ) -> VulkanNode {
        let left: CGFloat = 112
        let contentWidth = max(200, viewportSize.width - left - 36)

        let container = VulkanNode(
            id: "gameDetail.container",
            frame: CGRect(origin: .zero, size: viewportSize),
            clipsToBounds: true
        )

        // 1. Back button (top left, y = 95 - scrollY)
        let backBtn = VulkanControls.makeButton(
            id: "gameDetail.back",
            frame: CGRect(x: left, y: 95 - scrollY, width: 110, height: 34),
            title: loc("❮ Libreria"),
            action: .navigate(section: "library")
        )
        container.addChild(backBtn)

        // 2. Hero Banner (y = 140 - scrollY, height 260)
        let heroRect = CGRect(x: left, y: 140 - scrollY, width: contentWidth, height: 260)
        let heroNode = VulkanNode(
            id: "gameDetail.hero",
            frame: heroRect,
            cornerRadius: 16,
            backgroundColor: 0xFF1C2422,
            borderColor: VulkanControls.borderSubtle,
            borderWidth: 1.0,
            shadowColor: 0x60000000,
            shadowBlur: 16,
            shadowOffset: CGSize(width: 0, height: 6),
            textureID: game.heroTextureID,
            clipsToBounds: true
        )
        container.addChild(heroNode)

        // 3. Title & Metadata
        let titleNode = VulkanNode(
            id: "gameDetail.title",
            frame: CGRect(x: left, y: 416 - scrollY, width: contentWidth - 250, height: 38),
            text: game.title,
            fontSize: 28,
            isBoldText: true,
            textColor: VulkanControls.textPrimary
        )
        container.addChild(titleNode)

        let metaNode = VulkanNode(
            id: "gameDetail.meta",
            frame: CGRect(x: left, y: 456 - scrollY, width: contentWidth - 250, height: 22),
            text: "\(game.developer) • \(game.publisher)",
            fontSize: 14,
            isBoldText: false,
            textColor: VulkanControls.textSecondary
        )
        container.addChild(metaNode)

        // 4. Primary CTA Button (GIOCA / INSTALLA / AVVIO)
        let playBtnWidth: CGFloat = 170
        let playBtnHeight: CGFloat = 48
        let playTitle: String = game.isLaunching ? loc("AVVIO IN CORSO...") : (game.isInstalled ? loc("GIOCA") : loc("INSTALLA"))
        let playBtn = VulkanNode(
            id: "gameDetail.playButton",
            frame: CGRect(x: left, y: 494 - scrollY, width: playBtnWidth, height: playBtnHeight),
            cornerRadius: 12,
            backgroundColor: game.isLaunching ? 0xFF1B2825 : VulkanControls.accentActive,
            borderColor: VulkanControls.accentGreen,
            borderWidth: 1.5,
            shadowColor: 0x4098F5B9,
            shadowBlur: 8,
            shadowOffset: CGSize(width: 0, height: 2),
            text: playTitle,
            fontSize: 16,
            isBoldText: true,
            textColor: VulkanControls.accentGreen,
            isInteractive: !game.isLaunching,
            action: .launchGame(gameID: game.id)
        )
        container.addChild(playBtn)

        // 5. Options button (Gear icon next to Play button)
        let optionsBtn = VulkanControls.makeButton(
            id: "gameDetail.optionsButton",
            frame: CGRect(x: left + playBtnWidth + 14, y: 494 - scrollY, width: 48, height: playBtnHeight),
            title: "⚙",
            action: .openOptions(gameID: game.id)
        )
        container.addChild(optionsBtn)

        // 6. Hardware Acceleration Card (external GPU status)
        let egpuCard = VulkanControls.makeCard(
            id: "gameDetail.egpuCard",
            frame: CGRect(x: left, y: 560 - scrollY, width: contentWidth, height: 56)
        )
        let egpuStatusLabel = VulkanNode(
            id: "gameDetail.egpuCard.text",
            frame: CGRect(x: 18, y: 16, width: contentWidth - 36, height: 24),
            text: loc("⚡ Accelerazione eGPU: %1$@", game.graphicsEngineText),
            fontSize: 14,
            isBoldText: true,
            textColor: VulkanControls.accentGreen
        )
        egpuCard.addChild(egpuStatusLabel)
        container.addChild(egpuCard)

        // 7. Details / Storage Info Panel
        let detailsCard = VulkanControls.makeCard(
            id: "gameDetail.detailsCard",
            frame: CGRect(x: left, y: 630 - scrollY, width: contentWidth, height: 90)
        )
        let dHeading = VulkanNode(
            id: "gameDetail.detailsHeading",
            frame: CGRect(x: 18, y: 14, width: 200, height: 22),
            text: loc("Dettagli Archiviazione"),
            fontSize: 15,
            isBoldText: true,
            textColor: VulkanControls.textPrimary
        )
        detailsCard.addChild(dHeading)

        let dContent = VulkanNode(
            id: "gameDetail.detailsContent",
            frame: CGRect(x: 18, y: 42, width: contentWidth - 36, height: 34),
            text: loc("Spazio installato: %1$@  •  Spazio richiesto: %2$@", game.storageInstalledText, game.storageRequiredText),
            fontSize: 13,
            isBoldText: false,
            textColor: VulkanControls.textSecondary
        )
        detailsCard.addChild(dContent)
        container.addChild(detailsCard)

        // 8. About Section
        let aboutCard = VulkanControls.makeCard(
            id: "gameDetail.aboutCard",
            frame: CGRect(x: left, y: 734 - scrollY, width: contentWidth, height: 160)
        )
        let aboutHeading = VulkanNode(
            id: "gameDetail.aboutHeading",
            frame: CGRect(x: 18, y: 14, width: 300, height: 22),
            text: loc("Informazioni sul gioco"),
            fontSize: 15,
            isBoldText: true,
            textColor: VulkanControls.textPrimary
        )
        aboutCard.addChild(aboutHeading)

        let aboutContent = VulkanNode(
            id: "gameDetail.aboutContent",
            frame: CGRect(x: 18, y: 44, width: contentWidth - 36, height: 100),
            text: game.aboutText,
            fontSize: 13,
            isBoldText: false,
            textColor: VulkanControls.textSecondary
        )
        aboutCard.addChild(aboutContent)
        container.addChild(aboutCard)

        return container
    }
}

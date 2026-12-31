// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import CoreGraphics
import LauncherCore

/// Model representing a game entry in the Vulkan Library Grid.
public struct VulkanLibraryGameItem: Equatable, Sendable {
    public let id: String
    public let title: String
    public let platform: String
    public let coverTextureID: UInt32?
    public let isInstalled: Bool
    public let isExternalGPURecommended: Bool

    public init(
        id: String,
        title: String,
        platform: String = "macOS",
        coverTextureID: UInt32? = nil,
        isInstalled: Bool = true,
        isExternalGPURecommended: Bool = true
    ) {
        self.id = id
        self.title = title
        self.platform = platform
        self.coverTextureID = coverTextureID
        self.isInstalled = isInstalled
        self.isExternalGPURecommended = isExternalGPURecommended
    }
}

/// Replicates Ready-macOS's responsive library grid in the Vulkan UI Scene Graph.
public final class VulkanLibraryGridView {
    public static let edgeLeft: CGFloat = 112
    public static let edgeRight: CGFloat = 36
    public static let gridGap: CGFloat = 18
    public static let coverRatio: CGFloat = 1.5
    public static let titleHeight: CGFloat = 42

    /// Computes grid metrics given available viewport width.
    public static func computeMetrics(viewportWidth: CGFloat) -> (columns: Int, cardWidth: CGFloat, cardHeight: CGFloat, stride: CGFloat) {
        let contentWidth = max(100, viewportWidth - (edgeLeft + edgeRight))
        let columns = max(1, Int((contentWidth + gridGap) / 178))
        let cardWidth = floor((contentWidth - gridGap * CGFloat(columns - 1)) / CGFloat(columns))
        let cardHeight = cardWidth * coverRatio + titleHeight
        let stride = cardHeight + gridGap
        return (columns, cardWidth, cardHeight, stride)
    }

    /// Computes card frame for an item at index given grid metrics and scroll offset.
    public static func cardFrame(
        index: Int,
        metrics: (columns: Int, cardWidth: CGFloat, cardHeight: CGFloat, stride: CGFloat),
        scrollY: CGFloat,
        topOffset: CGFloat = 110
    ) -> CGRect {
        let col = index % metrics.columns
        let row = index / metrics.columns
        let x = edgeLeft + CGFloat(col) * (metrics.cardWidth + gridGap)
        let y = topOffset + CGFloat(row) * metrics.stride - scrollY
        return CGRect(x: x, y: y, width: metrics.cardWidth, height: metrics.cardHeight)
    }

    /// Builds the library grid node hierarchy.
    public static func build(
        viewportSize: CGSize,
        games: [VulkanLibraryGameItem],
        selectedGameID: String? = nil,
        searchQuery: String = "",
        scrollY: CGFloat = 0
    ) -> VulkanNode {
        let container = VulkanNode(
            id: "library.grid.container",
            frame: CGRect(origin: .zero, size: viewportSize),
            clipsToBounds: true
        )

        guard !games.isEmpty else {
            // Empty state
            let emptyMessage = searchQuery.isEmpty ? loc("La tua libreria comincia qui") : loc("Nessun risultato per “%1$@”", searchQuery)
            let emptyLabel = VulkanNode(
                id: "library.emptyMessage",
                frame: CGRect(x: edgeLeft, y: 180, width: max(0, viewportSize.width - edgeLeft - edgeRight), height: 40),
                text: emptyMessage,
                fontSize: 22,
                isBoldText: true,
                textColor: VulkanControls.textSecondary
            )
            container.addChild(emptyLabel)
            return container
        }

        let metrics = computeMetrics(viewportWidth: viewportSize.width)
        let visibleViewport = CGRect(origin: .zero, size: viewportSize)

        for (index, game) in games.enumerated() {
            let frame = cardFrame(index: index, metrics: metrics, scrollY: scrollY)

            // Viewport culling: only create nodes that intersect or are near the viewport
            guard frame.maxY >= 0 && frame.minY <= viewportSize.height else {
                continue
            }

            let isSelected = (game.id == selectedGameID)
            let card = VulkanNode(
                id: "game.\(game.id)",
                frame: frame,
                cornerRadius: 14,
                backgroundColor: isSelected ? VulkanControls.accentActive : 0xFF1E2827,
                borderColor: isSelected ? VulkanControls.accentGreen : VulkanControls.borderSubtle,
                borderWidth: isSelected ? 2.0 : 1.0,
                shadowColor: 0x40000000,
                shadowBlur: isSelected ? 12.0 : 6.0,
                shadowOffset: CGSize(width: 0, height: 4),
                isInteractive: true,
                action: .selectGame(gameID: game.id)
            )

            // Cover artwork area
            let coverHeight = frame.height - titleHeight
            let coverRect = CGRect(x: 0, y: 0, width: frame.width, height: coverHeight)
            let coverNode = VulkanNode(
                id: "game.\(game.id).cover",
                frame: coverRect,
                cornerRadius: 12,
                backgroundColor: 0xFF2A3432,
                textureID: game.coverTextureID,
                clipsToBounds: true
            )
            card.addChild(coverNode)

            // Platform badge (macOS / Windows)
            let badge = VulkanControls.makeBadge(
                id: "game.\(game.id).badge",
                origin: CGPoint(x: 10, y: 10),
                text: game.platform.uppercased()
            )
            coverNode.addChild(badge)

            // eGPU recommended badge if applicable
            if game.isExternalGPURecommended {
                let egpuBadge = VulkanControls.makeBadge(
                    id: "game.\(game.id).egpuBadge",
                    origin: CGPoint(x: 10, y: 34),
                    text: "eGPU"
                )
                coverNode.addChild(egpuBadge)
            }

            // Title label
            let titleRect = CGRect(x: 10, y: coverHeight + 6, width: frame.width - 20, height: 28)
            let titleNode = VulkanNode(
                id: "game.\(game.id).title",
                frame: titleRect,
                text: game.title,
                fontSize: 14,
                isBoldText: true,
                textColor: isSelected ? VulkanControls.accentGreen : VulkanControls.textPrimary
            )
            card.addChild(titleNode)

            container.addChild(card)
        }

        return container
    }
}

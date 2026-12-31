// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import CoreGraphics
import LauncherCore

/// Replicates Ready-macOS's 2-column Game Options modal popup in the Vulkan UI Scene Graph.
public final class VulkanGameOptionsView {

    public enum Tab: Int, CaseIterable, Sendable {
        case version = 0
        case graphics = 1
        case controller = 2

        public var title: String {
            switch self {
            case .version: return loc("Versione")
            case .graphics: return loc("Grafica")
            case .controller: return loc("Controller")
            }
        }
    }

    public struct OptionsState: Equatable, Sendable {
        public let gameID: String
        public let gameTitle: String
        public var activeTab: Tab
        public var selectedEngine: String
        public var selectedGPU: String
        public var vsyncEnabled: Bool
        public var selectedControllerMode: String

        public init(
            gameID: String,
            gameTitle: String,
            activeTab: Tab = .graphics,
            selectedEngine: String = "DXMT",
            selectedGPU: String = "GPU esterna",
            vsyncEnabled: Bool = true,
            selectedControllerMode: String = "XInput Emulation"
        ) {
            self.gameID = gameID
            self.gameTitle = gameTitle
            self.activeTab = activeTab
            self.selectedEngine = selectedEngine
            self.selectedGPU = selectedGPU
            self.vsyncEnabled = vsyncEnabled
            self.selectedControllerMode = selectedControllerMode
        }
    }

    public static let modalWidth: CGFloat = 700
    public static let modalHeight: CGFloat = 520

    /// Builds the 2-column game options modal popup.
    public static func build(
        viewportSize: CGSize,
        options: OptionsState
    ) -> VulkanNode {
        // 1. Dimmed Backdrop covering entire window
        let backdrop = VulkanNode(
            id: "modal.backdrop",
            frame: CGRect(origin: .zero, size: viewportSize),
            backgroundColor: 0x99000000,
            isInteractive: true,
            action: .dismissModal
        )

        // 2. Centered Modal Window Card
        let modalX = max(0, (viewportSize.width - modalWidth) / 2)
        let modalY = max(0, (viewportSize.height - modalHeight) / 2)
        let modalRect = CGRect(x: modalX, y: modalY, width: modalWidth, height: modalHeight)

        let modal = VulkanNode(
            id: "gameOptions.window",
            frame: modalRect,
            cornerRadius: 16,
            backgroundColor: 0xFF192022,
            borderColor: VulkanControls.borderSubtle,
            borderWidth: 1.0,
            shadowColor: 0x80000000,
            shadowBlur: 24,
            shadowOffset: CGSize(width: 0, height: 8),
            isInteractive: true
        )
        backdrop.addChild(modal)

        // 3. Header: "Opzioni del gioco" + Game Title
        let headerTitle = VulkanNode(
            id: "gameOptions.headerTitle",
            frame: CGRect(x: 24, y: 20, width: modalWidth - 48, height: 26),
            text: loc("Opzioni del gioco"),
            fontSize: 18,
            isBoldText: true,
            textColor: VulkanControls.textPrimary
        )
        modal.addChild(headerTitle)

        let headerSub = VulkanNode(
            id: "gameOptions.headerSubtitle",
            frame: CGRect(x: 24, y: 46, width: modalWidth - 48, height: 20),
            text: options.gameTitle,
            fontSize: 13,
            isBoldText: false,
            textColor: VulkanControls.textSecondary
        )
        modal.addChild(headerSub)

        // Divider
        let divider = VulkanNode(
            id: "gameOptions.divider",
            frame: CGRect(x: 24, y: 72, width: modalWidth - 48, height: 1),
            backgroundColor: VulkanControls.borderSubtle
        )
        modal.addChild(divider)

        // 4. Left Column: Navigation Tabs
        let leftColX: CGFloat = 24
        let leftColWidth: CGFloat = 180
        for tab in Tab.allCases {
            let tabY = 88 + CGFloat(tab.rawValue) * 44
            let isActive = (tab == options.activeTab)
            let tabBtn = VulkanControls.makeButton(
                id: "gameOptions.tab.\(tab.rawValue)",
                frame: CGRect(x: leftColX, y: tabY, width: leftColWidth, height: 38),
                title: tab.title,
                isActive: isActive,
                action: .selectTab(index: tab.rawValue)
            )
            modal.addChild(tabBtn)
        }

        // 5. Right Column Content Area
        let rightColX: CGFloat = 224
        let rightColWidth = modalWidth - rightColX - 24

        switch options.activeTab {
        case .graphics:
            buildGraphicsTab(in: modal, x: rightColX, width: rightColWidth, options: options)
        case .version:
            buildVersionTab(in: modal, x: rightColX, width: rightColWidth, options: options)
        case .controller:
            buildControllerTab(in: modal, x: rightColX, width: rightColWidth, options: options)
        }

        // 6. Bottom Action Bar
        let bottomY = modalHeight - 56
        let cancelBtn = VulkanControls.makeButton(
            id: "gameOptions.cancel",
            frame: CGRect(x: modalWidth - 216, y: bottomY, width: 96, height: 36),
            title: loc("Annulla"),
            action: .dismissModal
        )
        modal.addChild(cancelBtn)

        let saveBtn = VulkanNode(
            id: "gameOptions.save",
            frame: CGRect(x: modalWidth - 110, y: bottomY, width: 86, height: 36),
            cornerRadius: 10,
            backgroundColor: VulkanControls.accentActive,
            borderColor: VulkanControls.accentGreen,
            borderWidth: 1.0,
            text: loc("Salva"),
            fontSize: 14,
            isBoldText: true,
            textColor: VulkanControls.accentGreen,
            isInteractive: true,
            action: .custom(name: "saveOptions", payload: options.gameID)
        )
        modal.addChild(saveBtn)

        return backdrop
    }

    private static func buildGraphicsTab(in modal: VulkanNode, x: CGFloat, width: CGFloat, options: OptionsState) {
        // Section: Motore Grafico
        let engineHeader = VulkanNode(
            id: "gameOptions.engineHeader",
            frame: CGRect(x: x, y: 88, width: width, height: 22),
            text: loc("Motore Grafico"),
            fontSize: 14,
            isBoldText: true,
            textColor: VulkanControls.textPrimary
        )
        modal.addChild(engineHeader)

        let engines = ["DXMT (DirectX 11 -> Metal)", "Vulkan Nativo (MoltenVK)", "WineD3D (OpenGL)"]
        for (idx, eng) in engines.enumerated() {
            let isSel = options.selectedEngine.contains(eng.prefix(4))
            let btn = VulkanControls.makeButton(
                id: "gameOptions.engine.\(idx)",
                frame: CGRect(x: x, y: 116 + CGFloat(idx) * 38, width: width, height: 32),
                title: eng,
                isActive: isSel,
                action: .custom(name: "setEngine", payload: eng)
            )
            modal.addChild(btn)
        }

        // Section: GPU Selezionata
        let gpuHeader = VulkanNode(
            id: "gameOptions.gpuHeader",
            frame: CGRect(x: x, y: 242, width: width, height: 22),
            text: loc("Dispositivo di Rendering GPU"),
            fontSize: 14,
            isBoldText: true,
            textColor: VulkanControls.textPrimary
        )
        modal.addChild(gpuHeader)

        let egpuCard = VulkanControls.makeCard(
            id: "gameOptions.egpuSelection",
            frame: CGRect(x: x, y: 270, width: width, height: 50),
            isInteractive: true,
            action: .custom(name: "selectGPU", payload: "external")
        )
        let egpuLabel = VulkanNode(
            id: "gameOptions.egpuSelection.label",
            frame: CGRect(x: 14, y: 14, width: width - 28, height: 22),
            text: loc("● GPU esterna"),
            fontSize: 13,
            isBoldText: true,
            textColor: VulkanControls.accentGreen
        )
        egpuCard.addChild(egpuLabel)
        modal.addChild(egpuCard)

        // Section: VSync Toggle
        let vsyncLabel = VulkanNode(
            id: "gameOptions.vsyncLabel",
            frame: CGRect(x: x, y: 336, width: width - 60, height: 26),
            text: loc("Sincronizzazione Verticale (VSync)"),
            fontSize: 13,
            isBoldText: false,
            textColor: VulkanControls.textPrimary
        )
        modal.addChild(vsyncLabel)

        let vsyncToggle = VulkanControls.makeToggle(
            id: "gameOptions.vsyncToggle",
            origin: CGPoint(x: x + width - 50, y: 336),
            isOn: options.vsyncEnabled,
            action: .toggleSetting(key: "vsync", value: !options.vsyncEnabled)
        )
        modal.addChild(vsyncToggle)
    }

    private static func buildVersionTab(in modal: VulkanNode, x: CGFloat, width: CGFloat, options: OptionsState) {
        let versionHeader = VulkanNode(
            id: "gameOptions.versionHeader",
            frame: CGRect(x: x, y: 88, width: width, height: 22),
            text: loc("Eseguibile e Versione"),
            fontSize: 14,
            isBoldText: true,
            textColor: VulkanControls.textPrimary
        )
        modal.addChild(versionHeader)

        let card = VulkanControls.makeCard(
            id: "gameOptions.versionCard",
            frame: CGRect(x: x, y: 116, width: width, height: 60)
        )
        let vLabel = VulkanNode(
            id: "gameOptions.versionCard.label",
            frame: CGRect(x: 14, y: 18, width: width - 28, height: 24),
            text: loc("Predefinito: Windows x86_64 (.exe / Wine64)"),
            fontSize: 13,
            isBoldText: true,
            textColor: VulkanControls.textPrimary
        )
        card.addChild(vLabel)
        modal.addChild(card)
    }

    private static func buildControllerTab(in modal: VulkanNode, x: CGFloat, width: CGFloat, options: OptionsState) {
        let cHeader = VulkanNode(
            id: "gameOptions.controllerHeader",
            frame: CGRect(x: x, y: 88, width: width, height: 22),
            text: loc("Modalità Input Controller"),
            fontSize: 14,
            isBoldText: true,
            textColor: VulkanControls.textPrimary
        )
        modal.addChild(cHeader)

        let modes = ["Automatico", "XInput Emulation (DirectInput/Wine)", "Native GameController", "DualSense Direct via USB"]
        for (idx, mode) in modes.enumerated() {
            let isSel = options.selectedControllerMode == mode
            let btn = VulkanControls.makeButton(
                id: "gameOptions.ctrlMode.\(idx)",
                frame: CGRect(x: x, y: 116 + CGFloat(idx) * 40, width: width, height: 34),
                title: mode,
                isActive: isSel,
                action: .custom(name: "setControllerMode", payload: mode)
            )
            modal.addChild(btn)
        }
    }
}

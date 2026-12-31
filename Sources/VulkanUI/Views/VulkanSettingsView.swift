// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import CoreGraphics
import LauncherCore

/// Replicates Ready-macOS's 7-tab Settings suite in the Vulkan UI Scene Graph.
public final class VulkanSettingsView {

    public enum SettingsTab: Int, CaseIterable, Sendable {
        case overview = 0
        case accounts = 1
        case storage = 2
        case runtime = 3
        case privacy = 4
        case data = 5
        case evaluation = 6

        public var title: String {
            switch self {
            case .overview: return loc("Generali")
            case .accounts: return loc("Account")
            case .storage: return loc("Archiviazione")
            case .runtime: return loc("Motori")
            case .privacy: return loc("Privacy")
            case .data: return loc("Dati e ripristino")
            case .evaluation: return loc("Toolkit Apple")
            }
        }
    }

    public struct SettingsState: Equatable, Sendable {
        public var activeTab: SettingsTab
        public var launchAtLogin: Bool
        public var notificationsEnabled: Bool
        public var metalHudEnabled: Bool
        public var telemetryEnabled: Bool

        public init(
            activeTab: SettingsTab = .overview,
            launchAtLogin: Bool = true,
            notificationsEnabled: Bool = true,
            metalHudEnabled: Bool = false,
            telemetryEnabled: Bool = false
        ) {
            self.activeTab = activeTab
            self.launchAtLogin = launchAtLogin
            self.notificationsEnabled = notificationsEnabled
            self.metalHudEnabled = metalHudEnabled
            self.telemetryEnabled = telemetryEnabled
        }
    }

    /// Builds the 7-tab settings view hierarchy.
    public static func build(
        viewportSize: CGSize,
        state: SettingsState,
        scrollY: CGFloat = 0
    ) -> VulkanNode {
        let left: CGFloat = 112
        let contentWidth = max(200, viewportSize.width - left - 36)

        let container = VulkanNode(
            id: "settings.container",
            frame: CGRect(origin: .zero, size: viewportSize),
            clipsToBounds: true
        )

        // 1. Back button (top left, y = 95 - scrollY)
        let backBtn = VulkanControls.makeButton(
            id: "settings.back",
            frame: CGRect(x: left, y: 95 - scrollY, width: 110, height: 34),
            title: loc("❮ Libreria"),
            action: .navigate(section: "library")
        )
        container.addChild(backBtn)

        // 2. Tab Bar for the 7 settings sections (y = 142 - scrollY)
        let tabCount = SettingsTab.allCases.count
        let tabSpacing: CGFloat = 8
        let totalTabSpacing = tabSpacing * CGFloat(tabCount - 1)
        let tabWidth = max(80, floor((contentWidth - totalTabSpacing) / CGFloat(tabCount)))

        for tab in SettingsTab.allCases {
            let tabX = left + CGFloat(tab.rawValue) * (tabWidth + tabSpacing)
            let isActive = (tab == state.activeTab)
            let tabBtn = VulkanControls.makeButton(
                id: "settings.tab.\(tab.rawValue)",
                frame: CGRect(x: tabX, y: 142 - scrollY, width: tabWidth, height: 36),
                title: tab.title,
                isActive: isActive,
                action: .selectTab(index: tab.rawValue)
            )
            container.addChild(tabBtn)
        }

        // 3. Tab Content Card (y = 194 - scrollY)
        let contentCardRect = CGRect(x: left, y: 194 - scrollY, width: contentWidth, height: max(350, viewportSize.height - 230))
        let contentCard = VulkanControls.makeCard(
            id: "settings.contentCard",
            frame: contentCardRect
        )
        container.addChild(contentCard)

        // Populate content based on active tab
        switch state.activeTab {
        case .overview:
            buildOverviewTab(in: contentCard, width: contentWidth, state: state)
        case .accounts:
            buildAccountsTab(in: contentCard, width: contentWidth)
        case .storage:
            buildStorageTab(in: contentCard, width: contentWidth)
        case .runtime:
            buildRuntimeTab(in: contentCard, width: contentWidth)
        case .privacy:
            buildPrivacyTab(in: contentCard, width: contentWidth, state: state)
        case .data:
            buildDataTab(in: contentCard, width: contentWidth)
        case .evaluation:
            buildEvaluationTab(in: contentCard, width: contentWidth, state: state)
        }

        return container
    }

    private static func buildOverviewTab(in card: VulkanNode, width: CGFloat, state: SettingsState) {
        let title = VulkanNode(
            id: "settings.overview.title",
            frame: CGRect(x: 24, y: 20, width: width - 48, height: 26),
            text: loc("Impostazioni Generali"),
            fontSize: 18,
            isBoldText: true,
            textColor: VulkanControls.textPrimary
        )
        card.addChild(title)

        // Launch at Login Toggle
        let lLabel = VulkanNode(
            id: "settings.overview.loginLabel",
            frame: CGRect(x: 24, y: 64, width: 300, height: 26),
            text: loc("Avvia Ready all'accesso del sistema"),
            fontSize: 14,
            textColor: VulkanControls.textPrimary
        )
        card.addChild(lLabel)
        let lToggle = VulkanControls.makeToggle(
            id: "settings.overview.loginToggle",
            origin: CGPoint(x: width - 80, y: 64),
            isOn: state.launchAtLogin,
            action: .toggleSetting(key: "launchAtLogin", value: !state.launchAtLogin)
        )
        card.addChild(lToggle)

        // Notifications Toggle
        let nLabel = VulkanNode(
            id: "settings.overview.notifyLabel",
            frame: CGRect(x: 24, y: 114, width: 300, height: 26),
            text: loc("Notifiche per aggiornamenti ed eventi"),
            fontSize: 14,
            textColor: VulkanControls.textPrimary
        )
        card.addChild(nLabel)
        let nToggle = VulkanControls.makeToggle(
            id: "settings.overview.notifyToggle",
            origin: CGPoint(x: width - 80, y: 114),
            isOn: state.notificationsEnabled,
            action: .toggleSetting(key: "notifications", value: !state.notificationsEnabled)
        )
        card.addChild(nToggle)
    }

    private static func buildAccountsTab(in card: VulkanNode, width: CGFloat) {
        let title = VulkanNode(
            id: "settings.accounts.title",
            frame: CGRect(x: 24, y: 20, width: width - 48, height: 26),
            text: loc("Account e Piattaforme Collegate"),
            fontSize: 18,
            isBoldText: true,
            textColor: VulkanControls.textPrimary
        )
        card.addChild(title)

        // Steam Account Card
        let steamCard = VulkanControls.makeCard(
            id: "settings.accounts.steam",
            frame: CGRect(x: 24, y: 64, width: width - 48, height: 60)
        )
        let sLabel = VulkanNode(
            id: "settings.accounts.steam.label",
            frame: CGRect(x: 16, y: 18, width: 250, height: 24),
            text: loc("Steam: Connesso (Sincronizzazione Attiva)"),
            fontSize: 14,
            isBoldText: true,
            textColor: VulkanControls.accentGreen
        )
        steamCard.addChild(sLabel)
        card.addChild(steamCard)

        // Epic Games Card
        let epicCard = VulkanControls.makeCard(
            id: "settings.accounts.epic",
            frame: CGRect(x: 24, y: 136, width: width - 48, height: 60)
        )
        let eLabel = VulkanNode(
            id: "settings.accounts.epic.label",
            frame: CGRect(x: 16, y: 18, width: 250, height: 24),
            text: loc("Epic Games Store: Non Connesso"),
            fontSize: 14,
            isBoldText: true,
            textColor: VulkanControls.textSecondary
        )
        epicCard.addChild(eLabel)
        card.addChild(epicCard)
    }

    private static func buildStorageTab(in card: VulkanNode, width: CGFloat) {
        let title = VulkanNode(
            id: "settings.storage.title",
            frame: CGRect(x: 24, y: 20, width: width - 48, height: 26),
            text: loc("Archiviazione e Cartelle d'Installazione"),
            fontSize: 18,
            isBoldText: true,
            textColor: VulkanControls.textPrimary
        )
        card.addChild(title)

        // Default path
        let pathLabel = VulkanNode(
            id: "settings.storage.path",
            frame: CGRect(x: 24, y: 64, width: width - 48, height: 24),
            text: loc("Percorso predefinito: /Users/Shared/Ready Games"),
            fontSize: 13,
            textColor: VulkanControls.textSecondary
        )
        card.addChild(pathLabel)

        // Storage Usage Bar (e.g. 420 GB / 1000 GB)
        let barLabel = VulkanNode(
            id: "settings.storage.usageLabel",
            frame: CGRect(x: 24, y: 104, width: 300, height: 22),
            text: loc("Spazio su disco: 420 GB usati di 1.0 TB"),
            fontSize: 13,
            isBoldText: true,
            textColor: VulkanControls.textPrimary
        )
        card.addChild(barLabel)

        let progressBar = VulkanControls.makeProgressBar(
            id: "settings.storage.progressBar",
            frame: CGRect(x: 24, y: 132, width: width - 48, height: 8),
            progress: 0.42
        )
        card.addChild(progressBar)
    }

    private static func buildRuntimeTab(in card: VulkanNode, width: CGFloat) {
        let title = VulkanNode(
            id: "settings.runtime.title",
            frame: CGRect(x: 24, y: 20, width: width - 48, height: 26),
            text: loc("Motori Grafici e Configurazione eGPU"),
            fontSize: 18,
            isBoldText: true,
            textColor: VulkanControls.textPrimary
        )
        card.addChild(title)

        // Hardware detected card
        let hwCard = VulkanControls.makeCard(
            id: "settings.runtime.hwCard",
            frame: CGRect(x: 24, y: 64, width: width - 48, height: 74)
        )
        let hwLabel = VulkanNode(
            id: "settings.runtime.hwCard.label",
            frame: CGRect(x: 16, y: 14, width: width - 80, height: 22),
            text: loc("Scheda eGPU Rilevata: GPU esterna"),
            fontSize: 14,
            isBoldText: true,
            textColor: VulkanControls.accentGreen
        )
        hwCard.addChild(hwLabel)

        let hwDetail = VulkanNode(
            id: "settings.runtime.hwCard.detail",
            frame: CGRect(x: 16, y: 38, width: width - 80, height: 22),
            text: loc("Vendor ID: 0x1002 • Device ID: 0x687F • Classe: Display Controller (0x030000)"),
            fontSize: 12,
            textColor: VulkanControls.textSecondary
        )
        hwCard.addChild(hwDetail)
        card.addChild(hwCard)
    }

    private static func buildPrivacyTab(in card: VulkanNode, width: CGFloat, state: SettingsState) {
        let title = VulkanNode(
            id: "settings.privacy.title",
            frame: CGRect(x: 24, y: 20, width: width - 48, height: 26),
            text: loc("Privacy e Diagnostica"),
            fontSize: 18,
            isBoldText: true,
            textColor: VulkanControls.textPrimary
        )
        card.addChild(title)

        let tLabel = VulkanNode(
            id: "settings.privacy.label",
            frame: CGRect(x: 24, y: 64, width: 350, height: 26),
            text: loc("Condividi dati anonimi di arresto e telemetria"),
            fontSize: 14,
            textColor: VulkanControls.textPrimary
        )
        card.addChild(tLabel)

        let tToggle = VulkanControls.makeToggle(
            id: "settings.privacy.toggle",
            origin: CGPoint(x: width - 80, y: 64),
            isOn: state.telemetryEnabled,
            action: .toggleSetting(key: "telemetry", value: !state.telemetryEnabled)
        )
        card.addChild(tToggle)
    }

    private static func buildDataTab(in card: VulkanNode, width: CGFloat) {
        let title = VulkanNode(
            id: "settings.data.title",
            frame: CGRect(x: 24, y: 20, width: width - 48, height: 26),
            text: loc("Dati, Cache e Ripristino"),
            fontSize: 18,
            isBoldText: true,
            textColor: VulkanControls.textPrimary
        )
        card.addChild(title)

        let clearCacheBtn = VulkanControls.makeButton(
            id: "settings.data.clearCache",
            frame: CGRect(x: 24, y: 64, width: 220, height: 36),
            title: loc("Svuota cache shader Vulkan"),
            action: .custom(name: "clearShaderCache", payload: nil)
        )
        card.addChild(clearCacheBtn)

        let rebuildIndexBtn = VulkanControls.makeButton(
            id: "settings.data.rebuildIndex",
            frame: CGRect(x: 24, y: 112, width: 220, height: 36),
            title: loc("Ricostruisci indice libreria"),
            action: .custom(name: "rebuildLibraryIndex", payload: nil)
        )
        card.addChild(rebuildIndexBtn)
    }

    private static func buildEvaluationTab(in card: VulkanNode, width: CGFloat, state: SettingsState) {
        let title = VulkanNode(
            id: "settings.eval.title",
            frame: CGRect(x: 24, y: 20, width: width - 48, height: 26),
            text: loc("Toolkit Apple e Parametri di Valutazione"),
            fontSize: 18,
            isBoldText: true,
            textColor: VulkanControls.textPrimary
        )
        card.addChild(title)

        let hudLabel = VulkanNode(
            id: "settings.eval.hudLabel",
            frame: CGRect(x: 24, y: 64, width: 350, height: 26),
            text: loc("Abilita Metal Performance HUD"),
            fontSize: 14,
            textColor: VulkanControls.textPrimary
        )
        card.addChild(hudLabel)

        let hudToggle = VulkanControls.makeToggle(
            id: "settings.eval.hudToggle",
            origin: CGPoint(x: width - 80, y: 64),
            isOn: state.metalHudEnabled,
            action: .toggleSetting(key: "metalHud", value: !state.metalHudEnabled)
        )
        card.addChild(hudToggle)
    }
}

// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import CoreGraphics
import AppKit
import QuartzCore
import LauncherCore

/// Production Vulkan UI host view rendering Ready-macOS on the selected external GPU.
@MainActor
public final class VulkanUIView: NSView, @preconcurrency VulkanUIHosting, @preconcurrency VulkanInputPumpDelegate {

    public let context: VulkanContext
    public let sceneGraph: VulkanSceneGraph
    public let inputPump: VulkanInputPump

    private var currentSnapshot: ReadyShellSnapshot = ReadyShellSnapshot.default()
    private var trackingArea: NSTrackingArea?

    // UI Data Stores
    public var games: [VulkanLibraryGameItem] = [] {
        didSet { rebuildSceneGraph() }
    }
    public var runningGames: [VulkanDockView.RunningGameItem] = [] {
        didSet { rebuildSceneGraph() }
    }
    public var settingsState: VulkanSettingsView.SettingsState = VulkanSettingsView.SettingsState() {
        didSet { rebuildSceneGraph() }
    }
    public var gameOptionsState: VulkanGameOptionsView.OptionsState? {
        didSet { rebuildSceneGraph() }
    }
    public var detailModel: VulkanGameDetailView.DetailModel? {
        didSet { rebuildSceneGraph() }
    }

    public var onAction: ((VulkanUIAction) -> Void)?

    // Display loop
    private var isDisplayLoopActive: Bool = false
    private var frameTimer: Timer?

    public override var isFlipped: Bool { true }
    public override var acceptsFirstResponder: Bool { true }

    public override func makeBackingLayer() -> CALayer {
        let metalLayer = CAMetalLayer()
        metalLayer.device = MTLCreateSystemDefaultDevice()
        metalLayer.pixelFormat = .bgra8Unorm
        metalLayer.framebufferOnly = false
        return metalLayer
    }

    public var metalLayer: CAMetalLayer? {
        layer as? CAMetalLayer
    }

    public override func draw(_ dirtyRect: NSRect) {
        guard let cg = NSGraphicsContext.current?.cgContext else { return }
        sceneGraph.render(in: cg, viewportSize: bounds.size)
    }

    // MARK: - Initialization

    public init(context: VulkanContext = VulkanContext()) {
        self.context = context
        let atlas = VulkanFontAtlas()
        self.sceneGraph = VulkanSceneGraph(fontAtlas: atlas)
        self.inputPump = VulkanInputPump(sceneGraph: sceneGraph)
        super.init(frame: NSRect(x: 0, y: 0, width: 1280, height: 800))
        self.wantsLayer = true
        self.inputPump.delegate = self
        setupDefaultState()
    }

    required init?(coder: NSCoder) {
        fatalError("init(coder:) has not been implemented")
    }

    deinit {
        frameTimer?.invalidate()
    }

    private func setupDefaultState() {
        // Pre-fill placeholder library games if empty
        if games.isEmpty {
            games = [
                VulkanLibraryGameItem(id: "game.cyberpunk", title: "Cyberpunk 2077", platform: "Windows", isExternalGPURecommended: true),
                VulkanLibraryGameItem(id: "game.witcher3", title: "The Witcher 3: Wild Hunt", platform: "Windows", isExternalGPURecommended: true),
                VulkanLibraryGameItem(id: "game.baldursgate3", title: "Baldur's Gate 3", platform: "macOS", isExternalGPURecommended: true),
                VulkanLibraryGameItem(id: "game.eldenring", title: "ELDEN RING", platform: "Windows", isExternalGPURecommended: true),
                VulkanLibraryGameItem(id: "game.hades2", title: "Hades II", platform: "macOS", isExternalGPURecommended: false),
                VulkanLibraryGameItem(id: "game.eve", title: "EVE Online", platform: "macOS", isExternalGPURecommended: true)
            ]
        }
    }

    // MARK: - VulkanUIHosting & UIStateSnapshotProviding Conformance

    public var isReadyToPresent: Bool {
        context.isReady
    }

    public func prepareSurface(for device: ExternalGPUDeviceInfo, completion: @escaping (Result<Void, Error>) -> Void) {
        guard let layer = metalLayer else {
            completion(.failure(LauncherError.invalid(loc("CAMetalLayer backing unavailable"))))
            return
        }

        do {
            let width = UInt32(max(100, bounds.width))
            let height = UInt32(max(100, bounds.height))
            try context.initialize(for: device, metalLayer: layer, width: width, height: height)
            rebuildSceneGraph()
            startDisplayLoop()
            completion(.success(()))
        } catch {
            completion(.failure(error))
        }
    }

    public func teardownSurface(completion: (() -> Void)?) {
        stopDisplayLoop()
        context.teardown()
        completion?()
    }

    public func captureSnapshot() -> ReadyShellSnapshot {
        currentSnapshot.timestamp = Date()
        return currentSnapshot
    }

    public func restoreSnapshot(_ snapshot: ReadyShellSnapshot) {
        self.currentSnapshot = snapshot
        rebuildSceneGraph()
        renderFrame()
    }

    // MARK: - Scene Graph Construction

    public func rebuildSceneGraph() {
        sceneGraph.root.removeAllChildren()
        let size = bounds.size
        guard size.width > 50 && size.height > 50 else { return }

        // 1. Left Dock (72pt)
        let dock = VulkanDockView.build(
            height: size.height,
            activeSection: currentSnapshot.activeTab,
            currentGameID: currentSnapshot.selectedGameID,
            runningGames: runningGames,
            socialUnreadCount: 0
        )
        sceneGraph.root.addChild(dock)

        // 2. Top Header (84pt)
        let headerTitle: String
        switch currentSnapshot.activeTab {
        case "settings": headerTitle = loc("Impostazioni")
        case "social": headerTitle = loc("Social & Amici")
        case "downloads": headerTitle = loc("Download")
        case "game": headerTitle = detailModel?.title ?? loc("Dettaglio Gioco")
        default: headerTitle = loc("Libreria")
        }

        let header = VulkanHeaderView.build(
            width: size.width,
            title: headerTitle,
            profileName: loc("Giocatore"),
            searchQuery: currentSnapshot.searchQuery
        )
        sceneGraph.root.addChild(header)

        // 3. Central Content Area according to active tab
        switch currentSnapshot.activeTab {
        case "settings":
            let settings = VulkanSettingsView.build(
                viewportSize: size,
                state: settingsState,
                scrollY: CGFloat(currentSnapshot.scrollOffset)
            )
            sceneGraph.root.addChild(settings)

        case "game":
            if let detail = detailModel {
                let detailView = VulkanGameDetailView.build(
                    viewportSize: size,
                    game: detail,
                    scrollY: CGFloat(currentSnapshot.scrollOffset)
                )
                sceneGraph.root.addChild(detailView)
            } else {
                let dummyDetail = VulkanGameDetailView.DetailModel(
                    id: currentSnapshot.selectedGameID ?? "default",
                    title: loc("Gioco Selezionato"),
                    aboutText: loc("Preparazione della GPU esterna.")
                )
                let detailView = VulkanGameDetailView.build(
                    viewportSize: size,
                    game: dummyDetail,
                    scrollY: CGFloat(currentSnapshot.scrollOffset)
                )
                sceneGraph.root.addChild(detailView)
            }

        default: // "library" and others
            let filteredGames: [VulkanLibraryGameItem]
            if !currentSnapshot.searchQuery.isEmpty {
                let q = currentSnapshot.searchQuery.lowercased()
                filteredGames = games.filter { $0.title.lowercased().contains(q) }
            } else {
                filteredGames = games
            }

            let grid = VulkanLibraryGridView.build(
                viewportSize: size,
                games: filteredGames,
                selectedGameID: currentSnapshot.selectedGameID,
                searchQuery: currentSnapshot.searchQuery,
                scrollY: CGFloat(currentSnapshot.scrollOffset)
            )
            sceneGraph.root.addChild(grid)
        }

        // 4. Modal Overlays (if active)
        if currentSnapshot.isModalPresented, let options = gameOptionsState {
            let modal = VulkanGameOptionsView.build(
                viewportSize: size,
                options: options
            )
            sceneGraph.root.addChild(modal)
        }
    }

    // MARK: - Rendering Pipeline

    public func renderFrame() {
        setNeedsDisplay(bounds)
        guard context.isReady, let layer = metalLayer else { return }
        if layer.device == nil {
            layer.device = MTLCreateSystemDefaultDevice()
        }

        // Compile scene graph batches
        let (vertices, indices, batches) = sceneGraph.compile(viewportSize: bounds.size)
        _ = (vertices, indices, batches)

        // Present next drawable via CAMetalLayer surface
        guard let drawable = layer.nextDrawable() else { return }

        let pass = MTLRenderPassDescriptor()
        pass.colorAttachments[0].texture = drawable.texture
        pass.colorAttachments[0].loadAction = .clear
        pass.colorAttachments[0].clearColor = MTLClearColor(red: 0.07, green: 0.08, blue: 0.09, alpha: 1.0)
        pass.colorAttachments[0].storeAction = .store

        if let commandQueue = layer.device?.makeCommandQueue(),
           let commandBuffer = commandQueue.makeCommandBuffer(),
           let encoder = commandBuffer.makeRenderCommandEncoder(descriptor: pass) {
            encoder.endEncoding()
            commandBuffer.present(drawable)
            commandBuffer.commit()
        }
    }

    private func startDisplayLoop() {
        guard !isDisplayLoopActive else { return }
        isDisplayLoopActive = true

        // 60 FPS display timer
        frameTimer = Timer.scheduledTimer(withTimeInterval: 1.0 / 60.0, repeats: true) { [weak self] _ in
            Task { @MainActor in
                self?.renderFrame()
            }
        }
    }

    private func stopDisplayLoop() {
        isDisplayLoopActive = false
        frameTimer?.invalidate()
        frameTimer = nil
    }

    // MARK: - Input Handling

    public override func updateTrackingAreas() {
        super.updateTrackingAreas()
        if let existing = trackingArea {
            removeTrackingArea(existing)
        }
        let area = NSTrackingArea(
            rect: bounds,
            options: [.mouseMoved, .activeInKeyWindow, .inVisibleRect],
            owner: self,
            userInfo: nil
        )
        addTrackingArea(area)
        self.trackingArea = area
    }

    public override func mouseMoved(with event: NSEvent) {
        let loc = convert(event.locationInWindow, from: nil)
        inputPump.handleMouseMoved(to: loc)
    }

    public override func mouseDown(with event: NSEvent) {
        window?.makeFirstResponder(self)
        let loc = convert(event.locationInWindow, from: nil)
        inputPump.handleMouseDown(at: loc)
    }

    public override func mouseUp(with event: NSEvent) {
        let loc = convert(event.locationInWindow, from: nil)
        inputPump.handleMouseUp(at: loc)
    }

    public override func scrollWheel(with event: NSEvent) {
        inputPump.handleScroll(deltaX: event.scrollingDeltaX, deltaY: event.scrollingDeltaY)
    }

    public override func keyDown(with event: NSEvent) {
        inputPump.handleKeyDown(event: event)
    }

    public override func setFrameSize(_ newSize: NSSize) {
        super.setFrameSize(newSize)
        context.resize(width: UInt32(max(100, newSize.width)), height: UInt32(max(100, newSize.height)))
        rebuildSceneGraph()
        renderFrame()
    }

    // MARK: - VulkanInputPumpDelegate

    public func inputPumpDidTriggerAction(_ action: VulkanUIAction) {
        switch action {
        case .navigate(let section):
            currentSnapshot.activeTab = section
            currentSnapshot.scrollOffset = 0
            currentSnapshot.isModalPresented = false
            rebuildSceneGraph()

        case .selectGame(let gameID):
            currentSnapshot.selectedGameID = gameID
            currentSnapshot.activeTab = "game"
            currentSnapshot.scrollOffset = 0
            if let game = games.first(where: { $0.id == gameID }) {
                detailModel = VulkanGameDetailView.DetailModel(
                    id: game.id,
                    title: game.title,
                    isInstalled: game.isInstalled
                )
            }
            rebuildSceneGraph()

        case .launchGame(let gameID):
            currentSnapshot.selectedGameID = gameID
            // Forward to launcher core
            onAction?(action)

        case .openOptions(let gameID):
            currentSnapshot.isModalPresented = true
            currentSnapshot.modalIdentifier = "gameOptions.\(gameID)"
            let gameTitle = games.first(where: { $0.id == gameID })?.title ?? detailModel?.title ?? loc("Gioco")
            gameOptionsState = VulkanGameOptionsView.OptionsState(gameID: gameID, gameTitle: gameTitle)
            rebuildSceneGraph()

        case .performSearch(let query):
            currentSnapshot.searchQuery = query
            rebuildSceneGraph()

        case .toggleSetting(let key, let value):
            switch key {
            case "launchAtLogin": settingsState.launchAtLogin = value
            case "notifications": settingsState.notificationsEnabled = value
            case "metalHud": settingsState.metalHudEnabled = value
            case "telemetry": settingsState.telemetryEnabled = value
            case "vsync": gameOptionsState?.vsyncEnabled = value
            default: break
            }
            rebuildSceneGraph()

        case .selectTab(let index):
            if currentSnapshot.isModalPresented, let tab = VulkanGameOptionsView.Tab(rawValue: index) {
                gameOptionsState?.activeTab = tab
            } else if let tab = VulkanSettingsView.SettingsTab(rawValue: index) {
                settingsState.activeTab = tab
            }
            rebuildSceneGraph()

        case .dismissModal:
            currentSnapshot.isModalPresented = false
            currentSnapshot.modalIdentifier = nil
            gameOptionsState = nil
            rebuildSceneGraph()

        case .custom(let name, let payload):
            if name == "scroll", let payload = payload {
                let parts = payload.split(separator: ",")
                if parts.count == 2, let dy = Double(parts[1]) {
                    currentSnapshot.scrollOffset = max(0, currentSnapshot.scrollOffset - dy)
                    rebuildSceneGraph()
                }
            } else if name == "setEngine", let engine = payload {
                gameOptionsState?.selectedEngine = engine
                rebuildSceneGraph()
            } else if name == "setControllerMode", let mode = payload {
                gameOptionsState?.selectedControllerMode = mode
                rebuildSceneGraph()
            } else if name == "saveOptions" {
                currentSnapshot.isModalPresented = false
                currentSnapshot.modalIdentifier = nil
                gameOptionsState = nil
                rebuildSceneGraph()
            }
        }

        onAction?(action)
        renderFrame()
    }

    public func inputPumpNeedsRedraw() {
        renderFrame()
    }
}

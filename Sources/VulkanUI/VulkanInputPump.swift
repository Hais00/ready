// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import CoreGraphics
import AppKit
import LauncherCore

/// Delegate receiving processed actions from multi-modal user input.
public protocol VulkanInputPumpDelegate: AnyObject {
    func inputPumpDidTriggerAction(_ action: VulkanUIAction)
    func inputPumpNeedsRedraw()
}

/// Translates mouse, keyboard, and gamepad events into SceneGraph state updates and actions.
public final class VulkanInputPump {
    public weak var delegate: VulkanInputPumpDelegate?
    private weak var sceneGraph: VulkanSceneGraph?

    private var hoveredNode: VulkanNode?
    private var pressedNode: VulkanNode?
    private var focusedNode: VulkanNode?

    public init(sceneGraph: VulkanSceneGraph) {
        self.sceneGraph = sceneGraph
    }

    public func setSceneGraph(_ sceneGraph: VulkanSceneGraph) {
        self.sceneGraph = sceneGraph
    }

    // MARK: - Mouse Input

    public func handleMouseMoved(to point: CGPoint) {
        guard let scene = sceneGraph else { return }
        let hit = scene.root.hitTest(point: point)

        if hit !== hoveredNode {
            hoveredNode?.interactionState.isHovered = false
            hoveredNode = hit
            hoveredNode?.interactionState.isHovered = true
            delegate?.inputPumpNeedsRedraw()
        }
    }

    public func handleMouseDown(at point: CGPoint) {
        guard let scene = sceneGraph else { return }
        if let hit = scene.root.hitTest(point: point) {
            pressedNode = hit
            hit.interactionState.isPressed = true
            focusedNode?.interactionState.isFocused = false
            focusedNode = hit
            hit.interactionState.isFocused = true
            delegate?.inputPumpNeedsRedraw()
        }
    }

    public func handleMouseUp(at point: CGPoint) {
        guard let pressed = pressedNode else { return }
        pressed.interactionState.isPressed = false
        pressedNode = nil
        delegate?.inputPumpNeedsRedraw()

        guard let scene = sceneGraph else { return }
        if let hit = scene.root.hitTest(point: point), hit === pressed, let action = hit.action {
            delegate?.inputPumpDidTriggerAction(action)
        }
    }

    public func handleScroll(deltaX: CGFloat, deltaY: CGFloat) {
        // Delta dispatched as custom or scroll action
        delegate?.inputPumpDidTriggerAction(.custom(name: "scroll", payload: "\(deltaX),\(deltaY)"))
    }

    // MARK: - Keyboard Input

    public func handleKeyDown(event: NSEvent) {
        switch event.keyCode {
        case 36: // Enter / Return
            if let focused = focusedNode, let action = focused.action {
                delegate?.inputPumpDidTriggerAction(action)
            }
        case 53: // Escape
            delegate?.inputPumpDidTriggerAction(.dismissModal)
        case 123: // Left Arrow
            delegate?.inputPumpDidTriggerAction(.custom(name: "navigate_left", payload: nil))
        case 124: // Right Arrow
            delegate?.inputPumpDidTriggerAction(.custom(name: "navigate_right", payload: nil))
        case 125: // Down Arrow
            delegate?.inputPumpDidTriggerAction(.custom(name: "navigate_down", payload: nil))
        case 126: // Up Arrow
            delegate?.inputPumpDidTriggerAction(.custom(name: "navigate_up", payload: nil))
        default:
            if let chars = event.characters, !chars.isEmpty {
                delegate?.inputPumpDidTriggerAction(.custom(name: "text_input", payload: chars))
            }
        }
    }

    // MARK: - Controller Input

    private var navigator = ControllerNavigator()

    /// One state of Ready's controller framework (bits and signs of
    /// ready_input_state). Call it again without changes while a direction is held.
    public func handleController(buttons: UInt32, x: Float, y: Float, time: TimeInterval) {
        for event in navigator.update(buttons: ControllerButtons(rawValue: buttons), x: x, y: y, time: time) {
            switch event {
            case .move(.up): navigate("up")
            case .move(.down): navigate("down")
            case .move(.left): navigate("left")
            case .move(.right): navigate("right")
            case .activate:
                if let action = focusedNode?.action { delegate?.inputPumpDidTriggerAction(action) }
            case .cancel: delegate?.inputPumpDidTriggerAction(.dismissModal)
            case .west, .north, .menu, .guide, .previous, .next, .settingsTab: break
            }
        }
    }

    private func navigate(_ direction: String) {
        delegate?.inputPumpDidTriggerAction(.custom(name: "navigate_" + direction, payload: nil))
    }
}

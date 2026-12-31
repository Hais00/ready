// SPDX-License-Identifier: GPL-3.0-only
import Foundation

/// Canonical high-level UI snapshot for seamless bidirectional fallback between
/// native Metal/AppKit and external eGPU Vulkan presentation.
public struct ReadyShellSnapshot: Equatable, Codable, Sendable {
    public var activeTab: String
    public var selectedGameID: String?
    public var searchQuery: String
    public var scrollOffset: Double
    public var isModalPresented: Bool
    public var modalIdentifier: String?
    public var timestamp: Date

    public init(
        activeTab: String = "library",
        selectedGameID: String? = nil,
        searchQuery: String = "",
        scrollOffset: Double = 0.0,
        isModalPresented: Bool = false,
        modalIdentifier: String? = nil,
        timestamp: Date = Date()
    ) {
        self.activeTab = activeTab
        self.selectedGameID = selectedGameID
        self.searchQuery = searchQuery
        self.scrollOffset = scrollOffset
        self.isModalPresented = isModalPresented
        self.modalIdentifier = modalIdentifier
        self.timestamp = timestamp
    }

    public static func `default`() -> ReadyShellSnapshot {
        ReadyShellSnapshot()
    }

    public func encodeToJSON() throws -> Data {
        let encoder = JSONEncoder()
        encoder.outputFormatting = [.sortedKeys]
        encoder.dateEncodingStrategy = .iso8601
        return try encoder.encode(self)
    }

    public static func decodeFromJSON(_ data: Data) throws -> ReadyShellSnapshot {
        let decoder = JSONDecoder()
        decoder.dateDecodingStrategy = .iso8601
        return try decoder.decode(ReadyShellSnapshot.self, from: data)
    }
}

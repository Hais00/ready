// SPDX-License-Identifier: GPL-3.0-only

import Foundation
import ReadySteam

private final class ReadySteamLogBox: @unchecked Sendable {
    let handler: @Sendable (LogLevel, String, String) -> Void

    init(_ handler: @escaping @Sendable (LogLevel, String, String) -> Void) {
        self.handler = handler
    }
}

private let readySteamLogTrampoline: rs_log_callback_t = { level, subsystem, message, userData in
    guard let userData else { return }
    let box = Unmanaged<ReadySteamLogBox>.fromOpaque(userData).takeUnretainedValue()
    let sub = String(cString: subsystem)
    let msg = String(cString: message)
    box.handler(LogLevel(rawCValue: level), sub, msg)
}

/// Process-wide ReadySteam runtime owner.
///
/// Sessions created from this runtime retain a strong reference to `self`,
/// guaranteeing `rs_runtime_destroy` cannot execute while a session is alive
/// unless explicitly shut down.
public final class ReadySteamRuntime: @unchecked Sendable {
    public typealias LogHandler = @Sendable (LogLevel, String, String) -> Void

    private let lock = NSLock()
    private var handle: rs_runtime_t?
    private var logBoxPointer: UnsafeMutableRawPointer?

    public static var abiVersion: UInt32 {
        rs_abi_version()
    }

    public static var versionString: String {
        String(cString: rs_version_string())
    }

    public init(
        configuration: RuntimeConfiguration = RuntimeConfiguration(),
        logHandler: LogHandler? = nil
    ) throws {
        var boxPointer: UnsafeMutableRawPointer?
        if let logHandler {
            boxPointer = Unmanaged.passRetained(ReadySteamLogBox(logHandler)).toOpaque()
        }

        var createdHandle: rs_runtime_t?
        let status: rs_error_t = withOptionalCString(configuration.dataRootPath) { dataRootPtr in
            withOptionalCString(configuration.deviceFriendlyName) { deviceNamePtr in
                var config = rs_runtime_config_t(
                    header: makeStructHeader(rs_runtime_config_t.self),
                    data_root_path: dataRootPtr,
                    device_friendly_name: deviceNamePtr,
                    transport_mode: configuration.transportMode.rawValue,
                    log_level: configuration.logLevel.rawValue,
                    log_callback: boxPointer != nil ? readySteamLogTrampoline : nil,
                    log_user_data: boxPointer,
                    flags: configuration.flags,
                    reserved: 0
                )
                return rs_runtime_create(&config, &createdHandle)
            }
        }

        guard status == RS_OK, let validHandle = createdHandle else {
            if let boxPointer {
                Unmanaged<ReadySteamLogBox>.fromOpaque(boxPointer).release()
            }
            throw ReadySteamError(rawError: status != RS_OK ? status : RS_ERR_INTERNAL)
        }

        self.handle = validHandle
        self.logBoxPointer = boxPointer
    }

    deinit {
        destroyIfNeeded()
    }

    /// Explicitly destroys the underlying `rs_runtime_t` if not already destroyed.
    /// Safe to call multiple times.
    public func shutdown() {
        destroyIfNeeded()
    }

    public var isActive: Bool {
        lock.lock()
        defer { lock.unlock() }
        return handle != nil
    }

    internal func withHandle<Result>(_ body: (rs_runtime_t) throws -> Result) throws -> Result {
        lock.lock()
        defer { lock.unlock() }
        guard let handle else {
            throw ReadySteamError(code: .notInitialized, detailCode: "runtime_destroyed")
        }
        return try body(handle)
    }

    private func destroyIfNeeded() {
        let extractedHandle: rs_runtime_t?
        let extractedLogBox: UnsafeMutableRawPointer?

        lock.lock()
        extractedHandle = handle
        extractedLogBox = logBoxPointer
        handle = nil
        logBoxPointer = nil
        lock.unlock()

        if let extractedHandle {
            rs_runtime_destroy(extractedHandle)
        }
        if let extractedLogBox {
            Unmanaged<ReadySteamLogBox>.fromOpaque(extractedLogBox).release()
        }
    }
}

// SPDX-License-Identifier: GPL-3.0-only

import CoreImage
import Darwin
import Foundation
import ReadySteamKit

private func out(_ line: String) {
    print(line)
    fflush(stdout)
}

private func errOut(_ line: String) {
    fputs(line + "\n", stderr)
    fflush(stderr)
}

private struct CLIOptions {
    var offlineSmoke = false
    var username: String?
    var refreshToken: String?
    var refreshTokenStdin = false
    var dataRoot: String?
    var holdSeconds: Double = 3.0
    var testReconnect = false
    var verbose = false
    var showHelp = false

    static func parse(_ args: [String]) throws -> CLIOptions {
        var opts = CLIOptions()
        var i = 1
        while i < args.count {
            let arg = args[i]
            switch arg {
            case "--help", "-h":
                opts.showHelp = true
            case "--self-test", "--offline-smoke":
                opts.offlineSmoke = true
            case "--username":
                i += 1
                guard i < args.count else { throw CLIArgError("--username requires a value") }
                opts.username = args[i]
            case "--refresh-token":
                i += 1
                guard i < args.count else { throw CLIArgError("--refresh-token requires a value") }
                opts.refreshToken = args[i]
            case "--refresh-token-stdin":
                opts.refreshTokenStdin = true
            case "--data-root":
                i += 1
                guard i < args.count else { throw CLIArgError("--data-root requires a value") }
                opts.dataRoot = args[i]
            case "--hold-seconds":
                i += 1
                guard i < args.count, let val = Double(args[i]), val >= 0 else {
                    throw CLIArgError("--hold-seconds requires a non-negative number")
                }
                opts.holdSeconds = val
            case "--test-reconnect":
                opts.testReconnect = true
            case "--verbose", "-v":
                opts.verbose = true
            default:
                throw CLIArgError("Unknown argument: \(arg)")
            }
            i += 1
        }
        return opts
    }
}

private struct CLIArgError: Error, CustomStringConvertible {
    let description: String
    init(_ description: String) { self.description = description }
}

private func renderTerminalQR(_ text: String) -> String? {
    guard let data = text.data(using: .utf8),
          let filter = CIFilter(name: "CIQRCodeGenerator")
    else { return nil }
    filter.setValue(data, forKey: "inputMessage")
    filter.setValue("L", forKey: "inputCorrectionLevel")
    guard let image = filter.outputImage else { return nil }

    let extent = image.extent.integral
    let width = Int(extent.width)
    let height = Int(extent.height)
    guard width > 0, height > 0, width <= 256, height <= 256 else { return nil }

    var pixels = [UInt8](repeating: 255, count: width * height)
    let context = CIContext(options: [.useSoftwareRenderer: true])
    guard let colorSpace = CGColorSpace(name: CGColorSpace.linearGray) else { return nil }
    context.render(
        image,
        toBitmap: &pixels,
        rowBytes: width,
        bounds: extent,
        format: .L8,
        colorSpace: colorSpace
    )

    // Quiet zone of 2 modules around the matrix, rendered with UTF-8 half blocks.
    let quiet = 2
    let totalW = width + quiet * 2
    let totalH = height + quiet * 2
    func isDark(x: Int, y: Int) -> Bool {
        let mx = x - quiet
        let my = y - quiet
        guard mx >= 0, mx < width, my >= 0, my < height else { return false }
        // CIImage origin is bottom-left; flip vertically for top-to-bottom printing.
        let py = (height - 1) - my
        return pixels[py * width + mx] < 128
    }

    var lines = [String]()
    var y = 0
    while y < totalH {
        var line = String()
        line.reserveCapacity(totalW)
        for x in 0..<totalW {
            let top = isDark(x: x, y: y)
            let bottom = (y + 1 < totalH) ? isDark(x: x, y: y + 1) : false
            switch (top, bottom) {
            case (true, true): line.append("█")
            case (true, false): line.append("▀")
            case (false, true): line.append("▄")
            case (false, false): line.append(" ")
            }
        }
        lines.append(line)
        y += 2
    }
    return lines.joined(separator: "\n")
}

private func printUsage() {
    out("""
    ReadySteamDemoCLI (ReadySteam native C++20 + ReadySteamKit Swift Concurrency)

    Usage:
      ReadySteamDemoCLI --self-test | --offline-smoke
      ReadySteamDemoCLI [--data-root <path>] [--hold-seconds <N>] [--test-reconnect] [--verbose]
      ReadySteamDemoCLI --username <user> (--refresh-token <token> | --refresh-token-stdin) [options]

    Options:
      --self-test, --offline-smoke  Verify runtime/session init, snapshot, cancellation, and clean shutdown offline
      --username <user>             Steam account name (used with --refresh-token or --refresh-token-stdin)
      --refresh-token <token>       Existing refresh token for token logon (never printed to stdout/logs)
      --refresh-token-stdin         Read refresh token from first line of stdin
      --data-root <path>            Data root directory (defaults to a temporary directory)
      --hold-seconds <N>            Seconds to hold online session for heartbeat observation (default: 3)
      --test-reconnect              Exercise reconnect() while online
      --verbose, -v                 Enable debug log level
      --help, -h                    Show this help message
    """)
}

private func makeTempDataRoot() throws -> (url: URL, cleanup: Bool) {
    let dir = FileManager.default.temporaryDirectory
        .appendingPathComponent("readysteam-demo-\(UUID().uuidString)", isDirectory: true)
    try FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true, attributes: [.posixPermissions: 0o700])
    return (dir, true)
}

private func runOfflineSmoke(dataRootPath: String, logLevel: LogLevel) async throws {
    out("[Smoke] ABI version: \(String(format: "0x%08x", ReadySteamRuntime.abiVersion)) (\(ReadySteamRuntime.versionString))")
    let runtime = try ReadySteamRuntime(
        configuration: RuntimeConfiguration(
            dataRootPath: dataRootPath,
            deviceFriendlyName: "Ready for macOS",
            transportMode: .direct,
            logLevel: logLevel
        )
    ) { level, subsystem, message in
        out("[Log][\(level)][\(subsystem)] \(message)")
    }

    let session = try ReadySteamClientSession(
        runtime: runtime,
        configuration: SessionConfiguration(
            profileUUID: UUID(),
            generationUUID: UUID(),
            heartbeatIntervalSec: 15,
            requestTimeoutSec: 10
        )
    )

    let eventTask = Task {
        for await event in session.events {
            out("[Event] \(event)")
        }
    }

    let snap = try await session.snapshot()
    out("[Smoke] Initial snapshot: state=\(snap.connectionState) epoch=\(snap.sessionEpoch) friends=\(snap.friends.count)")

    // Verify async cancellation / offline error path cleanly without hanging.
    let cancelledTask = Task {
        try await session.fetchLibrary(paged: false)
    }
    cancelledTask.cancel()
    do {
        _ = try await cancelledTask.value
        out("[Smoke] Cancelled fetchLibrary unexpectedly succeeded")
    } catch let error as ReadySteamError {
        out("[Smoke] Cancelled/offline fetchLibrary returned expected ReadySteamError: \(error.code)")
    }

    do {
        try await session.goOffline()
    } catch let error as ReadySteamError {
        out("[Smoke] goOffline while offline returned expected ReadySteamError: \(error.code)")
    }

    await session.shutdown()
    eventTask.cancel()
    _ = await eventTask.result

    do {
        _ = try await session.snapshot()
        throw CLIArgError("Expected snapshot() after shutdown() to throw .notInitialized")
    } catch let error as ReadySteamError where error.code == .notInitialized {
        out("[Smoke] Post-shutdown snapshot rejected as expected (\(error.code))")
    }

    runtime.shutdown()
    out("[Smoke] Offline smoke test PASSED.")
}

private func runLiveDemo(options: CLIOptions, dataRootPath: String) async throws {
    let logLevel: LogLevel = options.verbose ? .debug : .warn
    out("[ReadySteam] Version \(ReadySteamRuntime.versionString) (ABI \(String(format: "0x%08x", ReadySteamRuntime.abiVersion)))")

    let runtime = try ReadySteamRuntime(
        configuration: RuntimeConfiguration(
            dataRootPath: dataRootPath,
            deviceFriendlyName: "Ready for macOS",
            transportMode: .direct,
            logLevel: logLevel
        )
    ) { level, subsystem, message in
        out("[Log][\(level)][\(subsystem)] \(message)")
    }

    let session = try ReadySteamClientSession(
        runtime: runtime,
        configuration: SessionConfiguration(
            profileUUID: UUID(),
            generationUUID: UUID(),
            heartbeatIntervalSec: 15,
            requestTimeoutSec: 180
        )
    )

    let eventTask = Task {
        for await event in session.events {
            switch event {
            case .stateChanged(let info):
                out("[State] \(info.state) (context=\(info.resultContext), eresult=\(info.steamEResult), reason=\(info.reason))")
            case .qrChallenge(let qr):
                out("")
                out("============================================================")
                out("QR Login (scan with Steam Mobile App):")
                if let ascii = renderTerminalQR(qr.url) {
                    out(ascii)
                }
                out("URL: \(qr.url)")
                out("============================================================")
                out("")
            case .guardChallenge(let challenge):
                out("[SteamGuard] method=\(challenge.method) prevIncorrect=\(challenge.previousIncorrect) instructions=\"\(challenge.instructions)\"")
                if challenge.method == .deviceCode || challenge.method == .emailCode {
                    out("[SteamGuard] Enter verification code: ")
                    if let code = readLine()?.trimmingCharacters(in: .whitespacesAndNewlines), !code.isEmpty {
                        Task {
                            do {
                                try await session.submitGuardCode(challengeID: challenge.challengeID, code: code)
                            } catch {
                                errOut("[SteamGuard] submitGuardCode failed: \(error)")
                            }
                        }
                    }
                }
            case .credentialsMinted(let creds):
                out("[Auth] Credentials minted for '\(creds.username)' (refresh token redacted).")
            case .personaUpdated(let persona):
                out("[Persona] steamID=\(persona.account.steamID) account='\(persona.account.accountName)' display='\(persona.account.displayName)' state=\(persona.account.personaState)")
            case .friendsUpdated(let friends):
                out("[Friends] update incremental=\(friends.incremental) count=\(friends.friends.count)")
            case .playingSessionChanged(let playing):
                out("[PlayingSession] blocked=\(playing.playingSession.playingBlocked) appID=\(playing.playingSession.playingAppID)")
            case .heartbeat(let hb):
                out("[Heartbeat] seq=\(hb.sequence) epoch=\(hb.sessionEpoch) state=\(hb.state)")
            case .chatMessage, .chatTyping, .gameInvite, .richPresenceUpdated:
                break
            }
        }
    }

    do {
        var resolvedAccount: AccountInfo?
        if let username = options.username, let token = options.refreshToken {
            out("[Connect] Connecting with refresh token for user '\(username)'...")
            let result = try await session.connect(username: username, refreshToken: token)
            resolvedAccount = result.account
            out("[Connect] Connected (alreadyOnline=\(result.alreadyOnline)).")
        } else {
            out("[Auth] Starting QR authentication session...")
            resolvedAccount = try await session.beginQRAuth(
                deviceFriendlyName: "Ready for macOS",
                persistentSession: true
            )
            out("[Auth] QR authentication completed.")
        }

        var snap = try await session.snapshot()
        var account = resolvedAccount ?? snap.account
        if account?.displayName.isEmpty ?? true {
            for _ in 0..<20 {
                try? await Task.sleep(nanoseconds: 100_000_000)
                snap = try await session.snapshot()
                if let updated = snap.account, !updated.displayName.isEmpty {
                    account = updated
                    break
                }
            }
        }
        if let account {
            out("[Account] steamID=\(account.steamID) accountName='\(account.accountName)' displayName='\(account.displayName)' personaState=\(account.personaState)")
        } else {
            out("[Account] Logged in (state=\(snap.connectionState)), awaiting persona update.")
        }

        out("[Library] Fetching owned library...")
        let library = try await session.fetchLibrary(paged: false)
        out("[Library] Total games: \(library.totalGames) (returned=\(library.games.count), licenseComplete=\(library.licenseMembershipComplete))")
        for game in library.games.prefix(15) {
            let title = game.title ?? "<untitled>"
            out("  - [\(game.appID)] \(title) (playtime=\(game.playtimeMinutes)m)")
        }

        out("[Friends] Fetching friends list (offset=0, limit=50)...")
        let friends = try await session.fetchFriends(offset: 0, limit: 50)
        out("[Friends] Total friends: \(friends.totalCount) (returned=\(friends.friends.count), hasMore=\(friends.hasMore))")
        for friend in friends.friends.prefix(15) {
            let gameSuffix = friend.gameName.isEmpty ? "" : " playing '\(friend.gameName)'"
            out("  - \(friend.steamID) '\(friend.displayName)' [\(friend.personaState)]\(gameSuffix)")
        }

        if options.testReconnect {
            out("[Reconnect] Dropping CM connection via goOffline() and reconnecting...")
            try await session.goOffline()
            let reconnected = try await session.reconnect()
            let postSnap = try await session.snapshot()
            out("[Reconnect] Completed (alreadyOnline=\(reconnected.alreadyOnline), state=\(postSnap.connectionState)).")
            let refreshedFriends = try await session.fetchFriends(offset: 0, limit: 10)
            out("[Reconnect] Verified post-reconnect friends query (total=\(refreshedFriends.totalCount)).")
        }

        if options.holdSeconds > 0 {
            out("[Session] Holding online session for \(options.holdSeconds)s...")
            try? await Task.sleep(nanoseconds: UInt64(options.holdSeconds * 1_000_000_000))
        }

        out("[Session] Logging out (preserving credentials)...")
        try? await session.logout(forgetCredentials: false)
    } catch {
        errOut("[ReadySteamDemoCLI] Error: \(error)")
        await session.shutdown()
        eventTask.cancel()
        _ = await eventTask.result
        runtime.shutdown()
        throw error
    }

    await session.shutdown()
    eventTask.cancel()
    _ = await eventTask.result
    runtime.shutdown()
    out("[Session] Shutdown complete.")
}

do {
    var options = try CLIOptions.parse(CommandLine.arguments)
    if options.showHelp {
        printUsage()
        Foundation.exit(0)
    }

    if options.refreshTokenStdin {
        options.refreshToken = readLine()?.trimmingCharacters(in: .newlines)
    }
    if (options.username != nil) != (options.refreshToken != nil) {
        throw CLIArgError("Both --username and --refresh-token (or --refresh-token-stdin) are required together.")
    }

    let rootInfo: (url: URL, cleanup: Bool)
    if let custom = options.dataRoot {
        let url = URL(fileURLWithPath: custom, isDirectory: true)
        try FileManager.default.createDirectory(at: url, withIntermediateDirectories: true, attributes: [.posixPermissions: 0o700])
        rootInfo = (url, false)
    } else {
        rootInfo = try makeTempDataRoot()
    }
    defer {
        if rootInfo.cleanup {
            try? FileManager.default.removeItem(at: rootInfo.url)
        }
    }

    if options.offlineSmoke {
        try await runOfflineSmoke(
            dataRootPath: rootInfo.url.path,
            logLevel: options.verbose ? .debug : .info
        )
    } else {
        try await runLiveDemo(options: options, dataRootPath: rootInfo.url.path)
    }
} catch let error as CLIArgError {
    errOut("Argument error: \(error)")
    printUsage()
    Foundation.exit(2)
} catch {
    errOut("Fatal: \(error)")
    Foundation.exit(1)
}

<!-- SPDX-License-Identifier: GPL-3.0-only -->
# Swift Integration (`ReadySteam.framework` & `ReadySteamKit`)

This document describes the Clang module layout for `ReadySteam.framework`, the Swift Concurrency package `ReadySteamKit` (`Engine/ReadySteam/Bindings/Swift/`), `ReadySteamDemoCLI`, and the integration state with `ReadyLauncher`.

---

## 1. `ReadySteam.framework` & `module.modulemap`

On macOS (`darwin-arm64` and `darwin-x86_64`), `CMakeLists.txt` builds `ReadySteam.framework` with:
- Umbrella header: `include/ReadySteam/ReadySteam.h`
- Sub-headers: `ReadySteamTypes.h`, `ReadySteamEvents.h`, `ReadySteamVersion.h`
- Install name: `@rpath/ReadySteam.framework/Versions/A/ReadySteam`
- Module map (`Bindings/C/module.modulemap`):
  ```modulemap
  // SPDX-License-Identifier: GPL-3.0-only
  framework module ReadySteam {
    umbrella header "ReadySteam.h"
    export *
    module * { export * }
  }
  ```

Bundle layout emitted under `Build/ReadySteam/darwin-arm64/ReadySteam.framework/`:
```text
ReadySteam.framework/
├── ReadySteam -> Versions/Current/ReadySteam
├── Headers -> Versions/Current/Headers
├── Modules -> Versions/Current/Modules
├── Resources -> Versions/Current/Resources
└── Versions/
    ├── Current -> A
    └── A/
        ├── ReadySteam
        ├── Headers/{ReadySteam.h,ReadySteamTypes.h,ReadySteamEvents.h,ReadySteamVersion.h}
        ├── Modules/module.modulemap
        └── Resources/Info.plist
```

All C ABI headers use `RS_ASSUME_NONNULL_BEGIN` / `RS_NONNULL` / `RS_NULLABLE` and fixed-width integer typedefs (`rs_error_t`, `rs_connection_state_t`, `rs_persona_state_t`, etc.) so Swift 5.10 / 6.4 imports them cleanly with strict concurrency checking.

---

## 2. `ReadySteamKit` Swift Concurrency Wrapper

`Engine/ReadySteam/Bindings/Swift/Package.swift` defines two products (`ReadySteamKit` library and `ReadySteamDemoCLI` executable) and `ReadySteamKitTests` (targeting macOS 14+). It resolves the framework directory from `READY_STEAM_FRAMEWORK_DIR` or defaults to `Build/ReadySteam/darwin-arm64`.

### 2.1 `ReadySteamRuntime` (`ReadySteamRuntime.swift`)
- `public final class ReadySteamRuntime: @unchecked Sendable` owns the opaque `rs_runtime_t` handle protected by `NSLock`.
- Bridges `rs_log_callback_t` via an `Unmanaged<ReadySteamLogBox>` trampoline to a `@Sendable (LogLevel, String, String) -> Void` handler.
- Exposes `shutdown()` (idempotent) and calls `rs_runtime_destroy` in `deinit`.

### 2.2 `ReadySteamClientSession` Actor & `ReadySteamClient` Facade (`ReadySteamClientSession.swift`, `ReadySteamClient.swift`)
- `public actor ReadySteamClientSession` wraps a single profile's `rs_session_t` (both direct in-process `rs_session_create` and authenticated `RDSM` IPC `rs_session_create_ipc(..., ipcSecret:)`).
- `public actor ReadySteamClient` and `public actor ReadySteamGameSession` (`ReadySteamClient.swift`) expose the high-level Swift Concurrency entry points (`connect()`, `authenticateWithQR()`, `currentAccount()`, `library()`, `friends()`, `setPresence(_:)`, `prepareGame(appID:platform:architecture:)`, `start()`, `finish()`, `shutdown()`).
- **Runtime Lifetime Safety:** Holds `public nonisolated let runtime: ReadySteamRuntime` strongly, guaranteeing `ReadySteamRuntime.deinit` cannot destroy `rs_runtime_t` while any `ReadySteamClientSession` is alive.
- **Event Stream:** Exposes `public nonisolated let events: AsyncStream<ReadySteamEvent>` constructed with `bufferingPolicy: .bufferingNewest(256)` covering all 12 `RS_EVENT_*` kinds (`stateChanged`, `qrChallenge`, `guardChallenge`, `credentialsMinted`, `personaUpdated`, `friendsUpdated`, `playingSessionChanged`, `chatMessage`, `chatTyping`, `gameInvite`, `richPresenceUpdated`, `heartbeat`).
  - `CredentialsMintedEvent` conforms to `CustomStringConvertible` / `CustomDebugStringConvertible` and redacts `refreshToken` as `<redacted>`.
- **Async Request Bridging & Cancellation:**
  - `performAsync` bridges C completion callbacks via `CheckedContinuation` and `withTaskCancellationHandler` (`rs_request_cancel(session, reqID)`).
  - `fetchLibrary(paged: ...)` accumulates paged callbacks into a single `LibrarySnapshot`, while `nonisolated func libraryPages(...) -> AsyncThrowingStream<LibrarySnapshot, Error>` streams pages incrementally as they arrive.
- **Non-blocking Teardown (`shutdown() async`):**
  - `rs_session_destroy` waits for C++ worker/callback threads to drain, so calling it synchronously on Swift Concurrency's cooperative thread pool could risk thread starvation.
  - `ReadySteamClientSession` defines a dedicated `private static let lifecycleQueue = DispatchQueue(label: "app.ready.ReadySteam.session.lifecycle", qos: .userInitiated)`:
    - `public func shutdown() async` extracts `(sessionHandle, retainedEventBox)` under `SessionLifecycleBox`'s lock, dispatches `rs_session_destroy` + `eventBox.finish()` onto `lifecycleQueue`, and awaits completion via `CheckedContinuation` without blocking cooperative worker threads.
    - `deinit` performs the same dispatch onto `lifecycleQueue` if `shutdown()` was not explicitly awaited, retaining `runtimeRef` until `rs_session_destroy` finishes.

### 2.3 `ReadySteamError` & Models (`ReadySteamError.swift`, `ReadySteamModels.swift`)
- `ReadySteamError` maps all 34 `RS_ERR_*` codes (`ReadySteamErrorCode`), `steamEResult`, `ReadySteamFailureReason` (`RS_FAIL_REASON_*`), `retryAfterSec`, and `detailCode`.
- Models (`AccountInfo`, `SessionSnapshot`, `LibraryItem`, `CatalogDetails`, `InstallPlan`, `GameAuthResult`, `FriendInfo`, `PrivacySettings`, `PresenceDetails`, `ChatMessage`, `GameInvite`, `AchievementsPage`, `CloudListResult`, `CloudTransferResult`) copy all borrowed C strings/arrays immediately inside C callback trampolines before returning from C.

---

## 3. `ReadySteamDemoCLI` & Offline Verification

`Engine/ReadySteam/Bindings/Swift/Sources/ReadySteamDemoCLI/main.swift` demonstrates the full Swift Concurrency lifecycle against `ReadySteam.framework`:
- `--offline-smoke` / `--self-test`: initializes `ReadySteamRuntime` + `ReadySteamClientSession`, inspects initial `snapshot()`, verifies task cancellation of `fetchLibrary`, exercises `goOffline()`, awaits `session.shutdown()`, verifies post-shutdown `snapshot()` throws `.notInitialized`, and calls `runtime.shutdown()`. **Verified passing** on `darwin-arm64`.
- Live mode (`ReadySteamDemoCLI [--verbose]` or `--username <user> --refresh-token-stdin`): renders a UTF-8 terminal QR code alongside the QR URL (`requestTimeoutSec: 180`) or reads a token from stdin, prints account info, fetches library & friends, optionally tests `reconnect()`, holds for heartbeat observation, logs out, and shuts down cleanly. *(Live pre-auth CM connection — 40 endpoints loaded, TLS WebSocket connected, QR challenge generated and rotated — was verified; full interactive QR approval was skipped per user request.)*

`Engine/ReadySteam/Tests/Swift/ReadySteamKitTests.swift` verifies (7/7 passing on `darwin-arm64`):
- `Bindings/C/ReadySteamCShim.c` struct header initialization and `RS_ERR_ABI_MISMATCH` rejection.
- All 34 `rs_error_t` mappings and `ReadySteamFailureReason`.
- Unterminated fixed C-string decoding.
- All 12 `RS_EVENT_*` event kinds and `CredentialsMintedEvent` token redaction.
- Model conversions (`InstallPlan`, `PlatformMask`, `SessionSnapshot`, `PrivacySettings`, `CloudListResult`).
- `ReadySteamClient` / `ReadySteamGameSession` offline lifecycle and `RS_TRANSPORT_IPC` configuration validation (`testReadySteamClientFacadeAndIpcValidation`).
- Duplicate `(profileUUID, generationUUID)` `.busy` rejection, distinct generation coexistence, strong `runtime` retention, cancellation, epoch increments on `goOffline`/`logout`, synchronous `.invalidArg` validation, `.notOnline` offline guards, double `shutdown()`, and post-shutdown `.notInitialized`.

---

## 4. `ReadyLauncher` Integration Status

### Implemented in Repository
- **`Package.swift`**: Conditionally compiles `ReadySteamKit` when `Build/ReadySteam/darwin-arm64/ReadySteam.framework/ReadySteam` (or `$READY_STEAM_FRAMEWORK_DIR`) exists, links `ReadySteam.framework` into `ReadyLauncher`, defines `READY_STEAM_NATIVE_AVAILABLE`, and adds `@loader_path/../Frameworks` and `@executable_path/../Frameworks` rpaths.
- **Bundle Staging & Signing (`Scripts/build_ready.py`, `Scripts/sign_ready.py`):** Embeds `ReadySteam.framework` into `Contents/Frameworks/ReadySteam.framework` (preserving symlinks) and signs `Versions/A/ReadySteam` -> `ReadySteam.framework` inside-out before signing `Ready.app`.
- **Backend Selector & Session Adapter (`Sources/ReadyLauncher/Stores/Steam/`):**
  - `ReadySteamBackendSelector.swift` provides `ReadySteamBackendMode` (`.legacy` vs `.native`, persisted under `ready.steam.backendMode` or overridden by `READY_STEAM_BACKEND`, falling back to `.legacy` when `READY_STEAM_NATIVE_AVAILABLE` is unset) and `ReadySteamSessionHandling`.
  - `ReadySteamClientSession.swift` implements `@MainActor final class ReadySteamClientSession: ReadySteamSessionHandling`, wrapping `ReadySteamKit.ReadySteamClientSession` and `ReadySteamSharedRuntime`.
  - `ReadySteamHostAdapter.swift` probes `ReadySteam.framework`, `ReadySteamHost`, and Windows `ReadySteamHost.exe` availability.
  - `Sources/ReadyLauncher/Downloads/SteamNativeDownloadProvider.swift` defines `ReadyDownloadSteamProvider`, `LegacyStoreClientSteamProvider`, and `ReadySteamNativeDownloadProvider`.

### Completed Wiring & Remaining Live Checks in `Sources/ReadyLauncher/`
Coordinator, settings, download provider, Cloud lifecycle, and resident service routing (`SteamClientUI`, `SteamAccountCoordinator`, `SteamLibraryCoordinator`, `SteamGameAuthorization`, `SteamCloudView`, `ReadyDownloads`, `ReadySocialTitleRequest`, `GameCloudLifecycle`, `ResidentSteamServices`, and `--frontend-self-test` JSON telemetry) are wired behind `ReadySteamBackendSelector`, compiled cleanly (native & fallback), and covered by `ReadyControlsTests` (8/8 passing); live authenticated end-to-end UI and real game launch verification remain pending.

### Social and Steam Cloud

The direct and authenticated RDSM transports expose the same friends, privacy, presence, chat, invitation, achievement, and Cloud operations through the C ABI. RDSM encodes results field by field and bounds the lists and strings it decodes. Callback data belongs to its request and is copied by ReadySteamKit before it crosses into Swift. Steam gaming activity belongs to the active game SDK. Ready's `set_activity` request reports `activity_managed_by_sdk` while connected.

Ready passes the Steam account selected by its Cloud view and automatic synchronization job to all three Cloud requests. A caller that sends the original C ABI struct layout keeps the original current-account behavior. A caller that sends an expected account receives an account mismatch if the authenticated identity differs. The profile session checks the original identity and epoch before Cloud RPCs, before and after the signed HTTPS transfer, and before publishing a local copy. Ready keeps the established account and profile store, licensed launch checks, conflict prompts, and private backups when switching between Steam backends.

`IpcStoreOperationTests`, `CloudTests` and `ReadySteamStoreRoutingTests` use synthetic requests to exercise identifier binding, stale-session refusal, malformed payload handling and Classic selection. These checks cover protocol behavior without a Steam account.

<!-- SPDX-License-Identifier: GPL-3.0-only -->
# ReadySteam

Native C++20 Steam protocol, session, authentication, library, licensing, social, achievements, Steam Cloud, content-provider, and game-host framework for **Ready**, with a stable versioned C ABI (`include/ReadySteam/`), Swift Concurrency wrapper (`Bindings/Swift/`), and native host binary (`Tools/ReadySteamHost/`).

## License Boundary

- Ready-authored source files under `Engine/ReadySteam/` are licensed under **`GPL-3.0-only`**.
- `ReadySteam` targets (`ReadySteam.framework`, `libReadySteam.so`, `ReadySteamCore`, `ReadySteamProto`, `ReadySteamHost`, `ReadySteamTests`) are strictly **`GPL-3.0-only`** because static OpenSSL 3.x is `Apache-2.0` (compatible with GPLv3, incompatible with `GPL-2.0-only`).
- `ReadySteam` must **never** be linked into `ReadyGPU.dylib` / LKL (`GPL-2.0-only`) or `DepotDownloader` (`GPL-2.0-only`).
- Upstream protocol reference is `SteamRE/SteamKit` `3.5.1-Alpha.1` (`LGPL-2.1-only`). Protobuf definitions under `Tools/proto/` are reproducibly extracted and SHA-256-verified from the pinned `SteamKit-3.5.1-Alpha.1` and `SteamTracking/Protobufs` (`Unlicense`) archives (`Tools/proto/LICENSE`, `Tools/proto/PROVENANCE.json`).
- `DepotDownloader` (`3.4.0`, `GPL-2.0-only`) remains strictly behind a separate subprocess boundary (`READY_DOWNLOAD_V1`) in Classico. The native provider uses the direct authenticated session for content transfers.

## Zero-Homebrew Offline Dependency Build

All third-party C/C++ dependencies are pinned in `Engine/ReadySteam/source.json` by exact URL, version/tag, license, and SHA-256 checksum, and compiled offline without Homebrew (`/opt/homebrew`, `/usr/local`, `/opt/local` are ignored via `CMAKE_IGNORE_PREFIX_PATH` / `CMAKE_IGNORE_PATH`):

| Dependency | Version | License | Role | Purpose |
| --- | --- | --- | --- | --- |
| `steamkit` | `3.5.1-Alpha.1` | `LGPL-2.1-only` | `reference_and_proto` | Upstream protocol reference (`sources.lock.json`) |
| `steamtracking-protobufs` | `89b77382edac5f747bfc196c2edf8996a7fe92bc` | `Unlicense` | `proto` | Exact `Resources/Protobufs` submodule commit for `SteamKit 3.5.1-Alpha.1` |
| `abseil-cpp` | `20250127.2` | `Apache-2.0` | `host_and_target` | Mandatory static dependency of Protobuf `v29.3` |
| `protobuf` | `v29.3` | `BSD-3-Clause` | `host_and_target` | Host `protoc` codegen + static `libprotobuf` + bundled `utf8_range` |
| `openssl` | `3.4.8` | `Apache-2.0` | `target` | TLS 1.2/1.3, RSA PKCS#1 (`EVP_PKEY`), AES-256-CBC/ECB, SHA-1/256, HMAC, CSPRNG |
| `ixwebsocket` | `v11.4.6` | `BSD-3-Clause` | `target` | Static WebSocket (`wss://`) client backed by OpenSSL & zlib |
| `libcurl` | `8.12.1` | `curl` | `target` | Bounded HTTPS client backed by OpenSSL & OS-native CA trust |
| `zlib` | System `libz.tbd` (Darwin) / `1.3.1` (Win/Linux) | `Zlib` | `target_non_darwin` | `CMsgMulti` GZip & `DepotManifest` deflate decompression |
| `zstd` | `v1.5.7` | `BSD-3-Clause` | `target` | Steam VZip (`VSZa`) / Zstd depot chunk & manifest decompression |
| `nlohmann_json` | `v3.11.3` | `MIT` | `header_only` | Store WebAPI JSON parsing, local cache, and `ReadySteamHost` JSON status |
| `doctest` | `v2.4.11` | `MIT` | `header_only_test` | Header-only C++20 unit test runner (`Tests/Unit/` only) |

### Bootstrap Dependencies & `.proto` Definitions

```sh
# Dry-run verification
python3 Engine/ReadySteam/Tools/build_deps.py --preset darwin-arm64 --dry-run

# Fetch, SHA-256-verify, extract Tools/proto/, and build host protoc + static target libs
python3 Engine/ReadySteam/Tools/build_deps.py --preset darwin-arm64
```

Outputs are installed to `Build/ReadySteamDeps/<preset>/` (git-ignored) with third-party notices in `Build/ReadySteamDeps/<preset>/notices/`. Source tarballs are cached under `~/Library/Caches/ready-build/readysteam-sources/` (override via `READY_STEAM_SOURCE_CACHE`).

## Build & Test Commands (`darwin-arm64`)

### 1. C++20 Framework, Unit Tests & `ReadySteamHost`

`python3 -B Engine/ReadySteam/build.py` does all of this section, builds the dependencies where they are missing and leaves a receipt, `ready-steam.json`, that names the sources. Ready's build runs it when the sources changed and refuses a component of other sources. The single steps, for work on the engine itself, write no receipt:

```sh
# Configure & build ReadySteam.framework + ReadySteamTests + ReadySteamDemoCLI
cmake -S Engine/ReadySteam --preset darwin-arm64
cmake --build --preset darwin-arm64

# Run C++20 unit tests (all offline doctest cases)
ctest --test-dir Build/ReadySteam/darwin-arm64 --output-on-failure

# Build & self-test native C++20 ReadySteamHost
cmake -S Engine/ReadySteam -B Build/ReadySteam/darwin-arm64 -DREADY_STEAM_BUILD_HOST=ON
cmake --build Build/ReadySteam/darwin-arm64 --target ReadySteamHost
./Build/ReadySteam/darwin-arm64/ReadySteamHost --self-test

# Verify zero Homebrew dynamic dependencies
otool -L Build/ReadySteam/darwin-arm64/ReadySteam.framework/ReadySteam
```

`otool -L` must show only `/System/Library/Frameworks/*`, `/usr/lib/libSystem.B.dylib`, `/usr/lib/libc++.1.dylib`, `/usr/lib/libz.1.dylib`, and `@rpath/ReadySteam.framework/Versions/A/ReadySteam`.

### 2. Swift Concurrency (`ReadySteamKit`) & `ReadySteamDemoCLI`

```sh
# Build & run offline Swift/C ABI integration tests (all XCTest cases)
swift build --package-path Engine/ReadySteam/Bindings/Swift
swift test  --package-path Engine/ReadySteam/Bindings/Swift

# Offline CLI smoke test (no network or credentials)
swift run --package-path Engine/ReadySteam/Bindings/Swift ReadySteamDemoCLI --offline-smoke

# Interactive QR login demo (requires live user QR scan on Steam mobile app)
swift run --package-path Engine/ReadySteam/Bindings/Swift ReadySteamDemoCLI --verbose

# Token logon reading refresh token from stdin (never pass tokens in logs/env)
swift run --package-path Engine/ReadySteam/Bindings/Swift ReadySteamDemoCLI --username <account> --refresh-token-stdin
```

## `ReadyLauncher` Integration & Backend Selector (`legacy` vs `native`)

- **Build & Packaging Wiring (Implemented):**
  - `Package.swift` detects `Build/ReadySteam/darwin-arm64/ReadySteam.framework/ReadySteam` (overridable via `READY_STEAM_FRAMEWORK_DIR`), conditionally adding the `ReadySteamKit` target to `ReadyLauncher`, defining `READY_STEAM_NATIVE_AVAILABLE`, and configuring `@loader_path/../Frameworks` / `@executable_path/../Frameworks` rpaths. Baseline `swift build --product ReadyLauncher` succeeds both with and without `ReadySteam.framework` built.
  - `Scripts/build_ready.py` copies `Build/ReadySteam/darwin-arm64/ReadySteam.framework` (preserving framework symlinks) into `Contents/Frameworks/ReadySteam.framework` and stages `ReadySteamHost` (when built) under `Contents/Resources/ReadySupport/ReadySteamHost`.
  - `Scripts/sign_ready.py` signs `Versions/A/ReadySteam`, `ReadySteam.framework`, and `ReadySteamHost` inside-out before signing `Ready.app`.
  - `Scripts/package_frontend.py` stages `.proto`, `.cmake`, `.modulemap`, `.in`, `CMakeLists.txt`, `CMakePresets.json`, `source.json`, and `Tools/proto/LICENSE` under `Engine/` for complete GPL/LGPL corresponding-source packaging.
- **Runtime Backend Selector & `ReadyLauncher` Integration (Phase 7):**
  - `Sources/ReadyLauncher/Stores/Steam/ReadySteamBackendSelector.swift` defines `ReadySteamBackendMode` (`legacy` vs `native`, defaulting to `legacy` via `UserDefaults` key `ready.steam.backendMode` or `READY_STEAM_BACKEND` environment override, falling back to `legacy` if `READY_STEAM_NATIVE_AVAILABLE` is unset) and `ReadySteamSessionHandling`.
  - `Sources/ReadyLauncher/Stores/Steam/ReadySteamClientSession.swift` implements the `@MainActor` `ReadySteamSessionHandling` / `ReadyStoreSession` bridge over `ReadySteamKit.ReadySteamClientSession`, while `Bindings/Swift/Sources/ReadySteamKit/ReadySteamClient.swift` exposes the high-level `ReadySteamClient` + `ReadySteamGameSession` Swift Concurrency facade and `rs_session_create_ipc`.
  - `Sources/ReadyLauncher/Downloads/SteamNativeDownloadProvider.swift` defines `ReadyDownloadSteamProvider`, `LegacyStoreClientSteamProvider`, and `ReadySteamNativeDownloadProvider`, wired into `ReadyDownloads.swift`.
  - `Sources/ReadyLauncher/Stores/Steam/ReadySteamHostAdapter.swift`, `SteamAccountCoordinator.swift`, `SteamClientUI.swift`, `SteamCloudView.swift`, `GameCloudLifecycle.swift`, `SteamGameAuthorization.swift`, and `ResidentSteamServices.swift` integrate native backend routing without deleting legacy fallbacks (verified with and without the native framework).

The [resident build guide](../../Docs/BUILD_READY_STACK.md#optional-native-steam-engine-on-apple-silicon) describes the optional Windows worker, required notices, ABI verification and packaging. [Store settings](../../Docs/STORES.md#readysteam) describe the account-scoped update policy. The production default for Windows game integration is still the managed worker. The experimental native x64 worker requires an explicit switch and a matching signed package.

## Target Matrix (`CMakePresets.json`)

| Preset | Target OS / Arch | Output Artifact | Host Build/Test Status on This Machine |
| --- | --- | --- | --- |
| `darwin-arm64` | macOS 14+ ARM64 | `ReadySteam.framework`, `ReadySteamTests`, `ReadySteamDemoCLI`, `ReadySteamHost` | Built and tested on Apple Silicon. See the [verification record](Docs/PORTING_STATUS.md) |
| `darwin-x86_64` | macOS 14+ x86-64 | `ReadySteam.framework`, `ReadySteamTests`, `ReadySteamHost` | Built & offline-tested under Rosetta 2 (`ReadySteamTests` 60/60 / 21,864 assertions, `arch -x86_64 ReadySteamHost --self-test` passed, `otool -L` Apple-system-only) |
| `windows-x64` | Windows x86-64 (`llvm-mingw`) | Static `ReadySteam.lib` + `ReadySteamHost.exe` | Static PE built and exercised offline through Wine Darwin ARM64/FEX and Wine Linux x64/FEX |
| `windows-x86` | Windows x86 32-bit (`llvm-mingw`) | Static `ReadySteam.lib` + `ReadySteamHost.exe` | Static PE compiled. Runtime selection remains disabled for this architecture |
| `windows-arm64` | Windows ARM64 (`llvm-mingw`) | Static `ReadySteam.lib` + `ReadySteamHost.exe` | Preset available, not tested |
| `windows-arm64ec` | Windows ARM64EC (`llvm-mingw`) | Static `ReadySteam.lib` + `ReadySteamHost.exe` | Preset available, not tested |
| `linux-x86_64` | Linux x86-64 | `libReadySteam.so`, `ReadySteamHost`, `ReadySteamTests` | Preset & sources present; Linux sysroot build not run on host |
| `linux-aarch64` | Linux AArch64 | `libReadySteam.so`, `ReadySteamHost`, `ReadySteamTests` | Preset & sources present; Linux sysroot build not run on host |

## Documentation

- [`Docs/ARCHITECTURE.md`](Docs/ARCHITECTURE.md) — Module architecture, versioned C ABI, Direct vs `RDSM` transports, and non-emulation/non-GPU boundaries.
- [`Docs/PORTING_STATUS.md`](Docs/PORTING_STATUS.md) — Complete Steam feature matrix and honest verification ledger.
- [`Docs/SESSION_LIFECYCLE.md`](Docs/SESSION_LIFECYCLE.md) — `SessionManager` & `ProfileSession` state machine, epoch fencing, reconnect backoff, sleep/wake, and teardown drain.
- [`Docs/SWIFT_INTEGRATION.md`](Docs/SWIFT_INTEGRATION.md) — `ReadySteam.framework`, `module.modulemap`, `ReadySteamKit` actor/streams, and `ReadyLauncher` integration status.
- [`Docs/PLATFORM_SUPPORT.md`](Docs/PLATFORM_SUPPORT.md) — OS/architecture matrix, `ReadySteamHost`, TLS trust, and platform IPC adapters.
- [`Docs/DOWNLOAD_PROVIDER.md`](Docs/DOWNLOAD_PROVIDER.md) — `ReadyDownloads` `SteamProvider` contract, `READY_DOWNLOAD_V1`, and native `ContentProvider`.

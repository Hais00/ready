<!-- SPDX-License-Identifier: GPL-3.0-only -->
# ReadyDownloads SteamProvider Contract & Native ContentProvider Architecture

This document defines the contract boundary between **ReadyDownloads** (queue orchestration, storage reservations, locking, and lifecycle state) and the **SteamProvider** download engine implementations: **Phase 5a** (`DepotDownloader`, `GPL-2.0-only`, separate process) and **Phase 5b** (native C++20 `ReadySteam::content_provider`, `GPL-3.0-only`), along with `LaunchResolver` and `AntiCheatScanner` verification and the `ReadyLauncher` `SteamProvider` integration seam.

---

## Queue ownership

With ReadySteam selected, the launcher implements list, prepare, run, status, control and launch resolution in `SteamDownloadQueue.swift` and `SteamNativeDownloadProvider.swift`. The two native stores share file and lock primitives in `NativeDownloadQueueFiles.swift`. Steam records live under `Profiles/<profile>/Stores/steam/NativeDownloadQueue`. Records contain the approved depot fingerprints, account digest and storage identity. No credentials or signed download URLs are persisted in those records.

Native receipts live under `Profiles/<profile>/Stores/steam/NativeContent/<appID>/<platform>`. The transfer runs on the authorized session. The selected engine and inactive reservations are preserved separately when switching stores. The app can verify a registered older installation against current manifests, without writing into its game folder. A mismatch leaves it outside native updates. The C++ worker inspects extra files before Swift reserves staging space and checks disk usage again before writing.

The classic provider retains its queue directory, subprocess-specific login IDs and the `READY_DOWNLOAD_V1` protocol described below.

## 1. Contract Ownership Boundary

`ReadyDownloads` (`Sources/ReadyLauncher/Downloads/ReadyDownloads.swift` and `StoreBridge/ready_downloads.py`) remains the single authority for durable download state and OS-level admission. Neither Phase 5a nor Phase 5b owns queue state, storage reservations, or user credentials on disk.

### What ReadyDownloads Owns

1. **Durable Job Queue & State Machine**
   - Stored under `<state_root>/Profiles/<profileID>/Stores/<store>/DownloadQueue/<jobID>.json` (`0600` private files, atomic temp-file + `fsync` + `rename`, guarded by `<jobID>.lock` and `<jobID>.run.lock`).
   - Tracks `schema: 1`, monotonic `sequence`, `state` (`queued`, `preparing`, `downloading`, `verifying`, `paused`, `pausing`, `cancelling`, `cancelled`, `retry_wait`, `authorization_required`, `interrupted`, `completed`, `failed`), `desiredState`, `attempts`, `pauseReason` (`manual`, `app_exit`, `game`), `autoResume`, `bytesCompleted`, `bytesTotal`, `networkBytesReceived`, and `expectedInstallPlan` / `planFingerprint` / `selectedManifests`.
   - Pause/cancel controls mutate `desiredState` durably; active workers never rely on persisted PIDs.

2. **Managed Storage Reservations (`libraries.json` + `ATTR_VOL_UUID`)**
   - `Storage/libraries.json` (`kind: "ready-game-storage-v1"`, guarded by `Storage/registry.lock`) binds `reservations[]` -> `installations[]` -> `libraries[]`.
   - Volume identity is anchored via Darwin `fgetattrlist(..., ATTR_VOL_UUID)` on the opened directory descriptor (not transient `st_dev` across remounts, and not mount-path lookups).
   - Pre-flight admission (`steam_install_plan.py`) verifies:
     - `expectedInstallPlan` SHA-256 fingerprint, `selectedDepots`, and freshness (`calculatedAt`).
     - Target directory `(st_dev, st_ino)` and volume UUID match the registered installation.
     - Free blocks on the volume satisfy `max(remainingBytes, requiredBytes - bytesCompleted)` plus all concurrent reservations on the same registered volume.

3. **Download Login Identity Isolation (`loginids.json`)**
   - `<state_root>/DownloadCoordination/loginids.json` (locked via `loginids.lock`) persistently maps each Steam download `jobID` to a unique `uint32_t` login ID in the reserved range `0xD0000000 .. 0xDFFFFFFF` (`0xD0000000 | counter`).
   - Assigning a disjoint `login_id` prevents Steam CM logon conflicts (`LoggedInElsewhere` / `LogonSessionReplaced`) with interactive profile sessions.

4. **Process-Wide `InstallationLease` (`InstallLocks/`)**
   - Protocol v2 symmetric reader/writer leases (`admission.lock` + `intent:*` / `reader:*` + legacy hierarchy locks) protect `installDir` and its ancestors against concurrent downloads, game launches, or directory replacements.
   - `ReadyDownloads` holds the write lease across the entire download execution and passes lease file descriptors down to child processes (`pass_fds`), re-verifying `(st_dev, st_ino)` and `volumeUUID` before and after transfer.

---

## 2. `ReadyDownloadSteamProvider` & `ReadySteamNativeDownloadProvider` Seam

To allow progressive migration behind the `ReadySteam` backend selector without altering `ReadyDownloads`'s queue or storage semantics, `Sources/ReadyLauncher/Downloads/SteamNativeDownloadProvider.swift` defines the `ReadyDownloadSteamProvider` protocol seam:
- **`LegacyStoreClientSteamProvider`:** Preserves the exact `StoreClient` / Python `ready_downloads.py` + `DepotDownloader` (`GPL-2.0-only`) path (`download_list`, `download_prepare`, `download_control`, `download_status`, `download_run`, `download_resolve_launch`).
- **`ReadySteamNativeDownloadProvider`:** Uses the selected Direct Steam session for PICS planning and the C++ content operation. The native content engine never invokes the Classic worker on an authorization, integrity or transfer failure. ReadyDownloads retains the job queue and reservations.
- **Native engine:** `rs_content_get_install_size_overview`, `rs_content_build_install_plan` and `rs_content_install` expose the native content operations. The Classic subprocess remains available through the Classic backend.

### Native installer

Call `ReadySteamKit.ReadySteamClientSession.contentInstall(_:progress:)` on the signed-in Direct session. A `SteamContentRequest` includes the Steam account, App ID, platform, branch, language, architecture, approved PICS fingerprint, physical data and installation paths and durable job UUID. Writes require the target device and inode. A recorded volume UUID takes precedence over a transient device ID and still binds the inode. The active account and session epoch are checked before using the plan and before publishing content.

The installer fetches the exact entitled depot set selected in the verified PICS plan. It binds the Steam CDN manifest to its depot and manifest ID and verifies each decrypted chunk and complete file. It validates file ranges and rejects conflicting depot paths and escaping links. Windows game payloads are staged by the macOS host. Windows and macOS remain separate editions, and resolved launch candidates come from PICS or a verified macOS bundle. A request to resolve the launch menu reopens the verified receipt and checks the executable SHA-256 without selecting a newer build.

ReadySteam stages content on the same volume beside the target. Restart a paused job with its original UUID and pins. The engine reuses verified staged files and partial chunks and checks each reused range against the authorized chunk digest. The final validation runs before replacing the target. A managed update also requires the previous PICS fingerprint and a storage reservation. It verifies the old receipt and its file index, preserves compatible local files, and retains the original directory as a sibling backup. A new install requires an empty target. Ready rejects changed local files and conflicting paths while preserving the original.

ReadySteam takes the shared installation lease for verification and the exclusive v2 lease for writes. APFS supports atomic exchange. On volumes that cannot exchange directories, Ready probes exclusive renaming and uses a durable journal with no-clobber renames. It checks account, plan and directory identities before reconciling an interrupted publication. A receipt records the new target identity after publication.

`Profiles/<profile UUID>/Stores/steam/NativeContent/<app ID>/<windows|macOS>/installed.json` stores the receipt privately. It contains `profileID`, `steamID`, `appID`, `platform`, `installDir`, `targetIdentity`, optional `volumeUUID`, `manifestFingerprint`, `manifests` and `launchResolution`. The separate content index is bound by SHA-256. Verification and import compare a user-selected installation with the pinned plan. Verification only reads game content. Successful import can store a private receipt, and the launcher handles library registration. A Classic installation whose old depot set differs from the current verified plan needs a matching historical manifest or a separate verified recovery path before it can enter native updates.

For an update reservation, call `inspectUpdate` with the installed receipt’s
previous fingerprint and the same account, App ID, platform and bound target.
This reads the native content index and lists the local tree under a read
lease. The response includes `extraFiles` and `extraBytes` for untracked regular
files that staging must preserve. Add those logical bytes to the new PICS
plan. The writer still checks the current tree and available volume blocks
before staging. This operation and replay of a completed receipt do not fetch
PICS or CDN content.

The content executor currently requires Direct transport on the Apple host. Native content execution through the IPC host, non-Apple filesystem publication, installation scripts and physical execution of installed games are outside these CPU checks. No shell is used to execute a publisher command.

---

## 3. Phase 5a vs. Phase 5b `SteamProvider` Implementations

| Aspect | Phase 5a (`DepotDownloader`) | Phase 5b (`ReadySteam` Native C++20) |
| --- | --- | --- |
| **License Boundary** | `GPL-2.0-only` (separate .NET process, never linked into `ReadySteam` or `ReadyLauncher`) | `GPL-3.0-only` (in `ReadySteamCore` / `ReadySteam.framework` / `ReadySteamHost`) |
| **Transport / IPC** | Subprocess spawned with `READY_DOWNLOAD_PROGRESS_JSON=1`, stdin credential injection (`READY_TOKEN_STDIN`), stdout `READY_DOWNLOAD_V1 <json>` events | Direct C++20 and C ABI progress and completion callbacks for native content |
| **Manifests & Cache** | `.DepotDownloader/depot.config` + `<depot>_<manifest>.manifest` + `.sha` | `DepotManifest` parser + AES-256 filename decryption |
| **CDN & Chunks** | .NET `SteamKit2.CDN` | `CDNClient` (`SteamCMClient` + bounded `HttpClient`) + `ChunkDownloader` |
| **Pinned Depot Plan** | `-depot <ids...> -manifest <ids...>` | `DepotSelector` + `InstallSizePlanner` -> `(depotID, manifestID)` set |

### `READY_DOWNLOAD_V1` Event Contract (Phase 5a & Parity Target for Phase 5b)

Structured progress events emitted on state transitions and throttled transfer updates:
- `plan`: `{"kind":"plan","phase":"verifying","totalBytes":N,"completedBytes":0,"networkBytesReceived":0}`
- `progress`: `{"kind":"progress","phase":"verifying"|"downloading","totalBytes":N,"completedBytes":C,"networkBytesReceived":R}`
- `error`: `{"kind":"error","code":"network_error"|"network_timeout"|"authentication_required"|"not_authorized"|"disk_full"|"local_io"|"integrity_error"|"engine_cancelled"|"rate_limited"}`
- `completed`: `{"kind":"completed","phase":"verifying","totalBytes":N,"completedBytes":N,"networkBytesReceived":R,"manifests":{"<depotID>":"<manifestID>"}}`

---

## 4. Native C++20 Modules (`Engine/ReadySteam/src/ContentProvider/`)

### `InstallSizePlanner` & `DepotSelector`
- Computes lightweight size/launch overviews (`rs_content_get_install_size_overview`) without requesting depot decryption keys, and full verified plans (`rs_content_build_install_plan`) with `DepotKeys` entitlement verification.
- Matches `SteamInstallSizes.cs` and `StoreBridge/steam_install_plan.py` SHA-256 `fingerprint` (`branch=="public"`, `language=="english"`, `architecture=="64"` for `READY_DOWNLOAD_V1` parity; parameterized branch/language/arch for direct callers).
- Traverses `dlcappid` and shared `depotfromapp` (bounded depth `<= 8`, `<= 512` parents), verified offline in `InstallSizeTests.cpp`.

### `DepotManifest`
- Parses Steam binary depot manifests wrapped in:
  - Raw binary framing (`0x71F617D0` `ContentManifestPayload`, `0x1F4812BE` `ContentManifestMetadata`, `0x1B81B817` `ContentManifestSignature`, `0x32C415AB` EOF marker).
  - ZIP single-entry archives (`PK\x03\x04`, Stored / Deflate / Zstd, including bit-3 data-descriptor / Central Directory lookup).
  - Zstd frames (`0xFD2FB528`) and zlib streams.
- Decrypts `filenames_encrypted` entries (and `linktarget`) using the 32-byte depot key:
  1. Base64-decode entry string.
  2. AES-256-ECB decrypt first 16 bytes (no padding) to recover the IV.
  3. AES-256-CBC decrypt remaining ciphertext with PKCS#7 padding.
  4. Trim trailing NUL byte(s), normalize `\` to `/`, and sort entries case-insensitively.
- Exposes `DepotFileEntry` (`filename`, `size`, `flags`, `sha_filename`, `sha_content`, `linktarget`, `chunks`) and `DepotFileFlag` helpers (`is_directory`, `is_executable`, `is_symlink`, `is_hidden`, `is_readonly`, `is_install_script`).

### `CDNClient`
- Queries Steam CM unified services via `SteamCMClient::send_service_method`:
  - `ContentServerDirectory.GetServersForSteamPipe#1` (filters `steam_china_only`, ranks by `priority_class` and `weighted_load`).
  - `ContentServerDirectory.GetCDNAuthToken#1`.
  - `ContentServerDirectory.GetManifestRequestCode#1`.
  - Plus `EMsg::ClientGetDepotDecryptionKey` for 32-byte depot keys.
- Constructs validated HTTPS URLs (with optional proxy templates and CDN auth query tokens) and executes bounded `HttpClient` transfers:
  - Manifests: `https://<host>/depot/<depotId>/manifest/<manifestId>/5[/<reqCode>]` (max 64 MiB).
  - Chunks: `https://<host>/depot/<depotId>/chunk/<shaHex>` (max 32 MiB, checked against `cb_compressed`).

### `ChunkDownloader`
- Decodes each encrypted depot chunk:
  1. AES-256-ECB decrypts the 16-byte IV prefix, then AES-256-CBC (PKCS#7) decrypts the compressed payload.
  2. Decompresses `VZa` (VZip header + 5-byte LZMA1 properties + raw LZMA1 stream + CRC32/size/`zv` footer), `VSZa` (VZstd header + Zstd frame + CRC32/size/`zsv` footer), raw Zstd, or `PK\x03\x04` Zip payloads.
  3. Verifies uncompressed length == `chunk.cb_original`, Adler-32 checksum (when `chunk.crc != 0`), and constant-time SHA-1 == `chunk.sha` (`RS_ERR_CLOUD_INTEGRITY` on mismatch).
- Writes files safely inside `install_dir`:
  - Rejects absolute paths, `:` / `://`, NUL bytes, and `.` / `..` traversal.
  - Opens `install_dir` and traverses/creates every parent directory with `O_RDONLY | O_DIRECTORY | O_NOFOLLOW` (preventing symlink escapes).
  - Writes chunks at `chunk.offset` into a `0600` `.readysteam.tmp.*` staging file opened with `O_CREAT | O_EXCL | O_NOFOLLOW`, applies `0755`/`0644` permissions (`fchmod`), `fsync`s, and commits atomically via `renameat`.
  - Confines manifest symlinks strictly within `install_dir` and supports progress callbacks + `std::atomic<bool>` cancellation.

---

## 5. `LaunchResolver` & `AntiCheatScanner`

### `LaunchResolver`
Pure C++20 port of `StoreBridge/launch_resolver.py` (verified in `LaunchResolverTests.cpp`):
- **Never infers arbitrary `.exe` files**: resolves only PICS `config/launch` entries (filtering `oslist` and `type` in `{"", "none", "default", "option"}`, rejecting `"tool"`/`"server"`) or a single verified macOS `.app` bundle when PICS has no entries.
- **Strict Path Confinement**: rejects absolute paths, `..` traversal, NULs, ambiguous case-insensitive collisions (`ambiguous_launch_path`), and symlinks whose canonical targets escape `install_dir` (`unsafe_launch_path`).
- **Binary Header Verification**:
  - **Windows PE**: `MZ` + `PE\0\0` via `O_NOFOLLOW`, supporting `x86` (`0x014C`), `x86_64` (`0x8664`), `arm64` (`0xAA64`), and `arm64ec` (`0xA641`).
  - **macOS Mach-O**: thin (`MH_MAGIC_64` / `MH_MAGIC`) and Universal FAT (`FAT_MAGIC` / `FAT_MAGIC_64`), validating `MH_EXECUTE` (`filetype == 2`), `arm64` / `x86_64` / `universal` CPU types, `.app/Contents/Info.plist` (`LSRequiresIPhoneOS` rejected, `CFBundleExecutable` confined), and rejecting iOS/tvOS/watchOS/simulator binaries (`LC_BUILD_VERSION` platform outside `{1, 6}`, `LC_VERSION_MIN_IPHONEOS`/`TVOS`/`WATCHOS`).
- **Argument Parsing**: Microsoft CRT rules for Windows, POSIX `shlex` rules for macOS, rejecting unresolved `%command%` templates.
- **Stable Candidate IDs & Ranking**: `<platform>:<sha256([rel_exe, args, rel_cwd])[:12]>`, deduplicating equivalent candidates and ranking `(primary, platformSpecific, nativeArch)`.

### `AntiCheatScanner`
Pure C++20 port of `StoreBridge/installation_anticheat.py` (verified in `LaunchResolverTests.cpp`):
- Read-only `O_NOFOLLOW` directory walk bounded by `kEntryLimit = 50000` and `kDepthLimit = 12`, skipping `.depotdownloader`, `.egstore`, and `.readysteamstaging`.
- Detects markers for **Easy Anti-Cheat** (`easyAntiCheat`), **BattlEye** (`battlEye`), **Vanguard** (`vanguard`), **Ricochet** (`ricochet`), **FairFight** (`fairFight`), **nProtect GameGuard** (`nProtect`), and **XIGNCODE** (`xigncode`).
- Computes `protectedBootstrap`, `linuxModulePair` (`easyanticheat_x64.dll` + `easyanticheat_x64.so` co-located), and binds `linuxX64Launcher` + `linuxX64LauncherSHA256` exclusively to a store-resolved, confined, regular, non-symlink `x86_64` PE executable (canonicalizing APFS spelling via `F_GETPATH` on Darwin and verifying `(st_size, st_mtime)` stability across the SHA-256 read).

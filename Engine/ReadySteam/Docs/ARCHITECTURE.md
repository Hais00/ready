<!-- SPDX-License-Identifier: GPL-3.0-only -->
# ReadySteam Architecture

`ReadySteam` (`Engine/ReadySteam/`) is a standalone C++20 Steam protocol, session, content-provider, and game-host integration framework designed to eliminate mandatory Python, .NET, Mono, and Homebrew runtime dependencies while preserving Ready's strict GPU, licensing, and non-emulation boundaries.

---

## 1. Strict Non-Emulation & Non-GPU Boundaries

1. **Zero GPU / Renderer / Windowing Responsibility:**
   - `ReadySteam` must **never** initialize Vulkan, Metal, OpenGL, `ReadyGPU.dylib`, MetalSharp, Gfxstream, Wine, FEX, OpenPCI, or standalone game windows.
   - All graphics, display embedding, overlay rendering, and Wine/FEX/LKD execution remain owned by Ready's existing engine and `ReadyLauncher`.
2. **Strict Non-Emulation Policy:**
   - `ReadySteam` never fabricates ownership responses, generates fake tickets, substitutes Steamworks DLLs (`steam_api.dll`, `steam_api64.dll`, `libsteam_api.dylib`), or bypasses DRM/anti-cheat (`CEG`, `SteamStub`, `EAC`, `BattlEye`, `Vanguard`, `Ricochet`, etc.).
   - `HostCoordinator` explicitly enforces fallback to the official Valve Steam client whenever publisher policy, protected anti-cheat, or DRM requires it.
3. **Credential & Secret Isolation:**
   - Persistent credentials remain owned by Ready's `CredentialVault` (`PrivateCredentialFile`, `0600` under `<data-root>/Credentials/`).
   - In-memory secrets use `core::SecretBuffer` (`OPENSSL_cleanse` on destruction/reset). Credentials, refresh tokens, ownership tickets, and depot keys are never written to process `argv`, environment variables, logs, diagnostics, or untrusted game processes.
4. **License Isolation (`GPL-3.0-only`):**
   - `ReadySteam` links static OpenSSL 3.x (`Apache-2.0`) and is therefore strictly **`GPL-3.0-only`**. It is never linked into `ReadyGPU.dylib` / LKL or `DepotDownloader` (`GPL-2.0-only`).

---

## 2. C++20 Module Architecture (`Engine/ReadySteam/src/`)

`CMakeLists.txt` compiles all `Tools/proto/*.proto` files into `ReadySteamProto`, compiles `src/`, `Transport/`, and the target `Platform/{Darwin,Windows,Linux}/` into `ReadySteamCore` (static library with hidden symbol visibility), and links `Bindings/C/ReadySteamCShim.c` + `ReadySteamCore` into the public `ReadySteam` library/framework (or static `ReadySteam` on Windows).

| Module | Files (`src/<Module>/`) | Responsibilities |
| --- | --- | --- |
| **Core** | `Crypto`, `ErrorMapping`, `Logging`, `StringUtils` | `SecretBuffer` (`OPENSSL_cleanse`), SHA-1/SHA-256/HMAC-SHA256, AES-256-CBC/ECB, RSA PKCS#1 (`EVP_PKEY_fromdata`/`EVP_PKEY_encrypt`), Base64, CSPRNG (`RAND_bytes`), Steam `EResult` -> `rs_error_t` mapping, secret-redacting logger. |
| **Networking** | `CMDirectory`, `HttpClient`, `SteamCMClient` | `ISteamDirectory/GetCMListForConnect/v1` discovery, `libcurl` bounded HTTPS transfers with OS-native CA verification, `IXWebSocket` (`wss://.../cmsocket/`) CM transport, `ClientHello` (`65580`), 3-second bounded close handshake, heartbeat timer. |
| **Protocol** | `EMsg`, `PacketFraming`, `JobRegistry`, `KeyValue`, `Compression` | Protobuf (`emsg \| 0x80000000`), `ExtendedClientMsgHdr` (`headerSize=36`, `canary=239`), `MsgHdr`, `EMsg::Multi` GZip inflate (64 MiB cap), zlib/deflate/zstd compression, binary KV1 & text VDF parser, monotonic `JobID` registry with deadlines & cancellation. |
| **Authentication** | `AuthSession`, `QRAuth`, `PasswordAuth`, `GuardChallenge`, `TokenLifecycle` | `BeginAuthSessionViaQR` (`9804`), `CAuthentication_GetPasswordRSAPublicKey` + RSA PKCS#1 password auth, `PollAuthSessionStatus`, `UpdateAuthSessionWithSteamGuardCode`, JWT expiry/refresh-window inspection. |
| **Session** | `SessionManager`, `ProfileSession` | `(profile_uuid, generation_uuid)` session registry, connection state machine, epoch fencing, finite reconnect backoff `[1,2,4,8,16,30]`s, `automatic_restart_suppressed_`, playing-session state, Darwin sleep/wake hooks, worker & callback drain. |
| **Library** | `OwnedGames`, `PICSBasic`, `PICSCache`, `PublicCatalogHTTP`, `LibraryAggregator` | `Player.GetOwnedGames#1`, `ClientPICSAccessTokens` / `ClientPICSProductInfo`, atomic versioned disk `PICSCache` (`<= 20,000` entries), `store.steampowered.com/api/appdetails` HTTPS client, merged paginated `LibrarySnapshot`. |
| **Licensing** | `LicenseList`, `PackageEntitlements`, `OwnershipTicket`, `DepotKeys` | `ClientLicenseList`, package -> app/depot entitlement resolution with `depotfromapp` traversal (depth `<= 8`, `<= 512` parents), `ClientGetAppOwnershipTicket` (SHA-256 + immediate cleanse), `ClientGetDepotDecryptionKey`. |
| **Social** | `FriendsBasic`, `SocialConfirmation`, `PrivacySettings`, `ChatService`, `RichPresence`, `GameInvites` | Persona/friend roster (`<= 20,000`), target-correlated `SetPersonaName`/`AddFriend`/`RemoveFriend` slot retention, `Player.GetPrivacySettings#1` / `GetPlayerLinkDetails#1`, `FriendMessages` history & 4096-byte chat send, rich presence KVs, game/lobby invite & safe `prepare_join`. |
| **Achievements** | `AchievementService` | `Player.GetGameAchievements` / `GetUserAchievements`, schema hash/version validation (`RS_ERR_ACHIEVEMENT_SCHEMA_CHANGED`), hidden-achievement redaction, icon URL sanitization, `<= 20,000` cap. |
| **Cloud** | `CloudService` | `ICloudService` batch/HTTP upload & download RPCs, bounded `libcurl` (`CURLOPT_FOLLOWLOCATION=0L`, `CURLOPT_NOPROXY="*"`, `CURLOPT_COOKIEFILE=""`), SHA-1 verification, `100 MB` (`100,000,000` bytes) cap, `O_NOFOLLOW` atomic staging & backup-before-replace. |
| **ContentProvider** | `InstallSizePlanner`, `DepotSelector`, `DepotManifest`, `CDNClient`, `ChunkDownloader`, `LaunchResolver`, `AntiCheatScanner` | `steam_install_plan` SHA-256 fingerprint parity, depot selection, binary/ZIP/Zstd `DepotManifest` parsing & AES-256 filename decryption, Steam CDN chunk fetching & SHA-1 verification, strict `LaunchResolver` (PE/Mach-O headers, no arbitrary `.exe` inference), read-only `AntiCheatScanner`. |
| **GameIntegration** | `AbiAdmission`, `RdyAuth1`, `ResidentControl`, `LifelineMonitor`, `GameSessionLease`, `HostCoordinator` | SHA-256 `steamclient*` admission & vtable checks, `RDYAUTH1` stdin frame parsing + `OPENSSL_cleanse` before DLL load, `RDYR`/`RDYP` resident control pipe, `RDYA` lifeline pipe + EOF monitor, `ServiceLeaseLock` & `ConnectionLifetimeStateMachine`, architecture & private Wine/IPC boundary validation. |

---

## 3. Stable Versioned C ABI (`include/ReadySteam/`)

- **`ReadySteamVersion.h`**: `RS_ABI_VERSION` (`1.0.0`, packed `uint32_t`), `RS_API` visibility/DLL attributes, `RS_STATIC_ASSERT`, Clang `_Nonnull` / `_Nullable` (`RS_ASSUME_NONNULL_BEGIN`/`END`) for clean Swift 5.10 / 6.4 imports.
- **`ReadySteamTypes.h`**:
  - Zero C++ types, templates, smart pointers, RTTI, or exceptions across the ABI.
  - All ABI fields and parameters use fixed-width integer typedefs (`rs_error_t`, `rs_connection_state_t`, `rs_persona_state_t`, `rs_friend_action_t`, `rs_platform_t`, `rs_arch_t`, etc.) with `static_assert` size checks — never raw C `enum`s.
  - Opaque handles `rs_runtime_t` and `rs_session_t`; request tracking via `rs_request_id_t` (`0` = `RS_REQUEST_ID_INVALID`).
  - Versioned structs start with `rs_struct_header_t { uint32_t struct_size; uint32_t abi_version; }`; mismatches fail with `RS_ERR_ABI_MISMATCH`.
  - Bounded `rs_result_info_t` (80 bytes: `error`, `steam_eresult`, `reason_enum`, `retry_after_sec`, `detail_code[64]`) never carries raw secrets or exception text.
- **`ReadySteamEvents.h`**: 12 unsolicited event kinds (`RS_EVENT_STATE` .. `RS_EVENT_HEARTBEAT`) delivered via `rs_event_callback_t` with borrowed pointers valid only during the callback, plus 17 typed async completion callback signatures.
- **`ReadySteam.h`**: Public entry points for runtime/session lifecycle, auth/connect, `rs_request_cancel`, `rs_session_get_snapshot`, library/catalog/licensing/install planning, social/achievements, Steam Cloud, and explicit `rs_*_free` memory destructors.

---

## 4. Transports: Direct ABI vs. `RDSM` Typed Binary IPC

`ReadySteam` implements two complementary transport layers under `Engine/ReadySteam/Transport/`:

1. **In-Process Direct Dispatch (`Transport/Direct/ReadySteamDirectABI.cpp`)**
   - Bridges the C ABI directly into `SessionManager` and `ProfileSession` using `noexcept` `extern "C"` wrappers, header/version validation, and `ProfileSession` worker/callback threads.
   - Currently used by `ReadySteam.framework`, `ReadySteamKit`, and `ReadySteamDemoCLI` (`RS_TRANSPORT_DIRECT`).
2. **Typed Binary IPC (`Transport/IPC/`: `IpcProtocol`, `IpcChannel`, `IpcClient`, `IpcServer`, `IpcSessionBridge`)**
   - Used for cross-process worker boundaries (`rs_session_create_ipc` -> `IpcSessionClient` -> `ReadySteamHost --ipc-worker <endpoint>` -> `IpcSessionDispatcher` -> `ProfileSession`) and tested end-to-end over `socketpair` / `DarwinUds` (`Tests/Unit/IpcTests.cpp`).
   - **Wire Format:**
     - **48-byte fixed little-endian `IpcFrameHeader`:** `magic[4] = "RDSM"`, `protocol_version = 1`, `flags` (`response`, `event`, `error`), `msg_type`, `payload_length` (`<= 4 MiB`), `request_id`, `session_epoch`, `profile_uuid[16]`.
     - **Payload:** `0 .. 4,194,304` bytes.
     - **32-byte Trailer:** `HMAC-SHA256` over `header || payload` using a per-session 32-byte CSPRNG `session_secret` verified in constant time (`CRYPTO_memcmp`).
   - **Security & Fencing Guarantees:**
     - OS peer identity verification (`getpeereid()` on Darwin UDS, `SO_PEERCRED` on Linux UDS, token-user DACL + `PIPE_REJECT_REMOTE_CLIENTS` on Windows NamedPipes).
     - Malformed frames (`BadMagic`, `BadVersion`, `OversizePayload`, `BadHmac`) trigger immediate clean channel closure without echoing untrusted bytes.
     - Rejects mismatched `profile_uuid` and stale `session_epoch` frames; supports monotonic deadlines and `MSG_CANCEL` (`target_request_id`).
     - `IpcSessionDispatcher` redacts `refresh_token` in forwarded `RS_EVENT_CREDENTIALS` events so permanent tokens never cross out-of-process worker boundaries.
   - The handshake negotiates catalog, licensing, social, achievement, Cloud and streaming library capabilities as an optional extension to RDSM v1. Older clients receive the original handshake and older workers retain their original operations. Requests for unavailable extensions return an explicit capability error.
   - Catalog details, ownership verdicts, PICS size and install plans, and social and Cloud operations use typed payloads. Ownership replies contain the application and Steam account verdict plus its digest. The raw ownership ticket stays inside the C++ session.
   - Library streams use bounded frames with one final reply and preserve the Windows and macOS size plans. Cancellation, timeout and worker disconnect terminate delivery for the matching request. Epoch changes invalidate outstanding account operations.
   - `SessionManager` stores sessions behind `SessionPort` so `RS_TRANSPORT_DIRECT` (`ProfileSession`) and `RS_TRANSPORT_IPC` (`IpcSessionClient` created via `rs_session_create_ipc`) share the same C ABI lifecycle, request cancellation, and event dispatch path.

---

### Launch an isolated RDSM worker

Run `ReadySteamHost --ipc-worker <endpoint> --profile <uuid> --secret-stdin` with a dedicated inherited stdin pipe. Write exactly 32 random bytes to it and close the writer. Provide the parent lifeline using Ready's existing descriptor or Windows handle environment field. On POSIX, the endpoint must be absent in an absolute, canonical directory owned by the current user with mode 0700. Use the same profile UUID and key with `rs_session_create_ipc`. Keep the key and any account credentials in their private channels throughout this exchange.

`ReadySteamHost --ipc-worker <endpoint>` starts a short offline worker smoke check with an ephemeral key. The regular launcher uses the direct framework transport. The new native content-install API uses that direct transport. Genuine Valve game SDK, admission checks and the Wine guest worker remain separate from the RDSM store service.

## 5. `ContentProvider`, `GameIntegration` & `ReadySteamHost`

- **`src/ContentProvider/`** provides the native C++20 replacement for Steam-specific `ReadyDownloads` planning/manifest/CDN/launch/anti-cheat logic without taking over Ready's download queue (`DownloadQueue/`) or storage registry (`Storage/libraries.json`). See [`DOWNLOAD_PROVIDER.md`](DOWNLOAD_PROVIDER.md).
- **`src/GameIntegration/`** + **`Tools/ReadySteamHost/`** provide the native C++20 replacement for `Windows/Ready.SteamHost/` (C#/.NET) and cross-platform host coordination for Darwin/Linux:
  - `HostApp` implements offline verification modes (`--self-test`, `--parse-credential`, `--wine-lifeline-check`, `--wine-resident-control-check`, `--wine-resident-control-reject-check`), resident commands (`--wine-resident-reconnect`, `--wine-resident-park`), `--ipc-worker <endpoint>`, and provider launch/probe modes (`--factory-probe`, `--wine-abi-probe`, `--wine-empty-cache-probe`, `--wine-instance-policy-probe`, `--ipc-consumer`, `--native-online-host`, `--native-user-diagnostic`, `-private_ip_override`).
  - `StatusWriter` preserves the original status stdout FD and optionally redirects `stdout`/`stderr` to `/dev/null` (`NUL` on Windows) before loading third-party binaries so untrusted DLLs cannot forge structured JSON status lines.
  - Preserves existing Ready host/guardian protocols (`RDYAUTH1` stdin frame, `RDYR`/`RDYP` resident control pipe, `RDYA` lifeline pipe, `ServiceLeaseLock`, private Wine HKCU / `ReadyNative-<uuid>` isolation).


### Windows PE worker and Wine SDK admission

The C++ PE worker supports the existing Wine worker launch and status contracts. It captures the guardian's read-only lifeline before redirecting SDK output, uses the prefix-local registry and writable Steam state, and produces its authenticated status only after Steam supplies a matching account, subscription and positive app ownership result. The resident loop verifies identity and subscription during play and requires renewed ownership after an explicit reactivation. A changed identity, revoked subscription or invalid callback stops the worker.

For `--native-sdk-peer <provider-root> <game-sdk>`, the launcher supplies the existing 16-byte account, App ID and host PID frame on a private pipe. The independent peer verifies the SDK file pin and checks that the private registry names the expected admitted provider and host. It then initializes the game's own SDK and verifies the returned account, subscription and App ID. Desktop and AppContainer probe routes retain their existing workers. An offline test never performs that SDK initialization.

The existing Wine guardian, prefix lease, game admission and official Valve components remain in place. Both Wine launch paths select the managed worker by default. An x64 game with ReadySteam selected and `READY_STEAM_WINE_HOST_CPP=1` uses the packaged PE after validating the app signature, its frontend inventory and the component binding. The worker, SDK peer and resident commands share the same selection. An invalid pin, revoked authorization or rejected SDK check terminates that operation. There is no implicit retry in a different worker. The online route still needs a live acceptance test.

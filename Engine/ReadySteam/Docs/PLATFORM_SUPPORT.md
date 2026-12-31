<!-- SPDX-License-Identifier: GPL-3.0-only -->
# ReadySteam Platform Support & Runtime Architecture

This document defines the supported operating systems, CPU architectures, toolchain/packaging constraints, process isolation boundaries, `ReadySteamHost` integration, OS-native TLS/IPC adapters, and exact build/test verification status for `Engine/ReadySteam/`.

---

## 1. Host vs. Worker vs. Game Architecture Separation

ReadySteam strictly separates three execution roles so native UI apps, Steam protocol workers, and guest/game processes never mix incompatible runtimes or licenses:

1. **Launcher / Host UI (`ReadyLauncher` on macOS, or native host shell)**
   - Links `ReadySteam.framework` (macOS) or `libReadySteam.so` (Linux) via the versioned C ABI (`include/ReadySteam/ReadySteam.h`) and Swift Concurrency wrapper (`Bindings/Swift/Sources/ReadySteamKit/`).
   - Owns persistent credentials (`CredentialVault`), profile UUIDs, generation UUIDs, and UI lifecycle.
   - Communicates either in-process (`RS_TRANSPORT_DIRECT`) or across an authenticated `RDSM` binary IPC boundary (`RS_TRANSPORT_IPC`) to an isolated worker (`ReadySteamHost --ipc-worker`).

2. **Steam Session & Content Worker (`ReadySteamHost` / `ReadySteamCore`)**
   - Strictly **`GPL-3.0-only`** (`OpenSSL 3.x` Apache-2.0 + `Protobuf` BSD-3-Clause + `Abseil` Apache-2.0 + `libcurl` + `IXWebSocket` + `zlib` + `zstd` + `nlohmann_json`).
   - Owns CM WebSocket (`wss://`) connections, Store/API HTTPS transfers, Steam Guard auth flows, `TokenLifecycle`, depot manifest/chunk downloads, Steam Cloud transfers, and pre-launch host authorization.
   - Never runs `.NET` / CLR / Mono (`DepotDownloader` is never linked into `ReadySteam` or `ReadyGPU`).

3. **Game / Guest Process Boundary (Wine+FEX, Rosetta 2, LKD+FEX)**
   - Runs the target game binary in its own OS/compatibility environment (`macOS` ARM64/x86-64, `Windows` PE under Wine+FEX, or `Linux` ELF under LKD+FEX).
   - Never links `ReadySteamCore` or `OpenSSL` directly into GPL-2.0-only graphics/kernel layers (`ReadyGPU.dylib` / LKL).
   - Receives only scoped, per-profile/per-app session handoff (`RDYAUTH1` payload over restricted pipe, zeroized via `OPENSSL_cleanse` before loading Valve `steamclient*`) and communicates over authenticated, same-UID IPC (`RDSM` or `RDYR`/`RDYP`/`RDYA` pipes).

---

## 2. Supported Targets (`CMakePresets.json`) & Build Status

| Preset | OS & Architecture | Build Toolchain | Output Artifacts | Ready Runtime Context | Current Verification Status |
| --- | --- | --- | --- | --- | --- |
| `darwin-arm64` | macOS 14+ ARM64 | Apple Clang (`/usr/bin/clang++`), zero Homebrew | `ReadySteam.framework`, `ReadySteamTests`, `ReadySteamDemoCLI`, `ReadySteamHost` | Native Apple Silicon `ReadyLauncher` & macOS ARM64 games | Compiled and tested offline with the native store. See [current checks](PORTING_STATUS.md). |
| `darwin-x86_64` | macOS 14+ x86-64 | Apple Clang (`-DCMAKE_OSX_ARCHITECTURES=x86_64`) | `ReadySteam.framework`, `ReadySteamTests`, `ReadySteamHost` | macOS x86-64 games under Rosetta 2 | **Built & offline-tested under Rosetta 2** (`ReadySteamTests` 60/60 / 21,864 assertions, `arch -x86_64 ReadySteamHost --self-test` passed, `otool -L` zero Homebrew/Python/.NET) |
| `windows-x64` | Windows x86-64 | `llvm-mingw` (`x86_64-w64-mingw32-clang++`) | Static `ReadySteam.lib` + `ReadySteamHost.exe` | 64-bit Windows games under Wine + FEX | Static PE compiled and verified offline in both Wine routes. |
| `windows-x86` | Windows x86 32-bit | `llvm-mingw` (`i686-w64-mingw32-clang++`) | Static `ReadySteam.lib` + `ReadySteamHost.exe` | Legacy 32-bit Windows games under Wine / WoW64 | Static PE compiled. Runtime selection remains disabled. |
| `windows-arm64` | Windows ARM64 | `llvm-mingw` (`aarch64-w64-mingw32-clang++`) | Static `ReadySteam.lib` + `ReadySteamHost.exe` | Native Windows ARM64 & Wine ARM64 | Preset available. Build and runtime verification pending. |
| `windows-arm64ec` | Windows ARM64EC | `llvm-mingw` (`arm64ec-w64-mingw32-clang++`) | Static `ReadySteam.lib` + `ReadySteamHost.exe` | Wine ARM64EC FEX JIT host | Preset available. Build and runtime verification pending. |
| `linux-x86_64` | Linux x86-64 | Clang/GCC + Debian/Lima sysroot | `libReadySteam.so`, `ReadySteamHost`, `ReadySteamTests` | Native Linux x64 / LKD + FEX guest runtime | Preset & Linux sources implemented; Linux sysroot build not yet executed |
| `linux-aarch64` | Linux AArch64 | Clang/GCC + Debian/Lima sysroot | `libReadySteam.so`, `ReadySteamHost`, `ReadySteamTests` | Native Linux ARM64 / Lima VM / container targets | Preset & Linux sources implemented; Linux sysroot build not yet executed |

---

## 3. Native `ReadySteamHost` (`Tools/ReadySteamHost/`)

`Tools/ReadySteamHost/` (`HostApp`, `HostPlatformCommon`, `HostPlatformDarwin`, `HostPlatformWindows`, `HostPlatformLinux`, `main.cpp`) is the native C++20 replacement for the C#/.NET `Windows/Ready.SteamHost/` worker and provides Darwin/Linux host parity:

- **Native Wine worker**. Windows targets link the C++ worker into a single PE. A signed Ready installation retains the managed worker and its runtime for the default path. With the opt-in x64 worker the native service starts directly, without running the CLR. See [packaging and selection](../../../Docs/BUILD_READY_STACK.md#optional-native-steam-engine-on-apple-silicon).
- **macOS Native Host Policy:** Ready's existing pure-C macOS host (`Scripts/steam_native_host_probe.c`, `steam_native_host_session.h`, `DYLD_INSERT_LIBRARIES` FS/IPC/lookup adapters, Mach bootstrap service, `SecStaticCodeCheckValidity`) is preserved; `HostPlatformDarwin.cpp` bridges `ReadySteamHost` cleanly with `DarwinUds` and `ServiceLeaseLock`.
- **Supported CLI & Host Modes (`HostApp::run`):**
  - **Self-check & Diagnostics:** `--self-test` (exercises `RDYAUTH1` + `OPENSSL_cleanse`, `ResidentControl` `RDYR`/`RDYP` loopback, `LifelineMonitor` `RDYA` + anonymous pipe EOF, and `HostCoordinator` architecture/fallback/private-IP gates without loading Valve DLLs), `--parse-credential`.
  - **Wine & Resident Control Parity:** `--wine-lifeline-check`, `--wine-resident-control-check`, `--wine-resident-control-reject-check`, `--wine-resident-reconnect`, `--wine-resident-park`.
    - **IPC Worker & App Boundary (`rs_session_create_ipc`):** `--ipc-worker <endpoint_path>` serves `RDSM` IPC requests (`IpcSessionDispatcher`) over `DarwinUds` / `LinuxUds` / `WindowsPipe`; `ReadyLauncher` / `ReadySteamKit` can connect either directly (`RS_TRANSPORT_DIRECT`) or out-of-process via `rs_session_create_ipc` (`IpcSessionClient`), with `refresh_token` redacted before crossing the IPC boundary.
  - **Provider & Launch Modes:** `--factory-probe`, `--wine-abi-probe`, `--wine-empty-cache-probe`, `--wine-instance-policy-probe`, `--ipc-consumer`, `--native-online-host`, `--native-user-diagnostic`, with optional `-private_ip_override <10.253.a.b|10.254.a.b>` (for Wine instance coexistence) and trailing `-nofriendsui` stripping.
- **`StatusWriter` Stdio Hardening:** Duplicates the original status stdout FD before redirecting process `stdout` and `stderr` to `/dev/null` (`NUL` on Windows) in provider/lifeline modes so third-party DLL output cannot spoof structured JSON status lines.

---

## 4. Platform Policies & Constraints

### 4.1 macOS (`Platform/Darwin/`)
- **Zero-Homebrew Policy:** `CMakeLists.txt` sets `CMAKE_IGNORE_PREFIX_PATH` and `CMAKE_IGNORE_PATH` to `/opt/homebrew;/usr/local;/opt/local`. All third-party C/C++ libraries are compiled statically from SHA-256-pinned tarballs into `Build/ReadySteamDeps/<preset>/`.
- **Dynamic Linkage:** `ReadySteam.framework` links only Apple system frameworks (`Security`, `CoreFoundation`, `CoreServices`, `SystemConfiguration`, `IOKit`) and `/usr/lib/{libSystem.B,libc++.1,libz.1}.dylib`.
- **Power / Sleep Awareness:** `DarwinPowerObserver` monitors `IORegisterForSystemPower` so active CM sessions cleanly quiesce before sleep and reconnect deterministically on wake.

### 4.2 Windows (`Platform/Windows/`)
- **`llvm-mingw` Static Single-PE Policy:** Links `ReadySteam` statically (`READYSTEAM_STATIC`) directly into `ReadySteamHost.exe` with `-static -static-libgcc -static-libstdc++`; no `libwinpthread-1.dll`, `libc++.dll`, `libgcc_s_*.dll`, or MSVC CRT redistributable DLLs are required.
- **Process Lifecycle:** `WindowsJobObject` creates a Job Object with `JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE` so spawned helpers never leak if `ReadySteamHost.exe` exits abnormally, and `WindowsProcess::prepare_inherited_handle_list` restricts inherited handles to explicit IPC pipes (`PROC_THREAD_ATTRIBUTE_HANDLE_LIST`).

### 4.3 Linux (`Platform/Linux/`)
- **Lima / Debian Sysroot Compatibility:** Built against standard glibc + Debian/Lima sysroots with no desktop-session assumptions (`systemd` user units or `D-Bus` are never required).
- **LKD / Voile + FEX Process-Family Compatibility:**
  - `LinuxProcess::enable_parent_death_signal(SIGTERM, expected_ppid)` calls `prctl(PR_SET_PDEATHSIG, SIGTERM)` and verifies `getppid() == expected_ppid` immediately after `fork()` to close the fork-to-prctl orphan race.
  - All IPC sockets and pipes open with `SOCK_CLOEXEC` / `O_CLOEXEC`, and `LinuxProcess::close_fds_except()` scrubs inherited file descriptors before `exec()`.

---

## 5. OS-Native TLS Trust & Authenticated Binary IPC (`RDSM`)

### 5.1 TLS Trust Adapters
Every platform bridges OpenSSL (`libcurl` + `IXWebSocket`) to the OS native trust store rather than shipping an unmaintained static CA file:

| Platform | Adapter | Mechanism |
| --- | --- | --- |
| macOS | `DarwinTlsTrust` (`Platform/Darwin/DarwinTlsTrust.*`) | `SSL_CTX_set_cert_verify_callback` -> `SecTrustCreateWithCertificates` + `SecPolicyCreateSSL` + `SecTrustEvaluateWithError`; exports Keychain anchors + Admin/User trust settings (`system_root_pems()`). |
| Windows | `WindowsTlsTrust` (`Platform/Windows/WindowsTlsTrust.*`) | `SSL_CTX_set_cert_verify_callback` -> `Crypt32` (`CertOpenSystemStoreW(0, L"ROOT")`, `CertGetCertificateChain`, `CertVerifyCertificateChainPolicy` with `CERT_CHAIN_POLICY_SSL` + `AUTHTYPE_SERVER` hostname validation). |
| Linux | `LinuxTlsTrust` (`Platform/Linux/LinuxTlsTrust.*`) | Probes `/etc/ssl/certs/ca-certificates.crt`, `/etc/pki/tls/certs/ca-bundle.crt`, `/etc/ssl/ca-bundle.pem`, `/etc/ssl/cert.pem`, configures OpenSSL `X509_STORE` with `SSL_VERIFY_PEER` + `X509_check_host` / `X509_check_ip_asc`. |

### 5.2 `RDSM` Typed Binary IPC & OS Transport Adapters
All out-of-process `ReadySteam` worker communication uses `RDSM` framing (`Transport/IPC/`):
- **48-byte fixed little-endian header:** `magic[4]="RDSM"`, `protocol_version=1`, `flags` (`response`, `event`, `error`), `msg_type`, `payload_length` (`<= 4 MiB`), `request_id`, `session_epoch`, `profile_uuid[16]`.
- **Integrity & Authentication:** 32-byte `HMAC-SHA256` trailer over `header || payload` using a 32-byte CSPRNG `session_secret`, verified with `CRYPTO_memcmp`.
- **Fail-Closed Policy:** Bad magic, unsupported version, oversize payload (`> 4 MiB`), or HMAC verification failure triggers an immediate clean connection close **without echoing untrusted bytes**. `profile_uuid` isolation and monotonic `session_epoch` fencing reject cross-profile or stale-epoch messages.
- **OS IPC Transports:**
  - **macOS (`DarwinUds`):** `AF_UNIX` `SOCK_STREAM` (`0700` dir / `0600` socket), `FD_CLOEXEC`, `SO_NOSIGPIPE`, `getpeereid()` enforcing `uid == geteuid()`, and `SCM_RIGHTS` FD passing.
  - **Linux (`LinuxUds`):** `AF_UNIX` `SOCK_STREAM` with `SOCK_CLOEXEC` / `accept4`, `MSG_NOSIGNAL`, `SO_PEERCRED` enforcing `uid == geteuid()`, and `SCM_RIGHTS` (`MSG_CMSG_CLOEXEC`).
  - **Windows (`WindowsPipe`):** `\\.\pipe\ReadySteam-<namespace>-<nonce>` NamedPipes with `PIPE_REJECT_REMOTE_CLIENTS` and a DACL restricted to the current process token user SID, plus `CreatePipe` inheritable anonymous pipes and `OVERLAPPED` bounded I/O.

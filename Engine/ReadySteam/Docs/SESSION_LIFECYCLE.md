<!-- SPDX-License-Identifier: GPL-3.0-only -->
# ReadySteam Session Lifecycle & Concurrency Model

`ReadySteam` centralizes Steam session management in `SessionManager` (`src/Session/SessionManager.*`) and `ProfileSession` (`src/Session/ProfileSession.*`), enforcing strict per-profile isolation, monotonic epoch fencing, bounded reconnects, power-state resilience, and deadlock-free teardown.

---

## 1. Ownership & `(profile_uuid, generation_uuid)` Uniqueness

- `SessionManager` is owned by `rs_runtime_t` (`ReadySteamRuntime` in Swift) and holds a shared `networking::CMDirectory` and `core::Logger`.
- Each active session is keyed in `SessionManager::sessions_` by:
  ```cpp
  struct ProfileKey {
      std::array<uint8_t, 16> profile_uuid;
      std::array<uint8_t, 16> generation_uuid;
  };
  ```
- **Uniqueness invariant:** Calling `rs_session_create` with a `(profile_uuid, generation_uuid)` pair that is already active returns **`RS_ERR_BUSY`**, preventing duplicate concurrent primary sessions for the same profile generation.
- Calling `rs_session_create` with the same `profile_uuid` and a **distinct `generation_uuid`** succeeds, enabling clean profile-generation handoffs or isolated secondary sessions without tearing down the previous instance prematurely.
- Calling `rs_session_create` after `SessionManager::shutdown()` fails with `RS_ERR_NOT_INITIALIZED`.

---

## 2. Connection State Machine (`rs_connection_state_t`)

`ProfileSession` tracks state under `state_mutex_` and emits `RS_EVENT_STATE` containing `(state, result_context, steam_eresult, invalidate_credentials, retry_after_sec, reason)`:

```text
  RS_CONN_OFFLINE (0) ──(begin_qr / begin_credentials)──▶ RS_CONN_AUTHENTICATING (2)
         │ ▲                                                        │
         │ │ (go_offline / reconnect_exhausted)                     │ (auth token minted)
         ▼ │                                                        ▼
  RS_CONN_CONNECTING (1) ◀──(connect / reconnect)─────────── [CM Logon]
         │                                                          │
         │ (logon OK)                                               │
         ▼                                                          ▼
  RS_CONN_ONLINE (3) ◀────(bounded reconnect succeeds)────▶ RS_CONN_RECONNECTING (4)
         │                                                          │
         ├──(apply_logoff / logout / remote kick)───────────────────┴──▶ RS_CONN_LOGGED_OUT (6)
         │
         └──(revoked / expired / AccountDisabled / AccountLockedDown)──▶ RS_CONN_AUTHORIZATION_REQUIRED (5)
```

`rs_conn_result_context_t` disambiguates the exact phase of each state transition: `NONE` (`0`), `LOGGED_OFF` (`1`), `LOGON_RESPONSE` (`2`), `TRANSPORT_CLEANUP` (`3`), `TRANSPORT_CONNECT` (`4`), `LOGON_START` (`5`).

---

## 3. Epoch Fencing & Stale-Reply Protection

- `ProfileSession` maintains an atomic monotonic counter `std::atomic<uint64_t> session_epoch_{1}` (exposed in `rs_session_snapshot_t::session_epoch` and every `rs_event_t::session_epoch`).
- `session_epoch_` is incremented atomically (`fetch_add(1, std::memory_order_acq_rel)`) on every session boundary transition:
  - `destroy()`
  - `apply_logoff(...)`
  - `go_offline(...)`
  - `logout(...)`
  - `reconnect_loop(...)` exhaustion
  - `handle_will_sleep()` and `handle_did_wake()`
- **Fencing rules:**
  - `require_online_epoch()` captures `(expected_epoch, steam_id)` while holding `state_mutex_` and verifying `state_ == RS_CONN_ONLINE && cm_client_.is_connected()`.
  - Async workers, `reconnect_loop`, and `apply_logoff` cleanup tasks check `session_epoch_.load() == expected_epoch` before touching `cm_client_`, mutating state, or emitting completion updates.
  - Across `RDSM` IPC (`Transport/IPC/`), `IpcChannel` and `IpcClient` enforce `min_session_epoch`, dropping stale-epoch responses/events and counting them in `rejected_epoch_count()`.

---

## 4. `automatic_restart_suppressed_` & Reconnect Backoff

- `automatic_restart_suppressed_` defaults to **`true`** at construction so an unauthenticated or offline session never initiates background connects.
- It is cleared (`false`) only after an explicit interactive auth or token logon succeeds and transitions into `RS_CONN_ONLINE`.
- **Suppression triggers (`automatic_restart_suppressed_ = true`):**
  - `apply_logoff(...)` — triggered on `EMsg::ClientLoggedOff` or terminal logon rejections such as `LoggedInElsewhere`, `LogonSessionReplaced`, `AccessDenied`, `InvalidPassword`, `Expired`, `Revoked`, `AccountDisabled`, `AccountLockedDown`. When `rejected_logon && eresult_invalidates_credentials(eresult)`, in-memory credentials are cleared, `token_state_.mark_revoked()` is set, and `RS_EVENT_STATE` emits `invalidate_credentials = true` with `RS_CONN_AUTHORIZATION_REQUIRED`.
  - Explicit `go_offline()` or `logout()`.
  - Exhaustion of the reconnect backoff schedule (`reconnect_exhausted` -> `RS_CONN_OFFLINE`).
  - `destroy()`.
- **Reconnect Backoff Schedule (`kReconnectBackoffSec`):**
  - Finite sequence: **`[1, 2, 4, 8, 16, 30]` seconds** (`kReconnectBackoffSec` in `ProfileSession.cpp`).
  - On macOS wake (`handle_did_wake()`), `start_reconnect_locked(true)` prepends an immediate **`0` second** attempt before `[1, 2, 4, 8, 16, 30]`.
  - Each attempt acquires `lifecycle_mutex_`, cleans up `cm_client_`, resets transient session services (`reset_session_services(false)`), connects with a **15s** timeout, and performs `perform_cm_logon` with a **15s** timeout.

---

## 5. Darwin Sleep / Wake Resilience (`Platform/Darwin/DarwinPowerObserver`)

- On macOS, `ProfileSession::initialize()` starts `DarwinPowerObserver`, which runs a dedicated `CFRunLoop` registered via **`IORegisterForSystemPower`**:
  - `kIOMessageCanSystemSleep`: calls `IOAllowPowerChange`.
  - `kIOMessageSystemWillSleep`: invokes `handle_will_sleep()` before calling `IOAllowPowerChange`:
    - If state is `ONLINE`, `RECONNECTING`, or `CONNECTING` with valid credentials and `!automatic_restart_suppressed_`, sets `was_online_before_sleep_ = true`, increments `session_epoch_`, stops any active reconnect loop, sets `RS_CONN_RECONNECTING` (`reason = "system_sleep"`, `RS_CONN_CTX_TRANSPORT_CLEANUP`), disconnects `cm_client_`, and emits `RS_EVENT_STATE`.
  - `kIOMessageSystemHasPoweredOn`: invokes `handle_did_wake()`:
    - If `was_online_before_sleep_ && !automatic_restart_suppressed_ && credentials_.valid`, clears `was_online_before_sleep_`, increments `session_epoch_`, sets `RS_CONN_RECONNECTING` (`reason = "system_wake"`), and calls `start_reconnect_locked(true)` for immediate bounded recovery without waiting on dead TCP sockets.

---

## 6. Game Host & Download Worker `login_id` Coexistence

Steam disconnects an existing logon (`LoggedInElsewhere` / `LogonSessionReplaced`) if two concurrent connections share the same `obfuscated_private_ip` (`login_id`):

| Consumer | `login_id` Allocation / Range | Isolation Rules |
| --- | --- | --- |
| **Primary Launcher Session (`ProfileSession`)** | Caller-provided `config.login_id` or random `1 .. 0x7FFFFFFF` (`generate_login_id()`) | Sent in `CMsgClientLogon::obfuscated_private_ip` |
| **Download Worker (`ReadyDownloads`)** | Persistent per-job ID in `0xD0000000 .. 0xDFFFFFFF` (`DownloadCoordination/loginids.json`) | Disjoint upper range; never collides with launcher `1 .. 0x7FFFFFFF` |
| **Game Host (`ReadySteamHost`)** | Distinct `host_login_id` (`HostCoordinator::is_disjoint_login_id(host_login_id, desktop_login_id)`) + optional `-private_ip_override 10.253.a.b` / `10.254.a.b` (`b != 0`) | Host receives only bounded `RDYAUTH1` stdin credential frame (zeroized via `OPENSSL_cleanse` before DLL load) and `ServiceLeaseLock` |

---

## 7. Teardown & Drain Sequence (`ProfileSession::destroy`)

`ProfileSession::destroy()` (called by `rs_session_destroy` and `~ProfileSession`) is idempotent and deadlock-safe even if invoked re-entrantly from a worker or event callback:

1. Atomically sets `destroying_ = true`; returns immediately if already destroying.
2. Increments `session_epoch_`, sets `automatic_restart_suppressed_ = true`, and clears/zeroizes `credentials_` and `token_state_`.
3. Stops `DarwinPowerObserver` (`CFRunLoopStop` + thread join).
4. Cancels `guard_sm_` / `pending_guard_` and wakes any `logon_waiting_` condition variable with `EResult::Cancelled`.
5. Sets `cancel_flag` and invokes `on_cancel` on every entry in `active_requests_`.
6. Resets session services (`reset_session_services(false)`).
7. Stops and joins `reconnect_thread_` and `heartbeat_thread_` (detaching if `get_id() == std::this_thread::get_id()`).
8. Disconnects `cm_client_` and clears CM callbacks.
9. Waits on `worker_cv_` until `active_workers_ <= target_workers` (where `target_workers = 1` if called re-entrantly from a worker thread, else `0`) and joins/detaches `workers_`.
10. Delivers `RS_ERR_CANCELLED` to any uncompleted entries remaining in `active_requests_`.
11. Waits on `worker_cv_` until `active_callbacks_ <= target_cbs` (re-entrancy-aware) and clears `on_event_` / `event_user_data_`.

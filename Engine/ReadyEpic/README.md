<!-- SPDX-License-Identifier: GPL-3.0-only -->
# ReadyEpic

ReadyEpic is Ready's C++20 port of the Epic client workflows used from Legendary 0.20.43. It exposes a versioned C ABI and the ReadyEpicKit Swift wrapper. Ready holds the authenticated Epic profile, selects the Windows or macOS build and requests entitlement checks and the publisher's launch authorization. Windows games use the same verified store session with Ready's Wine ARM64 and Linux Wine x64 backends.

| Area | Native workflow |
| --- | --- |
| Account | Verify the authorized Epic account, renew a provisioned OAuth session, and use Epic's official browser or device login |
| Library | Read paginated library or entitlement records, platform assets, catalog metadata, publisher requirements and artwork links |
| Launch | Check the selected edition against the account's Live asset and publisher requirements, request an ownership token when required and mint a fresh exchange code |
| Installations | Check Live versions, resolve authorized manifests, verify supported BuildPatch files and chunks, and publish verified content using the installation lease |
| Cloud | Check local and remote versions, preserve publisher exclusions, verify save files and chunks, and upload or restore a save revision after profile and revision checks |
| Social | Read friends and pending requests and apply Epic-authorized relationship operations. Check Ready's Account and Social views for available actions |

The native installer accepts the verified unencrypted BuildPatch formats documented by the pinned Legendary release. Encrypted or unrecognized BuildPatch data returns a capability error before installation. Epic and each publisher still authorize the account and title at launch.

ReadyEpic is the only Epic backend. Its profile and deployment remain separate from Steam.

### Epic browser and device authentication

Ready reuses existing account sessions and uses ReadyEpic's built-in Legendary 0.20.43 public Epic Games Launcher OAuth client (`legendary/api/egs.py`, `clientID` `34a02cf8f4414e29b15921876da36f9a`) when no override is configured. Both onboarding and **Account → Epic Games** open Ready's embedded non-persistent WebKit browser (`EpicBrowserLogin`) on Epic's login page and automatically read the redirect authorization code.

Optionally, an operator may override the client by provisioning a generic password in the macOS login Keychain for service `app.ready.epic.oauth`, account `authorized-client`. The item data is a JSON object with `launcher.clientID` and `launcher.clientSecret`, or Legendary's `egl_config` schema (`client_id`, `client_secret`, optional `version` and `label`, top-level or nested under `egl_config`). The `device.clientID` and `device.clientSecret` values enable the compatible device flow when that Epic client permits it. Because Legendary's launcher client does not allow `deviceAuthorization`, device mode falls back to browser login unless an explicit `device` client is configured. Malformed explicit overrides fail closed with `oauth_configuration_required`. Pending `authState` tokens are bound to the resolved `clientID` as well as the profile and expiration.

Supported OAuth operations include `epic_auth_begin`, `epic_auth_complete`, `epic_auth_poll`, `refresh`, `epic_auth_client` (offline non-secret client metadata), `epic_auth_client_credentials` (app-only token grant), `epic_auth_exchange` (`exchange_code` grant), `epic_auth_invalidate` (session kill), and `epic_auth_refresh_config` (explicitly fetches `egl_config` from `https://api.legendary.gl/v1/version.json`).

ReadyEpic sends OAuth grants only to Epic's account service. It checks the resulting session against the authenticated account, respects expiry, and passes account credentials and launch arguments through the private profile path. Signed manifest, save and content URLs are held in memory and are requested without the account authorization header.

### Optional Epic game invite notifications on macOS

Ready shows the store's accepted friends even when Epic does not share presence.
The **Epic Games** filter isolates that roster. The optional ReadyEpicInvites process
uses the official [Epic Online Services C SDK](https://onlineservices.epicgames.com/sdk)
for incoming lobby, session and custom invites. It signs in separately through Epic
Account Services (Basic Profile) and EOS Connect. It does not request Online Presence.
The SDK subscriptions cover the configured EOS product and deployment only. There
is no assumption of access to the launcher's global inbox or other games' invites.

1. Configure the product, sandbox, deployment, linked native client and Epic Account
   Services application in the [Developer Portal](https://dev.epicgames.com/portal/).
   Enable the corresponding client policy services described in the
   [Lobbies](https://dev.epicgames.com/docs/epic-online-services/multiplayer/lobbies-and-sessions/lobby-interface/lobbies-guide/get-notified-about-lobby-events),
   [Sessions](https://dev.epicgames.com/docs/epic-online-services/multiplayer/lobbies-and-sessions/sessions-interface/sessions-intro)
   and [Custom Invites](https://dev.epicgames.com/docs/epic-online-services/player-and-game-data/custom-invites-interface)
   guides. The test accounts must have access to the deployment.
2. Provision a generic password in the macOS login Keychain with service
   `app.ready.epic.eos` and account `social-client`. Store a JSON object with the
   string fields `productID`, `sandboxID`, `deploymentID`, `clientID` and `clientSecret`.
   Use the deployment's native client. Allow the signed helper to read that specific item
   without prompting. Keep configuration out of the repo, command line, logs and bundle.
3. Download the C SDK archive pinned in [source.json](source.json). Verify its SHA-256
   and extract the SDK outside tracked sources. With the normal build prerequisites,
   run these commands from the repository root.

```sh
cmake -S Engine/ReadyEpic --preset darwin-arm64 -DREADY_EPIC_EOS_SDK=/absolute/path/to/SDK
cmake --build Build/ReadyEpic/darwin-arm64 --parallel 4
ctest --test-dir Build/ReadyEpic/darwin-arm64 --output-on-failure
READY_EPIC_EOS_ENABLED=1 ./build.sh
```

Staging the helper and macOS runtime requires the explicit packaging flag. Check
Epic's distribution terms and the repository licensing policy before distributing an
enabled build. No vendor headers or binaries belong in source control.

The helper subscribes before login and tries persistent authentication. For interactive
authorization select an Epic friend and use **Options → Connect Epic invites** with the same account
as the active Ready profile. A new EOS player profile is created only on explicit
selection of **Create EOS profile**. The worker checks the local Epic account and
the product user receiving each notification. It resolves sender identity through
EOS Connect when available. Ready matches the sender to an accepted friend.
Only the invite kind, a deduplication fingerprint and optional sender ID cross the
private pipe. The custom payload and join data are ignored.

To smoke test packaging, run `Contents/MacOS/ReadyEpicInvites --sdk-check` in the
bundle. This initializes the SDK without an account. For a live test use two consenting
users of the same deployment. Verify one alert and one message per incoming type,
including a recipient with no visible presence. Ignore removes the notification locally.
Notifications expire in ten minutes. They never start a game or accept a remote invitation.
Switch profiles and verify no previous invitations are displayed.

## Windows execution permissions

The Unix executable bit in an Epic BuildPatch manifest can be absent on Windows
helpers. [Wine's file creation rules](https://github.com/Zagrios/voile-wine/blob/d532071ce42d17229c8ec09b9d71616c98bac6d5/server/file.c#L205-L209)
recognize executable names independently. ReadyEpic grants owner execute
access for verified x86 and x64 PE programs in Windows staging, including
resumed downloads and files recovered from a previous installation. It checks
the image type as well as the extension, uses the verified descriptor, and
never adds execution for group or other users. This step leaves the original
installation, imports, local extras, account binding and file digests intact.
It confers no store or online authorization.

## Build and test

ReadyEpic links Apple-supplied libcurl, zlib and CoreFoundation on macOS 14 and later. Its C++ JSON dependency is nlohmann JSON v3.11.3. The default CMake paths reuse the headers and license already present in `Build/ReadySteamDeps/darwin-arm64` after ReadySteam's pinned dependency build. Otherwise unpack the [locked JSON archive](source.json) after checking its SHA-256 digest and pass its `include` and `LICENSE.MIT` paths.

```sh
cmake -S Engine/ReadyEpic --preset darwin-arm64
cmake --build Build/ReadyEpic/darwin-arm64 --parallel 2
ctest --test-dir Build/ReadyEpic/darwin-arm64 --output-on-failure
swift test --package-path Engine/ReadyEpic/Bindings/Swift -j 2
swift build --product ReadyLauncher -j 2
```

For a separate build directory, add `-B <framework-dir>` and set `READY_EPIC_FRAMEWORK_DIR` to it for SwiftPM and `build.sh`. With unpacked JSON sources, configure with `-DREADY_EPIC_JSON_INCLUDE=<path-to-include> -DREADY_EPIC_JSON_LICENSE=<path-to-LICENSE.MIT>`. Packaging stages the framework selected by SwiftPM, removes the development rpath and signs the embedded framework with Ready. A source build without the framework includes the Classic Epic client.

C++ tests inject a transport and verify identity mismatch, expired sessions, launch admission, pagination, content and social contracts. Cloud tests exercise manifest and chunk serialization, verify signed transfers against a simulated service, compare snapshots and restore a real isolated local directory. Swift tests cover the C ABI, structured errors and argument validation without an Epic account.

## Provenance

ReadyEpic and ReadyEpicKit use GPL-3.0-only. The port uses Epic protocol and format behavior documented by Legendary 0.20.43, commit `f6fb31181594f564e822bcd9f0905aabaf7ad45f`. Preserve the GPL license, the Legendary attribution and the MIT dependency license. The pinned references, provenance and notices ship with the corresponding Ready sources. See [source lock](source.json), [NOTICE](NOTICE), and [Ready's distribution policy](../../Docs/LICENSES.md).

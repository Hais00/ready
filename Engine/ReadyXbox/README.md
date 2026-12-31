<!-- SPDX-License-Identifier: GPL-3.0-only -->
# ReadyXbox

ReadyXbox connects a Microsoft account to a Ready profile. The whole engine, a C++20 core with its C API,
framework, Swift binding and tests, lives in its own repository,
[Hais00/ready-xbox-auth](https://github.com/Hais00/ready-xbox-auth/tree/ready/xbox-auth), a fork of
[Xodus](https://github.com/xodus-gaming/xodus) limited to authentication. This folder has the pin
([source.json](source.json)) and the recipe ([build.py](build.py)).

```sh
python3 Engine/ReadyXbox/build.py --test
swift build --product ReadyLauncher
```

The recipe checks the archive of the pinned commit, puts its sources in `Build/ReadyXbox/source`, where
`Package.swift` finds `ReadyXboxKit`, and the framework in `Build/ReadyXbox/darwin-arm64` or
`READY_XBOX_FRAMEWORK_DIR`. `./build.sh` runs it when the pinned commit is not built yet. A launcher
compiled without the framework says that the service is not available.

To change the engine, commit and push in the fork, then update `commit`, `source_url` and `sha256` here.

## Client ID

Ready signs in as a public desktop client: OAuth authorization code with PKCE and no secret. Whoever
distributes a build registers it once in the [Microsoft Entra admin center](https://entra.microsoft.com):

1. **Supported account types**: personal Microsoft accounts.
2. **Authentication → Add a platform → iOS / macOS**, with the bundle ID of the app. Complete builds use
   `app.ready.inprocess` and the launcher alone `app.ready.launcher`. The redirect is
   `msauth.<bundle ID>://auth`.
3. **Allow public client flows**: yes.

The application (client) ID is public. Ready uses the first one that it finds:

| Where | For |
| --- | --- |
| `READY_XBOX_CLIENT_ID` and `READY_XBOX_REDIRECT_URI` in the environment of Ready | Development |
| `defaults write <bundle ID> ready.xbox.clientID <ID>`, and `ready.xbox.redirectURI` | A person with their own ID |
| `ReadyXboxClientID` and `ReadyXboxRedirectURI` in Info.plist | The build. `./build.sh` writes them from the two variables above or from `Resources/Info.plist` |

The redirect can be left out when it has the form of point 2. This repository has no client ID yet: a build
without one explains it on the sign-in page and everything else works.

## In Ready

- `XboxClientSession` has the life cycle of the Steam and Epic sessions: start, sign-in, cancellation,
  reconnection, offline mode and sign-out, for one profile at a time.
- The page opens with `ASWebAuthenticationSession` and a private browser session. When the library is on
  the monitor of an external GPU, macOS cannot put that window there. Ready then shows the same page in a
  private web view, mirrored like the one of Epic Games.
- Sessions are in the macOS keychain, one item for each profile and data folder. Ready's Swift code never
  receives a token.
- The Microsoft connection and the access to Xbox Live are separate states. The account page says when
  Xbox does not accept the account or this client ID.
- Library, downloads and games are not part of this step. They need permissions that Microsoft gives
  separately, and `ReadyStoreSession` requests answer `unsupported_operation` until then.

[How the engine verifies the account, renews and removes a session](https://github.com/Hais00/ready-xbox-auth/blob/ready/xbox-auth/README.md)

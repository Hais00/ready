# Store integration

Ready uses ReadySteam and ReadyEpic for authentication, library, downloads, cloud and social data.
There is no store engine switch. Old backend preferences and environment overrides are ignored.
The packaged Python environment remains for GOG, Amazon and installation tasks. Its store
dispatcher rejects Steam and Epic requests.

Build both native frameworks and the matching ReadySteamHost.exe before packaging.
See the [build guide](BUILD_READY_STACK.md#native-steam-engine-on-apple-silicon).
Supply an authorized [Epic OAuth application](../Engine/ReadyEpic/README.md#epic-browser-and-device-authentication)
for browser login and token renewal. A valid existing session can still be used until renewal.
If the application is missing, Ready reports the error and retains the stored account.

## Signing in

First run and account settings share a sign-in page inside the current window.
Steam offers a password form and a live QR from ReadySteam. Scan with Steam
Mobile or submit the form and follow any Steam Guard prompts. A successful
sign-in returns to the store chooser. Epic opens in a private Ready WebKit view. Ready accepts the JSON response
only from the top-level HTTPS redirect for the client that ReadyEpic selected. It passes
the single-use code to ReadyEpic and verifies the account before displaying it as connected.
Xbox opens Microsoft's page in the system sign-in window, with a private browser session. On the monitor
of an external GPU, which that window cannot reach, Ready shows the page in a private web view.
Closing the window cancels the attempt. The login view and QR code use transient surfaces
on an external display and are excluded from the library image cache.

## Chat

Steam game invites appear in the sender's conversation alongside messages. Accept uses the
existing validated launch path. Ignore removes the invite. Epic notifications from authorized
products can be dismissed locally. Unmatched senders are grouped in a read-only store conversation.
Invites expire after ten minutes. Steam chat image markup and direct image links from supported
CDNs are rendered inline, including a preview for a link in the composer. Downloaded images are
bounded and cached in memory. Previewing a URL never uploads an attachment.

## Windows Steam games

The signed package pins the C++ Windows worker and guardian. The worker runs in the game's
Wine environment. The installer verifies the PE architecture and signed inventory before
provisioning Valve dependencies. Use the x64 worker for 64-bit games. To support 32-bit games,
build the windows-x86 preset and set `READY_STEAM_WINDOWS_HOST_X86` to its ReadySteamHost.exe.
The Linux host retains its existing mount ABI. The reserved directory contains no managed runtime.

## ReadySteam

Ready uses the profile’s own session for the catalog, entitlement checks, native downloads, community features and Steam Cloud. A request tied to a previous account cannot fall back to a second account or silently switch store engines. **Classico** keeps the original SteamBridge and DepotDownloader subprocesses. Each queue retains its work and storage reservations while inactive.

**Impostazioni → Archiviazione → Aggiornamenti Steam** exposes per-account controls in the native mode. **Controlla adesso** compares the current authorized depot manifests with installed receipts. **Aggiorna ora** queues verified changes. You can opt in to checks every 15 minutes while Ready is idle. Switching accounts, playing a game or turning off automatic updates pauses the relevant automatic work. An explicit manual pause always wins.

**Verifica installazioni precedenti** compares files already registered in Ready with the authorized Steam release. A complete match records the current manifest and enables future updates. Files stay untouched during verification. Older or modified copies without a matching baseline require separate reconciliation. Ready checks free space for staging, preserves local extras and retains the prior tree for an update. See [native queue details](../Engine/ReadySteam/Docs/DOWNLOAD_PROVIDER.md).


## ReadyEpic

ReadyEpic uses the active profile for account verification, catalog, installations, updates, publisher authorization, Epic Cloud, and supported social operations. Epic launch authorization applies to both the Wine ARM64 and Linux Wine x64 Windows backends. The existing private OAuth channel is available to users with an established Epic account. [Framework and supported workflows](../Engine/ReadyEpic/README.md)

Ready keeps friends without a published status in **All** and the **Epic Games** filter. [Optional EOS invite notifications](../Engine/ReadyEpic/README.md#optional-epic-game-invite-notifications-on-macos) appear in Social for the configured product only.

ReadyEpic lists accepted friends, incoming and outgoing requests, and blocked accounts. Ready confirms a change after the Epic service accepts it. The list shows presence only for accepted friends when Epic supplies an explicit state to the signed-in account. Chat, presence changes, and store-wide social privacy settings are unavailable through Ready. Existing local history files remain in the profile data. The achievement page marks personal state unavailable when Epic supplies the public definitions alone. [Epic account visibility rules](https://dev.epicgames.com/docs/epic-online-services/accounts-and-social/eos-epic-account-services/eos-data-privacy-visibility?lang=en-US) · [Friends service interoperability reference](https://github.com/LeleDerGrasshalmi/FortniteEndpointsDocumentation/tree/fd9976b18b9eae22993f168bef47cf6a0998a07e/EpicGames/FriendsService) · [Presence service interoperability reference](https://github.com/LeleDerGrasshalmi/FortniteEndpointsDocumentation/blob/fd9976b18b9eae22993f168bef47cf6a0998a07e/EpicGames/PresenceService/Presence/GetPresence.md)

The bundled frontend's `--frontend-self-test` reports `readyEpicNativeAvailable`, `readyEpicABICompatible`, and `readyEpicBackendMode` without a store login. Use a disposable absolute `--data-root` to check a bundled native build without changing the saved selection.

## Steam Cloud saves

The optional Linux x64 package keeps cloud associations and baselines separate for Darwin Wine, Linux Wine on Apple, and the Linux Vulkan prefix. This applies to Steam and Epic. The selected profile, account, installed variant and store title still scope every association. Choose the save file or its dedicated folder under the selected prefix's drive_c/users or drive_c/ProgramData after it exists. Switching renderers never copies an existing save or automatically uploads it to another account. The launcher checks the path again after Wine exits. The existing backup and conflict rules apply. Steam Cloud configuration alone does not grant a Linux Steam launch.

With the game closed, open **Libreria → game → Opzioni → Steam Cloud** and use the Steam account connected to the active Ready profile. The page lists files already stored for the game's Steam App ID. **Scarica…** saves the selected file to a new local path. To restore it to a game, use the save location for the installed macOS or Windows edition. **Sostituisci nel cloud…** takes a local file and first saves the previous cloud version to the backup location you choose.

### Automatic synchronization

Select the edition you play in **Opzioni**, open **Steam Cloud**, select a cloud file and choose **Collega file locale…**. Select the file used by that edition, or its existing parent folder if the file is absent. When you select a folder, Ready uses the filename suggested by Steam Cloud. Repeat for each file you want to synchronize. Ready stores the associations separately per Ready profile, Steam account, App ID and game edition.

Ready checks the linked files before launch and again after the game's supervised session has exited. It compares each file with the last digest confirmed on both sides. One changed copy is transferred automatically. If both copies changed, or both differ on the first sync, choose the local copy, the Steam Cloud copy or defer the decision. Ready keeps a private copy of the version it replaces under `Backups/SteamCloud` in the Ready data directory. A missing local copy is restored from the cloud. A missing cloud entry leaves the local file in place. You can unlink a file from the Steam Cloud page.

Both automatic and manual transfers handle existing cloud entries up to 100 MB per file. Use the same edition and save format as the selected cloud file. The launcher checks the Steam digest and byte count before saving a download. It checks the cloud revision before replacing a file and verifies that Steam reports the new digest after the batch. If a revision changes mid-transfer or Steam reports an unconfirmed upload, check the listing before retrying.

Ready calls the Cloud unified service through the selected Steam session. Classico uses the pinned SteamKit bridge and ReadySteam implements the protocol in C++ with account and session checks across the transfer. Steam authorizes each operation for the logged-in account. File transfers use the HTTPS endpoints supplied by Steam without logging their URLs. Protocol reference and provenance are in [Valve’s ICloudService documentation](https://partner.steamgames.com/doc/webapi/icloudservice) and [the SteamKit dependency lock](../sources.lock.json).

## ReadyXbox

ReadyXbox connects the Microsoft account of the active profile and shows its gamertag. The session is in the
macOS keychain, while Steam and Epic keep theirs in private files. The connection is optional in the first
run. It does not give access to the Xbox library, downloads or games, which need permissions that Microsoft
grants separately. A build needs its own [client ID](../Engine/ReadyXbox/README.md#client-id).
`--frontend-self-test` reports `readyXboxNativeAvailable` and `readyXboxClientConfigured`.

## Epic Cloud saves

Select the edition you play in **Opzioni → Epic Cloud** and link its dedicated local save folder. Use the native macOS save folder or the real folder used by the Windows game in the Ready Wine prefix. Ready stores the association separately for each Ready profile, Epic account, title and edition. Epic Cloud requires a title that advertises cloud saves for that edition and a current Epic login.

Ready checks the linked folder before it requests the Epic launch authorization and again after the game's supervised session has exited. It compares file paths and digests against the last verified sync. When both sides changed, choose the local folder, the cloud version, or defer. The first upload can create a cloud save. Ready preserves the local files when an established cloud copy disappears.

Ready verifies downloads in a temporary directory, keeps files outside the publisher's cloud filters in the local folder, and publishes the restored folder atomically. It backs up the replaced copy under `Backups/EpicCloud` in the Ready data directory. Each sync handles up to 4096 folder entries and 512 MiB of file contents. Use a dedicated folder on a macOS volume that supports atomic directory exchange.

ReadyEpic implements Legendary’s authenticated save protocol and BuildPatch formats in C++. The Classic Epic adapter uses the pinned Python Legendary release. Both paths apply Ready’s revision checks and backup handling. [Pinned dependency](../StoreBridge/dependencies.lock.json) · [Legendary save format](https://github.com/Heroic-Games-Launcher/legendary/blob/0.20.43/legendary/utils/savegame_helper.py)

## Verify an existing Epic Windows installation

Close Ready first. Sync the Epic catalog from the intended Ready profile using its own authorized account. Keep a private copy of the catalog, storage registry and preferences. Run the signed resident executable once with the Epic app name from that catalog and the canonical path of the existing game folder.

~~~sh
"$APP/Contents/MacOS/ReadyEngine" --import-epic-windows "$EPIC_APP_NAME" "$GAME_DIRECTORY"
~~~

Use `--verify-epic-windows` instead of `--import-epic-windows` to check the same manifest, file hashes and launcher without publishing an installation record or changing the library. Either command may refresh the signed-in Epic session. A publisher may use an internal build name that differs from the storefront app name. Ready checks the account, app, namespace and catalog item against the Windows asset. Legendary checks the downloaded manifest against the hash from that asset's endpoint. Ready matches the asset version and requires the second manifest to have the same internal name, build ID, launcher, arguments and file identities.

The importer uses the profile's StoreClient and the authenticated Windows asset and manifest. It takes the installation lease, checks the file list and content hashes, rechecks the launcher against the manifest, resolves the original arguments and working directory and scans anti-cheat evidence. It does not launch a game, request chunk downloads or move files. Incomplete content returns 65 with counts, whole-file bytes requiring verification or repair and up to 32 affected relative paths. Those bytes are not a download estimate. Do not send the diagnostic to a public log.

Registration reuses a matching storage library or adds the parent directory without changing the default library. It preserves the existing variant ID, uses the normal adoption and launch index and reopens the catalog. A repeated import validates the same installation. A different root for an already installed edition, an unrecognized launcher, symbolic links, missing entitlement or an account change prevents admission. The command expects the installed game to have a Windows x64 entry. No store credentials are accepted on the command line.

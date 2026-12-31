# Distribution policy

Our original launcher, overlay, and synthetic test code are GPL-3.0-only. `LICENSE` contains the full license. GameNative architecture is a reference; any translated or copied implementation must preserve its GPL notices and attribution. Its closed helpers are not incorporated.

Ready files marked `GPL-2.0-only OR GPL-3.0-only` are available under either version.
The GPLv2 option covers the Ready code carrying that identifier when linked with LKL
in `ReadyGPU.dylib`. See the [GPLv2 text](../LICENSES/GPL-2.0-only.txt) and the
[LKL build recipe](../Engine/Kernel/README.md) for the corresponding source inputs.

| Component | License / distribution treatment |
| --- | --- |
| Wine | LGPL-2.1-or-later; the native runtime revision and complete ordered patch list are pinned in [Engine/Wine/source.json](../Engine/Wine/source.json) |
| DXVK | zlib; retain upstream license |
| DXMT current development source | LGPL-2.1-or-later; unchanged source and official development artifact pinned separately in DXMTIntegration/dxmt.lock.json; old release license must not be assumed for current main |
| VKD3D-Proton | LGPL-2.1; retain license and corresponding source |
| Mesa KosmicKrisp (Vulkan on the Apple GPU) | mostly MIT; built from the [pinned release](../Engine/KosmicKrisp/source.json) with Ready's patch. `mesa-license.rst` ships beside it |
| Mesa RADV and radeonsi, libva (AMD driver) | mostly MIT; built from [pinned sources](../Engine/RADV/source.json) with Ready's patches. `mesa-license.rst` and `libva-license.txt` ship beside them. The H.264 and HEVC options are on: they add the commands for the card's own video unit, not a software codec. The licence grants no patent rights on those formats |
| AMD GPU firmware | binary, redistributable under `LICENSE.amdgpu`, shipped with it |
| NVIDIA user-space driver, GSP firmware, DLSS core (`nvngx.dll`, `_nvngx.dll`) | proprietary, NOT open source and not covered by our GPL. Shipped unmodified with NVIDIA's licence. Rules, checks and open questions: [NVIDIA driver](NVIDIA_DRIVER.md) |
| NVIDIA open kernel modules | MIT, dual MIT/GPL-2.0 once linked; Ready's [two patches](../Engine/NVIDIA/patches/) are in this repository |
| NVIDIA proprietary kernel modules | never in an app; a developer can build them locally |
| dxvk-nvapi | MIT; ships with its licence |
| glibc stubs (`libdl`, `libpthread`, `librt`) | LGPL-2.1-or-later, unmodified Debian files pinned in [source.json](../Engine/RADV/source.json) (`libc6`) |
| MoltenVK | Apache-2.0 and third-party notices |
| Qt 6.7.3 (development display renderer) | QtCore, QtGui, Qt QML and Qt Quick offer GPL-3.0-only terms compatible with Ready. Audit the deployed modules, plugins and transitive libraries individually before distribution. Include their notices and exact corresponding source. |
| Epic Online Services C SDK | Optional external proprietary dependency of the separate ReadyEpicInvites executable. Excluded by default. Review [Epic licensing](https://onlineservices.epicgames.com/en-US/licensing) and GPL compatibility before distributing an enabled build. |
| ReadyEpic | GPL-3.0-only Legendary C++ port. Keep the upstream provenance, GPL text and the MIT notice for the pinned JSON header. See [ReadyEpic sources](../Engine/ReadyEpic/source.json) and [NOTICE](../Engine/ReadyEpic/NOTICE). |
| ReadyXbox | GPL-3.0-only C++ port of the authentication parts of Xodus, built from the [pinned commit](../Engine/ReadyXbox/source.json) of its public fork, which is the corresponding source. The framework carries the GPL text, the NOTICE with the Xodus attribution and the MIT notice for the JSON header. No client ID or secret of Microsoft or of another launcher is included |
| SteamKit | LGPL-2.1-only; retain its exact corresponding source and notices |
| GameNative | GPL-3.0; reference source lives outside this repository |
| Apple GPTK sample resources | Apache-2.0; independent of proprietary runtime |
| Apple D3DMetal and evaluation redist | proprietary, NOT open source; excluded from the source and from the app. [Ready downloads it](RENDERERS.md#apples-d3dmetal) on the player's Mac during its setup, from public copies of Apple's `redist` folder, and accepts only Apple's exact files. Apple's licence and acknowledgements are in every copy of Ready and next to the installed files |
| Valve Steam client / Steamworks SDK / Proton lsteamclient | not covered by our GPL; do not copy or relabel as free source; any legitimate external client integration stays an explicit optional runtime boundary |

The license of the 4.0 beta 4 toolkit explicitly permits certain **non-commercial** redistribution in sections 2A/2C, but that is not an open-source license. The launcher must not impose Apple's non-commercial restriction on its GPL code. Keep Apple's files separate and do not claim the complete optional Apple rendering stack is open source. The public distribution must be usable without it.

Before release: generate source/binary inventory; verify each actual shipped file's license; provide exact corresponding source and modifications for copyleft dependencies; omit credentials, downloaded games, store assets, proprietary runtimes, private logs, build caches, and vendor binaries lacking a redistribution grant. The releases up to v0.31 are pre-releases in a private repository. Check them against this page before the repository becomes public.

The corresponding source for the native Wine runtime and embedded wineserver
includes the pinned upstream tree, the ordered [Wine patches](../Engine/Wine/patches/)
and the [Wine build recipe](../Engine/Wine/build.py). The original Ready host
code is in [Engine/Host](../Engine/Host/). The Wine license text is in
[LICENSES/LGPL-2.1.txt](../LICENSES/LGPL-2.1.txt).

The experimental native remote-layer transport contains our GPL SPI bindings only. `CAContext` and `CALayerHost` are proprietary system framework implementations supplied by macOS; neither their implementation nor Apple private headers are bundled. The API pattern was researched in [WebKit](https://github.com/WebKit/WebKit/blob/main/Source/WebKit/Platform/cocoa/LayerHostingContext.mm); no WebKit implementation is vendored. Private interfaces have no cross-version stability guarantee; this is an experimental runtime dependency, not an open-source Apple component.

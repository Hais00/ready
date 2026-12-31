# Linux x86-64 Wine in resident Ready

The [standalone AArch64 Linux loader](build_arm64.py) used for ARM64 diagnostics
and recorder tests has its own LKD source stage and CPU engine. Build and
check it independently of the launcher:

```sh
python3 -B Engine/LinuxWine/build_arm64.py --work "$WORK" --output "$OUT"
python3 -B Engine/LinuxWine/tests/test_arm64_host.py "$OUT/ready-lkd-arm64"
```

The [VP9 and AV1 hardware decoder](arm64/Video.hpp) can also be exercised
independently. The [test client](tests/video/decode.cpp) queries the driver's
Vulkan Video queues before device creation, opens a decoder on a key frame
and reads NV12 pictures. It covers 8-bit 4:2:0 material. Callers must provide
their own software decoder for unsupported streams. The [offline checks](tests/test_video_decode.py)
use a mock card and the Mac's video hardware. They do not measure browser
playback or a physical card.

The default game engine remains [Darwin Wine ARM64 and ARM64EC](../Wine/README.md). These development paths share a pinned Linux Wine build.

The resident build is ready for controlled compatibility tests. On an M4, the RTX 2080 Ti rendered the Win64 Vulkan, DXVK D3D11 and vkd3d-proton D3D12 samples through OpenPCI without a monitor. Apple M4 rendered D3D11 through DXMT in the Ready window. The tests used offline programs built from this tree. AMD, external scanout, physical removal, authenticated store sessions, cloud transfers and online EAC admission remain unverified. The bridge implements a [bounded Vulkan subset](#win64-vulkan-draw-and-readback).

| Experiment | Vulkan or graphics owner | Boundary demonstrated |
| --- | --- | --- |
| `test_in_process.py` | Native diagnostic host with a device and queue created before loading the guest | A Win64 call passes through Linux Wine, LKD and FEX to the same Darwin PID. A GPU fill, fence and coherent readback return a word to Win64. The host checks guest exit 37 and submits again. |
| Resident Apple D3D11 | Ready owns the Apple GPU session, DXMT, window, overlay and WSD endpoint | The provisioned 4 KiB process runs Wine, FEX, LKD and the threaded Neptune renderer. The standalone host and renderer remain available for packages without the optional module. |
| Resident Vulkan profile | The existing OpenPCI device, Qt window, overlay and graphics queue | The Linux x64 Wine process enters the signed 4 KiB owner. DXVK and vkd3d-proton submit work to this device through Wine Vulkan and the Ready bridge. WSD carries window and input events. |
| Resident transfer self-test | Existing OpenPCI Vulkan device and graphics queue | The shared transfer routine runs once on the render thread after display lock, or after the first real Qt frame in the explicit offscreen probe. This test can run without a game. |
| Signed 4 KiB guest probe | The resident Qt device and queue, acquired once before the first guest instruction | The same Ready PID runs Win64, a threaded ELF, a failed load and Win64 again. The owner checks another transfer and draws the library after guest exit. |

The shipping launcher never loads the diagnostic runner. The in-process test has one guest per disposable host, a fixed function identifier and no guest-supplied native function pointer. The test script checks upstream revisions, copies the runner, translates the FEX instruction pointer through G2H for thunk lookup, installs the handler before InitCore, adapts the main-image lookup for a dylib and returns the owner process's ordinary last-task exit to its caller. Wine child processes still exit separately. The original source tree and static archives stay untouched.

Keep the original single-use diagnostic on 16 KiB hosts. Never unload either guest module or run arbitrary games with a probe entry point. The separate 4 KiB module has its own lifecycle, ABI and pinned source overlays. See the [resident procedure](#signed-guest-in-the-resident-owner).

## Store and presentation boundaries

The external library now runs in the signed `ReadyLibraryClient` process.
The resident Vulkan owner keeps the game device, graphics queue, KMS
presenter and native HUD. It samples a shared UI plane only when needed.
Build the client, the offscreen Qt plugin and the resident module together
using the [build guide](../../Docs/BUILD_READY_STACK.md#resident-host-validation).
The separate [shared-LKL lab](../../Docs/SHARED_LKL.md) exercises one local
Vulkan driver per executable. Successful CPU tests do not qualify a physical
vendor ICD for independent hardware submissions.

Ordinary Windows titles keep the original ARM64 Darwin Wine and FEX path. With the optional package installed, a matching Steam or Epic Windows variant offers **Opzioni → Grafica → Wine ARM64 · Darwin** and **Wine Linux x64 · EAC v1**. On the first launch of a detected candidate, Ready asks which backend to use if no choice was saved. The choice is bound to the profile, store, title, variant and original launcher hash. A new launcher needs a new choice. Only select the Linux option after confirming publisher support. It does not enable EAC or assert online compatibility. Store authorization, the original launcher and the publisher's integrity checks remain required.

The resident Apple transport reports when prefix preparation finishes and
the verified Windows command is about to start. Ready gives that
preparation up to ten minutes and starts the first-frame timeout with the
Windows command. This keeps cold Wine setup on a slow external
volume out of the rendering deadline.

Set `READY_LINUX_WINE_LOADER_ERRORS=1` for one diagnostic launch to
record Wine's module errors and DLL loads in its resident log. Keep the
log private. The option selects Wine's module and DLL diagnostic channels.

For a single Linux Wine title launch, `READY_LINUX_DYNAMIC_LINKER_DIAGNOSTICS=1`
passes `LD_DEBUG=libs,files` to the guest. `READY_LINUX_WINE_MAPPING_DIAGNOSTICS=1`
records Wine's module and virtual-memory trace. Both write to the resident
log and may include local paths. Use a private log and disable them for normal
runs. `LKD_TRACE=1` also records guest paths for failed
`openat` lookups so missing runtime files can be identified. Keep that
trace private.

- StoreBridge scans verified Windows installations at completion and refreshes older completed jobs on status. The selected entry and each launch option retain their own store executable, arguments and working directory. Ready pins the actual x64 entry by SHA-256. It recognizes a protected launcher, an unambiguous module pair, or a store-selected Launcher.exe beside exactly one protected option in a complete scan. A chooser stays in charge of its own mode selection. A setup file alone never selects Linux. No store or game ID redirects the launch to a sibling file. A changed or mismatched entry requires fresh installation evidence.
- Evidence cannot identify EAC v1 versus v2 reliably, establish publisher opt-in or prove admission. Use this development package only with publisher-confirmed Linux/Proton v1 titles and their original launchers, modules and store authorization. See [Valve's publisher instructions](https://partner.steamgames.com/doc/steamhardware/proton) and the [pinned LKD v1 report](https://github.com/Zagrios/voile-lkd/blob/624ffd0c4408c4718d76d899db7d699e57d6386d/docs/V1.md). No anti-cheat binary, modification or service emulation is included.
- The optional package activates the experimental route for matching Epic variants. The resident route checks the original launcher under the installation lease before setup and again before entry. The separate host uses ReadySessionHost to verify its host and image. Epic authorization follows any cloud prompts. The active profile, account and client generation must still match at launch. Keep the two Wine prefixes separate. See the [save binding rules](../../Docs/STORES.md#steam-cloud-saves).
- Steam detection uses the same installation evidence. A launch on the resident Vulkan or Apple route requires an x64 component binding for this exact Ready engine, the original game SDK and an authenticated lease in the Linux prefix. The older separate-host route cannot borrow a Darwin Steam session. Builds without the optional runtime keep their ordinary launch paths.
- [WSD v1](https://github.com/Zagrios/voile-lkd/blob/624ffd0c4408c4718d76d899db7d699e57d6386d/wsd/PROTOCOL.md) supplies window and input events. Resident Apple samples compatible shared client buffers on Metal. Resident Vulkan acknowledges WSD buffers without reading their pixels. Only a presentation from the active generation can admit a game. A GDI splash cannot admit a D3D session.

## Linux Wine audio on macOS

The [pinned Wine overlay](source.json) supplies
[`wineobeliskaudio.drv`](https://github.com/Zagrios/voile-wine/tree/d532071ce42d17229c8ec09b9d71616c98bac6d5/dlls/wineobeliskaudio.drv).
Ready implements its [WSD v1 audio messages](https://github.com/Zagrios/voile-lkd/blob/624ffd0c4408c4718d76d899db7d699e57d6386d/wsd/wsd_protocol.h)
in the hosted view. The server is created by `prepareLinuxGuest` before
Wine starts. The Mac window, PyroWave and direct monitor all keep this
endpoint, including when the view handles input only. Frame presentation
and focus do not gate audio. Darwin Wine uses its own Core Audio driver.

Each process opens a separate WSD connection. Its stream IDs are local to
that connection. OPEN passes a writable fd and the offset and size of a
64-byte ring header followed by interleaved PCM. The receiver checks the
layout and file bounds, maps the ring shared and closes the fd. Each peer
can hold 16 streams, with at most 16 MiB per ring and 64 MiB mapped in total.
A refused request produces a Linux error before the next PONG.

Each output uses Apple's [DefaultOutput unit](https://developer.apple.com/documentation/audiotoolbox/kaudiounitsubtype_defaultoutput),
which tracks the selected Mac output. Core Audio converts the requested
sample rate and format (S16, S24, S32, F32 or unsigned 8-bit). START allows
the render callback to consume frames. Missing frames become silence and
increment the underrun counter. STOP preserves queued data. RESET while
stopped discards it. CLOSE and disconnect dispose the audio objects before
unmapping memory.

Input needs microphone permission previously granted to Ready. If permission
is missing, OPEN_INPUT returns `-EACCES` and playback stays available. A
capture queue publishes whole frames and counts dropped frames when the
ring is full. Wine resets the capture read position. To diagnose playback
set `READY_WSD_AUDIO_VERIFY=1` for one run and check `READY_WSD_AUDIO` at
stream close for the format, render count, presence of a signal and underruns.
The diagnostic never logs samples.

### Audio timing with PyroWave

Before launching a Vulkan title with PyroWave, Ready binds its host-side
WSD view to the title's presentation clock. This works with the resident
renderer and with a separate Wine host. Each peer keeps the clock alive
until its final output unit has stopped. A missing clock, an uncompressed
framebuffer, direct monitor output, Apple rendering, web playback and
microphone capture all retain their existing audio paths.

The WSD v1 ring carries sample positions. It does not carry the timestamp
of a game event. The pinned Wine driver normally tries to publish around
three device periods of audio. The ring capacity, typically at least 100 ms,
only bounds the queue. At each output callback Ready samples its actual
depth and estimates the last publication between two observations.
It combines that estimate with the output unit's host timestamp and the
measured PyroWave delay. This measures timing at the Wine and Metal
boundaries. It cannot observe the game's own mixer queue, display response
or acoustic delay.

Each stream has a private PCM history. Wine continues to see the usual read
cursor, padding, device position and underruns. Delayed audio can still be
heard during a ring underrun. STOP pauses that history, RESET discards it,
and CLOSE retires it. See [PyroWave timing](../PyroWave/README.md) for the
shared clock and correction policy. Set `READY_AV_SYNC=0` before launch to
disable the correction.

### Offline audio checks

Use a short private working directory on an external volume.

~~~sh
python3 -B Engine/LinuxWine/test_audio.py --work "$WORK" --cpu-only
python3 -B Engine/LinuxWine/test_audio.py --work "$WORK"
python3 -B Engine/LinuxWine/test_audio.py --work "$WORK" --app "$APP" \
  --zig "$ZIG" --wine-cc "$MINGW/bin/x86_64-w64-mingw32-clang" --resident
~~~

The first command is silent. It checks ring copying, capture overrun,
invalid counters and wrap. It also runs the WSD output callback with an
in-memory audio unit and synthetic uptime. It checks timing, removal and
return of the video clock, a delayed tail during an underrun, pause,
reset and disconnect, under AddressSanitizer and UndefinedBehaviorSanitizer.

The other commands also play brief quiet tones on the current output.
They do not activate a window, request microphone access, use a store
account or claim an external card. The second runs the WSD server with
native shared memory. The third passes Linux memfds through FEX and runs
a Win64 program using WinMM and XAudio2 in disposable prefixes. The
optional `--resident` check signs a CPU-only 4 KiB test host using the
development app's profile. Those checks measure the actual Core Audio
callback. Physical output switching, listening quality and authorized
microphone capture still need manual tests.

## Managed store launchers

The pinned [Wine loader](https://github.com/Zagrios/voile-wine/blob/d532071ce42d17229c8ec09b9d71616c98bac6d5/dlls/ntdll/loader.c) uses builtin mscoree for IL-only executables. The app packages the shared Wine Mono version required by the runtime and Wine Gecko 2.47.4 for its Windows architectures. Ready enables the builtins during prefix preparation and launch when the corresponding add-ons are installed. Installation consumes the read-only Wine mount with existing or new prefixes. Assembly metadata is used to check prerequisites for the original launcher. [Wine compatibility components](../../Docs/BUILD_READY_STACK.md#windows-compatibility-components)

The offline test compiles a disposable x64 C# application and exercises it in the packaged 16 KiB guest. With mscoree disabled Wine reported a missing DLL and returned status 0xc0000135, observed as exit 53. With builtin mscoree and the shared runtime the program printed its marker and returned 37. Other failures can produce the same exit byte. The test does not exercise a store account, graphical chooser, 4 KiB process, EAC service or online session. [Rocket League lists Linux and Steam Deck](https://www.rocketleague.com/news/easy-anti-cheat-comes-to-rocket-league-on-pc-today/). This does not certify Ready or identify an EAC version.

## Reproduce locally

Use an external working directory on Apple Silicon, Python 3.11+, Xcode, CMake, Ninja, Autoconf 2.73, Homebrew bison, flex, Vulkan headers and MoltenVK. Get Zig and llvm-mingw from [source.json](source.json). `build_amd64_root.py` makes the amd64 Debian root from the image layer and the two Vulkan packages pinned there. `build_tls.py` adds the packages with the TLS and client libraries. Neither runs anything from Debian. A package that the live pool no longer has is taken from snapshot.debian.org. Keep all tools and runtime inputs outside the checkout.

Run from the repository root with `WORK` set to the external directory. Set `VKSDK` to the output of `Engine/Vulkan/build.py`, `ZIG` to the Zig executable and `MINGW` to the toolchain directory. Use a fresh output directory for Wine. The Darwin host recipe fetches the four FEX core dependencies at their gitlink revisions. It builds local fmt and xxHash archives even when Homebrew provides CMake packages, because the pinned runner links those archives by path. Its NOTICE includes the dependency licenses.

```sh
P=Engine/LinuxWine
R="$WORK/package"
mkdir -p "$R"
python3 "$P/build_amd64_root.py" --cache "$WORK/debs" --output "$WORK/root-base" --download
python3 "$P/build_tls.py" --base-root "$WORK/root-base" --output "$WORK/root-tls" --cache "$WORK/debs" --download
ROOT="$WORK/root-tls"
python3 "$P/build_host.py" --work "$WORK/build" --output "$R/host"
python3 "$P/build_resident.py" --work "$WORK/build" --output "$R/host" --zig "$ZIG" --vulkan "$VKSDK" --mingw "$MINGW"
python3 "$P/build_apple.py" --work "$WORK/apple-build" --output "$R/host"
python3 "$P/build_probes.py" --mingw "$MINGW" --zig "$ZIG" --vulkan "$VKSDK" --wow64 --output "$WORK/probes"
python3 "$P/build_wine.py" --work "$WORK/build" --root "$ROOT" --zig "$ZIG" \
  --mingw "$MINGW" --vulkan --wow64 --wine12-preview --output "$R/wine"
ln -s "$ROOT" "$R/rootfs"
python3 -c 'import json,urllib.request,sys; urllib.request.urlretrieve(json.load(open(sys.argv[1]))["graphics"]["url"],sys.argv[2])' \
  "$P/source.json" "$R/graphics.tar.xz"
python3 -c 'import json,urllib.request,sys; urllib.request.urlretrieve(json.load(open(sys.argv[1]))["winePreview"]["mono"]["url"],sys.argv[2])' \
  "$P/source.json" "$R/wine-mono.tar.xz"
sh Scripts/build_session_host.sh
swift build --product ReadyLauncher
swift build --product ReadyLauncherUI
swift build --product LauncherCore
BIN="$(swift build --show-bin-path)"
python3 Scripts/test_installation_anticheat.py
python3 Scripts/test_store_installation.py
python3 Scripts/test_steam_cloud_sync.py
# Use the StoreBridge Python environment with the pinned Legendary 0.20.43.
"$STORE_PYTHON" Scripts/test_epic_cloud.py
python3 "$P/test_in_process.py" --work "$WORK/build" --root "$ROOT" --wine "$R/wine" \
  --mingw "$MINGW" --vulkan /opt/homebrew/opt/molten-vk/lib/libMoltenVK.dylib
python3 "$P/test_wine_layout.py" --root "$ROOT" --wine "$R/wine"
python3 "$P/test_host.py" --host "$R/host" --root "$ROOT" --zig "$ZIG" --wine "$R/wine" --mingw "$MINGW"
python3 "$P/test_window.py" --host "$R/host" --root "$ROOT" --input-zig "$ZIG"
python3 "$P/test_window.py" --host "$R/host" --root "$ROOT" --wine "$R/wine" --mingw "$MINGW" --ready "$BIN/ReadyLauncher"
```

The Linux guest stays x86-64. `--wow64` adds Wine's i386 PE modules alongside its x86-64 PE modules, using the same pinned source, 64-bit Unix runtime and Linux prefix. The x86-64-only build is still available by omitting the flag and choosing a fresh output directory. Object directories remain separate. The standard 64-bit Wine bootstrap runs the prefix update. It installs the 32-bit Windows helpers in SysWOW64. No 32-bit Linux root or second OpenPCI instance is needed.

The Linux package exports both `wine` and `wine64` as entry points to the same x86-64 Unix build. The Windows application path and all store arguments stay unchanged. The internal loader and preloader layout follows the [Voile Linux package](https://github.com/Zagrios/Voile/blob/9193c76a8a7b6845ad4b4310ed6efd91c55581af/scripts/build-linux.sh#L228-L232). These are relative links inside the read-only Wine tree. The build records SHA-256 digests of the two ELF executables and verifies the links, target architecture and digests before packaging. The original signed x64 and WoW64 receipts remain valid for their original layouts.

The package verifies the exact source and TLS receipt, and the PE signatures, machine types and optional header formats of the required Windows modules. The 64-bit side supplies wineboot and the WoW64 bridge. Both architectures supply ntdll, kernel32 and rundll32. A mismatched or undeclared i386 tree fails validation. `test_owner.py --guest-probes` uses an isolated prefix and a Win64 program that checks the 32-bit system utility and launches a Win32 child twice. The second executable has a space and a non-ASCII character in its filename. For each launch the parent verifies the process image path through Win32 and checks exit code 37. This covers helper launches. It does not certify 32-bit rendering, publisher services or online admission.

The input Debian root must contain the pinned Vulkan packages. The TLS step creates a new copy. Keep the original root and Wine output untouched. The production x86-64 guest requires Schannel and BCrypt even when a title uses its own HTTP library. The Linux Wine configure step passes `--with-gnutls`, checks for `libgnutls.so.30` and verifies the cipher functions. It uses a fresh object directory separate from the older console build. The host-only Wine tools retain their minimal build.

### Network interface

The standalone host and the resident module use the same
[Wine network policy](../../Docs/WINE_NETWORK.md) at the LKD host socket calls.
Use a rebuilt host and resident module with this setting.

### HTTPS and certificate checks

`build_tls.py` accepts the SHA-256-pinned Debian amd64 packages in `source.json`. Its source list was verified against signed Debian trixie and trixie-security index files. It extracts the libraries, build headers and copyright notices without executing maintainer scripts. Only the pinned Mozilla roots populate the guest bundle at `/etc/ssl/certs/ca-certificates.crt`. No local keychain certificates or private keys are packaged. The base system supplies libc, GMP, nettle and hogweed. To update the locked packages, verify the Debian Release signatures, package-index hash, exact package versions, hashes, dependency closure and Mozilla trust changes before reviewing a new sorted receipt. Packaging checks the receipt and every file and link it names, and requires the actual GnuTLS soname in secur32, bcrypt and crypt32. Reusing an old packaged engine without replacing its Linux runtime does not update Wine.

~~~sh
python3 "$P/build_tls.py" --verify --output "$ROOT"
python3 "$P/test_https.py" --work "$WORK" --mingw "$MINGW" --root "$ROOT" --host "$R/host" --wine "$R/wine"
# Also verify public HTTPS reachability, without any account or game data.
python3 "$P/test_https.py" --work "$WORK" --mingw "$MINGW" --root "$ROOT" --host "$R/host" --wine "$R/wine" --online
# The same Win64 probe through Darwin Wine and ARM64EC FEX. Use a signed resident app.
python3 "$P/test_https.py" --work "$WORK" --mingw "$MINGW" --darwin-app "$APP" --online
~~~

The probe generates an ephemeral self-signed loopback leaf outside the guest mounts. The Windows request must fail with an invalid authority and the server must receive no HTTP request. The pinned Wine [WinHTTP implementation](https://github.com/Zagrios/voile-wine/blob/d532071ce42d17229c8ec09b9d71616c98bac6d5/dlls/winhttp/net.c#L390-L437) wraps certificate error 12045 in channel error 12157. The test requires the specific certificate diagnostic in that case. The optional public test accepts an HTTP status only after TLS and hostname validation. No redirects, publisher secrets, invitations, matchmaking or anti-cheat modules are involved.

On M4 the earlier Win64 probe reproduced `0x80090305` during Schannel credential acquisition. The rebuilt Linux Wine probe and the existing Darwin Wine ARM64EC path both obtained `SEC_E_OK`, rejected the private test certificate, and received HTTP 404 from an unauthenticated HEAD on the Epic API root. The status establishes a TLS connection. Game login requires a separate check with the original launcher.

### Wine 12

This is the Wine that Ready ships: Wine 12.0-rc1, built with
`--wine12-preview`. It requires `--vulkan`, `--wow64` and Autoconf 2.73, and
the Wine Mono archive from `winePreview.mono` in source.json as the
package's wine-mono.tar.xz. The packager verifies the runtime receipt and
the archive digest.

It builds pinned WineHQ sources with the Linux window, audio
and controller drivers from the pinned Voile source. It also applies
the pinned Proton EAC compatibility exports patch.
Its attribution is retained in patches/wine12-eac-exports.patch.
It also applies the pinned native syscall range from GE-Proton
through MetalSharp Wine 15.5. This lets dynamically mapped Linux code
above 0x700100000000 use the LKD syscall path. The original attribution
is in patches/wine12-native-syscall-range.patch. With
patches/wine12-exe-base.patch an exe stays in its first process when
the server's random base is out of the engine's reach. With
patches/wine12-obelisk-fasthid.patch a game's ReadFile on one of Ready's
virtual pads takes the report from a file winebus.so shares in the
server's directory, without the wineserver, winedevice and hidclass round
trip (identical reports; WINE_OBELISK_FASTHID=0 turns it off; ntdll.so and
winebus.so only). ../Wine/patches/0011-cache-memory-queries.patch, one file for
both of Ready's Wines, keeps the last answer to VirtualQuery for every region. The checked patch
adapts the driver interfaces, the Linux memory layout and the process
handoff to Ready's existing resident host. Without the flag build_wine.py
makes the older Voile Wine 11, for comparison in a disposable prefix. It uses
the archive from `wineMono`.

### Linux client libraries

The same build_tls.py step stages the guest libraries in the
[Debian client lock](client-libraries.json). The pinned trixie and
trixie-security package indexes were checked against the signed Debian
Release files. The archive SHA-256, version, Debian source package and
index are recorded for each input. Staging selects shared libraries,
X11 locale tables and the packages' copyright notices without running
maintainer scripts or adding a display or D-Bus service. The virtual
display and input driver remain Obelisk. No host socket is added.

The [source lock](source.json) pins a second file inventory independent
of the TLS trust store. New Wine builds record its digest. Packaging
checks the actual links and file hashes against the Wine receipt.
An older Wine build can still be checked with its original guest root.
Use a new output directory for the updated guest root and Wine pair.
Run test_host.py with --zig to load libatomic, libcurl, libdbus, libelf,
libunwind and libX11 in an offline x86-64 process with immediate symbol
resolution. This checks loadability and does not exercise any store login.

### Vulkan SDK and fixtures

Set `VKSDK` above to the pinned Engine/Vulkan output with the headers and registry. The Vulkan probe takes a trusted native library exporting vkGetInstanceProcAddr. A standalone loader may select a different device from Ready. Check the printed device, PID, page size, callback count and GPU result.

To test the staging code and Apple path without the full signed resident host, use a fresh temporary app fixture. Only the Linux runtime is staged in it. The debug launcher supplies the real window.

```sh
APP="$(mktemp -d)/Ready.app"
PYTHONPATH=Scripts python3 - "$APP" "$R" <<'PY'
from pathlib import Path
import sys, build_ready
app, package = map(Path, sys.argv[1:])
(app / build_ready.SUPPORT).mkdir(parents=True)
build_ready.install_linux_wine(app, package, '-')
PY
python3 -B "$P/test_mono.py" --app "$APP"
python3 "$P/test_d3d11.py" --app "$APP" --bin "$BIN" --mingw "$MINGW"
```

The test builds a harmless PE, uses the Swift profile with synthetic installation metadata, checks a rejected hash, launches the supervised guest and verifies Apple adapter, 120 Present calls and the Ready overlay round trip. It runs offline without a store account or an EAC component. The expected negative test prints an image-change error. The D3D11 renderer may report unsupported D3D12 symbols.

### Resident Apple D3D11

The Apple route uses DXMT. To inspect selected Vulkan requirements alongside that test, provide a trusted native Vulkan library. This separate signed diagnostic creates a Vulkan instance, queries the physical devices and exits. It neither owns an OpenPCI endpoint nor proves D3D compatibility by itself.

~~~sh
python3 Engine/LinuxWine/test_vulkan_capabilities.py --profile Build/Ready.app/Contents/embedded.provisionprofile \
  --vulkan "$VKSDK" --library /opt/homebrew/opt/molten-vk/lib/libMoltenVK.dylib
~~~

On Apple M4 with 4 KiB pages, MoltenVK 1.4.0 reported Vulkan 1.4.323 and exposed robustness2, but robustBufferAccess2 and nullDescriptor both returned false. The [pinned vkd3d-proton 3.2 device checks](https://github.com/HansKristian-Work/vkd3d-proton/blob/16ff748bd71a8662ac993fdf66f79370357608c4/libs/vkd3d/device.c#L2718-L2729) require both. The Apple profile therefore remains D3D11 only. No driver capabilities are overridden.

The optional Apple build needs Meson, Ninja, Mako, PyYAML and pkg-config. Development was checked with Python 3.11, Meson 1.6.1, Mako 1.3.10 and PyYAML 6.0.3. It builds the pinned Neptune renderer and libepoxy into a private arm64 library with the server and worker modes set to thread. Only the two Ready lifecycle symbols are exported. The adapter opens an authenticated Unix socket in the private WSD directory and joins its worker on release. It loads the packaged DXMT framework directly. The standalone server's command-line loop, signal handlers, recording and process workers are unused.

Build the signed resident app and the debug Swift products first. Use a private development checkout on APFS. The test makes a temporary clone with the debug UI if needed, signs it with the same development profile and removes the clone on exit. Run in the background. The AppKit window will show the two test programs. The test disables automatic external GPU discovery and uses an isolated data directory with IP networking denied.

~~~sh
python3 Engine/LinuxWine/test_apple.py --app Build/Ready.app --bin "$BIN" --mingw "$MINGW" --draw
~~~

On M4, two Win64 programs returned to the library in one signed 4 KiB PID. DXGI selected Apple, DXMT loaded in that PID, both programs completed 120 Present calls and the menu opened and resumed twice. The second program verified the triangle and background at frames 0, 59 and 119. WSD can replace an old pending frame with a newer one. The AppKit layer counters distinguish those updates from the guest's Present calls. The timing line measures intervals between Windows Present returns, which can run ahead of display refresh. Apple D3D12 is outside this DXMT profile.

Use `--stream --detach` for a 2×2 texture that changes every frame in a renderer launched by a separate Win64 bootstrap. The bootstrap exits immediately. The M4 completed both sessions, checked the center and corner of the second program at all 120 frames and received both key and click transitions after resume. The signed window test with private LKD sockets counted 240 Metal submissions and 236 positive presentation timestamps before teardown. The view stops counting when it closes, so these counters cannot classify the four remaining submissions. WSD receive to Metal presentation for the textured triangle measured 19.362 ms median and 19.659 ms p90. The median presentation interval was 6.945 ms.

Ready imports a compatible shared buffer as a linear Metal texture, keeps the newest pending frame and submits it on the window display link. It returns the buffer when the GPU finishes reading and sends the drawable's actual presentation time separately. A replaced buffer is released unshown. Unsupported memory layouts retain the copy fallback. The layer uses two drawables. The app maps pointer coordinates through the same aspect-fit rectangle. The test delivers a key and a centered click to the private view after resuming. Both Win64 windows received down and up events at the expected coordinates.

In the 640×360 shader test, immediate CPU release originally let 120 presents collapse to 46 AppKit updates. With display pacing, Metal received 120 submissions and reported 117 positive drawable timestamps in each of two runs. For those runs the medians from WSD receive to Metal presentation were 20.20 and 26.14 ms, with p90 values 25.85 and 26.31 ms. Both had a 6.945 ms median interval. The corresponding three-drawable baseline measured 32.98 ms median and 39.57 ms p90. This is a local presentation interval and excludes game simulation, rendering before WSD and panel response.

## Unix packet socket compatibility

Run `test_host.py` with `--zig` and `--seqpacket` to check a local
`AF_UNIX SOCK_SEQPACKET` pair. The CPU fixture forks a sender, checks
both message boundaries and verifies the sender PID, UID and GID
delivered through `SO_PASSCRED`. The guest runs offline.

On Apple M4 with the same Debian root and probe executable, both
Ready's standalone host and the signed 4 KiB resident owner returned
`ESOCKTNOSUPPORT` from `socketpair`. MetalSharp Wine 15.5's Linux
host delivered both messages and their correct sender credentials.
The [MetalSharp change](https://github.com/metalsharp/MetalSharp-Wine/commit/89fb93fb41f5630273973285a4791ddb9c3d746e)
describes WebKitGTK helper processes and the native Linux Epic client's
sign-in callback. The result establishes an IPC compatibility gap.
It does not explain the Rocket League EAC result below.

## Private Wine process family and EAC initialization

The resident owner runs Wine setup and the title as consecutive Linux guests.
Each private launch now receives a fresh LKD process family after the previous
one has no live processes. A family that still has Wine workers is reused for
the `wineserver -w` phase; Steam's joined family remains unchanged. The first
guest process of the family outlives Wine's launchers, so their children
always have a live reaper. With a selected rendering child that process is
`ready-child`, which then becomes the game. If the game does not take its
place it waits for `wineserver`. Without one it is a `/bin/sh` that does the
same. The verified store executable and its arguments are passed unchanged; no
anti-cheat module or response is replaced.

Only the first guest process runs inside Ready and draws without a round trip
for each Vulkan call. A shell in front of `ready-child` took that place: on an
RTX 2080 Ti the Rocket League menu at 2560 × 1440 fell to 6.4 FPS, with all its
frames from another process. With the order above the owner renders again, EAC
still reports 301 and the same menu reaches about 295 FPS with a 360 FPS cap.

On Apple M4 with 4 KiB pages, Rocket League Update 61 and the verified Epic
account, the prior direct Wine launch ended at EAC 208 / Launch Error 256.
The EAC initializer's `getppid()` returned 1 and `/proc/1/comm` failed with
`ENOENT`. Keeping a shell without renewing the family still returned 208,
because the family's reaper was the earlier Wine setup process. With both
changes, the initializer saw parent PID 2, read its `/proc/<pid>/comm`, and
the original bootstrapper logged 301, `Successfully initialized the Easy
Anti-Cheat module`, then returned 0. Wine loaded `RocketLeague.exe` and DXMT
initialized on Apple. The official EAC module bytes matched the successful
MetalSharp control. No external GPU was available for this trial.

A 301 does not show that the game has the module. With it in place Rocket
League still logged `EAC: bAntiCheatEnabled=(False)` on every start, on Apple
and on NVIDIA. Pieces of MetalSharp Wine 15.5, where the same game build logs
`True`, were exchanged with Ready's one at a time, then source file by source
file: the engine, guest root and graphics made no difference, and
`dlls/ntdll/unix/virtual.c` alone did. Wine 12's server gives each exe a random
base near the top of a 47-bit address space, above the end of the Linux
engine's. Wine took the exe mapped elsewhere for a failure and ran it again
through `start.exe`, in a second process, while the publisher's launcher had put
the module into the first. With patches/wine12-exe-base.patch the game stays in
the first process. Read the result in the game's own `Launch.log`:

    [EAC][Client] Init: registered
    EAC: bAntiCheatEnabled=(True)

This is local initialization. Admission to an online match is the publisher's
decision and was not tried.

## Each process opens the driver for itself

The engine is the Voile LKD and fexdarwin tree that MetalSharp Wine publishes (`source/lkd`, see `host` in source.json), with Ready's patches. A descendant of the first Linux process is a host `fork()` copy, in which NVIDIA's driver cannot run. At the guest's `execve` it starts again as `ReadyEngine --linux-title-again` in the same process, and the new program opens the driver on its first Vulkan call. See [Docs/SHARED_LKL.md](../../Docs/SHARED_LKL.md#wine-x86-64-ogni-processo-il-suo-driver) for the measurements. `READY_LINUX_PER_PROCESS=0` keeps a single drawing process. Wine ARM64 follows the same rule: its Windows processes are programs already, and a child opens the driver on its first Vulkan request.

Check what crosses an `execve` without a card. Build the static test, put it in place of Wine in a disposable copy of the app, and run the title host there:

```sh
zig cc -target x86_64-linux-musl -static -O1 Engine/LinuxWine/tests/exec_handoff.c -o handoff
```

It prints `HANDOFF ok …` per case and `HANDOFF passed=14 failed=0`, with the time of one start.

## Resident hardware handoff

Rebuild the Qt Vulkan module and provisioned resident engine from this revision following the [build guide](../../Docs/BUILD_READY_STACK.md). Run `./build.sh --resident-engine "$ENGINE" --linux-wine-runtime "$R"`. The ordinary build also accepts the runtime with `--engine`. Use a development build only. Check the component notices and corresponding source before any redistribution.

1. Launch the resident executable with `READY_DISPLAY_LIBRARY_LINUX_TRANSFER_TEST=1` and an attached external monitor. Check for `READY_DISPLAY_LIBRARY linux-transfer`, the selected vendor/device, `status=0 readback=52445931`, continuing flips and working library input. This opt-in synchronous test waits for a fence. Observe the log externally without terminating a live GPU owner.
2. With the same connector, run `test_resident.py` with `--guest-probes` and add `--mapping-lifetime --present`. Check the adapter, pixel readback, `linux-wsi` counts and the post-guest transfer. Repeat separately with `--d3d 11` and `--d3d 12` in place of the two flags. Each invocation must acquire and release OpenPCI once. Verify visible output and input on the monitor separately from the automated checks.
3. Use [the mixed sequence](#switch-between-wine-backends) for consecutive launches through the embedded Qt library. This test always renders offscreen. Verify the Ready PID, matching `linux-first-frame` generations, overlay, return to the library and resource cleanup. Use [controlled output retirement](#consecutive-resident-title-sessions) for the recovery check. This leaves physical hot unplug untested.
4. For a live store test, choose an owned Windows title with publisher-confirmed Linux EAC v1 support. Keep the original launcher and modules. Record the selected GPU, backend, store and launch option. Check that the selected profile and verified account remain bound to the same prefix through preflight, play, exit and save reconciliation. Keep credentials, authorization data and user files out of the report. Record online admission only after joining a protected session.

### Transfer and library regression test

The resident Qt event loop and AppKit share the main thread. An idle Quit request must let the Qt loop unwind before AppKit waits for termination. The signed debug launcher checks this with `--data-root` pointing to an empty private directory plus `--display-library --skip-permission-setup --exercise-resident-idle-quit`. Set `READY_DISPLAY_LIBRARY_SECONDS=15` and `READY_DISPLAY_LIBRARY_QUIT_WHEN_DONE=1` for this automated fixture. Run it in the background on an idle adapter. On the RTX 2080 Ti with no monitor attached, the in-app Quit completed with LKL halt 0, OpenPCI released 1 and display exit 0.

Use the provisioned ReadyEngine.app or the packaged resident Ready.app. The test catalog needs a private copy of a `library.pb` with at least two selectable cards. Run one command at a time in the background on an idle adapter. Supply `--vendor amd` or `--vendor nvidia` when selecting a GPU.

```sh
python3 Engine/LinuxWine/test_resident.py --app "$APP" --data-root "$CATALOG" --offscreen
python3 Engine/LinuxWine/test_resident.py --app "$APP" --data-root "$CATALOG" --connector "$CONNECTOR"
```

The script checks the PID, 4 KiB layout, a single OpenPCI acquisition, readback, navigation, subsequent rendering, clean LKL shutdown and release. The second command requires a connected monitor. The first sets `READY_DISPLAY_LIBRARY_LINUX_OFFSCREEN_TEST=1` only for `--resident-display-probe` with the transfer test enabled. It renders 120 Qt frames into device-local memory, using queue-idle synchronization for image reuse. The log distinguishes this mode with `offscreen=1`. It measures neither physical flips nor frame rate.

### Controllers

`ReadyInput` serves `/run/obelisk/input.sock` for the winebus of this Wine, see
[controllers](../../Docs/CONTROLLERS.md#wine-linux-x64). The test runs a Windows x64 program
in the standalone host with its own prefix, without a pad, GPU or IP network:

```sh
python3 Engine/LinuxWine/test_controllers.py --runtime "$R" --mingw "$LLVM_MINGW"
```

It checks the values, 2000 presses at 1 kHz, rumble, four pads, quick and real replugs,
the round trip, and Ready's service with simulated DualSense, DualShock 4 and Xbox pads.

### Signed guest in the resident owner

The optional build_resident.py step creates a second arm64 dylib using a temporary copy of the clean pinned sources. Keep its resident.json receipt alongside it. The standalone host keeps its original 16 KiB FEX configuration. The resident package verifies the source, overlay and output digests and signs the new library inside Contents/Frameworks. Keep the two development fixtures outside the bundle.

~~~sh
./build.sh --resident-engine "$ENGINE" --linux-wine-runtime "$R"
python3 Engine/LinuxWine/test_resident.py --app Build/Ready.app --data-root "$CATALOG" \
  --offscreen --guest-probes "$WORK/probes"
~~~

For a monitor, replace --offscreen with --connector and the connector name. Only use fixtures built from the reviewed local sources. The diagnostic uses a temporary prefix. The Linux address reservation can be tested without acquiring OpenPCI by setting READY_DISPLAY_LIBRARY_LINUX_LAYOUT_ONLY=1, READY_DISPLAY_LIBRARY_LINUX_TRANSFER_TEST=1 and READY_DISPLAY_LIBRARY_LINUX_GUEST_TEST to the fixture directory when invoking the resident display probe.

The CPU-only lifetime test signs a temporary minimal owner with the same development profile. It runs two independent sessions in A, B, A, B order, checks the guest contents of /tmp and /dev/shm, refuses a symbolic link, then checks the host umask, descriptor limit, signal action and process environment after every release.

~~~sh
python3 Engine/LinuxWine/test_owner.py --host "$R/host" --root "$ROOT" --wine "$R/wine" \
  --profile "$ENGINE/Contents/embedded.provisionprofile" --guest-probes "$WORK/probes"
~~~

The resident LKD overlay leaves the owner's file creation permissions and descriptor limit unchanged. Before entering Linux Wine, Ready sets its process soft descriptor limit to at most 65,536, bounded by the existing hard limit and Darwin's per-process ceiling. Higher inherited limits are preserved. No system defaults or hard limits change. A Launch Services app can inherit only 256 descriptors, even though a Linux task initially sees 1,024. The CPU test with `--guest-probes` starts one disposable owner at 256, checks repeated preparation and verifies 768 simultaneous regular file opens in both the guest and its forked and exec'd child. Each guest sees its own temporary storage under the private WSD directory or disposable test home. The host retains its own process family and does not export its service socket via environment variables. Forked Wine processes inherit the family. The standalone host keeps the original startup code.

`patches/fex-entry-points.patch` makes an invalidation drop every entry point that the macOS port maps, not only a unit's own entry and its return addresses. Without it the head of a loop stayed mapped after its DLL was unloaded, and a function of the next DLL at that address ran the old loop: with `rsaenh.dll` followed by `winevulkan.dll`, DXVK's first `vkCreateEvent` wrote past its event object, and the title ended before its first frame with status 0. `test_owner.py --guest-probes` runs `tests/reused_code.c` for this. The standalone 16 KiB host is built from the unpatched pinned tree and still has the defect.

#### The memory order of x86

x86 programs rely on an order of loads and stores that ARM does not promise. FEX keeps it with ordered instructions, which cost time in all code. Apple's processors can keep it themselves: `patches/fexdarwin-hardware-tso.patch` asks for that mode on every guest thread (`thread_set_x86_64_compat`, as Ready's own Wine does) and lets FEX use plain loads and stores. macOS allows it to a program signed with `com.apple.developer.cross-architecture-support`, which the provisioned Ready executable has. The log says `READY_LINUX_TSO hardware=1`. `READY_FEX_HARDWARE_TSO=0` keeps the ordered instructions, for a comparison.

macOS refuses the mode to a process after `fork`, until it runs a new program, and the threads of the child do not keep it either. So a forked child goes back to ordered instructions and forgets every translation made for the other mode before it runs guest code. An `exec` gives the mode back.

`test_owner.py --guest-probes` runs `tests/memory_order.c` with the mode and without it: a writer and a reader on two threads, with plain, vector and string moves, before a fork, in the child and after it. Neither way may find old data. On an M4, updating an object through a pointer takes 0.3 ns with the mode and 1.0 ns without. Built for the Mac itself (`clang -O2 tests/memory_order.c`), the program finds old data thousands of times: that is the check of the test.

Add `--check-pages` to build_resident.py to test the staged translator's page constants and adjacent-page accounting. The 4 KiB variant uses FEX's host page size for the translation cache checks, guarded ranges and diagnostics. LKD sizes its mincore result buffer for as many host pages as guest pages. The signed CPU test submits two full 256-page batches, checks the output boundaries and verifies ENOMEM after unmap.

The CPU service roles of the provisioned Ready executable use the same signed module and x64 Wine. The offline control test needs a versioned external SteamWineHost x86_64 component selector. It verifies the local runtime inventory and bundle signature, uses a disposable prefix and denies IP networking. No login, game, SDK or Valve module is run by the test.

~~~sh
python3 Engine/LinuxWine/test_steam_service.py --app Build/Ready.app --selection "$STEAM_COMPONENT_SELECTOR" --bin "$BIN"
~~~

With the debug LauncherCore products in BIN, the test first creates a private component selector for this exact application from the verified external libraries. It runs the packaged Python builder offline with macOS system Python and reopens the result using the production Swift binding loader. The installer and Swift reader must both reject a mismatched runtime pair. The temporary selector and worker are removed after the guardian and server have finished. The original external selection is read-only throughout.

The Python installer accepts the same ready-app-relative-v1 layout as LauncherCore. It checks the resident application structure, derivation kind, UI and canonical loader and wineserver locations before dependency retrieval. The normal on-demand installation still requires the original pinned provider files. Run Scripts/test_ready_runtime_document.py and Scripts/test_store_installation.py with both system and development Python to cover runtime paths and store digest compatibility.

For the experimental native Steam worker, build with the [Windows worker recipe](../../Docs/BUILD_READY_STACK.md#optional-native-steam-engine-on-apple-silicon). The checks below take no login data or provider SDK. The first runs the selected PE through both Wine implementations. The second runs the signed Linux service under the existing guardian with empty client and .NET directories. Use a short private path in `T`.

```sh
python3 -B Engine/LinuxWine/test_steam_cpp_worker.py --app "$APP" --work "$T"
python3 -B Engine/LinuxWine/test_steam_service.py --app "$APP" --work "$T" --native-worker
```

The C++ worker requires ReadySteam native mode, a Windows x64 title and explicit `READY_STEAM_WINE_HOST_CPP=1`. The signed owner and selector validate its architecture and digest. Omission retains the original .NET worker. Both implementations require genuine provider authorization for games.

On M4 the existing Seatbelt controls passed. ReadySteamHost ran under Windows .NET 10.0.15, observed the inherited lifetime pipe and its EOF and exercised its named-pipe transport. An SDK peer without pinned game images was rejected before launch. The fixed control input comes from the account-free mode in Windows/Ready.SteamHost/Program.cs. The online worker still needs its genuine grant and the original SDK delivered with the game.

The resident launcher prepares the Linux prefix under the session lease before requesting a fresh grant from the existing broker. The guardian supervises the Windows worker through the signed engine's CPU-only role. The SDK peer uses the same Wine, LKD family and prefix. The installed PE and SDK hashes are checked again. Only the authenticated lease can provide the live health and game-lifetime pipe endpoints through the private Steam entry point. The guest receives the validated Steam namespace and identifiers. The credential frame stays in the worker's private input channel. The game cannot initialize OpenPCI through the service. When the game ends, Ready retires its Linux guest before releasing the lifetime pipe and then waits for exact-prefix cleanup.

This integrates the launch and cleanup paths. The controls above do not establish that a Steam account authenticated, a particular publisher's SDK admitted a game, an Epic ownership token was consumed, a real save synchronized, or EAC admitted an online session.

With the optional guest probes the CPU test also checks independently launched 4 KiB clients. One starts Wine and creates a named Windows event and shared section. A joining bootstrap starts a child and returns immediately. The child updates the shared section after 6.2 seconds. A second bootstrap checks cancellation of a detached child. A final client opens both NT objects, checks the earlier writes, updates the shared data and signals the provider's event. Opening a missing provider fails. This test exercises no account or GPU.

A shared prefix alone was insufficient on M4. The participants also need a private Linux PID registry, shared Wine server path, futex and NT synchronization tables. Each participant reaps only its own Darwin children. The private family directory must be outside every guest bind. LKD passes its internal descriptor records and eventfd state through POSIX shared memory without a name. The service sandbox continues to deny named POSIX shared memory. Under it LKD uses unlinked files in the session temporary directory, and both kinds can be received.

The client of an existing Wine server waits on its own registered descendants using kqueue. The five-second drain limit applies after cancellation or during service cleanup. An active game can keep the graphics endpoint and store lifetime open after its launcher returns. A private stop word is inherited only across forks of that invocation. On a close request the owner relays cancellation to those guests. The provider and unrelated Ready children retain their own lifetimes.

The separate 16 KiB host uses a different lifetime boundary. ReadySessionHost creates a short owner-only Darwin temporary directory after it has checked the host and image pins. It keeps this directory outside the guest mounts, holds a descriptor until the supervised group exits, and removes only the directory with the matching identity. This also collects local socket files left behind by a child. Other backends keep their original temporary directory. Rebuild the supervisor with `sh Scripts/build_session_host.sh` before using `test_host.py`, or supply `--session-host` with the signed helper in `Contents/Resources/ReadySupport/Build`. The offline check covers a Unix socket, a nested directory, a symlink outside it and an independent native launch.

The resident LKD memory service also uses the private family directory, including across independent clients of a shared server. Its socket is scoped to the same owner-only directory as the notification socket. A child that exits without unlinking its socket is covered by the family cleanup. The signed test verifies the live provider endpoint, its survival across client cancellation and its disappearance on release. The title tests check for stray endpoints before deleting their temporary directories.

* The dedicated launch selects the Darwin allocator before re-exec. On M4 the nano zone mapped 512 MiB at 0x600000000000 and split Wine's high user range. The pinned Wine uses the native syscall range beginning at 0x700100000000. A truncated window reproduced exit 159 even in an independent CPU-only test. LKD reserves a continuous inaccessible range before Qt initializes the device. It checks the reservation before entering the guest. The address range is virtual. Wine, FEX and the task threads start after the first Qt frame.
* The module serializes launches, rebuilds the FEX context, checks guest memory through LKD and decodes Vulkan only in the owner PID. The Qt thread services the callback queue. The original transfer diagnostic is unavailable to forked processes. The owner joins guest threads and watchdogs, restores signal actions, waits for wineserver in the same family and prefix and reaps only registered children. Outstanding children block a new launch.
* The M4 and RTX 2080 Ti test passed with six device queries, six GPU fill/readbacks and an independent 0x52445932 readback after the guest. The run rendered 954 Qt frames offscreen including five after return. The driver reported zero connected outputs. The independent Apple M4 tests passed the 16 KiB MoltenVK callback and the separate-host DXMT D3D11 test with 120 presents and overlay resume.
* The fixed transfer ABI covers only the reviewed fixtures. Native engine faults, device removal during a guest, arbitrary executables, direct game rendering, store sessions and online EAC admission require independent validation. The x64-only Wine prefix can log a missing syswow64 rundll32 during initial setup.

### Win64 Vulkan draw and readback

Set VULKAN to the output of Engine/Vulkan from this checkout. The development build also needs glslangValidator and spirv-val. Rebuild the guest module and Qt module together when their interfaces change.

~~~sh
python3 Engine/LinuxWine/build_probes.py --mingw "$MINGW" --zig "$ZIG" \
  --output "$WORK/probes" --vulkan "$VULKAN"
python3 Engine/LinuxWine/test_resident.py --app Build/Ready.app --data-root "$CATALOG" \
  --offscreen --guest-probes "$WORK/probes" --vulkan
clang++ -std=c++17 -I "$VULKAN/include" Engine/LinuxWine/tests/vulkan_wire.cpp \
  Engine/LinuxWine/vulkan/ReadyLinuxVulkan.cpp -o "$WORK/wire" && "$WORK/wire"
~~~

The Win64 test loads Wine's own vulkan-1.dll. In this disposable guest only, the Linux dynamic linker finds the private libvulkan.so.1 in the read-only fixture directory. The generated stubs use the registry pinned in Engine/Vulkan. They send typed command IDs and guest addresses through FEX. LKD validates memory copies on the guest thread. The native decoder uses an object table, borrows the resident Vulkan instance, physical device, logical device and graphics queue, and schedules queue calls on the Qt owner. Guest destruction releases only guest resources. No second hardware acquisition occurs.

The test submits a real graphics pipeline and two shaders. It alternates red and green and checks the analytic coverage and background of every 64 by 64 frame after a fence. On M4 with RTX 2080 Ti, Win64 selected 10de:1e07 and checked 491,520 pixels across 120 frames with zero mismatches. The native counters recorded 120 draws, 120 submissions and 120 read mappings, two allocations and zero outstanding objects. The guest returned 39 and the owner read back 0x52445932 before completing five more Qt frames.

Add `--mapping-lifetime` to run a Linux ELF client first. Each of eight 2 MiB buffers copies a word from the beginning to the final four bytes on the GPU. The program waits for the fence and checks the word, including explicit coherent flush and invalidate cases. It alternates vkUnmapMemory with the implicit unmap performed by vkFreeMemory. Linux mincore verifies that both ends of each shadow are absent before process exit. On RTX 2080 Ti all eight passed, followed by the full Win64 draw, 128 combined submissions and maps, ten allocations, zero remaining objects and a successful owner readback.

This is a deliberately bounded Vulkan subset for trusted tests. Unsupported extension chains and unknown object IDs are rejected. Mapped memory uses staging copies at synchronization points. Persistent mappings with simultaneous writes and a complete general-purpose Vulkan implementation are outside the verified contract. The draw test measures rendering and readback separately from presentation. Keep the fixture library out of production prefixes and game directories.

### 32-bit Windows Vulkan mappings

In WoW64, Wine 12 rejects pointers above 4 GiB. An ordinary Linux
`mmap(NULL, ...)` for the shadow could therefore make both DXVK and
vkd3d-proton fail with `VK_ERROR_OUT_OF_HOST_MEMORY`. The Linux x86-64
Vulkan profile offers `VK_KHR_map_memory2` and `VK_EXT_map_memory_placed`
in the guest. The ICD still receives ordinary mappings and needs neither
extension. Rebuild the module that contains `ReadyLinuxVulkan.cpp` and
the guest `libvulkan.so.1` with its `vulkan.json` receipt together.

Wine supplies a committed, page-aligned Linux address for the whole
allocation and adds the requested offset itself. The guest library uses
that range as its shadow. The existing LKD checks, copies and eligibility
rules for sharing coherent system pages still apply. The guest never
supplies a native address. A reserve unmap keeps the Linux range inaccessible
for reuse or release by Wine. Range placement is disabled.

The [CPU test](tests/placed_memory.cpp) links the guest entry points to the
native decoder and a simulated ICD with no placement support. It checks
feature negotiation, a 32-bit guest address, reuse, release, denied copies
and invalid requests. Use the pinned Vulkan SDK from `Engine/Vulkan`.

~~~sh
python3 -B Engine/Wine/tests/test_wow64_vulkan.py --vulkan "$VULKAN"
~~~

### Win32 presentation on the resident device

Use the same probe build, with the signed host, Qt module and Linux guest module from the same revision.

~~~sh
python3 Engine/LinuxWine/test_resident.py --app Build/Ready.app --data-root "$CATALOG" \
  --offscreen --guest-probes "$WORK/probes" --present
~~~

The fixture registers the pinned Wine Obelisk window driver in a temporary prefix. The existing ReadyLinuxGameView accepts WSD clients from the resident executable and owns the focus endpoint. Wine maps the Win32 surface to its headless host interface. Ready implements the FIFO swapchain with device-local sampled images. Present waits on the render semaphores on the Qt queue and keeps the last image out of circulation until the next image has been composed. Qt imports the VkImage on that device. Pixel validation uses a separate readback buffer and does not feed the compositor.

On the RTX 2080 Ti the Win64 app created a two-image 640 by 360 swapchain. It presented 120 frames with 120 verified triangle draws. The fixture toggled the Qt overlay while rendering, resumed and returned to the library. The physical monitor remained disconnected. This test does not check physical scanout, user input latency or the transitions of a real title.

### Resident D3D11 through DXVK

Build the fixtures with --vulkan and use the resident app's bundled x64 DXVK libraries. The test copies them into the private guest home, without changing an installed game or a persistent Wine prefix.

~~~sh
python3 Engine/LinuxWine/test_resident.py --app Build/Ready.app --data-root "$CATALOG" \
  --offscreen --guest-probes "$WORK/probes" --d3d 11
~~~

The Linux Direct3D profile negotiates Vulkan 1.3 features before Qt adopts the device. It uses a graphics queue, plus one that only copies where a process opens the driver for itself ([below](#a-queue-for-copies)), and filters extension and feature queries to match the device setup. Its typed marshalling covers dynamic rendering, synchronization2, timeline semaphores, pipelines, descriptors, command buffers and WSI. The worker releases the object lock while waiting for a fence, a timeline value or an idle queue, so a second thread can submit that work.

On the RTX 2080 Ti, DXVK 3.1.1 used D3D feature level 11.0. DXGI returned 10de:1e07. The shader probe recorded 240 native draw calls, 364 submissions and 120 presents, an overlay round trip and zero outstanding Vulkan objects. DXVK reported unavailable external memory features and missing monitor metadata. The test does not prove complete Vulkan 1.3 conformance or compatibility with an arbitrary D3D workload.

### Descriptor heaps

Where each process opens the driver for itself, which is the default, the bridge
offers `VK_EXT_descriptor_heap` and `VK_KHR_shader_untyped_pointers` when the
driver has them. DXVK and vkd3d-proton then use the binding model they use in
Ready's own Wine, and their heaps stay on the card
([why this matters](../../Docs/OPENPCI.md)).

There, each device of a title is a native device of its own, on a native instance
that carries the names the title gave: the same as in Ready's own Wine. With
`READY_LINUX_PER_PROCESS=0` all devices of a title share one that Ready opened
itself, and the bridge does not offer the heaps. With them, that went wrong twice
on an RTX 2080 Ti:

- NVIDIA's driver goes by the engine name. For `vkd3d` a raw buffer descriptor
  takes as much room as a typed one, which vkd3d-proton needs to keep a heap at
  all. For any other name it takes less, and vkd3d-proton gives the heaps up
  without an error. Under the name `vkd3d`, though, DXVK's clamped samplers repeat
  the texture.
- The driver still wrote to the last heap of a device that the title had closed.
  With the next one, multisample work ended in a page fault of the card and a lost
  device.

The host opens the native instance when the title first asks something about the
card, and the device at `vkCreateDevice`. When the title closes its device, the
native one stays until the next device, or a question from an instance with other
names, takes its place, so a title that ends does not wait for it. On the card's
monitor the library shows from then until the new device presents, as with Ready's
own Wine. A title can have one device at a time. While it has one, the driver
answers questions about the card as that device's instance.

`tests/guest_devices.cpp` covers this without a GPU, and
`Scripts/test_game_port.py` the same on a simulated monitor. The log names the
engine on the `READY_LINUX_RENDERER` lines, and with `VKD3D_DEBUG=info`
vkd3d-proton says `VK_EXT_descriptor_heap enabled`.

The heaps are ordinary buffers of the guest. Copying a descriptor or using it
in a shader does not pass through the bridge, only writing one does:
`vkWriteResourceDescriptorsEXT` and `vkWriteSamplerDescriptorsEXT` write into
private storage, and exactly the bytes of each descriptor go to the guest,
which may keep data of its own right behind them. The driver never gets a guest
pointer. An image view with a YCbCr conversion is refused, because the driver
would write one descriptor per plane. Resource types that the bridge does not
decode are refused too. `tests/descriptor_heap.cpp` covers this without a GPU.

### A queue for copies

Direct3D on Vulkan copies all the time: textures that a level loads, buffers, and
the descriptors of each submission where the heap is on the card. With one queue
all of that stands in line in front of the drawing. Where the card has a family
that can do nothing but copy, the bridge offers it as a second family with one
queue, as the driver does in Ready's own Wine. DXVK and vkd3d-proton then use it by
themselves. The owner's thread submits to both queues, and a command buffer goes
only to the kind of queue that its pool was made for.

This needs a native device that belongs to the title, so like the descriptor heaps
it exists where each process opens the driver for itself. A card without such a
family (AMD, with Mesa's defaults) has one family, as before.
`READY_LINUX_COPY_QUEUE=0` in Ready's environment turns it off for a comparison,
and the `READY_LINUX_RENDERER` lines say `copies=own-queue` or `copies=same-queue`.
`tests/guest_devices.cpp` covers this without a GPU.

### Secondary command buffers and uploads

Native Vulkan games can record uploads in secondary command buffers on either
queue family. The decoder accepts `vkCmdExecuteCommands` on a recording primary
and checks each secondary's guest ID, level, family and recording state before
calling the driver. Different pools in the same family work together. Both
`vkQueueSubmit` and `vkQueueSubmit2` accept primaries only. They check that each
referenced secondary still has the same recording. Re-recording, resetting or
freeing a secondary or resetting or destroying its pool invalidates the old
reference. A successful submission consumes one-time recordings. A rejected
command is reported at the end of its own recording.

The decoder copies the inheritance record for each secondary. For render pass
continuation it translates the render pass and optional framebuffer IDs, or
copies the dynamic rendering inheritance record and its color formats. The
begin chain accepts a single-device mask. Other input extensions on these two
records are rejected. The guest still owns synchronization of pending work and
render pass compatibility. Staged coherent writes are copied before a host
`vkSetEvent` as well as before queue submission and `vkSignalSemaphore`.

Legacy `vkQueueSubmit` also accepts `VkTimelineSemaphoreSubmitInfo`. The decoder
copies both 64-bit value arrays and checks them against each submit's handle
lists. A list containing a timeline semaphore needs a value for every slot,
including binary slots. A binary-only list can omit the values.

The checks follow the command buffer rules in the
[pinned Vulkan-Headers v1.4.366 registry](../Vulkan/source.json). The message
layout and generated guest stubs are unchanged. Rebuild the native decoder in
the display module. Run the wire test above and this CPU test for both queues,
secondary copy replay, invalid references, reset and submission failure.

~~~sh
clang++ -std=c++17 -I "$VULKAN/include" Engine/LinuxWine/tests/guest_devices.cpp \
  Engine/LinuxWine/vulkan/ReadyLinuxVulkan.cpp -o "$WORK/guest-devices"
"$WORK/guest-devices"
READY_LINUX_VK_MODE=generic "$WORK/guest-devices"
~~~

#### Offline Wine upload tests on SwiftShader

Use the Wine 12 WoW64 build and resident module from the [local build](#reproduce-locally).
Set `R` to the runtime directory containing `rootfs`, `wine` and `host`. Supply a
local SwiftShader CPU ICD, the Apple development profile used by the
[4 KiB owner test](#signed-guest-in-the-resident-owner) and its signing identity.
Install GNU coreutils for `gtimeout`. Choose a short, writable `WORK` path with
room for two disposable prefixes.

~~~sh
python3 -B Engine/LinuxWine/test_vulkan_uploads.py \
  --runtime "$R" --work "$WORK" --vulkan "$VKSDK" --mingw "$MINGW" \
  --profile "$ENGINE/Contents/embedded.provisionprofile" \
  --software-driver "$SWIFTSHADER/libvk_swiftshader.dylib" --pressure
~~~

Use `--whole-maps` to compare against full coherent mirrors for private
transfer sources. By default the WoW64 child reads the exact copy ranges
through its existing memory service. See [native uploads](../../Docs/VULKAN_UPLOADS.md)
for the scope of the optimization and the meaning of the byte counters.

The test checks the Wine, FEX module and guest Vulkan library receipts. It
builds the [native upload probe](../Host/DirectVulkan/tests/vulkan-uploads.cpp)
and a separate [legacy timeline probe](tests/vulkan_timeline.cpp) for Windows
x64 and x86. The probes run through Wine's builtin `vulkan-1.dll`, the guest
ELF library and the native decoder in an offline sandbox. The owner gives
each process a separate object table. A WoW64 rendering child uses the
resident child channel and checked memory copies. The private-session
supervisor stays alive until `wineserver -w` returns. An x64 probe runs
directly and can also use shared mappings. The test checks the actual
renderer and rejects leftover endpoints for both paths.

Both programs must verify their readbacks and exit with no Vulkan failures
or outstanding objects. The timeline test replays a secondary copy three
times with mixed binary and 64-bit timeline semaphores. Omit `--pressure`
to skip the six extra 32 MiB sources and 64 submissions. The
[CPU adapter](../Host/DirectVulkan/tests/upload-icd.hpp) models separate
memory types and queues on one software device. These tests check data
and dispatch behavior. They cannot measure physical VRAM or PCIe performance.

### Direct3D on a software Vulkan driver

The same 4 KiB fixture can use Lavapipe to test the real DXVK and
vkd3d-proton DLLs on both Windows architectures. The driver must report
a CPU, Mesa llvmpipe, Vulkan 1.3 or newer and `dualSrcBlend`. DXVK requires
that feature. The SwiftShader build used for the native tests lacks it.
The fixture uses the driver's real features, heap types and queues. It
offers WSI for DXGI initialization and fails if a test presents an image.
These results cover the WoW64 mappings and the ordinary Direct3D paths.
Measuring the discrete-card VRAM path still requires a physical GPU.

The example uses Apple Clang, LLVM 19, Meson, Ninja, Bison, Flex and the
[Mesa 26.3.1 source pin](../RADV/source.json) from a completed Ready build.
Build a separate CPU driver outside the application. Only the test loads it.
Set `ENGINE_WORK` to the engine build work directory and `CPU` to a new
scratch directory. Use the same short `WORK`, `R`, `ENGINE`, `VKSDK` and
`MINGW` paths as in the previous test.

~~~sh
export LLVM_CONFIG="$(brew --prefix llvm@19)/bin/llvm-config"
export PATH="$(dirname "$LLVM_CONFIG"):$(brew --prefix bison)/bin:$(brew --prefix flex)/bin:$PATH"
export PYTHONPATH="$ENGINE_WORK/radv/python"
CC=/usr/bin/clang CXX=/usr/bin/clang++ OBJC=/usr/bin/clang \
  meson setup "$CPU/build" "$ENGINE_WORK/radv/mesa" --wrap-mode=nofallback \
    --buildtype=release -Doptimization=1 -Dplatforms= -Dgallium-drivers= \
    -Dvulkan-drivers=swrast -Dgles1=disabled -Dgles2=disabled -Dopengl=false \
    -Dgbm=disabled -Dglx=disabled -Degl=disabled -Dllvm=enabled -Dshared-llvm=enabled \
    -Dshader-cache=disabled -Dlibunwind=disabled -Dzstd=disabled \
    -Dauto_features=disabled -Dcpp_rtti=true
LVP=src/gallium/targets/lavapipe/libvulkan_lvp.dylib
ninja -C "$CPU/build" -j2 "$LVP"
python3 -B Engine/LinuxWine/test_vulkan_uploads.py \
  --runtime "$R" --work "$WORK" --vulkan "$VKSDK" --mingw "$MINGW" \
  --profile "$ENGINE/Contents/embedded.provisionprofile" \
  --software-driver "$CPU/build/$LVP" --pressure \
  --windows "$APP/Contents/Resources/Engine/windows" \
  --vkd3d-tree "$ENGINE_WORK/windows/vkd3d-proton-v3.2"
~~~

The full run checks six cases per architecture. D3D8 and D3D9 compare
256 tiles each. D3D11 exercises the D3D10 wrapper and 2,049 buffer
generations. `--pressure` adds a second D3D11 run keeping 48 buffers
alive. D3D12 checks a 12 MiB readback over 157 submissions. Supplying
`--vkd3d-tree` adds the range, texture and shader readback test using the
pinned shader headers. Each process must finish with zero decoder errors
and no outstanding objects. All copies stay inside disposable directories.

### Shaders in parts, and off the lock

A driver takes tens of milliseconds for a pipeline that it has not seen before, and
DXVK learns only with the draw which vertex shader, fragment shader and output format
go together. Without `VK_EXT_graphics_pipeline_library` it has to make the whole
pipeline there and then, in the middle of a picture: a stop at the first explosion of
a kind. With it, DXVK makes each shader's part when the game creates the shader, on
its own threads, and only links the parts at the draw.

The bridge offers that extension, with `VK_KHR_pipeline_library`, where each process
opens the driver for itself and the driver has both. Ready's own Wine talks to the
driver directly and always had them. A library names only its own part and leaves the
pointers of the others undefined, so the bridge reads no more than the parts that
`VkGraphicsPipelineLibraryCreateInfoEXT` announces. `READY_LINUX_PIPELINE_LIBRARIES=0` in
Ready's environment turns it off for a comparison. If one game draws wrongly with it, a file
`dxvk.conf` with the line `dxvk.enableGraphicsPipelineLibrary = False` in the directory that
the game starts in does the same for that game.

`vkCreateGraphicsPipelines` and `vkCreateComputePipelines` also no longer hold the
bridge's lock while the driver works, so other threads of the game keep drawing and
presenting. The objects that a pipeline is made of count its makers. Destroying one of
them, or the device, waits for that count.

`tests/pipeline_build.cpp` covers both without a GPU. With a software driver as its
argument it also draws the same triangle from four linked parts and from one whole
pipeline, and compares the pictures byte for byte.

### Resident D3D12 through vkd3d-proton

~~~sh
python3 Engine/LinuxWine/test_resident.py --app Build/Ready.app --data-root "$CATALOG" \
  --offscreen --guest-probes "$WORK/probes" --d3d 12
~~~

The D3D12 probe uses the bundled x64 DXGI and vkd3d-proton DLLs. It creates a direct command queue, a two-buffer swapchain, a root signature, graphics pipeline, render target views and a fence. Each frame transitions a buffer, clears it, draws, presents, signals a new fence value and checks completion. DXGI and D3D12 can each open their own guest instance while Ready keeps its single native instance and queue. The WSI implements the surface-capabilities-2 queries used by vkd3d-proton.

RTX 2080 Ti, vkd3d-proton 3.2 and DXVK 3.1.1 completed 120 draws, 120 presents and 482 native submissions. The overlay opened and closed during presentation, both instances were released and the post-guest transfer succeeded. The driver reported no connected monitor.

The two Direct3D probes compile matching HLSL shaders with Wine. They sample the magenta triangle and its alternating black and blue background on frames 0, 59 and 119. A stale background on the second D3D12 sample exposed a persistent mapping bug. The staging fallback tracks the last synchronized contents and transfers changes in each direction so an unrelated submission cannot overwrite newer GPU output. The 16 MiB mapping used by the D3D12 probe still incurs comparison and storage costs.

The threaded regression sequence also exits Linux with thirteen live pthreads before the next image. The resident runner blocks its wakeup signal during thread creation and retirement to keep pending LKD wakeups out of Ready's own signal handlers.

### Game installations on another volume

A Linux guest sees the verified installation through a read-only bind. Wine can report a nested volume such as `Z:\game\` for a file on a different device from the guest root. Resolving that directory through `QueryDosDeviceW` can fail with `ERROR_FILE_NOT_FOUND` even after opening the executable. That also breaks the NT form of `GetFinalPathNameByHandleW`. See the pinned [Wine volume lookup](https://github.com/Zagrios/voile-wine/blob/d532071ce42d17229c8ec09b9d71616c98bac6d5/dlls/kernelbase/volume.c#L836) and [final handle name](https://github.com/Zagrios/voile-wine/blob/d532071ce42d17229c8ec09b9d71616c98bac6d5/dlls/kernelbase/file.c#L1946-L2005).

Ready compares the installation and guest-root device numbers. A cross-volume installation gets a DOS drive in the private Linux prefix. The link targets the actual guest mount, /game in the resident or /mnt/ready-game in the standalone host. Ready reuses the same letter, prefers R when available and preserves existing mappings and raw devices. A fresh prefix receives the usual C and Z links before Wine starts, following [Wine's prefix initialization](https://github.com/Zagrios/voile-wine/blob/d532071ce42d17229c8ec09b9d71616c98bac6d5/dlls/ntdll/unix/server.c#L1501-L1509).

Both Linux entry points pass the verified executable's absolute Unix
guest path to Wine and set WINEARCH=win64, consistent with the Linux
invocation observed in [MetalSharp Wine 15.5](https://github.com/metalsharp/MetalSharp-Wine/releases/tag/v15.5).
Wine resolves the DOS name from its drive mappings. The installation
lease, working directory and original publisher arguments are unchanged.

The resident checks the optional letter and exact link target under the home lock, both before Wine setup and before entering the title. The installation lease still validates the original host path and launcher digest. This changes neither the game files nor their write permissions. Original store arguments and the Unix working directory are preserved.

Run `swift test --filter LinuxWineGameDriveTests` and compile `Engine/Host/DisplayLibrary/tests/linux_game_drive.cpp` with C++17 for the private-directory and link checks. For an end-to-end check, put the `test_titles.py` work directory on another writable volume than the signed app, use `--auto-child --child 11 --child 12`, and look for `READY_WIN64_CHILD volume-path=verified`. This is a local Windows fixture that compares its NT file path with its process image name, then starts its own renderer relative to that image. No store account is required.

### Unicode paths in the Linux guest

The guest starts with a small explicit environment. Without a locale, Debian glibc selects the C character set and [Wine 11.0](https://github.com/Zagrios/voile-wine/blob/d532071ce42d17229c8ec09b9d71616c98bac6d5/dlls/ntdll/unix/env.c#L280-L314) can choose an ASCII code page for Unix filenames. Pass `LC_CTYPE=C.UTF-8` from the resident owner, the Linux store service and the standalone frontend. This choice applies only to the Linux guest and leaves the other locale categories alone. The stock root provides `C.utf8`.

On Apple M4, a local Win64 parent could launch `Tools And Helpers\Sample a.exe` but received error 2 for `Tools And Helpers\Sample α.exe`. The two files were copies of the same offline test program. This occurred both on the same APFS volume and on another HFS+ volume, for the 4 KiB owner and 16 KiB guest host. With the UTF-8 character type, the four runs passed image path queries before resuming the child and after its ready signal, as well as an independent WoW64 helper launch. No protected application was involved. These checks do not attribute an unrelated launcher status to a particular Windows call.

To reproduce the regression checks, build the probes with `--wow64` and run `test_owner.py --guest-probes` as above. For managed x64 code the `test_mono.py` check also runs a copy renamed on the host. A slow external disk can use `--work "$WORK" --timeout 180` for that check. The timeout is per test invocation and does not change application launch timing.

### Vulkan on the Apple GPU

Without an external GPU the resident Vulkan profile draws on the Mac's own, through
[KosmicKrisp](../KosmicKrisp/README.md). It is the default there. DXMT remains as the other choice for Direct3D 10
and 11, see [Renderers](../../Docs/RENDERERS.md). The guest side is the same as on a card: Wine Vulkan, DXVK,
vkd3d-proton and the Ready bridge.

- Ready's process opens the device. Each finished picture is copied once, on the GPU, into the window's next
  Metal drawable ([ReadyLinuxMacPicture.inc](../Host/DisplayLibrary/ReadyLinuxMacPicture.inc)).
- The Apple GPU shares its memory with the CPU. Uploads that a card gets through a staging copy are written in place.
- `READY_APPLE_VULKAN=1` with `READY_WINE_GPU=0` selects the route. With an external GPU nothing of it is loaded.

### Graphics selection across Wine loaders

Each Linux prefix belongs to one set of libraries. `prefix-vulkan` uses the
resident DXVK and vkd3d-proton, on an external GPU and [on the Apple GPU](#vulkan-on-the-apple-gpu).
`prefix` uses the packaged DXMT pair. When a game changes renderer, the first
start in the other prefix copies the Windows user folders over. A store launcher can start a new Wine loader
without its original override environment. In that case the pinned
[Wine load-order implementation](https://github.com/Zagrios/voile-wine/blob/d532071ce42d17229c8ec09b9d71616c98bac6d5/dlls/ntdll/unix/loadorder.c)
consults the prefix registry. A local Win64 fixture reproduced Wine's
builtin DLLs loading even with the native files present in System32.
The former native-only environment also made the same imports fail
with error 126 in a Win32 helper using Wine's SysWOW64 directory.

Ready stages a small [Win64 prefix utility](prefix_graphics.c) at
/opt/wine/share/ready/graphics.exe in the read-only Wine tree. It runs
during regular prefix setup in place of the Graphics registry command.
It sets the obelisk driver as before and adds only missing per-user
graphics preferences using Wine's registry APIs. The application still
receives an explicit [native then builtin load order](https://manpages.debian.org/trixie/wine/wine.1.en.html).
The Steam client selection remains native-only. Neither the store command
nor the verified application entry is replaced. No Windows application
folder is written by the utility. Darwin Wine has its own setup.

The Vulkan prefix gets DXVK (D3D8, D3D9, D3D10Core, D3D11 and DXGI)
and vkd3d-proton (D3D12 and D3D12Core) from the engine's Windows build.
System32 uses x64. With `--wow64`, SysWOW64 uses x32. An existing
`.ready-graphics` ledger keeps its original x64 keys and records new
32-bit keys separately. The installer checks both directories before
changing either and refuses to replace unknown customizations or follow
symlinks. DXMT prefixes keep its 64-bit pair and builtin 32-bit DLLs.

Rebuild with the build_wine.py command above and use a clean resident
engine when packaging. Wine's build receipt and the signed runtime receipt
record the tool version, source SHA-256 and executable SHA-256. An older
runtime without the tool retains its driver-only setup. A declared tool
that fails validation is an error. To revert use the previous signed app.
New per-prefix preferences persist across app versions. Back up a private
prefix with Wine closed before testing if an exact rollback is required.

Run the following on an Apple Silicon test Mac with a private short WORK path.

~~~sh
python3 -B Engine/LinuxWine/test_prefix_graphics.py --app "$APP" --mingw "$MINGW" --work "$WORK"
~~~

The test uses the signed Linux guest host and temporary prefixes. It
checks the PE images loaded by both architectures with and without the
launcher environment, then verifies a custom entry survives a second
setup. It opens no graphics device or store connection. These checks cover
DLL selection only. An official protected launch needs independent evidence.

### Consecutive resident title sessions

The optional package checks the 4 KiB host and ELF library receipts. The application locates the private Linux libvulkan.so.1 under ReadySupport/LinuxWine/vulkan and binds it read-only at /opt/ready-vulkan. The resident service takes one launch at a time through ready_resident_linux_start_v1. Store arguments stay in memory and any Epic ownership file lives in the private WSD directory. The UI accepts frame and exit events only for the current launch generation. Close first requests a normal window close. Only the matching Linux guest can receive the delayed cancellation request.

Each Ready profile and store title has a private LinuxWineX64V1 home. The Vulkan worker locks that home and uses prefix-vulkan. The Apple route uses prefix. The resident code installs the bundled DXVK and vkd3d-proton libraries only in the Vulkan prefix, refusing to replace unknown customizations. Game files stay read-only. The worker retires Wine and LKD and checks that every guest mapping has returned to the inaccessible placeholder before another title can enter. The original Darwin Wine graphics pipeline is independent of this module.

When a Linux presentation error requests shutdown before the first frame, Ready keeps the original message and appends the nonzero supervisor exit status when it arrives. A user cancellation keeps its own message. For a local diagnosis, compare `stopOrigin`, `linuxFirstFrame`, `linuxCloseRequested`, and `exitStatus` in the private `session-result.json`. An exit observed during shutdown can be a consequence of the close request. A successful store session and a successful HTTP transfer alone establish neither a rendered frame nor admission to a protected session. Reproduce the ordering offline with `swift test --filter ReadyLinuxLaunchFailureTests`.

~~~sh
python3 Engine/LinuxWine/test_titles.py --app Build/Ready.app --bin "$BIN" \
  --guest-probes "$WORK/probes" --data-root "$CATALOG" --vendor nvidia
~~~

Add `--recovery` to insert a third Win64 program between D3D11 and D3D12. It checks all 491,520 pixels, waits for its last submission and returns 42 with live Vulkan resources. The owner must reclaim them and restore Qt before the next game. This passed on RTX 2080 Ti with 360 presentations and one acquisition. A separate earlier launch failed with Vulkan initialization error -3 before Wine. The harness now retains phase, module and relocation diagnostics for future startup failures. The recovery test does not simulate or prove physical hot unplug.

Use `--retire-surface --child 12 --detach` for a controlled output loss. The offline fixture retires the Qt surface after the middle guest's own exit, while that guest still has live graphics objects. The owner must report ENODEV for that generation, release the last texture without drawing on the failed target, rebuild the output, repeat the transfer and only then launch D3D12. On the RTX 2080 Ti the two transfers both returned 0x52445931 in one OpenPCI acquisition and the three programs completed 360 presentations.

For a running title, Ready requests guest shutdown and keeps servicing queued work until all guest callbacks have ended. Long host waits on guest fences and timeline semaphores release the object lock and use driver timeouts of at most 100 ms so they can observe session cancellation or a lost child. Only driver completion permits a readback. A surface loss can reuse the hardware owner. Device failure ends the affected display session. This cannot bound a driver stuck inside a native call such as device idle. A physical cable or box removal during an active title needs its own hardware test.

Add `--child 11 --child 12` to use ordinary CreateProcessW from a separate Win64 launcher for each renderer. LKD implements process creation with a Darwin fork. A child cannot use copied Vulkan handles. For a title launch only, each calling thread can send the same typed Vulkan messages over a private inherited channel. Ready checks the kernel peer PID, UID and live LKD family membership before assigning a process-local object table. Guest reads, writes and string checks still execute on the originating guest thread. The original Ready process owns all driver objects, the hardware and presentation. No GPU endpoint is granted to store workers or Wine setup.

The CPU probe checks two children, four threads each, invalid addresses and multi-block memory transfers. The RTX test observed a rendering child and a separate query-only client per session. Both rendering children drew, checked the samples and completed 120 presentations in one owner. The harness requires zero remaining objects and zero command failures, and accepts a query-only client only when it has zero draws, submissions and presents. Process tables and worker records now grow on demand. The first 64 simultaneous streams can use the inherited snapshot area. Further workers use checked stream copies. This pool size only affects the optimization. Admission still requires a live family member and available system resources.

Run `clang++ -std=c++17 -fno-exceptions Engine/LinuxWine/tests/dynamic_workers.cpp -o /tmp/ready-workers && /tmp/ready-workers` on macOS to exercise 72 concurrent transport threads with synthetic memory callbacks. This test covers descriptor admission and snapshot overflow without an LKD guest or GPU.

By default the launcher waits for its child. Add `--detach` to close the handles and exit immediately after CreateProcessW. On the RTX 2080 Ti both detached renderers completed all 120 presentations each in the original owner. The median/p90 intervals were 2.478/2.971 ms for D3D11 and 9.395/10.017 ms for D3D12. This private Wine prefix and the shared-server CPU test exercise separate paths.

The child path uses a demand-paged shared area with one 512 KiB read slot per thread. LKD validates the source and copies it into the slot. The native decoder uses it only until the next read. No game gets a pointer to driver memory. With `--child 11 --child 12 --trace-vulkan` on M4 and RTX 2080 Ti, median/p90 intervals fell from 14.089/15.311 to 2.450/2.992 ms in D3D11 and from 69.415/69.971 to 9.407/9.975 ms in D3D12. These are offscreen composition intervals. The 4 MiB DXVK and 16 MiB vkd3d-proton maps were still read in full at each upload synchronization point in this measurement.

Add `--stream` to that command for a changing workload. D3D11 updates a 2×2 texture each frame and samples it through an SRV and point sampler. D3D12 maps an upload buffer once, writes float constants and binds a root CBV at four successive offsets, moving to a previously untouched part of the allocation every 30 frames. The shader must produce 120 distinct colors per API. The tests read and check the center and corner on every frame, including after the last offset change.

On M4 and RTX 2080 Ti, the original whole-map synchronization completed all 480 pixel checks. D3D11 opened 4 and 64 MiB maps, made 481 submissions and recorded 30.812/31.237 ms median/p90 intervals. D3D12 opened 16 and 2 MiB maps, made 482 submissions and recorded 10.497/11.346 ms. Checked snapshot bytes totaled 34,296,823,808 and 9,078,571,008 respectively. These counters measure host memory copied into the private child bridge. They cannot establish PCIe or Thunderbolt bandwidth.

The resident LKD overlay can protect cold 512 KiB blocks of the private Linux staging map. It requires a page-aligned anonymous read/write VMA, no sharing, no translation watch and no executable permission. This optimization never changes Vulkan driver memory. The decoder observes one upload and protects clean blocks before another complete comparison. The first guest or checked LKD write restores that block and makes it permanently subject to ordinary comparisons. Each subsequent skip requires the same ticket, range, eligible VMA and actual read-only host protection. A map change, unsupported layout, failed check, unavailable module function or exhausted ticket table falls back to copying. GPU readbacks still compare against the baseline. The table covers at most 64 spans of 32 MiB per Linux process.

The signed CPU test exercises stores from multiple guest threads including the last byte of a 32 MiB span, LKD copies, invalid addresses, shared and read-only exclusions, changing protections, discard and unmap in the original guest and two children. With the same streaming probes the RTX owner checked all 480 pixels again. D3D11 copied 643,301,376 snapshot bytes and measured 11.110/12.811 ms median/p90. D3D12 copied 917,504,000 bytes and measured 6.780/7.208 ms. Neither the per-frame readbacks nor the initial checked copies were disabled.

The offline test compiles the Swift profile and feeds its plans directly into the resident service with a private WSD view. Use --plans-only to validate the plans without opening a GPU. The test checks rejection of an incorrect image hash and a locked home, two independent executable images and prefixes, D3D11 and D3D12 samples, first-frame and exit generations and a single OpenPCI acquisition. On the RTX 2080 Ti the two titles each presented 120 frames to Qt in one PID. This covers the service boundary. It does not exercise a store login, a library click, a protected game, a physical flip or online admission.

### AppKit and embedded Qt regression

~~~sh
python3 Engine/LinuxWine/test_titles.py --app Build/Ready.app --bin "$BIN" \
  --guest-probes "$WORK/probes" --data-root "$CATALOG" --vendor nvidia \
  --embedded --child 12 --detach
~~~

The embedded variant uses the same temporary signed debug UI technique as the Apple test. It starts with an empty private library, selects the requested adapter and runs the actual AppKit window, input endpoint and embedded Qt loop in the 4 KiB process. The host monitor can show a black Ready input window. The external GPU renders offscreen. Only the debug client accepts the fixture request file. It requires the synthetic fixture identity and fixed arguments. IP networking stays disabled.

Both window tests require the frontend and runtime to resolve inside the signed development app. Neither sets a project path override. With `--embedded --child 11 --child 12 --detach` both launchers exited before the renderers, which completed 240 presentations and two menu transitions in the original Qt owner. D3D11 received the centered click and key events in the child. Both generations released the input socket, returned the same window and left no Vulkan objects.

The test uses the application's window preparation, title start, first-frame, menu, resume, exit and window cleanup functions. The embedded loop must render at least five more library frames before each next launch. Only the Qt confirmation can mark the input-only view as presented. The D3D11 program sleeps 12 ms after each Present to allow input, so its intervals are unsuitable for performance comparisons.

On M4 and RTX 2080 Ti the two rejected launches left the same window and no stale view. The D3D11 and detached D3D12 programs presented 120 frames each. Qt composed three and four frames under the menu respectively. D3D11 received both transitions of a key and a mouse button at (320, 180) after resume. The same window returned to the library each time. This bypasses catalog selection and the store workflow for an offline graphics test. Keep those checks separate from user-owned title admission.

The test surface records 119 intervals between 120 completed Qt presentations using the Darwin monotonic clock. For the M4 and RTX 2080 Ti, one consecutive run of the 640×360 fixtures gave these results with the overlay closed. The D3D11 drawing fixture has no sleep. The D3D12 fixture waits on a fence every frame. These intervals include translation, synchronization, readbacks and composition. They exclude startup, the first frame and any physical scanout. They cannot predict game frame rate.

| API | Total for 119 intervals | Median | p90 | Longest |
| --- | ---: | ---: | ---: | ---: |
| D3D11 | 166.069 ms | 1.318 ms | 1.815 ms | 2.732 ms |
| D3D12 | 860.216 ms | 7.092 ms | 7.716 ms | 14.391 ms |

vkd3d-proton can destroy and recreate the swapchain immediately after frame zero. Ready retires the guest IDs and keeps the last image and its allocation until a replacement has finished composition or the logical device is released. The tests require exactly one return to the library per title, after the last measured frame. The D3D12 overlay probe also passed across this transition. A busy output image defers composition without resubmitting the guest's wait semaphores.

### Coherent readback coverage

Ready accumulates the enclosing range of possible GPU writes over the whole allocation lifetime, including aliases and commands that can be submitted again. Known buffer transfers and supported single-layer color copies have bounded destinations. Bindings to images, unknown layouts and unsupported footprints select full comparisons. Buffer translation assumes writes unless the command is known to read only. For example, [uniform buffer descriptors](https://docs.vulkan.org/spec/latest/chapters/descriptors.html#descriptors-uniformbuffer) supply shader inputs. Storage buffer descriptors keep the full buffer range.

The [Khronos addressing model](https://github.khronos.org/SPIRV-Registry/extensions/KHR/SPV_KHR_physical_storage_buffer.html) distinguishes the hybrid memory model from the physical pointer storage class. The pinned [DXBC compiler](https://github.com/doitsujin/dxbc-spirv/blob/bf14419e5fa7eacb817b7b632f03cb61d61bbad7/spirv/spirv_builder.cpp) can declare the model for shaders that have no physical pointer types. When recording a pipeline bind, any possible physical pointer operand, unrecognized model or inconclusive check selects the full readback path for that guest. A coincidental literal can also select it. This check affects copy coverage only. No shader code or acceptance decision is changed.

The same M4 and RTX 2080 Ti streaming test passed all 480 changing pixel checks with both optimizations. This table uses `--stream --child 11 --child 12 --trace-vulkan` with the overlay closed. Time is the interval between consecutive offscreen Qt completions. The last two columns cover the host comparisons during coherent readback synchronization. Initial map copies, explicit invalidation and guest uploads are separate.

| API | Median | p90 | Longest | Full-map bytes | Compared bytes |
| --- | ---: | ---: | ---: | ---: | ---: |
| D3D11 | 2.518 ms | 3.146 ms | 10.291 ms | 26,096,959,488 | 2,928 |
| D3D12 | 2.744 ms | 3.271 ms | 7.868 ms | 11,022,630,912 | 301,344 |

With the same dynamic workload launched directly in the owner, use `--stream --trace-vulkan`. The release test bundle completed the two programs in one signed 4 KiB process. D3D11 measured 1.135/1.471 ms median/p90, and D3D12 measured 1.295/2.643 ms. The two auxiliary processes queried the adapter only, with zero submissions and zero draws. One OpenPCI acquisition served both titles. The driver reported zero connected outputs.

The small compared counts reflect the two specific pixel samples per frame. Larger copies, storage access and physical pointers can expand the bounds to the full map. Separately, `--mapping-lifetime --present` checked writes to the final four bytes, eight unmaps, 491,520 triangle pixels, 120 Qt presentations and a final 0x52445932 readback.

### Darwin compatibility

Run the CPU check in the background with an empty private work directory and space for a disposable Windows prefix. Wine can briefly show its initial configuration window. The fixture denies IP networking, disables external GPU acquisition and exercises the ordinary Darwin Wine loader in the same signed bundle that contains the optional Linux module.

~~~sh
python3 Engine/LinuxWine/test_darwin.py --app Build/Ready.app --mingw "$MINGW" --work "$TEMP"
~~~

The ARM64 and x64 programs each check argument boundaries, Windows events, 4 KiB pages and writes across three pages. The x64 launch must emit the FEX trace. The test waits for wineserver between launches. This is a CPU compatibility check. External display scanout needs a separate test.

### Consecutive Linux titles

~~~sh
python3 Engine/LinuxWine/test_titles.py --app Build/Ready.app --bin "$BIN" \
  --guest-probes "$WORK/probes" --data-root "$CATALOG" --vendor nvidia --embedded
~~~

The fixture starts the debug AppKit client and runs a Linux DXVK window, then a Linux vkd3d-proton program, on one GPU owner. The owner must close both clients, release the high reservation and relinquish OpenPCI exactly once.

The embedded display retains an inaccessible guest address window between launches, while macOS can allocate its long-lived high mappings. The window is capped at 113 TiB of virtual address space. Current and maximum protection must both be none before reuse or release. A previous implementation gave up the entire range after each Linux launch. The next Linux program could then fail with ENOMEM.

Add `--child 11 --child 12 --detach` to check two bootstraps that exit before their renderers. In the signed RTX test the two child processes issued 240 and 120 native draws respectively, each presented 120 frames and each finished with zero outstanding objects and zero command failures. No LKD service sockets remained in the test directory.

## Automatic in-process Wine rendering child

Ready can place **one Windows rendering child** in the existing Linux address window of the Darwin GPU owner. The original store entry runs unchanged in a separate Linux guest process created by LKD fork. Its Windows child still comes from Wine CreateProcess and the real wineserver. Windows parent and child IDs remain distinct. The Linux process executing the renderer occupies the original guest slot, so the Linux parent/child tree differs from the Windows tree. Other processes retain the previous transport. No second Wine instance shares the global FEX base or overwrites the owner's mappings.

The guest protocol is an independent implementation against the pinned LGPL-2.1-or-later Wine fork. See [process.c, send_to_cx_loader and spawn_process](https://github.com/Zagrios/voile-wine/blob/d532071ce42d17229c8ec09b9d71616c98bac6d5/dlls/ntdll/unix/process.c#L296-L521), [loader.c](https://github.com/Zagrios/voile-wine/blob/d532071ce42d17229c8ec09b9d71616c98bac6d5/dlls/ntdll/unix/loader.c#L732-L777) and [server.c](https://github.com/Zagrios/voile-wine/blob/d532071ce42d17229c8ec09b9d71616c98bac6d5/dlls/ntdll/unix/server.c#L1747-L1764). No upstream Wine code or game assets are copied. The optional helper creates a volatile UseAltLoader rule in a private wineserver and refuses existing rules. A one-shot Linux socket in the private guest tmp directory accepts Wine's original command, environment, standard streams and server connection. The guest then execs the bundled Wine loader in the same slot. The original store entry and authorization stay mandatory. No alternate command is synthesized. The handshake uses IPC once at startup. The rendering child's Vulkan calls subsequently take the owner's direct FEX thunk path.

Ready selects this route automatically on the resident Linux x64 Vulkan backend, independent of GPU vendor and monitor or Mac return. The launcher, working directory and installation root are the only search bases. After locking the verified installation and private home, Ready reads the publisher's `EasyAntiCheat/Settings.json` or `EasyAntiCheat_EOS/Settings.json` (up to 64 KiB). The relative `executable` must resolve to one distinct regular x86-64 PE inside that installation. Parent traversal, symbolic links, ambiguous targets and invalid binaries cannot select a child. Only the validated basename filters Wine's one-shot request. Ready never starts the named file itself. Without a usable selector the original image stays in the owner and any forked clients use IPC. A launcher that draws directly already uses the owner's Vulkan path. Apple DXMT and Darwin Wine keep their existing routes.

A private server uses the volatile rule described above. An existing rule or unavailable listener keeps the normal launch path. A joined Steam family uses helper version 2 with `--shared` and makes no registry changes to the provider. The pinned Wine interface consumes its alternate-loader socket on the first request. If that request is for another program, Wine handles it normally and the launcher is never run twice. Unsupported launch sequences, pre-existing filters and programs requiring a different per-request Unix working directory can therefore retain IPC. No metadata test proves service compatibility or online admission.

With a matching runtime, check `READY_LINUX_ROUTE child=auto`, then `READY_WINE_SLOT child=accepted`, the owner and renderer PIDs in the frame trace, and the final `READY_LINUX_DIRECT` and child counters. The selection line records intent only. Set `READY_DISPLAY_LIBRARY_LINUX_RESIDENT_CHILD=0` to keep the original launcher in the owner, or use a validated sibling basename for a diagnostic override. Unset the variable to restore automatic selection.

The normal Vulkan build with `--mingw` produces both helpers. To rebuild just those helpers or test the handoff offline, use the same pinned tools. Repackage with the updated runtime, Qt resident module and presenter before the signed test.

~~~sh
python3 Engine/LinuxWine/build_child.py --zig "$ZIG" --mingw "$MINGW" --output "$R/host"
python3 Engine/LinuxWine/test_render_child.py --runtime "$R" --mingw "$MINGW" --work "$WORK"
python3 Engine/LinuxWine/test_titles.py --app "$APP" --bin "$BIN" --guest-probes "$WORK/probes" \
  --data-root "$CATALOG" --vendor nvidia --child 11 --child 12 --auto-child
~~~

For an A/B comparison, set READY_DISPLAY_LIBRARY_LINUX_FRAME_TRACE=1 for both runs. Use `READY_DISPLAY_LIBRARY_LINUX_RESIDENT_CHILD=0` for the IPC control and leave that variable unset for the automatic run. Keep graphics settings, scene and monitor mode unchanged. Use separate private stderr files and one launch per file. Run `python3 Engine/LinuxWine/compare_child.py ipc.log direct.log`. The default measurement counts successful guest frame presentations in the 60 seconds starting 20 seconds after the first frame. It checks display mode, sequence continuity and the rendering route. These are owner-side completions, not physical scanout timestamps. Tracing is disabled by default.

### Default route verification on M4 and RTX 2080 Ti, 2026-12-14

The signed resident app used the installed Epic launcher for Rocket League and the saved Linux x64 profile on DP-2. The menu used 3840 × 2160 at 119.880 Hz with VSync off and a 360 FPS cap. No environment override selected a renderer, GPU, connector, mode, mapping, queue, scanout or worker. The frame trace, HUD verification and KMS flight counters were enabled. The overlay opened after the measurement and closed before the ordinary timed exit request.

The first accepted frame was time zero. With `measure(Path(log), True, 20, 60)`, presentations in [20, 80) seconds used one renderer PID equal to the owner. For 1% low, take 1000 divided by the mean in ms of the slowest 216 of the 21,585 adjacent frame intervals. The separate KMS completion ring uses the same time window. A pending flip can cross either boundary.

| Counter | Events | Per second | 1% low | Median ms | P95 ms | P99 ms | Maximum ms |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Accepted game frames | 21,586 | 359.77 | 268.62 | 2.788 | 2.983 | 3.189 | 9.113 |
| Completed KMS flips | 21,587 | 359.78 | 278.37 | 2.787 | 3.008 | 3.115 | 9.335 |

The driver accepted Immediate. The display refreshed at 119.880 Hz. The KMS histogram recorded 2.53 ms median and 2.61 ms P90 from presenter entry to commit completion, including the input fence. Physical scanout and input latency are outside this interval. The whole session recorded four shared mappings totaling 196 MiB, zero staged mappings, 32,001 of 32,001 worker commits completed and zero bridge command failures. The HUD used the inline atlas. Direct KMS resumed after the overlay. The title still required the guest cancellation fallback after its windows closed (status 137, 928 Vulkan objects before owner cleanup). Ready returned to the library, shut down LKL and reported `openpci_released=1`. The app exited successfully. This was one menu measurement. It establishes neither an A/B speedup nor online admission.

The offline `--auto-child --child 11 --child 12 --stream --shared-memory` run on the same board verified 120 changing frames per API, one GPU acquisition and one release. Both children ran in the owner with zero outstanding objects or failures. A separate `--child 11 --stream` control provided no child metadata. Its D3D11 renderer completed 120 frames via IPC with 68 MiB staged. The D3D12 original image completed 120 frames in the owner with 18 MiB shared and zero staged bytes. Both runs verified pixel values and rejected an incorrect store digest and a busy home. The CPU DRM fixture exercises the same default selection on AMD and NVIDIA. Only the NVIDIA board was attached for this hardware check.

### Build 16 observations on Apple M1 and RTX 2080 Ti

On 2026-12-13 the signed resident fixture completed two D3D11 and two D3D12 runs on the RTX with one rendering child per launch. Each submitted 120 frames via the direct table with zero reported failures or outstanding objects at shutdown. The second pair exercised streaming updates and a bootstrap that exited immediately. Wrong launcher hashes and busy homes were rejected. A separate disposable prefix with a pre-existing loader filter was left unchanged.

Rocket League from Epic was launched through Ready four times on the same display at 3840 × 2160, 119.993 Hz. No match was entered. The original verified store launcher and game files were unchanged. The two direct runs used the opt-in filter for `RocketLeague.exe`. Each interval starts 20 seconds after the first presentation and lasts 60 seconds. Frame time percentiles use only adjacent frames inside that interval.

| Run | Vulkan route | Frames | FPS | Median ms | P95 ms | Maximum ms |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| 1 | Child IPC | 152 | 2.53 | 544.27 | 600.61 | 648.37 |
| 2 | Direct | 803 | 13.38 | 73.52 | 90.03 | 150.82 |
| 3 | Direct | 308 | 5.13 | 189.83 | 326.54 | 4814.77 |
| 4 | Child IPC | 465 | 7.75 | 118.86 | 174.21 | 270.15 |

The two intervals per route averaged 5.14 FPS via IPC and 9.26 FPS direct. Results overlap. The direct runs reported all game presentations on the Ready PID and zero on separate Wine processes. Both routes still logged descriptor pool exhaustion. The first direct session ended after the measurement when a slow display operation triggered an unavailable event during diagnostic sampling. The next direct session continued until closed from the overlay. Both direct sessions reported guest status 137 and successful release. Closing IPC runs returned -16 and -89, with one busy Linux release. All four Ready processes reported OpenPCI release on quit. These build 16 figures predate the current defaults.

## Shared mappings and direct KMS

Shared mappings, direct KMS and asynchronous acquisition are enabled by default where supported. Set any of the three switches below to `0` to disable that feature independently. Rebuild the 4 KiB module, resident Qt display module and ReadyVulkanPresent from the same revision. The LKD patch applies after the lifetime patch at the pinned Voile-LKD revision. The Linux Vulkan wire format is unchanged.

* `READY_DISPLAY_LIBRARY_LINUX_ALIAS=1` permits a second virtual mapping of the driver's CPU-visible system pages in the original LKD address space. The host supplies the driver pointer. The guest only supplies its private anonymous read/write range. Only whole, page-aligned, coherent allocations outside device-local memory qualify. LKD prevents replacement, protection changes and remapping during the lease. At release, private pages replace the alias before the driver unmaps. Aliases do not survive into forked clients or a subsequent guest. Partial ranges, BAR memory, ordinary forked renderers and unsupported mappings keep staging and synchronization. This does not enable or resize BAR1.
* `READY_DISPLAY_LIBRARY_LINUX_KMS=1` requests a dedicated set of game framebuffers from the library's existing KMS presenter. DXVK or vkd3d-proton renders into those images directly. With synchronous scheduling, WSI passes the exact acquired image index and waits for completion. Unavailable KMS functions, offscreen runs and incompatible sizes or formats retain the Qt route. The overlay samples the game with explicit layout transitions, then direct flips resume. A failed flip is reported as an output error. A replaced chain stays alive until the next successful frame or session teardown.
* With KMS enabled, `READY_DISPLAY_LIBRARY_LINUX_KMS_ASYNC=1` uses the native presenter for acquisition as well as submission on chains with at least three images. It requires the release-image export in ReadyVulkanPresent. Older presenters and double buffering keep the synchronous path. The presenter excludes pending and visible images. The first flip of each chain and the first after the overlay still wait for completion. Subsequent presents settle the preceding flip, submit with the render fence and return, allowing the guest to work on a third image. The queue stays on the resident owner. Qt finishes sampling before releasing the overlay image. Auto on the Linux KMS game chain uses four images, DXVK/vkd3d latency queue 1, an in-flight limit of 3 and asynchronous scheduling. Explicit fields take precedence. One frame in flight disables deferred acquisition. Per-title VSync and driver support determine whether Immediate is available.

Verify `READY_LINUX_MEMORY shared=` and `READY_LINUX_KMS completed=` separately. The initial Qt library KMS swapchain alone is insufficient evidence of game scanout. The extra setup for these tests uses no game binaries in the source tree.

~~~sh
python3 Engine/LinuxWine/test_titles.py --app "$APP" --bin "$BIN" --guest-probes "$WORK/probes" \
  --data-root "$CATALOG" --vendor nvidia --child 11 --child 12 --auto-child --stream --shared-memory
~~~

This test checks 120 changing frames per graphics API, the direct renderer PID, host mappings, retirement and pixel values. It is offscreen. Checking direct KMS requires a monitor attached to the GPU. Quit Ready and wait for release before any physical disconnection.

For the automatic asynchronous route, check `READY_LINUX_KMS registered=4` with `async=1`, then `completed=1` at handoff and `submitted=` during steady presentation. A successful `READY_LINUX_FRAME` then timestamps the accepted submission. One flip at most may be pending. Use the same scene and refresh for both runs and compare sustained throughput. These intervals cannot establish input latency or the physical scanout time. The resident launcher holds a user-initiated activity for the external Wine Linux session because the game output is outside WindowServer.

### Optional VSync for Wine Linux on an external monitor (build 20)

In Opzioni del gioco → Grafica, select Wine Linux x64 and an external or automatic GPU. Toggle VSync and save. The choice takes effect on the next launch and follows the profile, store, game, variant and verified launcher digest. The default is on. The Apple and Wine Darwin routes keep their own presentation policies. This option does not change the game's FPS cap.

With VSync off, the resident owner probes `DRM_CAP_ATOMIC_ASYNC_PAGE_FLIP` before offering Vulkan IMMEDIATE in addition to FIFO. The request enables KMS for this title when available. Ready requests a zero DXGI sync interval for DXVK, while a guest choosing FIFO stays synchronized. Only consecutive direct flips on the same game swapchain may use `DRM_MODE_PAGE_FLIP_ASYNC`. The first image, library and overlay remain synchronized. Immediate presentation can tear. If the driver rejects this mode, the presenter resubmits the same framebuffer and render fence using the regular path, disables immediate submission for this swapchain and logs the fallback. Other display errors are propagated.

Check `READY_LINUX_KMS vsync=off immediate=accepted` for driver acceptance. A capability report alone does not establish that the driver accepted a specific format or that scanout was immediate. Linux permits the first accepted async update to synchronize. The backend uses a blocking atomic ioctl for immediate flips, with an input fence and unchanged ACTIVE property. This keeps the previous image protected until completion without setting a new CRTC output fence pointer. The independent build 19 option controls overlap on the regular presentation path.

Ready uses the [Linux 7.3.8 DRM UAPI](https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/include/uapi/drm/drm_mode.h?h=v7.3.8) and [atomic property rules](https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/drivers/gpu/drm/drm_atomic_uapi.c?h=v7.3.8) from the pinned kernel. See also [Vulkan present modes](https://docs.vulkan.org/refpages/latest/refpages/source/VkPresentModeKHR.html). Run the CPU wire test above with and without `--immediate`. Compile the standalone presenter test with the same headers.

~~~sh
clang++ -std=c++17 -isystem "$VULKAN/include" Engine/Host/DirectVulkan/tests/kms-immediate.cpp -o "$WORK/kms-immediate"
"$WORK/kms-immediate"
~~~

### Build 17 observations on Apple M1 and RTX 2080 Ti

On 2026-12-14, the signed 4 KiB process passed the D3D11 and D3D12 streaming tests. The two titles mapped 68 MiB and 18 MiB respectively via the shared path, with no staging, 120 successful presents each, zero outstanding objects and no Vulkan failures. CPU tests also cover refusal, implicit free, BAR exclusion, noncoherent memory and partial mappings.

Rocket League (Epic) ran via the original launcher and the resident rendering child on DP-2 at 3840 × 2160 and 119.993 Hz. All four runs used the same build and the same menu. Counted guest presentations over [20 s, 80 s) relative to first frame. The KMS path waits for the completed flip. The Qt path records completed rendering and an accepted display submission. Neither is an independent panel measurement.

| Run order | Host memory | Presentation | Frames | FPS | Median ms | P95 ms | Max ms |
| --- | --- | --- | ---: | ---: | ---: | ---: | ---: |
| 1 | Shared | KMS | 3593 | 59.88 | 16.67 | 16.72 | 97.65 |
| 2 | Shared | Qt | 3720 | 62.00 | 16.14 | 16.85 | 33.19 |
| 3 | Staged | KMS | 780 | 13.00 | 75.01 | 83.40 | 183.45 |
| 4 | Staged | Qt | 815 | 13.58 | 73.13 | 86.16 | 111.13 |

A separate attempt with shared memory and Qt timed out before its first frame and was excluded. The next fresh start produced run 2. Each completed launch recorded three coherent system mappings totaling 132 MiB, all shared or all staged as selected. The combined run registered three game framebuffers. After the measured interval it switched to Qt for the overlay and back to KMS, with 6643 direct flips and 1177 sampled frames across the full session. Vulkan descriptor-pool exhaustion still appeared in the logs. The overlay close path ended the Linux guest with status 137 and release 0. Ready returned to the library and released OpenPCI on quit. This single run per configuration measures the menu only, without online play or verification on other GPUs.

### Diagnosing launch and shutdown in build 18

[DXVK 3.1.1 at b1a1c99](https://github.com/doitsujin/dxvk/blob/b1a1c99ab52b687cf950d62c88bc2fa316b41663/src/dxvk/dxvk_descriptor_pool.cpp#L43-L65) requests another pool when an allocation fails. The bridge preserves the Vulkan result and clears every failed output handle as specified by [vkAllocateDescriptorSets](https://docs.vulkan.org/refpages/latest/refpages/source/vkAllocateDescriptorSets.html). The diagnostic counts a recovery only when the next descriptor allocation on the same dispatch thread succeeds with the same single layout in a different pool. This is a correlation heuristic. Unmatched exhaustion and fragmentation remain failures. Device errors are counted independently.

Two Rocket League menu launches on the same RTX 2080 Ti owner with shared mapping and KMS recorded 1875/1875 and 552/552 matched retries. The first run recorded 3600 owner presentations in the standard 60-second interval. Neither launch reproduced the earlier first-frame timeout. The retry regression test covers a detached detail page after an admission failure.

For resident output, check the WSD close request, delivery, window retirement and the generation-checked stop separately. In both runs the window disappeared but the guest still required cancellation even with a temporary 12-second grace period (status 137, release 0). The default remains five seconds. Release 0 describes cleanup and does not imply a graceful game exit. A guest without a window may still be saving. Never release its prefix or graphics resources on window disappearance alone.

## What a game was waiting for

A stop of 20 to 300 ms leaves no trace in an average. With
`READY_STALL_LOG=/private/folder/prefix` in the host's environment, each process of a
session writes `prefix.<pid>.txt`. The process that shows the pictures watches their
times. If the next one is late, after a run of regular ones, it wakes the others
through a shared page, and all of them note what their threads are doing until the next
picture: the Linux system call or Vulkan command each one is in and since when, its
native and Windows call stacks, the CPU it used, the file whose memory it waits for, and
for every wait that ended, which thread ended it and how late the wait returned.

What is late depends on the game. A stop is written if it lasts at least 17 ms and at least
two and a half times as long as the game's pictures usually take: 17 ms for one of 150
pictures a second or more, 42 ms for one of 60. The first look comes at 70 % of that. A game
that needs more than 28 ms for each picture has no stops. Of short ones in a row, as when a
game becomes slow, four are written, and after them only those of 40 ms or more. A process
writes at most 64 MiB.

The other programs of Ready appear with their CPU time. With the Steam version of
a game that goes for the store's own Wine processes too, `wineserver` included: they start before
the measurement. The guest sees neither the variable nor the files, and without the
variable there are no threads, no files and one branch per system call.

Ready sets it by itself for as long as it measures a game's frame times, and puts the files
beside that measurement ([performance overlay](../../Docs/PERFORMANCE_OVERLAY.md)). To read
them:

~~~sh
python3 Engine/LinuxWine/stall_report.py "$MEASUREMENT"            # or --above 40
~~~

`test_stall_log.py` makes stops with a known cause, a wait for another thread, once long and
once of 22 ms, work in the game itself, a slow Vulkan command, a file read from the disk
through its mapping, and a plain sleep soon after another stop, and checks that the report
names each. Of ten short stops in a row it must write four, and in a game of 80 pictures a
second none for a picture that is only 14 ms late. Before that, a process that shows pictures ends in the middle
of a stop, and the next one takes over.

### How late a sleep may end

Wine and the games give many of their threads a low priority. Ready used to pass that
on to macOS as a latency tier as well, and XNU then ended their timers up to 75 ms late:
17 sleeps of 1 ms took 65 to 85 ms. On Linux a low priority only says who runs first. The
tier is now the most exact one for all of them (19 ms for the same sleeps), and priority and
throughput tier are as before. This is `host_sched_apply` in
patches/lkd-resident.patch.

### What the processes share stays in memory

A pipe or an event that one process sends to another travels as a small record, and so does
each new thread of Wine. The records were files without a name. To make one, and to close
the last descriptor on it, macOS writes to the catalog of the volume, and waits when that
disk is busy. In a match of 2026-12-27 a new thread waited 1813 ms so, and `wineserver`
468 and 234 ms. The tables of the synchronization objects, of the futexes and of the
processes are mapped files too, because the processes find them by name. macOS writes their
pages out, and a store to such a page waits for that: 393 ms once, for the game, its driver
and `wineserver` together.

[lkd-shared-memory.patch](patches/lkd-shared-memory.patch) makes the records in POSIX shared
memory and locks the tables in memory, 13 MB for a whole session. A program whose sandbox has
no such memory, as the store's own, still makes files, and can use the records it gets. With
four programs writing to the same disk (409 MB/s), the longest of each over 34 s:

| | On the disk | In memory |
| --- | --- | --- |
| Make, use and close a record | 347 to 1175 ms | 0.1 ms |
| Write to a table | 206 ms | 0.1 ms |

### File names on a slow disk

Many games look for files that do not exist, on the thread that draws. Linux answers such
a repeated question from memory. macOS reads the catalog of the volume, and game data pushes
those pages out. In a match of Rocket League on a USB hard disk (2026-12-25), 58 of 77 stops
were such questions, 60 to 140 ms each.

[lkd-folder-names.patch](patches/lkd-folder-names.patch) keeps the names of a folder in memory
once its disk has proved slow. The folder's own times are read at each question, and the
names count only while those are the times of the listing and at least two seconds old, so a new, renamed
or deleted file is seen by the next question. Only a missing name and a listing are answered this way,
and only between ASCII names. A thread of low priority asks for the files of a
folder in use once a minute, so that macOS keeps their data. Quick disks are asked as before.

The test is `test_fs_names` in LKD's own tests. `LKD_TEST_NAMES_DIR=/Volumes/Disk/folder`
selects the volume. HFS+, with its whole seconds, is the hard case. How long the questions
take on a cold hard disk with a game was not measured yet.

### The log can be a file too

In the same match the picture stopped for 613 ms and then 308 ms. The thread that gives
pictures to the monitor was writing one line of its log, `READY_PORT slow=…`, to a disk that did
not answer. `ReadyPortPresent.cpp` now hands these lines to a thread that only writes. The
loader of the Linux drivers no longer writes a line for each aligned allocation: a driver makes
thousands of them while it compiles a shader. `port-present` checks the first with a log that
stops for 400 ms: the picture was handed over after 404 ms before, after 0.1 ms now.

## Measuring the resident Vulkan bridge

The Linux x86-64 ELF driver still uses the 288-byte v2 message. The signed
module runs the pinned Linux FEX and LKD overlay from source.json. The ARM64EC
translator under Engine/FEX serves the separate Darwin backend. These changes
keep the thunk ID, checked guest copies, per-process object tables, queue owner
and IPC fallback unchanged.

Set `READY_LINUX_VK_MODE=generic` to disable the new fast paths. The other
values are `cache` for lazy per-State device and instance lookup, `scratch`
for an aligned 2 KiB argument buffer per dispatch, `both` for the preceding
two, and `fast` (default) to also dispatch scalar Draw and DrawIndexed before
constructing the argument decoder. Failed lookups are never cached. Copies
beyond the inline capacity keep stable independent blocks under the original
64 MiB decoder budget. Even concurrent waits which unlock the object table
keep separate buffers. Every path checks command buffer identity and type.

For separate diagnostic runs set `READY_LINUX_VK_PROFILE=1` or pass
`--profile-vulkan` to test_titles.py. This emits per-command totals only on
session teardown. Times are wall-clock nanoseconds summed across invocations.
Elapsed includes initial mutex acquisition, checked argument reads and writes,
handle translation, resolution and native driver calls. Contention counts
failed initial try-locks. Driver time includes native fence waits. Owner wait
is the synchronous queue round trip less time spent inside the owner callback.
Owner work includes driver calls and display work, so it overlaps driver time.
Do not add those two counters. Copies count attempted explicit argument
transfers, excluding translated strings and mapped-memory synchronization.
Heap blocks count argument spill allocations. The separate READY_LINUX_MEMORY
line records shared and staged maps. These CPU counters cannot measure GPU
execution or physical refresh. Disable profiling, VK_TRACE and overlay for
timings. Logging and fine-grained clocks have measurable cost.

~~~sh
P=Engine/LinuxWine
clang++ -O2 -std=c++17 -I "$VKSDK/include" "$P/tests/vulkan_wire.cpp" \
  "$P/vulkan/ReadyLinuxVulkan.cpp" -o "$WORK/wire"
"$WORK/wire"
"$WORK/wire" --immediate
for mode in generic cache scratch both fast
do
  READY_LINUX_VK_MODE="$mode" READY_WIRE_BENCH=1 "$WORK/wire"
done
python3 "$P/test_thunk_time.py" --root "$ROOT" --wine "$R/wine" --host "$R/host" \
  --profile "$ENGINE/Contents/embedded.provisionprofile" --zig "$ZIG"
python3 "$P/test_compare_direct.py"
python3 "$P/compare_direct.py" A1.log B1.log A2.log B2.log A3.log B3.log
~~~

For a source baseline compile the same test file against the original
ReadyLinuxVulkan.cpp with the same compiler and flags. The CPU fixture
uses 128 command buffers, a million calls per operation and checked native
stand-ins. The signed thunk timer uses seven 250,000-call batches after
20,000 warmups with a real translated ELF and no GPU. Its time includes
guest packing, checked LKD reads and writes, callback and loop overhead.
Neither test predicts commercial game frame rates.

The last command checks a series of alternating direct sessions with
`measure(path, True, 20, 60)` on each log. Use one stderr log per process.
Keep the same scene, quality and hardware. Use separate series for each mode.
Add `--immediate` only when testing VSync off. Add `--nvml` only for separate
runs with READY_NVML_SAMPLE_MS=2000. Confirm the configured value in the launch
environment and check observed sample gaps in the report. 1% low is 1000 divided
by the mean of the slowest ceil(N/100) frame intervals in milliseconds.
P95 and P99 use nearest rank. Asynchronous samples count accepted presentations.
The periodic submitted counter does not count completed physical flips.

Use `python3 Engine/LinuxWine/profile_report.py diagnostic.log` for JSON
totals by command, class and whole log. This includes all clients and
initialization work. Keep each diagnostic run separate from the timing series.
The direct comparison reports per-process mapping summaries and guest status
separately. For example, status 137 with release 0 indicates an abnormal
guest exit even though host cleanup succeeded. A missing teardown, a frame
count mismatch or an overlay left open during warmup invalidates the run.

For private, offline troubleshooting only, add
`--guest-dumps "$WORK/new-dump-directory"` to a test_titles.py
`--resident-child` run. The directory must be new and on a filesystem
that enforces permissions. If 60 seconds elapse between child acceptance and
the first frame, the fixture requests one FEX snapshot via the pinned host's
dump-request mechanism. The fixture never signals the owner or cancels
the guest. This requires opting in at launch. Keep the directory private and
out of commits. Inspect guest futex addresses and wait sites locally.
Run `python3 Engine/LinuxWine/test_first_frame.py` without a GPU to check
the timer lifecycle.

### Launching an installed title on the resident display

The existing `--launch-installed-game <library-id>` option can also wait for
the automatic resident display. Pass the Ready catalog ID from the active
profile. Once fullscreen and the output mode are ready, the launcher resolves
the installed variant through its usual play path, including any store and
cloud prompts. The selection is consumed once. It does not choose a different
backend, bypass a login or install a missing game. Avoid combining a targeted
launch with simulated library navigation.

For supervised offline menu measurements, opt into a normal session close with
`READY_DISPLAY_LIBRARY_LINUX_BENCH_SECONDS=95` alongside
`READY_DISPLAY_LIBRARY_LINUX_FRAME_TRACE=1` and the explicit installed launch.
The 80–3600 second deadline starts at the first Linux presentation. Adding
`READY_DISPLAY_LIBRARY_LINUX_BENCH_OVERLAY=1` requests the menu at the deadline,
resumes after four seconds and requests close ten seconds after the deadline.
Keep this outside the measured interval. These actions check the original
launch generation. A second manual title cannot inherit them. The application
remains at the library after guest cleanup. Quit it normally and check
`openpci_released=1` before the next trial.

### Timing and overlapping immediate flips

Set `READY_LINUX_KMS_TIMING=1` for one separate immediate-mode diagnostic
without the worker. After the first accepted immediate flip, collect seconds
20 through 80 on that swapchain. The presenter alternates pairs of ordinary
blocking atomic commits and split measurements in ABBA order. In the split
case the owner polls the exported render sync file before passing the same
descriptor to the same ioctl. This adds an extra poll, scheduling and clock
reads. Compare the blocking and split totals before interpreting either
component. The fence interval is remaining work when presentation starts.
It cannot measure the full GPU frame. The commit interval includes LKL,
the driver and scheduling. It does not measure optical display latency.
The diagnostic emits aggregate microseconds on swapchain retirement, with
10 µs histogram bins, lower edges for quantiles and the last bin starting
at 40,950 µs. Errors and unsuccessful pre-waits are excluded and counted.

Automatic Linux KMS scheduling overlaps one blocking immediate commit
with subsequent rendering where the driver allows it. This requires the Linux display owner,
direct scanout, VSync off and real driver acceptance. Keep
`READY_DISPLAY_LIBRARY_LINUX_KMS_ASYNC=1` for a deferred present. The first
handoff and first successful immediate commit stay synchronous. A dedicated
worker borrows a framebuffer ID and an exported input fence. It never submits
Vulkan commands, registers images or calls Qt. The owner alone claims images,
updates visibility and closes descriptors. It drains the previous result
before the next present or framebuffer destruction. With three images the
third can be acquired while the old and pending images remain protected.
A busy or unsupported commit falls back only after rejection. A hard error
is propagated as surface loss. Worker creation failure leaves the synchronous
path intact. A worker and split timings should be tested separately.

Verify `READY_LINUX_KMS pipeline queued=... completed=...` at teardown. These
are whole-session worker commits. Handoffs, sampled overlay frames and the
first synchronous flip are excluded. Frame trace timestamps still represent
accepted presentations. An extra in-flight flip can affect latency. Set
`READY_LINUX_KMS_PIPELINE=0` to compare synchronous immediate commits.
Unset it to restore automatic scheduling. No wire format, guest API or kernel changes
are required. The CPU test in Engine/Host/DirectVulkan/tests/kms-immediate.cpp
checks acquisition during a stalled commit, finite waits, ownership, failure
propagation and fallback with and without the switch.

Use `READY_LINUX_KMS_TIMING=flight` in separate runs with
`READY_LINUX_KMS_PIPELINE=0` and `READY_LINUX_KMS_PIPELINE=1`. This leaves the input fence attached during
the blocking commit. The interval starts inside ready_kms_swapchain_present
under the presenter lock, before draining the previous flip and exporting
the new fence. It ends on the thread that returns from the successful
immediate commit, before waking the owner. The two components are time
before entering the commit and time inside it, including any render wait.
Report total quantiles directly. The measurement excludes input sampling,
simulation, guest recording, the preceding queue handoff, monitor scanning
and pixel response. Do not equate it with input-to-photon latency.

#### M4 and RTX 2080 Ti menu measurements, December 2026

One M4 16 GB with a Thunderbolt 40 Gb/s enclosure, PCIe Gen3 ×4 under
load and NVIDIA 620.85.02 was tested on a direct DP link at 3840×2160
119.993 Hz. Rocket League Epic, original launcher, main menu map, 100%
render scale, 360 FPS cap, VSync off with the immediate commit accepted,
resident renderer and shared mappings. No online match was attempted.
Each clean interval starts 20 seconds after the first presentation and
lasts 60 seconds. Each pair began with the optimized variant, with a
fresh process and OpenPCI release between sessions. No NVML or per-command
profiling in these intervals.

| Route | FPS in the three intervals | Mean FPS | Median of three 1% lows | Median P50 / P95 / P99 (ms) |
|---|---|---:|---:|---|
| Original dispatcher (e168650, same targeted launch controls) | 126.88, 137.60, 133.10 | 132.53 | 98.27 | 7.51 / 7.95 / 8.88 |
| Optimized dispatcher (88ccc51) | 145.65, 149.40, 151.17 | 148.74 | 125.61 | 6.67 / 7.40 / 7.74 |
| Worker off, same experimental bundle | 150.80, 146.83, 152.15 | 149.93 | 120.68 | 6.74 / 7.16 / 7.79 |
| Worker on, same experimental bundle | 226.53, 228.75, 218.68 | 224.66 | 207.51 | 4.42 / 4.53 / 4.57 |

The first pair of dispatchers also differed in launcher UI revision and
bundle storage. Startup I/O and other host tasks were not controlled.
A separate controller fixture ran during some launches. The early 1% lows
were especially variable. The second comparison only toggled the worker.
In separate NVML runs with the sampler set to 2000 ms, median GPU activity
rose from 66% with the optimized dispatcher to 99% with the worker.
The worker run used 259.65 W median and 2596 MiB VRAM, reaching 75 °C.
One further diagnostic pair measured KMS present-to-completion P50/P90
of 4.17/4.31 ms synchronous and 6.98/7.12 ms with the worker. The
throughput improvement has a latency cost at this boundary. Keep the
worker off for the original synchronous path. Neither test measures
complete input latency. The display refresh remains unchanged.

The overlay returned to direct KMS. Guest shutdown still required the
existing cancellation deadline (status 137, release 0). An earlier
immediate-mode launch timed out before the first frame and was excluded.
The signed GPU owner released OpenPCI after every game process. These
observations are limited to this menu and hardware.

### Resident Mac return

In **Impostazioni → Motori**, select the Ready library screen and the
game screen independently. Reopen Ready to apply screen and transport
choices. Automatic on both retains the usual external monitor selection.
With one selector set to the Mac and the other automatic, both use the Mac.
An explicit monitor selection takes precedence for that screen. With the
library on the Mac and games on the eGPU monitor, the resident output waits
for a launch before requesting the first mode. Use the existing display
settings to pick the physical connector and mode. The per-game GPU choice is
separate. Apple rendering retains its own graphics backend.

The Mac return selector supports PyroWave and an uncompressed framebuffer
for the resident Vulkan owner. The Linux owner still passes
the original protected image, arguments and store session to the Linux
guest. It binds a CAMetalLayer on the native side by launch generation.
The layer and host handles never enter the guest message. With both
screens on the Mac, the eGPU monitor is not used for scanout.

* PyroWave negotiates codec features during device creation. The codec alone
  treats BAR memory as inaccessible to the CPU. Bitrate, chroma and packet
  budgets follow the same preferences as Darwin.
* Framebuffer copies pixels through coherent system memory to Metal, including
  an RGBA to BGRA reorder when needed. This uses more bandwidth and skips the
  codec. Neither Mac route uses KMS flips.

### Vulkan presentation controls

Impostazioni → Motori → Presentazione Vulkan saves independent choices for
Monitor della GPU, Mac · PyroWave and Mac · Framebuffer. Editing a target
does not switch the video route. The resident owner reads the selected
output profile at startup. Restart Ready to apply it. Automatico restores
the previous policy. Existing VSync and diagnostic choices are respected
when the corresponding field is automatic. Explicit launch environment
values override saved fields for that launch only.

| Preset | Images | Render queue | In flight | Mac mode | GPU monitor mode |
|---|---:|---:|---:|---|---|
| Automatico | auto | auto | auto | auto | auto |
| Prestazioni | 3 | 3 | 3 | Mailbox | auto |
| Latenza bassa | 3 | 1 | 2 | Mailbox | auto |
| Ultra | 3 | 1 | 1 | Immediate | auto |

The three explicit presets enable asynchronous operation. Personalizzato
stores the individual choices. Ultra here is a fixed one-frame limit.
The separate READY_LOW_LATENCY timing algorithm is documented in GPU_TUNING.md.

| Native override | Meaning |
|---|---|
| READY_PRESENT_MODE | auto, fifo, immediate or mailbox |
| READY_SWAPCHAIN_IMAGES | 0 or 2–8 images, subject to the application minimum |
| READY_RENDER_QUEUE | 0 or 1–8 frames requested from DXVK and vkd3d-proton |
| READY_FRAMES_IN_FLIGHT | 0 or 1–3 frames of presentation work |
| READY_PRESENT_ASYNC | auto, on or off |

Zero keeps the corresponding default. Vulkan image count, application
render-ahead, native work in progress and physical display cadence are
different measurements. The render setting supplies dxgi.maxFrameLatency,
d3d9.maxFrameLatency and VKD3D_SWAPCHAIN_LATENCY_FRAMES to the Linux Wine
launch. DXGI buffer count, waitable objects and the game's own throttling
can further restrict this. Native Vulkan games do not use DXGI. Refer to
[DXVK 3.1.1](https://github.com/doitsujin/dxvk/blob/b1a1c99ab52b687cf950d62c88bc2fa316b41663/src/d3d11/d3d11_swapchain.cpp#L725-L739)
and [vkd3d-proton 3.2](https://github.com/HansKristian-Work/vkd3d-proton/blob/16ff748bd71a8662ac993fdf66f79370357608c4/libs/vkd3d/swapchain.c#L1538-L1574).
The controls apply to the eGPU Vulkan owner. Apple DXMT has a separate path.

- FIFO keeps presentation order. Immediate requests unsynchronized Metal
  presentation or an immediate KMS flip where supported. The first handoff
  and Qt overlay use regular submission. A rejected immediate flip falls
  back to a normal flip.
- Mailbox keeps only the latest replaceable candidate. On Darwin, the
  worker selects the image before encoding, preserving application semaphore
  waits and present fences even for skipped images. On Linux, only the
  owner submits Vulkan commands. One worker waits for the existing fence
  and prepares an independent packet or upload buffer. Another worker
  decodes or blits into the drawable. In asynchronous PyroWave Mailbox with
  two or more slots, the Qt owner keeps one replaceable guest image before
  encoding. The output queue never replaces a packet that has already cost
  GPU work. An empty image request flushes the last candidate and drains
  the final work. Raw framebuffer retains its original packet queue.
- Mac return uses display sync for FIFO and Mailbox. Synchronous Mailbox
  falls back to FIFO. One slot serializes processing. The limit covers
  presenter work up to completion of the Metal commands, excluding later
  compositor queuing. See PERFORMANCE_OVERLAY.md for displayed frames.
- Direct KMS keeps the scanout image, at most one irreversible flip and,
  for Mailbox, one replaceable candidate. With two images, one frame in
  flight or synchronous operation it falls back to FIFO. Four images and
  three frames in flight allow another image to replace the candidate while
  the submitted flip is in progress. A replaced image waits for its own
  render fence before it can be reused. Only game chains use this policy.
  The Linux immediate worker also runs when asynchronous operation is
  selected with a deferred chain. Control the old experimental switch
  independently when using Automatico.

### Linux x64 PyroWave selection and compute queues

The first candidate is submitted immediately. Subsequent presents consume
their game semaphores in the original order but may replace the candidate
before recording the PyroWave commands. The native timer follows the
configured display rate and preserves the deadline across small scheduling
delays. If a previous encode or packet is outstanding, keep the candidate
replaceable. A queued notification from the decoder permits another
selection as soon as the packet is consumed. A single-shot deadline flushes
a still image even if the game stops submitting. This is a target cadence,
not a physical vblank timestamp.
Presentation latency starts on entry, including time as a candidate.

Automatic takes this path too, while the game draws without VSync and low
latency is off (see ReadyAutoPresent.h). With VSync, or with low latency,
every frame goes on at once and none waits as a candidate. The WSI tells
the stream the mode of each present through ready_linux_stream_mode_v1. A
candidate that waits when the mode changes is encoded first, so frames keep
their order. Require READY_LINUX_STREAM automatic mode=mailbox
chosen=before-encode in the log before measuring it.

Rocket League, menu, 1920 × 1080 into Ready's window on a 60 Hz Mac screen,
RTX 2080 Ti, 2026-12-25. The screen gave no presentation times, so the age is
the time from the game's present to Metal's presented callback, in a lab build:

| Automatic | Game FPS | Card use | Card power | Age median / P90 ms |
|---|---:|---:|---:|---:|
| Until 2026-12-25: FIFO, because build.py did not export the mode entry | 60 | 26 % | 29 W | not measured |
| Chosen after encoding (READY_LINUX_PREENCODE=0) | 360 (game cap) | 64 % | 153 W | 50.7 / 51.7 |
| Chosen before encoding (default) | 360 (game cap) | 42 % | 133 W | 28.7 / 29.6 |

After encoding, a packet waited about 15 ms for its drawable. The timer now
offers one frame for each refresh, and that frame finds the drawable free.

The WSI retains the latest game image. A selected image may still be
read after a newer candidate arrives. The encoder holds a second, short
lease until its fence signals. Acquisition prefers another free image and
respects the timeout when only the leased image is available. Swapchain
retirement drains outstanding reads before freeing the backing memory.

- READY_LINUX_PREENCODE=0 restores the previous post-encode selector.
- READY_LINUX_ASYNC_COMPUTE=1 requests a dedicated compute-only queue for
  pre-encode selection. Both queues belong to the same resident device.
  Swapchain image sharing is concurrent across those two families. Where
  enabled, a timeline semaphore marks the graphics work at each offer.
  The selected image waits for its own point even when newer game work is
  queued before selection. Otherwise a binary semaphore at submission is
  reused only after the encode fence. No host handles enter the guest.
  If the device or codec cannot provide this path, use graphics.
  Require READY_LINUX_COMPUTE active=1 and distinct family indices before
  labelling a measurement async compute.
- READY_LINUX_MAILBOX reports offers, actual selections, replacements,
  cancellations and status. Cross-check selected against pipeline submitted
  and delivered, then measure positive Metal presentation times separately.
  The selection counts include startup and teardown.

Run the mixed return test below with --presentation mailbox 3 3 3 on.
For the dedicated-family test add --async-compute. The CPU test in
Engine/Host/DirectVulkan/tests/linux-mailbox.cpp covers cadence, resize,
the last candidate and image retirement. Compile with C++17 and the same
Vulkan include path as vulkan_wire.cpp.

### Pre-encode benchmark on Apple M4 with RTX 2080 Ti

Rocket League via Epic, Linux Wine x64, MENU_Main_p, 3840 × 2160 at
144 Hz on the Mac input. Auto PyroWave reported 4:4:4 and a target of
1,736,111 bytes per frame (2 Gbps at 144 Hz). All runs used three
swapchain images, DXVK queue limit 3, at most three output jobs, asynchronous
Mailbox, game cap 360, the same HUD and the same frame trace. No overlay
transition occurred in the measured interval. Start a fresh resident owner
per run. Collect both timestamp rings every 20 seconds to avoid wraparound.
Count events in seconds [20,80) from the first accepted game frame.
Compute 1% low as 1000 divided by the mean of the slowest ceil(N/100)
frame intervals in ms. Latency here starts at native present entry and
ends at a positive Metal presentation time. It excludes input and simulation.

| Selector and queue | Game FPS | Game 1% low | Metal FPS | Metal 1% low | Present to Metal median / P90 ms |
|---|---:|---:|---:|---:|---:|
| Previous, after encoding | 213.77 | 165.89 | 143.93 | 139.18 | 31.54 / 34.08 |
| Before encoding, graphics | 280.83 | 154.56 | 143.93 | 139.18 | 36.09 / 40.00 |
| Before encoding, dedicated compute | 254.33 | 127.60 | 143.62 | 114.92 | 26.96 / 29.41 |

The baseline used the post-encode fallback in an earlier build of this
change. The two final runs used the same signed bundle with only
READY_LINUX_ASYNC_COMPUTE changed. Graphics used family 0. Compute
used family 2 with timeline feedback. Median sampled GPU encode times
were 2.23 ms on graphics and 4.14 ms on compute. A longer encode can
overlap rendering. Distinct queues alone do not quantify GPU overlap.

Across the entire final graphics run, 24,539 offers produced 12,815
encodes and 11,724 replacements. With compute, 22,676 offers produced
12,779 encodes and 9,897 replacements. Both delivered all encoded packets
to Metal. The old selector had discarded 6,182 packets after encoding.
The game counter can exceed screen refresh. Neither new mode improved
the 1% low of the game in this sample. Keep dedicated compute opt-in.
These are single intervals, not a statistical guarantee or online gameplay
measurements. The timed guest exits returned the known 137 status. Each
benchmark returned to the library, released OpenPCI and exited normally.

Earlier experiments informed the scheduling choice. Blocking the owner
during selection gave 204.58 game FPS on graphics and 231.05 on compute.
Deferring without decoder feedback or timeline markers gave 282.12 on
compute but only 111.58 displayed FPS. The final implementation combines
deferral with a queued notification and per-offer graphics dependencies.

For a diagnostic, set READY_DISPLAY_LIBRARY_STREAM to pyrowave or framebuffer,
READY_DISPLAY_LIBRARY_LOCAL to 1 for the Mac library or 0 for the external
library, and optionally READY_DISPLAY_LIBRARY_LINUX_STREAM_MODE to a value
such as 3840x2160@120. Without this last override the host derives a mode
from the Mac screen. The transport is required to match the selected route.
Check the Linux stream settings, encoder, first drawable and final byte
counts. Count actual Metal presentations separately from encodes.

Run test_titles.py with a signed app and the regular isolated test arguments,
plus --mac-return pyrowave --child 11 --child 12 --resident-child
--detach. Repeat with --mac-return framebuffer. Build the probes and the
debug ReadyLauncherUI first. The fixture runs a Linux D3D11 and a Linux
D3D12 session in one PID. It checks pixel readback, window input, overlay
return and OpenPCI retirement.

Pass --presentation mailbox 3 3 3 on to the Mac test to check the
policy, image count, queue limits, replacement counts and drain. Also test
--presentation immediate 2 1 2 on and --presentation fifo 3 2 1 off.
Check READY_VIDEO, READY_LINUX_WSI for the Vulkan request and
READY_LINUX_STREAM pipeline for queue occupancy. Delivered packets can still be dropped by Metal. CPU tests
include vulkan_wire.cpp with no flag, --immediate and --mailbox, plus
DirectVulkan/tests/kms-immediate.cpp, darwin-queue.m and linux-output-queue.cpp.

### Presentation validation on M4 and RTX 2080 Ti

Each row ran Linux Wine D3D11 and D3D12 in the same resident owner on
14 December 2026. Both applications presented 120 frames each. Each sequence
passed readback, overlay, return to library and OpenPCI release. Counts below
are positive Metal callbacks by teardown. A missing callback alone cannot
identify a discarded image.

| Mac return and policy | Images / queue / flight | D3D11 | D3D12 |
|---|---|---:|---:|
| PyroWave Mailbox async | 3 / 3 / 3 | 119 | 27 |
| Framebuffer Immediate async | 2 / 1 / 2 | 118 | 72 |
| PyroWave FIFO synchronous | 3 / 2 / 1 | 118 | 118 |

In the original Mailbox exercise at 65ddb05 the old Linux D3D12 worker
replaced 88 of 120 packets before delivery. The async high-water marks for
D3D11 and D3D12 were 1/3 for Mailbox and 2/2 for Immediate. These are queue
checks on short fixtures.

Rocket League's Epic menu on Linux x64 also exercised the physical DP-2
output at 3840 × 2160, 119.993 Hz. With Mailbox, four Vulkan images, a
render limit of three and three frames in flight, the game reached 359.48
accepted presents/s over seconds 20–80 with a 360 FPS cap. The 1% low
was 141.94 FPS (reciprocal of mean duration of the slowest 1%, rounded up
to whole intervals). A separate ten-second sample recorded 120 completed
flips/s. Over the lifetime of the mailbox worker, 35,281 submissions
produced 12,037 flips and 23,244 replacements. No KMS error occurred.
The overlay returned to direct output. Closing the guest returned 137,
then the library resumed and the owner released OpenPCI and exited with
status zero.

For the same title on the Mac input at 3840 × 2160 and 144 Hz, the
Prestazioni values (Mailbox, 3 / 3 / 3, async) used PyroWave 4:4:4 with a
2 Gbps target. Count each ring's timestamps in the same interval [20,80)
seconds from the first accepted frame. Sample the bounded rings every
20 seconds or faster to avoid overflow. No overlay transition occurred.

| Counter | Frames | FPS | 1% low | Median ms | P95 ms | P99 ms | Peak ms |
|---|---:|---:|---:|---:|---:|---:|---:|
| Game presents | 12,370 | 206.17 | 104.19 | 4.81 | 5.46 | 6.90 | 50.22 |
| Metal displayed | 8,613 | 143.55 | 111.84 | 6.95 | 6.95 | 6.95 | 41.67 |

From native presentation entry to confirmed Metal display, the median
was 29.35 ms and P90 was 32.92 ms. Median sampled GPU encode time was
2.24 ms (544 samples). The latency excludes input and game simulation.
These single runs exercise different outputs and refresh rates. They do
not constitute a controlled performance comparison. With the Mac window
occluded, Metal may report unshown frames while rendering continues.




For the common Auto table, 16:10 and ultrawide scaling, and global custom
settings, see [the stream settings](../../Docs/PERFORMANCE_OVERLAY.md).
The native Linux driver can read AArch64 CTR_EL0 inside a direct Vulkan
callback on an FEX thread. The resident signal adapter checks both the MRS
syndrome and the exact instruction before invoking the saved host handler.
It accepts a handled trap only if the PC advances by one instruction.
The CPU test in test_thunk_time.py exercises that route before warmup and
checks signal restoration. A change to this overlay requires rebuilding
the resident library and receipt from the updated source.json patch hash.

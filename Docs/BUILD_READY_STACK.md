# Build Ready

From the repository root on Apple Silicon with full Xcode, Python 3.11 or later
and these tools from Homebrew, run:

```sh
brew install llvm llvm@19 lld make cmake ninja meson pkgconf bison flex glslang autoconf
```

```sh
./build.sh
```

The result is `Build/Ready.app`. Build ReadySteam, its C++ Windows worker and
ReadyEpic first using the native store sections below. The package includes the Swift
launcher, native helpers and the Icon Composer asset in `Resources/Ready.icon`.

`build.sh` builds the in-process engine with [Scripts/build_engine.py](../Scripts/build_engine.py).
The [kernel](../Engine/Kernel/README.md) and [Wine](../Engine/Wine/README.md)
guides say what each part uses. The backend and Wine need the macOS 27 SDK. Last
built with Xcode 27.2, llvm and lld 23.1.3, llvm@19 19.1.7, make 4.4.1, cmake 4.0.3,
ninja 1.13.1, meson 1.6.1, bison 3.8.2, flex 2.6.4, glslang 16.6.0 and
autoconf 2.73.

The AMD Vulkan driver, its VA-API libraries and NVIDIA's `libdrm` are Linux ARM64 code. On macOS
[Engine/RADV](../Engine/RADV/build.py) and [build_libdrm.py](../Engine/NVIDIA/build_libdrm.py)
cross compile them against a small Debian 13 root made of the packages pinned in
[source.json](../Engine/RADV/source.json). The patches listed in `Engine/RADV/build.py` are applied in
that order. No virtual machine is needed. With `--vm` both scripts use gcc in one instead (`brew install lima`).

The Vulkan driver of the Apple GPU is [KosmicKrisp](../Engine/KosmicKrisp/README.md), the `kosmickrisp` step. It needs
`brew install spirv-llvm-translator spirv-tools` and Xcode's Metal toolchain
(`xcodebuild -downloadComponent MetalToolchain`). Which renderer a game gets is in [Renderers](RENDERERS.md).

Every archive is checked against its pin, and a stalled download ends by itself. When a server refuses (GitHub limits
anonymous downloads), the message names the place in `$WORK/sources` for a copy obtained in another way.

This makes the basic app. The app that ships has more parts: [The complete app](#the-complete-app).

To package an existing engine, run `./build.sh --engine /path/to/ReadyEngine.app`.
For a source build, set `READY_ENGINE_PROFILE` to a development provisioning
profile with cross-architecture support for `app.ready.inprocess` to enable
Windows launches. Use `READY_SWIFT_SCRATCH`, `READY_ENGINE_WORK` and
`READY_ENGINE_OUTPUT` to select build directories.

Ready is signed ad hoc unless `READY_SIGN_IDENTITY` names a codesign identity
(Developer ID or Apple Development). Ready's sensors helper serves only a Ready
signed by its own team, so the Mac's CPU power counters need a real identity;
see [PERFORMANCE_OVERLAY.md](PERFORMANCE_OVERLAY.md).

## Browser

Packaged builds require the pinned [macOS WebKit build](../Engine/WebKit/README.md).
Set `READY_WEBKIT_WORK` to an SSD directory outside the Ready checkout.
Its default is the parent of the checkout. The first build fetches the
pinned revision and builds it with Xcode. A changed patch requires a matching
rebuild. Set `READY_VULKAN_DIR` to the engine Vulkan output containing
`include/vulkan/vulkan.h` when reusing an existing GPU owner.
The launcher-only SwiftPM target can run with system WebKit for UI tests.

## Native Metal games

See [macOS game hosting](NATIVE_GAMES.md) for admission, output selection
and compatibility. A resident bundle with ReadyGPUOwner includes one
`Contents/MacOS/ReadyNativeGPU` executable for both supported external
vendors. It reuses the owner's existing loader, GPU client and presentation
libraries. Keep the renderer isolated from the launcher and the game.

Install Rust 1.98 or newer, Git, and Xcode's Metal toolchain. Set
`READY_NATIVE_GAMES_WORK` to an SSD directory outside the source tree.
`READY_METAL2VULKAN_SOURCE` optionally supplies a local Git repository
containing the [pinned revision](../Engine/NativeGames/source.json).
`READY_VULKAN_DIR` and `READY_PYROWAVE_DIR` default to the `vulkan` and
`pyrowave` subdirectories of `READY_ENGINE_OUTPUT`. Keep the PyroWave
header and its matching bundled library together. An isolated build and
CPU-side validation of the renderer can be run with the following command.

```sh
python3 Engine/NativeGames/build.py --test \
  --output "$READY_NATIVE_GAMES_WORK" \
  --vulkan "$READY_VULKAN_DIR" --pyrowave "$READY_PYROWAVE_DIR"
```

Package with the regular resident build. The build verifies the pinned
Git tree, exports only the required crates and applies the local patches
there. On every build, including a warm cache, it verifies the SHA-256
digest of the patched export recorded in `Engine/NativeGames/source.json`.
The digest covers sorted relative paths, a NUL delimiter after each path
and the 32-byte SHA-256 of each file. A mismatch forces a fresh export.
Cargo uses the checked-in lockfile. The emitted license file is
installed beside the other application notices. The optional Apple shader
compiler is used at runtime only when a game supplies Metal source. A game
that supplies compiled libraries has no such toolchain dependency.

For an offline staging check, use a checkout containing the pinned revision.

```sh
python3 -B Engine/NativeGames/tests/test_source.py \
  --checkout "$READY_METAL2VULKAN_SOURCE" --work "$READY_NATIVE_GAMES_WORK"
```

[MetalBench](../Tests/MetalBench/README.md) provides an optional Apple GPU
test of the complete translation chain. The test executable is excluded
from release builds. The production Apple route stays on Metal.

## Native code buffers for x86-64 translation

Build both the `wine` and `fex` steps and stage their outputs together. The
ARM64EC translator uses `libreadyfexjit1.so` beside `ntdll.so` in
`wine/lib/wine/aarch64-unix`. The 32-bit translator keeps its usual allocator.

On supported Apple Silicon hosts, the translator asks the loaded Wine instance
to register its shared code buffers as [Apple JIT mappings](https://developer.apple.com/documentation/apple-silicon/porting-just-in-time-compilers-to-apple-silicon).
Wine first reserves an aligned range. It keeps the inaccessible last page and
requests the rest at the same address without replacing other mappings. The
Windows view of the code is execute/read. The compiler switches the writing
thread to write mode during code copies, linking and fixups. Other threads
can keep executing translated code on the same page.
The translator retains its existing atomic stores and instruction-cache flushes.
Wine releases the mapping through the usual virtual memory path.

If the bridge or allocator is missing, page sizes differ from 4 KiB, or a
mapping, alignment or guard check fails, FEX can still use its usual Windows
allocation for that buffer. The same process can use both types of buffers.

For comparison, set `READY_FEX_NATIVE_JIT=0` in the engine environment before
launching. Leave it unset for normal operation. `READY_FEX_JIT_TRACE=1` logs
the process ID, allocator availability and successful or declined buffer sizes.
Check the game process separately from any Windows helper processes. These
switches do not change the GPU driver, game settings or signing requirements.

Run `python3 Engine/FEX/tests/test_native_jit.py` on macOS to check library
selection, fallback, buffer bounds and nested writes. This test simulates
the addresses and protection switches and requires no Wine prefix or GPU.

## Native code called from x86-64 code

A game calls native code all the time: Wine's libraries, and Ready's own Direct3D
libraries (below). x86 needs two float modes of the processor (`FPCR.NEP` and `FPCR.AH`)
that native code must not have, and the translator used to write that register twice per
call. Each write stalls the core for about 10 ns, longer than most of these calls take.
[0004-ready-lazy-float-modes.patch](../Engine/FEX/patches/0004-ready-lazy-float-modes.patch)
turns the modes on only at the entries of translated code that computes floats before it
leaves again, and off only when they are on. Measured on an M4: a lock taken and released
from x86-64 code went from 74 to 30 ns, and to 53 ns with float code in between.

[float_modes.c](../Engine/FEX/tests/float_modes.c) checks the results. It runs 46 float
operations right after native calls, on 20,000 inputs each with NaN, infinities, zeros and
denormals, in three modes. The reference is the same program under Rosetta. No GPU is
needed:

```sh
clang -arch x86_64 -O2 -msse4.1 -o rosetta Engine/FEX/tests/float_modes.c && ./rosetta > rosetta.txt
"$MINGW/bin/x86_64-w64-mingw32-clang" -O2 -msse4.1 -o float_modes.exe Engine/FEX/tests/float_modes.c
WINEPREFIX="$PREFIX" READY_WINE_GPU=0 READY_WINE_SCREEN=off \
  "$APP/Contents/MacOS/ReadyEngine" --wine "$PWD/float_modes.exe" 1 > wine.txt
diff rosetta.txt <(tr -d '\r' < wine.txt | grep FLOAT)
```

An argument is the time in seconds to measure a native call, printed as `NATIVE_CALL`.
Without the modes 102 of the 138 lines differ.

An engine with a new translator puts it in existing prefixes at the next launch
(`install_translators` in [ReadyWineLauncher.m](../Engine/Host/ReadyWineLauncher.m)):
Wine itself does so only when its own `wine.inf` is newer.

## Direct3D libraries that run natively

`Engine/Windows/build.py` builds the 64-bit DXVK, vkd3d-proton and NVAPI twice. Ready's own
Wine takes the ARM64EC ones (`windows/*/arm64ec`): a game sees x86-64 libraries, as on Windows
on Arm, and they run without the translator, DXVK's command thread included. The Linux x86-64
Wine takes the ones in `x64`, 32-bit games the ones in `x32`. `READY_NATIVE_GRAPHICS=0`
takes the x86-64 ones in Ready's Wine too, for a comparison.

Measured on 2026-12-25 on an M4 with an RTX 2080 Ti, without a monitor, a D3D11 program with
6000 draws per frame, median of 40 frames, three runs each:

| | Draw calls, game's thread | CPU time of the process | Card |
| --- | ---: | ---: | ---: |
| x86-64 libraries, old translator | 3.6 ms | 12.3 ms | 1.41 ms |
| ARM64EC libraries, old translator | 3.9 ms | 11.4 ms | 1.41 ms |
| x86-64 libraries, new translator | 3.6 ms | 11.4 ms | 1.41 ms |
| ARM64EC libraries, new translator | 2.2 ms | 9.7 ms | 1.41 ms |

Every pixel was right in every run. vkd3d-proton's own tests give the same results with both.
A game that waits for the card gets the same frame rate and leaves more of the processor free.

### Native Vulkan uploads on external cards

Darwin Wine and the per-process Linux Wine host can stage large dedicated
transfer sources in private VRAM on discrete NVIDIA and AMD cards. The
[native Vulkan guide](VULKAN_UPLOADS.md) explains the eligibility checks,
the maximum 8 MiB DMA ring per device, rollback, and CPU and GPU probes.
The implementation is part of both host libraries. Rebuild `display` as
well as `resident` after changing it.

A full migration from an older package also needs the new WoW64 mappings,
Windows libraries and the Linux guest. Rebuild the [Linux Wine package](../Engine/LinuxWine/README.md#reproduce-locally)
with the matching `build_wine.py` and `build_resident.py`. The latter produces
the updated `libvulkan.so.1` and `vulkan.json`.

### Direct3D 8–11 uploads on external cards

The [DXVK guide](../Engine/Windows/DXVK.md) covers dynamic buffer uploads in
both Wines, the limits on private memory, the independent rollback switch and
the CPU and card tests for 32-bit and 64-bit games.

### Direct3D 12 uploads on external cards

Darwin Wine and the Linux Wine guest enable cached VRAM staging by default for
discrete AMD (RADV) and NVIDIA (proprietary) adapters with a small host heap. The
ARM64EC, x64 and x32 vkd3d-proton libraries select this path from the Vulkan device
even if a game replaces the environment. DXVK uses a separate allocator.

Eligible UPLOAD allocations need a compatible private device-local type and host-visible
memory on a heap of at most 2 GiB. CPU-visible device memory, imported or shared buffers
and unsupported layouts keep the normal allocation path. Write tracking and the bounded
copy ring are described in [Shared LKL](SHARED_LKL.md). The launcher's separate
[GLCache optimization](BUSY_DISK.md) applies only to NVIDIA.

After a complete build, rebuild the affected engine components and run the CPU checks
from the repository root with the same `WORK`, `OUT`, `QT` and signing profile.

```sh
python3 Scripts/build_engine.py --work "$WORK" --output "$OUT" --qt "$QT" --steps wine,windows,host,display,resident
swift build --product ReadyLauncher
swift test --filter NVIDIAResidentCacheTests
TREE="$WORK/windows/vkd3d-proton-v3.2"
cc -std=c11 -O2 -Wall -Wextra -Werror -I"$TREE/include/private" -I"$TREE/libs/vkd3d" \
  -I"$TREE/khronos/Vulkan-Headers/include" Engine/Windows/tests/upload_policy.c -o "$WORK/upload-policy"
"$WORK/upload-policy"
python3 Engine/Windows/tests/upload_ranges.py --tree "$TREE" --work "$WORK/upload-ranges"
"$WORK/llvm-mingw/bin/x86_64-w64-mingw32-clang" -O2 Engine/Wine/tests/write-watch.c -o "$WORK/write-watch.exe"
"$WORK/llvm-mingw/bin/x86_64-w64-mingw32-clang++" -O2 -static Engine/Windows/tests/upload_staging.cpp \
  -ld3d12 -ldxguid -o "$WORK/upload.exe"
for arch in x86_64 i686; do
  "$WORK/llvm-mingw/bin/$arch-w64-mingw32-clang++" -std=c++17 -O2 -static \
    -I"$TREE/tests/shaders/descriptors/headers" Engine/Windows/tests/upload_ranges.cpp \
    -ld3d12 -ldxguid -o "$WORK/upload-ranges-$arch.exe"
done
```

The [CPU simulation](../Engine/Windows/tests/upload_ranges.py) builds the range and
transfer code from the patched source with AddressSanitizer and UBSan. It simulates
write tracking and the GPU, checks that skipped pages stay dirty, and tests aliasing
resources, overlapping lists, cache pressure, recycled validity masks, allocation
failures, ring reuse and counter rollover. On arm64 it exercises both the portable
and NEON copy routines.

Package the launcher with the rebuilt engine as in [The complete app](#the-complete-app).
Run `write-watch.exe` with the rebuilt Darwin Wine and `upload.exe` on each supported
card, first without arguments and then with `--placed`. The optional `--pressure` case
reserves six 128 MiB heaps. Verify readback and the vkd3d log with `VKD3D_DEBUG=info`
and `VKD3D_CONFIG=log_memory_budget`. The first run should report `Mapped 12288 KiB of
UPLOAD through the transfer queue` and `Using exact UPLOAD comparisons`. Placed resources
use a 131072 KiB heap.

Run the [range probe](../Engine/Windows/tests/upload_ranges.cpp) with the same logging.
It uses an 8 MiB placed heap, replays a closed DIRECT list and checks overlapping reads
across two lists, a 3D texture box, a DIRECT to COPY fence and a shader that reads
through a descriptor updated after Close. Expect six initial transfers of 4,096 bytes
each despite a 2 MiB CPU write per iteration. The texture needs 1,776 bytes in 12
regions. These are submitted UPLOAD copy sizes. They exclude readback, descriptors
and link overhead. The success line reports 2,126,356 bytes checked and 17 signals.

Repeat the range probe with `--pitched`. It replays a 37 × 512 RGBA8 copy five
times per row pitch (256, 512, 1,024 and 2,048 bytes). Each pitch should submit
75,776 bytes in 512 regions on the first pass. An unchanged replay and a write
to row padding require no transfer. Changing a pixel transfers one 148-byte row.
The fifth pass is unchanged. The probe also replays two disjoint one-byte reads
and checks every byte of the 2 MiB source, including the padding. Expect 3,612,678
bytes checked and 24 signals.

The RTX 2080 Ti gave these UPLOAD byte counts under Darwin Wine on 2026-12-27.
The previous ARM64EC run used only the patches through `explicit-upload-ranges.patch`.
The last column matched across ARM64EC, x64 and x32.

| `--pitched` phase | One interval per page | Disjoint intervals |
| --- | ---: | ---: |
| 20 texture copies | 1,515,520 | 303,696 |
| 3 pairs of one-byte reads | 6 | 2 |
| Final full-buffer check | 2,026,111 | 2,097,152 |
| Total | 3,541,637 | 2,400,850 |

The final check fills partially valid pages in one contiguous transfer. The
previous version skipped the most recently cached row and issued 482 regions.

Run each comparison in a fresh process. Add one option to `VKD3D_CONFIG` alongside
`log_memory_budget` for diagnosis, then omit logging for timing runs.

| Option | Expected behavior |
| --- | --- |
| Default | Cached staging. The log shows `Checking N explicit UPLOAD ranges` for eligible submissions. |
| `no_upload_ranges` | Keep the cache and scan all UPLOAD buffers. The first six transfers in the range probe each cover 2 MiB. |
| `upload_staging` | Plain staging without the cache or range filter. The mapping line remains. |
| `no_upload_staging` | Direct uploads take precedence over all staging options. No staging mapping is logged. |

The NVIDIA-specific `nv_upload_staging` and `nv_upload_staging_cached` switches still
select plain and cached staging respectively. The generic switches take precedence.

On 2026-12-27 the RTX 2080 Ti passed both readback probes under Darwin Wine with
ARM64EC, x64 and x32 libraries. The x32 run included Wine's WoW64 placed mapping
fix. The ARM64EC range probe also passed with `no_upload_ranges`. On the same
RTX the Linux x64 Wine checked all 2,126,356 bytes using the new Windows
libraries and submitted six separate 4 KiB copies in the first six steps.
The CPU policy test covers both vendors. Validation on physical RADV
hardware remains pending.

## Development build for the external display

The external-display build uses the same prepared kernel, Vulkan headers and NVIDIA
sources as ReadyEngine. It also needs [Qt 6.7.3](#qt) with its RHI headers,
the Qt Shader Tools baker (`qsb`), and a signed ReadyEngine.app with the
macOS cross-architecture profile. Build after Ready and its game
sessions have exited. The renderer retains ReadyEngine's macOS 11 Mach-O SDK
stamp for the LKL address-space layout. The outer application and the bundled
Qt frameworks still require macOS 14 or later.

LKL reserves module code and a demand-paged data range together before
starting the kernel. A nearby 64 MiB reservation is preferred. A 32 MiB
reservation and the existing per-allocation gap search cover tighter
layouts. Module data has no execute permission. Each module returns its
own data mappings and shutdown releases only the unused tail and code.
On the RTX 2080 Ti a fragmented 4 KiB process had previously failed to
find 21,536,768 contiguous bytes for module data before entering Wine.
With early placement all 16 data allocations (42,729,472 bytes) fit the
reservation. Check the actual startup log for `data_reserve` and `reserved=1`.

The following CPU test exercises non-overwriting placement, reuse by an
unrelated allocator and release of the unused tail. It passed with
16 KiB host pages and in a signed development host with 4 KiB pages.

~~~sh
clang -std=gnu11 -O2 -Wall -Wextra -Werror Engine/Backend/tests/module_placement_test.c -o "$WORK/module-placement"
"$WORK/module-placement"
~~~

The display owner retains the external GPU across game launch requests.
In both packages, the external QML library runs in a signed sibling
`Contents/MacOS/ReadyLibraryClient`. Its Qt Quick scene renders offscreen
on the built-in Apple GPU. A private shared surface feeds one texture item
in the existing Vulkan presenter. Only the owner accesses OpenPCI, LKL and
the monitor. The client gets no GPU-owner entitlements. A separate display
owner permits games on an independent GPU and rejects conflicting ownership.
The [resident build](#resident-host-validation) can share the original OpenPCI
acquisition with Darwin Wine or with the optional Linux Wine module.

The native Vulkan presentation layer can draw HUD regions directly onto a
compatible display swapchain image before presenting it. The game keeps its
images and render queue. See [the draw-list format](../Engine/Host/DirectVulkan/ReadyPresentLayers.h).

```sh
python3 Scripts/build_display_library.py \
  --engine-build /path/to/ready-engine-build/out \
  --qt /path/to/qt \
  --deploy-qt \
  --output /path/to/ready-display-assets

./build.sh \
  --engine /path/to/ready-engine-build/out/ReadyEngine.app \
  --display-library /path/to/ready-display-assets
```

With those assets built into Ready, opening the app starts the Vulkan renderer
for the external display. The app enters its fullscreen Space after the
receiver locks. The launcher owns the catalog and actions, and the renderer
owns the display lease. On loss of the display link Ready releases input capture
and presents the AppKit library during recovery.

`--deploy-qt` bundles the frameworks and QML plugins. Omit it for an SDK-linked
development build. Additional dependency search directories can be supplied
with `--qt-libpath`. Release licensing follows [the distribution policy](LICENSES.md).

### Resident host validation

The signed engine executable can load `libReadyLauncherUI.dylib` before Swift
runs. Build it with `swift build --product ReadyLauncherUI` and provide it to
`Engine/Host/build.py --resident-ui`. `--frontend-self-test` then validates the
Swift launcher from inside the 4 KiB process.

For the resident display diagnostic, build Qt assets with
`build_display_library.py --resident-module` and pass their directory to
`Engine/Host/build.py --resident-display-assets`. The assets must include
`libReadyResidentDisplay.dylib`, `ReadyLibraryClient`, the Qt offscreen
platform plugin and `ReadyExternalDisplay`. Rebuild them together. The
standalone renderer and resident host use the same client protocol. A missing
or incompatible helper does not enable an in-process library scene.

The signed `--resident-display-probe --data-root /path/to/data` diagnostic
projects a catalog through Swift. For a synthetic test with no catalog or
monitor access, follow the [offline procedure](SHARED_LKL.md).

Pass the Qt SDK to `Engine/Host/build.py --resident-qt` to deploy the resident
module's frameworks and QML plugins inside the same application. Check for
both `Contents/PlugIns/platforms/libqcocoa.dylib` and `libqoffscreen.dylib`.
The helper is an additional executable in the Qt deployment. Additional
dependency directories use `--resident-qt-libpath`.

`./build.sh --resident-engine /path/to/ReadyEngine.app` assembles a Ready app
from a provisioned host with the Qt deployment, resident display module and
Wine payload. The top-level app holds the engine, its runtime configuration
and the Swift launcher. The owner forwards input and receives actions on
a nonblocking control channel. The signed engine remains the app's executable.
The small native HUD path and game scanout stay with the owner.

### Home, Browse and Social

Home shows installed games, Browser and sites saved in the current profile.
Use [Share in Browser](WEB_APPS.md) to add a site.
Running apps move to the front. Browse includes uninstalled store games.

Browse is in alphabetical order, also for games that run or are installed. It
ignores case and accents, orders numbers by value and keeps articles. Titles
that start with a digit or a symbol come first, under `#`. The row holds the
games of one letter. A step beyond its last game brings the next letter's row
from below, and a step back brings the previous one from above. The alphabet at
the bottom marks the current letter. A click on a letter, or down from the
actions and then left and right, goes to its first game. Up returns to the
actions, A and B to the row. Y on the controller goes from the row to the
alphabet and back. Letters without games are dim, and other alphabets add
their own after Z. A search has the same rows for its results.

The order and the rows are in `LibraryAlphabet.swift`. The monitor receives the
place of every letter (`hubRows`) and the start of the rows beside the
current one (`hubNear`), never the whole library.

Use left and right on the row, up to reach the tabs and tools, or either
shoulder button to switch tabs. Down reaches the selected title's actions.
The ellipsis opens details and a secondary click opens the game options.
The download queue is still available from the application menu.

The header holds the three tabs, the media widget, recording, settings, sound,
Bluetooth and Wi-Fi. In a narrow window the tools stand closer. Search (⌘F),
import (⌘O) and the browser (⌘L) are in the menus.

Social is the third tab, with the unread count beside its name. It opens
below the same header, which does not move or fade. Its sections are part of
the walk with the shoulder buttons: Home, Browse, the sections of Social in
order, then Home again. Choosing the open tab keeps the conversation.

Launching a title shows progress and cancellation on its tile. Hosted games
take the foreground when their first frame and session are ready. A game
that owns a separate native window takes focus at process start. Guide brings
the game back into focus in Home with its controls, achievements and widgets
below the row. The row stays fixed when scrolling. Guide or Escape in a web
app returns to its tile and keeps the tab alive. Move the pointer to the
top of a web app for navigation, notification and close controls.

### The library on the external card

`ReadyLibraryClient` has two renderers for one scene. Without an owner process
it draws on the Mac's GPU and shares pixels with the display owner. As a client
of the [shared owner](SHARED_LKL.md) it opens the card's Vulkan driver, creates
its own device and renders into the images that the monitor scans out.

It needs `Frameworks/ReadyGPUClient.dylib` with `SharedLKL/ScanoutPort.c`, and
an owner backend built with `--display-library`.
[build.py](../Engine/Backend/SharedLKL/build.py) does both. The client is linked as for macOS 11, because the
Linux driver uses x18. It runs with 16 KiB pages and has no entitlements.

When `READY_LIBRARY_OWNER` (the owner's program) and
`READY_LIBRARY_OWNER_BACKEND` (its driver) are set, the resident display module
opens no GPU. It starts the owner with the library as its client, forwards input
and receives actions. `READY_DISPLAY_CONNECTOR` and
`READY_DISPLAY_MODE=3840x2160@119.880` choose the output.

The library ends with its channel, also when that closes while it is still starting. One
that does not is stopped by the owner: SIGTERM after 5 seconds, SIGKILL after 10. Its
next one then finds the monitor free. The first picture may take 60 seconds, because the
driver compiles its shaders and the disk may be busy with a game. Later pictures have 20 seconds.

Compare both renderers offline, in a new directory outside `/Users`:

```sh
python3 -B Scripts/test_library_pixels.py --work "$WORK" --pictures \
  --sdk "$ENGINE_BUILD/vulkan" --qt "$QT" --software-driver libvk_swiftshader.dylib
```

The test also simulates a monitor and checks pacing, idle pages, a game that
takes the monitor and returns it, and the loss of the monitor. `--reference`
compares with the client of an earlier build. `--card /path/to/Ready.app` is the
hardware run on the card's monitor.

To check the real widget layout, run the Swift session tests with
`READY_CONTROLLER_PREVIEW` set to a private fixture directory and pass
that directory to `--session-preview`. The comparison freezes the clock
and backdrop and measures the game blur away from the widget text.
For changed scenes the comparison checks flat colors strictly, allows
antialiasing only within the neighboring pixel coverage, and reports the
raw differences. An intentional one-pixel shift and a color offset must
both fail the check.

### Recorder of the external monitor

`ReadyRecorder` records what the card's monitor shows, with the card's encoder. `Engine/Host/build.py
--shared-gpu` puts it into the engine. For an engine built before, build it alone and package it with
`--recorder`:

```sh
python3 Engine/Host/Recording/build.py --vulkan "$ENGINE_BUILD/vulkan" --output "$OUT/recorder"
./build.sh --resident-engine "$ENGINE_APP" --recorder "$OUT/recorder"
```

The three programs of `Engine/Backend/SharedLKL/build.py` must come from the same revision: an older owner
does not know the recorder. [RECORDING.md](RECORDING.md#external-card) has the rest.

### Titles that need the library's card

A Wine ARM64 title opens the external GPU from its own process, with its own
driver. When the display library holds that card, Ready ends the library,
waits until its GPU owner has returned and then starts the title. The card is
free only after the Linux kernel has halted and OpenPCI has confirmed the
release. `releaseDisplayLibrary` and `restoreDisplayLibrary` in
`Sources/ReadyLauncher/Play/DisplayLibraryIntegration.swift` are the two ends
of this exchange. Quitting the library is the same request as closing Ready.

A library drawn by the separate renderer starts again when the title ends.
A resident library does not: LKL cannot boot twice in one process. Ready then
stays on the Mac and asks to be reopened.

A Linux x64 title runs in processes of its own and opens the card there
([SHARED_LKL.md](SHARED_LKL.md#wine-x86-64-ogni-processo-il-suo-driver)).
Apple-only launches do not acquire an external GPU.

The backend uses a separate thread-local storage generation for each LKL
kernel lifetime. The library uses the RADV already provided by the branch.

Display recovery keeps retired Vulkan swapchains alive until the output session
closes. This lifetime rule applies to the DRM and NVKMS paths. On DRM,
Ready also stops the display event reader before reopening the connector,
so any delayed flip callbacks still refer to live swapchain images. The
session retains up to four retired outputs.

The resident host keeps the original OpenPCI and LKL owner. A serial worker
handles monitor queries, Vulkan display enumeration, output setup, the
first submission and recovery drains. The Qt timer polls the result without
queuing work behind a slow driver. Qt scene changes and the Swift control
callbacks remain on the main thread. A stopped driver is never raced by
another acquisition. Recovery requires the driver call to return.

For direct scanout, Ready enumerates progressive timings on the DRM
connector with the Linux GETCONNECTOR ioctl. KMS does not depend on a
nonempty Vulkan display list or a WSI presentation plane. Vulkan still
renders every frame. The WSI path remains available for explicitly named
Vulkan displays and drivers without exportable KMS images. An unavailable
saved timing falls back to an advertised 1080p60 timing or the first
available timing for that session. Explicit changes are acknowledged only
after the new output locks.

#### Direct HUD validation

After editing the direct HUD shaders, regenerate the embedded header with
`python3 -B Engine/Host/DirectVulkan/display-shaders/build_hud.py`.
This requires glslangValidator and spirv-val. Rebuild the presenter, Qt
resident module and Swift launcher together. The atlas uses an internal
process-local API. Guest Vulkan messages and Linux Wine receipts are
unchanged. See [performance overlay](PERFORMANCE_OVERLAY.md) for the
CPU and offscreen Vulkan checks.

### Resident fullscreen startup

When a physical eGPU is selected, AppKit enters its fullscreen Space
before the embedded Qt event loop starts. The `startup-space entered`
diagnostic measures the native transition only. Input capture still
requires a visible output, focus and an active Space. Cancelling during
entry prevents GPU acquisition. If discovery cannot bind a monitor
within 12 seconds of registering the resident controls, the launcher
restores the desktop window while discovery continues. Offscreen tests
and helper launches keep their separate startup paths.

### Library refresh rate

The external Qt library schedules drawing and Qt Quick animation updates
from the chosen output timing in millihertz. For example, 119880 mHz
gives about 8.342 ms per frame. The clock uses absolute monotonic deadlines
and includes time spent rendering and submitting the previous image.
It skips overdue frames after a stall. Static pages keep their low-rate
redraw and game presentation retains its own timing.

The Qt KMS scene imports each scanout image once. It owns the render
targets for the life of that scene and shares a depth buffer across
serialized frames. The KMS presenter still owns the images and fences.
The launcher preserves relative mouse deltas during capture and restores
AppKit coalescing on release. During movement the cursor samples real
timestamped positions using 8–12 ms of history, with no extrapolation.
Clicks, drags and wheel events use the latest exact position. Cover encoding runs on two background
workers. Only a completed image for the current request is published.

Use `READY_DISPLAY_LIBRARY_FRAME_STATS=1` for one-second log samples.
`frame-clock` records the target on attachment and mode changes. The
`cadence` lines count completed library submissions and received mouse
events. The log also counts timer ticks and pointer updates and reports
aggregate rendering and presentation time in microseconds. To measure
sustained drawing independently of input, enable statistics and set
`READY_DISPLAY_LIBRARY_REDRAW_SECONDS=15` (maximum 60 seconds after
each attachment). These counters do not measure panel refresh or game FPS.
Measure during motion with the library focused. The Qt 6.7.3
[animation driver](https://github.com/qt/qtbase/blob/v6.7.3/src/corelib/animation/qabstractanimation.cpp#L682-L729)
is advanced by the render loop on the Qt main thread.

```sh
clang++ -std=c++17 -Wall -Wextra -Werror Engine/Host/DisplayLibrary/tests/frame_clock.cpp -o "$WORK/frame-clock"
"$WORK/frame-clock"
clang++ -std=c++17 -Wall -Wextra -Werror Engine/Host/DisplayLibrary/tests/pointer_timeline.cpp -o "$WORK/pointer-timeline"
"$WORK/pointer-timeline"
```

### External library covers

Home and Browse use the same rounded alpha mask for covers. Browse shows
artwork in color before and after installation. Home includes the games
whose installation has finished. The original image remains in the artwork
cache and both sections can reuse its URL.

Run the following check on a Mac with a Vulkan-enabled Qt 6.7.3 build,
Vulkan headers and a working Vulkan driver. It renders to a texture and
checks the artwork colors and rounded corners without acquiring a display or
opening a game.

```sh
qt=/opt/homebrew/opt/qt
dir=Engine/Host/DisplayLibrary
clang++ -std=c++17 -include arm_acle.h -F"$qt/lib" -I"$qt/include" \
  -I"$qt/include/QtGui/6.7.3/QtGui" -I/opt/homebrew/opt/vulkan-headers/include \
  -framework QtCore -framework QtGui -framework QtQml -framework QtQuick \
  -framework CoreFoundation -framework Security \
  -Wl,-rpath,"$qt/lib" "$dir/tests/covers.cpp" -o "$WORK/covers"
"$WORK/covers" "$dir/ReadyLibrary.qml"
```

### Wheel input on the external display

The resident launcher sends AppKit scroll deltas in logical coordinates,
including the gesture phase and event timestamp. Ordinary wheel steps
need an angular delta. The Qt 6.7.3
[Flickable event handler](https://github.com/qt/qtdeclarative/blob/v6.7.3/src/quick/items/qquickflickable.cpp#L1499-L1709)
uses that field for unphased wheel events. For trackpads, preserve
the pixel displacement and momentum phase following the
[Qt Cocoa input conventions](https://github.com/qt/qtbase/blob/v6.7.3/src/plugins/platforms/cocoa/qnsview_mouse.mm#L593-L672).
The original one-axis and two-axis helper messages remain supported.
Run the wheel regression test on an Apple silicon Mac with Qt 6.7.3.

```sh
qt=/opt/homebrew/opt/qt
dir=Engine/Host/DisplayLibrary
clang++ -std=c++17 -include arm_acle.h -F"$qt/lib" -I"$qt/include" \
  -framework QtCore -framework QtGui -framework QtQml -framework QtQuick \
  -framework CoreFoundation -framework Security \
  -framework QtTest -Wl,-rpath,"$qt/lib" "$dir/tests/wheel.cpp" -o "$WORK/wheel"
QT_QPA_PLATFORM=offscreen QT_QUICK_BACKEND=software "$WORK/wheel" "$dir/ReadyLibrary.qml"
```

### Linux DRM events on AMD and NVIDIA DisplayPort

The single-GPU LKL instance publishes a generation counter at
`drm_client_dev_hotplug`. Its callback never invokes the renderer.
Ready coalesces changes for 750 ms, probes DRM at discovery and on an
event, and checks cached connector, link-status and CRTC properties every
five seconds during stable scanout. The library uses three consistent
active samples before enabling input. An atomic TEST_ONLY validation
precedes the initial commit. The connector status reflects the driver's
view. A person looking at the panel must confirm image quality.

With only DisplayPort outputs, both amdgpu/RADV and nvidia-drm use
this path when the driver supports DRM mapping, dma-buf export, DRM
format modifiers and external semaphore FDs. The driver controls the
link. Ready does not repeatedly send AUX or DDC requests. Explicit WSI,
mixed outputs, missing scanout extensions, older backends without the
generation counter, and `READY_DISPLAY_AUX_DIAGNOSTICS=1` retain the
receiver probe path. The default event path can detect a monitor that
is connected after startup even when no AUX node is exposed.

The AMD interrupt handlers in `amdgpu_dm_irq.c` notify the DRM hotplug
helpers. The Ready [LKL patch](../Engine/Kernel/drm-hotplug.patch)
observes their common client notification. Use the Linux 7.3.8 graphics
sources pinned in [the kernel lock](../Engine/Kernel/source.json). Rebuild
the kernel, display backend and resident display module together.

A process interrupted during a resident display session skips automatic
eGPU attachment on its next ordinary startup. A clean restart can
attach again. Keep the enclosure powered and Thunderbolt connected
until Ready has closed and OpenPCI has released the GPU. Only the
monitor may be power cycled during the hotplug test.

### Standalone 1080p test

This is an independent implementation of a DRM/KMS test pattern using
the [Linux DRM UAPI](https://docs.kernel.org/gpu/drm-uapi.html) and the
[libdrm modetest workflow](https://android.googlesource.com/platform/external/libdrm/+/45f3d9bab6abcddbc55b68235f9c3fbe9fa1d2a4/tests/modetest/modetest.c)
as references. The UAPI declarations and license notice are in
`Engine/Backend/src/ready_linux_drm.h`. No libdrm test code is bundled.
Close the regular launcher before running the probe on a signed resident
build. Use a private, empty data directory.

```sh
work=$(mktemp -d)
READY_NVIDIA_MODESET_PARAMETERS=debug=1 \
  /Applications/Ready.app/Contents/MacOS/ReadyEngine \
  --resident-display-probe --data-root "$work" --kms-modetest auto 120
```

Use `auto` with a single connected DisplayPort output or specify a DRM
connector name such as `DP-2`. Duration is 1–900 seconds. Type q and
Return to stop early. The probe creates an XRGB8888 dumb buffer with
eight color bars, a grayscale strip and white border. It requests
1920×1080 progressive near 59.94 Hz. It does not initialize a Vulkan
ICD, Qt scene or Wine. Check the kernel log for repeated link training
failures. A driver without CRTC_GET_SEQUENCE reports the counter as
unavailable. The interrupt counters do not measure displayed frames.
A stalled driver call can delay exit. Send SIGTERM to the probe for
Ready's emergency release path, never SIGKILL. Verify
`openpci_released=1` or `termination release released=1`.

```sh
clang -std=c11 -IEngine/Backend/src -Wall -Wextra -Werror Engine/Backend/tests/kms_pattern_test.c -o "$work/pattern"
"$work/pattern"
```

### Optional receiver diagnostics

The AUX path checks the receiver before configuring a display. On the
selected NVIDIA DP port it requests D0 from D3 or D3 AUX, then verifies
the reply. Output and interface scale can change without starting another
LKL kernel. A physical GPU change requires a fresh process.

The AUX command layout follows the NVIDIA 620.85.02
`ctrl0073dp.h` interface in the [pinned driver](../Engine/NVIDIA/source.json).
The D0 handshake follows [DRM DP link power-up](https://github.com/torvalds/linux/blob/8abc1c8badc11c859bb4ba43211611347e59c55c/drivers/gpu/drm/display/drm_dp_helper.c).
For NVIDIA DP, Ready uses the selected SOR's DP_GET_CAPS response and
the sink's DPCD DSC_SUPPORT, DSC_REV and FEC_CAPABILITY registers. It reads
DSC_ENABLE and FEC_CONFIGURATION after the first commit and again when
the link settles. A negative value means unknown. FEC readiness and DSC
capability alone do not establish that the stream is compressed. NVKMS
selects compression automatically. Ready never writes the decoder state.
Set `READY_DISPLAY_READ_INPUT=1` for one read-only MCCS input query per
mode setup. An unsupported or unverified reply gives -1.

On AMD, `READY_DISPLAY_AUX_DIAGNOSTICS=1` also logs the sink's DSC
support, decoder enable, FEC capability and FEC readiness after the
commit and on stable attachment. Ready locates the selected connector's
`drm_dp_auxN` child registered by `amdgpu_dm_connector_late_register`
and reads its DPCD offsets through a read-only LKL descriptor. Failed
reads give -1. This does not query the GPU encoder or force DSC.
NVIDIA RM controls are specific to NVIDIA.

For direct SST, DPCD lane alignment alone is insufficient. The first
receive port must also indicate stream synchronization. Ready resets
the optional DRM link-status property to GOOD as part of the atomic
modeset to request recovery. See the [DPCD definitions](https://github.com/torvalds/linux/blob/8abc1c8badc11c859bb4ba43211611347e59c55c/include/drm/display/drm_dp.h)
and [DRM connector properties](https://docs.kernel.org/gpu/drm-kms.html#standard-connector-properties).
Link status cannot prove that the panel is displaying a picture.

Run the session tests without connecting a display.

```sh
clang++ -std=c++17 -Wall -Wextra -Werror -pthread Engine/Host/DisplayLibrary/tests/display_link.cpp -o "$WORK/display-link"
"$WORK/display-link"
clang -std=gnu11 -Wall -Wextra -Werror -IEngine/Backend/src \
  Engine/Backend/tests/drm_dp_test.c Engine/Backend/src/ready_display_state.c -o "$WORK/drm-dp"
"$WORK/drm-dp"
```

The renderer selection test uses simulated Vulkan and KMS capabilities.
On an Apple silicon build host with Qt 6.7.3, set `VULKAN` to the
Vulkan build directory containing `include/vulkan` and run the following.

```sh
qt=/opt/homebrew/opt/qt
host=Engine/Host
clang -O2 -isystem "$VULKAN/include" -c "$host/DirectVulkan/ReadyDirectVulkan.c" -o "$WORK/direct.o"
clang++ -O2 -std=c++17 -include arm_acle.h -F"$qt/lib" -Wl,-rpath,"$qt/lib" \
  -I"$qt/include" -I"$qt/include/QtGui/6.7.3/QtGui" -I "$VULKAN/include" \
  -I"$host" -I"$host/DirectVulkan" -IEngine/Backend/src -ISources/ReadyHostedView/include \
  -framework QtCore -framework QtGui -framework QtQml -framework QtQuick \
  -framework CoreFoundation -framework Security \
  "$host/DisplayLibrary/tests/drm_route.cpp" "$host/DisplayLibrary/ReadyLibraryChannel.cpp" \
  Engine/LinuxWine/vulkan/ReadyLinuxVulkan.cpp "$WORK/direct.o" -o "$WORK/drm-route"
"$WORK/drm-route"
```

The names and the order of the outputs (`DP-2`, `HDMI-A-1`, `DVI-D-1`) come from the
backend. This test gives it a synthetic DRM device; `KERNEL` is the kernel build directory.

```sh
clang -std=gnu11 -Wall -Wextra -Werror -Wno-unused-parameter -DLKL_HOST_CONFIG_POSIX \
  -DLKL_USER_PAGE_SIZE=65536 -DREADY_DISPLAY_LIBRARY_BUILD -I"$KERNEL/lkl/include" \
  -IEngine/Backend/src -IEngine/Host/DirectVulkan \
  Engine/Backend/tests/kms_connectors_test.c -o "$WORK/connectors"
"$WORK/connectors"
```

What the owner does when an HDMI monitor stays black is tested with a synthetic receiver.

```sh
clang -std=gnu11 -Wall -Wextra -Werror -Wno-unused-parameter -DLKL_HOST_CONFIG_POSIX \
  -DLKL_USER_PAGE_SIZE=65536 -DREADY_DISPLAY_LIBRARY_BUILD -I"$KERNEL/lkl/include" \
  -IEngine/Backend/src -IEngine/Host/DirectVulkan -IEngine/Backend/SharedLKL \
  Engine/Backend/tests/scanout_receiver_test.c -o "$WORK/receiver"
"$WORK/receiver"
```

For physical validation use a Radeon with one DP or HDMI monitor and first
run the standalone pattern above. Then check normal library startup,
monitor sleep and reattachment in the same process, and a clean release.
Keep the PCIe enclosure connected for the entire session.

Ready requests fixed refresh on the NVIDIA external output. The NVKMS
modeset disables G-SYNC and Adaptive-Sync and checks the driver's reply
before accepting the mode.

While the overlay is visible, Qt samples the game image on the eGPU and
applies its Gaussian blur to the live backdrop. Once it closes, the next game
frame goes straight to KMS again.

## The complete app

The published Ready has every optional part, all built from one revision of this repository:
the engine with the library for the monitor of the card, the Linux Wine, the browser, and the
native Steam, Epic and Xbox engines. Everything comes from the pins in `Engine/*/source.json`,
`Engine/LinuxWine/client-libraries.json` and
`Scripts/*.lock.json`. No earlier Ready is needed.

```sh
# READY_ENGINE_PROFILE: a development provisioning profile, see above. QT: the Qt prefix.
WORK=$PWD/Build/EngineWork OUT=$PWD/Build/Engine
python3 Scripts/build_engine.py --work "$WORK" --output "$OUT" --qt "$QT"
```

With `--qt` the last steps are `display` and `resident`. The result is
`$OUT/resident/ReadyEngine.app`: the host with the payload, the Qt module and the client of the
library. A later build can repeat single steps: `--steps windows,resident` for a new DXVK,
`--steps radv,resident` for a new RADV patch, `--steps shared,display,resident` for a change of the
GPU service, `--steps kernel,nvidia,shared,display,resident` for a kernel patch.

Then prepare the other parts, each with its own guide:

| Part | Guide | Result |
|---|---|---|
| Linux Wine | [Linux Wine](../Engine/LinuxWine/README.md#reproduce-locally) | `R` |
| Browser | [WebKit integration](WEB_APPS.md) | Included in the launcher |
| Steam | [Native Steam engine](#optional-native-steam-engine-on-apple-silicon) | `READY_STEAM_DEPS_DIR`, `READY_STEAM_FRAMEWORK_DIR`, `READY_STEAM_WINDOWS_DEPS_DIR`, `READY_STEAM_WINDOWS_HOST` |
| Epic | [Native Epic engine](#optional-native-epic-engine-on-apple-silicon) | `READY_EPIC_FRAMEWORK_DIR` |
| Xbox | [Native Xbox account](../Engine/ReadyXbox/README.md) | Built from its pin by `build.sh`. `READY_XBOX_CLIENT_ID` for the sign-in |

```sh
READY_QT_DIR="$QT" ./build.sh --resident-engine "$OUT/resident/ReadyEngine.app" --linux-wine-runtime "$R"
```

`--resident-engine` also accepts an earlier complete Ready.app built from the same engine sources.
Its Linux Wine is reused unless `--linux-wine-runtime` supplies a new one, and
`--reuse-bundled-stores` can keep its store tools. This only saves time. The packager warns when a
reused Linux Wine does not match the pins of this revision.

### Size and debug information

Before signing, [strip_debug.py](../Scripts/strip_debug.py) uses `llvm-strip` from
`brew install llvm` to remove debug information from Linux and Windows files. What stays:

- function names, so that a crash or a profile can still be read
- everything a loader maps, compared byte for byte with the original. A file that would change stays as it was built
- files that a receipt in the app names by SHA-256, and all of NVIDIA's, whose licence allows only unmodified files

For development, `--development` keeps the debug information:

```sh
READY_QT_DIR="$QT" ./build.sh --development --resident-engine "$OUT/resident/ReadyEngine.app" …
```

It needs inputs that still have it. A lighter app given as `--resident-engine` has already lost it, while the outputs
of the single steps keep it. The addresses are the same in both kinds of app: to read an address of the lighter one,
use the file with the same name in those outputs.

### Qt

Ready ships Qt 6.7.3 ([qt.lock.json](../Scripts/qt.lock.json)), in the build that Homebrew made of
that archive. The client uses Qt's private RHI and Vulkan headers, so the build refuses any other
version. Homebrew now installs a newer Qt. Its 6.7.3 formula can be taken from the history of
homebrew-core:

```sh
brew tap-new "$USER/ready" && brew tap --force homebrew/core
brew extract --version=6.7.3 qt "$USER/ready" && brew install "$USER/ready/qt@6.7.3"
QT="$(brew --prefix)/opt/qt@6.7.3"
```

These commands compile Qt and have not been run for the last build, which used the package
already installed. Qt built by hand from the pinned archive should do as well (not tried): it needs the
modules `qtbase`, `qtshadertools`, `qtdeclarative` and `qtsvg` with Vulkan enabled. While packaging, Ready
writes the version, license, source and SHA-256 of Qt and of every library that comes with it to
`Contents/Resources/ReadySupport/THIRD_PARTY_BINARIES.md`. The list of the last build is in
[QT_LIBRARIES.md](QT_LIBRARIES.md).

## Optional Linux Wine runtime

Ready ships the Wine 12 profile: `build_wine.py --vulkan --wow64 --wine12-preview`. For the complete Linux package, pass `--wow64` to both `Engine/LinuxWine/build_wine.py` and `Engine/LinuxWine/build_probes.py`. This adds the Windows i386 helpers to the x86-64 Linux guest. Keep the 64-bit Unix runtime and Vulkan bridge. The build validates the PE machine types and records `windowsArchitectures` in the packaged Linux receipt. Omit the option for the original x64-only package. The Darwin Wine runtime is built independently. When supplying a new `--linux-wine-runtime`, use the clean `ReadyEngine.app` from `Engine/Host/build.py` as `--resident-engine`. A previously assembled Ready.app already carrying the Linux module will fail the duplicate file check. Keep that bundle intact for rollback.

Place the locked Wine Mono binary archive at `DIR/wine-mono.tar.xz` alongside `graphics.tar.xz`. The [Linux Wine recipe](../Engine/LinuxWine/README.md#reproduce-locally) shows how to obtain both. Packaging verifies the archive and notice, then adds a shared CLR under the read-only Wine installation. Keep the corresponding source archive named in the lock for distribution. Reusing an old resident bundle without refreshing its Linux payload preserves its existing runtime. Rebuild the display module and supply the new payload to upgrade managed launcher support.

### Windows compatibility components

The Darwin Wine build and the resident app packager stage Wine Mono 11.3.0
for ARM64, x86 and x64. The x64 Linux profile keeps the Mono version pinned
for its Wine build: 11.3.0 for the Wine 12 profile. Both packagers stage Wine Gecko 2.47.4 for Windows x64
and for x86 when the runtime includes 32-bit Windows support. Wine Gecko
2.47.4 has x86 and x64 upstream builds. Darwin prefix preparation enables
MSHTML for x86 titles. The x64 Darwin test currently faults during OLE
initialization before MSHTML starts. The x64 archive is still available
to applications that load MSHTML at runtime.

The build downloads the pinned, unmodified archives once and validates the
size, SHA-256 and license notices. Set `READY_WINE_ADDONS_CACHE` to reuse a
local mirror or build offline after populating the cache. Staging writes to
the new build only. A nonresident package made from an existing signed
engine uses the add-ons that were installed when that engine was built.
Running a title can use the installed shared libraries from its own prefix.

| Component | Purpose and installation source |
|---|---|
| Wine Mono | Compatibility with .NET Framework applications and MSI custom actions. Signed packaging records the bundled version. |
| Wine Gecko | Wine's MSHTML implementation for x86 and x64 applications. |
| Microsoft Visual C++ | The v14 runtime covers apps built with VS 2017 through VS 2026. Older families can be installed side by side from Microsoft or the publisher's redistributable. |
| DirectX legacy components | Publisher installers or Steam Common Redistributables provide legacy D3DX, XInput and XAudio libraries requested by individual games. |
| Native .NET, XNA, OpenAL, PhysX and WebView2 | Application-specific components. Use the architecture and version declared by the publisher. Native .NET Framework and Wine Mono require their own prefix configuration. |

The installer and update integration for commercial redistributables is
tracked separately from the shared Wine add-ons. The signed Ready bundle
includes the add-on source references and license notices. [Wine add-on lock](../Scripts/wine_addons.lock.json) · [Microsoft Visual C++](https://learn.microsoft.com/en-us/cpp/windows/latest-supported-vc-redist/) · [Valve Common Redistributables](https://partner.steamgames.com/doc/features/common_redist) · [Epic Game Prerequisites](https://dev.epicgames.com/docs/epic-games-store/services/game-prereqs-installer?lang=en-US)

`python3 Scripts/prepare_windows_redistributables.py --cache DIR` fills an
external cache from Microsoft's version-specific download URLs. The lock
covers v14 for ARM64, x86 and x64, the x86 and x64 packages for VC++ 2005,
2008, 2010, 2012 and 2013, DirectX June 2010 and the .NET Framework 4.8.1
offline installer. The package and timestamp
signatures were verified before pinning their SHA-256 digests. The cache
is a local build and testing input. [Microsoft package lock](../Scripts/windows_redistributables.lock.json)

The development option `--linux-wine-runtime DIR` stages a locally built Linux guest host, Wine x64, a clean Debian amd64 root and the pinned Apple D3D11 renderer subset. It works with `--engine` and `--resident-engine`. Rebuild the resident display module from the same revision. The [Linux Wine guide](../Engine/LinuxWine/README.md) covers the optional signed 4 KiB module, offline fixtures and OpenPCI queue test. Only a resident host receives the module from `build_resident.py`. The original 16 KiB in-process runner remains a separate one-shot test.

For in-process resident Vulkan, pass `--zig "$ZIG" --vulkan "$VKSDK" --mingw "$MINGW"` to `build_resident.py`. Keep `libvulkan.so.1`, `vulkan.json`, `libcuda.so.1`, `cuda.json`, `ready-child`, `ready-filter.exe` and `resident-child.json` next to the module and its receipt in the runtime's host directory. The Vulkan step can also read the exported `MINGW` directory. To refresh the private and joined Wine handoff separately, run `python3 Engine/LinuxWine/build_child.py --zig "$ZIG" --mingw "$MINGW" --output "$R/host"`. Rebuild `Scripts/build_display_library.py --resident-module` and `Engine/Host/build.py` from the same revision before packaging with `--resident-engine` and `--linux-wine-runtime`. A frontend-only rebuild reuses native defaults from the input app. The packager warns when reusing an older Linux display, presenter or child helper. The packager verifies the guest library against the reviewed bridge sources. Use `Engine/LinuxWine/test_titles.py` with private offline fixtures to check consecutive Win64 launches. Do not include test executables or launch plans in the bundle.

For in-process Apple D3D11 add the `build_apple.py` step from the [Linux Wine guide](../Engine/LinuxWine/README.md#resident-apple-d3d11). Keep its library, notice and receipt together. This requires the signed 4 KiB module and the resident display library. The test bundle uses Ready's window, WSD, DXMT and an in-process Neptune server. The library uses the pinned local DXMT framework supplied by the existing optional archive.

## Bundled store tools

The build prepares ARM64 CPython for GOG, Amazon and installers. ReadySteam and ReadyEpic use their compiled C++ engines.

A signed resident build of the same engine revision can supply the engine, graphics and Linux Wine assets. Use `./build.sh --resident-engine /path/to/Ready.app` with a trusted, signature-verified input. Without such an app, make the input with the commands in [The complete app](#the-complete-app). Only reuse an application whose engine and display sources match this checkout. The frontend and store payload are rebuilt.

For a separate signing Mac, append `--stage-for-signing` and transfer the staged app while preserving symlinks and modes. The staging directory is unsuitable for distribution. Use the same team identity as the resident executable and retain its provisioning profile. On the signing Mac run the first command below. Test the final image from a relocated path on a registered Mac with the second command.

```sh
python3 Scripts/sign_ready.py Build/Unsigned/Ready.app --identity "$READY_SIGN_IDENTITY"
python3 Scripts/test_bundled_stores.py /path/to/Ready.app
```

The test checks the signed frontend, inventory, native services, store adapters and Python installers without a personal account.

## Native Steam engine on Apple Silicon

[Engine/ReadySteam/build.py](../Engine/ReadySteam/build.py) builds the [ReadySteam sources](../Engine/ReadySteam/README.md), runs their tests and writes a receipt, `ready-steam.json`, with one hash of the sources beside the product. `build.sh` runs it when the receipt names other sources, and packaging stops on a component of other sources. The pinned dependencies are built first where they are missing.

```sh
python3 -B Engine/ReadySteam/build.py            # --check only says whether the build is current
swift test --package-path Engine/ReadySteam/Bindings/Swift
swift build --product ReadyLauncher
swift build -c release --product ReadyLauncherUI
swift test
```

The products go to `Build/ReadySteam/darwin-arm64` and the dependencies to `Build/ReadySteamDeps/darwin-arm64`. Set `READY_STEAM_FRAMEWORK_DIR` and `READY_STEAM_DEPS_DIR` for other places, and `--work` for CMake's folder. To build the dependencies alone on another disk, pass `--cache-dir`, `--work-dir` and `--output-dir` to `Engine/ReadySteam/Tools/build_deps.py`.

The Windows x64 process for Wine requires the project's LLVM-MinGW toolchain. This builds a PE with statically linked dependencies. The pinned Windows protobuf patch selects portable initialization for PE/COFF. The Windows worker and the Darwin IPC worker are distinct executables.

```sh
export READY_LLVM_MINGW_BIN="$MINGW/bin"
export PATH="$READY_LLVM_MINGW_BIN:$PATH"
export READY_STEAM_WINDOWS_DEPS_DIR="$PWD/Build/ReadySteamDeps/windows-x64"
python3 -B Engine/ReadySteam/build.py --preset windows-x64
export READY_STEAM_WINDOWS_HOST="$PWD/Build/ReadySteam/windows-x64/ReadySteamHost.exe"
```

Run the resident build above with these environment variables, including `READY_EPIC_FRAMEWORK_DIR` for the Epic framework. Use a newly assembled owner and the matching Linux package. The build verifies the PE format and adds the binary, its receipt and the corresponding sources and notices. Only the optional executable selected via `READY_STEAM_WINDOWS_HOST` is added. Rebuild the store tools after changes to their inputs. Use an existing short, writable, private test directory for `T`.

```sh
./build.sh --resident-engine "$ENGINE" --linux-wine-runtime "$R"
APP="$PWD/Build/Ready.app"
python3 -B Scripts/test_bundled_stores.py "$APP"
python3 -B Scripts/test_steam_native_worker.py
python3 -B Engine/LinuxWine/test_steam_cpp_worker.py --app "$APP" --work "$T"
python3 -B Engine/LinuxWine/test_steam_service.py --app "$APP" --work "$T" --native-worker
```

The last two commands are offline, require the packaged native x64 worker and load no Valve libraries. The service test runs against the signed resident entry point with empty external mount directories. The guest cannot use the network. A build without the optional worker still supports the classic path.

The build requires the native x64 worker. Set `READY_STEAM_WINDOWS_HOST_X86` to the corresponding windows-x86 executable for 32-bit games.

## Native Epic engine on Apple Silicon

Build [ReadyEpic](../Engine/ReadyEpic/README.md) before the launcher. It uses the same pinned JSON headers and license as ReadySteam and the macOS system transport. Set `READY_EPIC_FRAMEWORK_DIR` for SwiftPM and `build.sh` if building the framework outside `Build/ReadyEpic/darwin-arm64`.

```sh
cmake -S Engine/ReadyEpic --preset darwin-arm64
cmake --build Build/ReadyEpic/darwin-arm64 --parallel 2
ctest --test-dir Build/ReadyEpic/darwin-arm64 --output-on-failure
swift test --package-path Engine/ReadyEpic/Bindings/Swift -j 2
swift build --product ReadyLauncher -j 2
```

The staged app includes the ReadyEpic framework linked by SwiftPM. Configure [native OAuth](../Engine/ReadyEpic/README.md#epic-browser-and-device-authentication) before signing in.

## Optional interface sounds

The packaging recipe renders Pebble, Crest and Lantern with system WebKit
from a checksum-verified React Bits source commit. Pebble back is rendered
at −7 semitones. If the source or renderer is unavailable, the build
continues without the cues. Set `READY_INTERFACE_SOUNDS=0` for an explicitly
silent build. The app resources include the sounds’ upstream notice when the
render succeeds. [Source and licensing details](../THIRD_PARTY_NOTICES.md#optional-interface-sounds)

## Setup lettering

Building the app requires Qt's `qsb` and WebKit for the setup artwork.
The build fetches the pinned Metallic Paint component and its license
from the same revision as Color Bends. For an offline build, point
`READY_METALLIC_PAINT_DIR` to a directory with `MetallicPaint.jsx` and
`LICENSE.md` from that revision. Both inputs are checked before use.
The resulting depth map, compiled Metal source and license are included
in the signed app. No website is loaded during setup.

## Color Bends backdrop

A normal build fetches the Color Bends fragment and license from the same
verified React Bits commit as the sounds. Ready compiles the violet preset
for the Apple GPU and the Qt Vulkan client. To use the matching local Metal
export instead, set `READY_COLOR_BENDS_DIR` to a directory containing
`ColorBends.metal` and `LICENSE-react-bits.md`. This path verifies both
files and converts the supplied Metal fragment to GLSL for Qt. To build
offline without the export, set `READY_COLOR_BENDS_DOWNLOAD=0`. The built-in
shader is independent and uses the same palette on both renderers.

Both shaders are turned by a quarter from the original preset. Noise stays
below one 8-bit step: it prevents banding in dark gradients without visible
grain. Every library item has a stable `mood` (`BackdropMood`) that shifts
the hues and the width and softness of the bands. Angle, scale and frequency
never change: the shader adds a constant to its coordinates before it scales
them, so another value would move the whole picture, often to an empty, black
part. For the same reason the clock swings within the part of the cycle where
bands fill the picture (`CanvasColorBackdrop.drift`) instead of running on.
Selecting an item without artwork eases into its mood in 1.1 seconds. Reduce
Motion applies it at once. `Scripts/test_color_backdrop.py` compares the two
renderers and fails when any mood or phase leaves the picture mostly dark.

For a resident refresh select Qt with `READY_QT_DIR` so the packager can
run `bin/qsb`. Rebuild the external client and resident display module from
this checkout to include the background clock and logical viewport updates.
The Apple-only packager needs no Qt SDK. `READY_COLOR_BACKDROP_MOTION=0`
freezes the background for capture. `READY_COLOR_BACKDROP_PHASE` selects
a fixed point on the animation timeline.

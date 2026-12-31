# Wine

See the [optional Linux x86-64 prototype](../LinuxWine/README.md) for the separate development profile, GPU probe and current limits.

The default Ready engine runs Wine inside its own process. The Unix side is native
macOS arm64, Windows code is aarch64 or ARM64EC, and x86-64 game code is translated by FEX
(`Engine/FEX`). Upstream is Wine 12.0-rc1 (`source.json`); `patches/0001-ready-in-process.patch`
holds the engine changes and `patches/0002-ready-hosted-presentation.patch` (applied after it)
shows the game inside Ready's window:

| Area | Files | Change |
| --- | --- | --- |
| msync | `server/{inproc_sync.c,object.h,protocol.def,request*.h,trace.c}`, `dlls/ntdll/unix/{sync,server,thread}.c`, `include/wine/{msync_shm.h,server_protocol.h}` | Mach-semaphore synchronisation shared between processes. |
| Robustness | `dlls/ntdll/unix/signal_arm64.c`, `dlls/ntdll/signal_arm64ec.c`, `dlls/ntdll/unix/server.c`, `server/{mach,process,thread}.c` | SIGUSR2 context restore under FEX, unwind loops stopped, no fd-cache deadlock when a thread dies, Mach messages routed by sender, process termination that leaves time to release the GPU. |
| macOS details | `dlls/ntdll/unix/system.c`, `server/fd.c` | ARM64 CPU identification on macOS, mount-point reparse data. |
| Diagnostics | `server/{request,trace}.c`, `server/Makefile.in` | `WINESERVER_STATS=<seconds>`: server load by request type. |
| Screen | `dlls/winemac.drv/*`, `dlls/win32u/sysparams.c` | `READY_WINE_SCREEN`: Wine sees the Mac panel in real pixels or the external GPU's monitor; display modes are emulated on top. |
| GPU identity | `dlls/win32u/{d3dkmt,sysparams,win32u_private}.c` | The Vulkan GPU that renders is the Windows adapter, also for processes without Vulkan. |
| FEX and CUDA | `loader/wine.inf.in`, `configure.ac`, `configure`, `dlls/nvcuda/*` | FEX registered as the x86-64 and x86 emulator; `nvcuda` (from wine-nvcuda, see `dlls/nvcuda/LICENSE.nvcuda.md`) for NVIDIA GPUs. |

| Hosted presentation (0002) | `dlls/winemac.drv/{ready_hosted.m,ready_hosted_input.m,ready_hosted_mouse_motion.h,ready_wine_hosted.h}`, `dlls/winemac.drv/{cocoa_app,cocoa_main,cocoa_window}.m`, `dlls/winemac.drv/{macdrv_main,mouse,window}.c`, `dlls/winemac.drv/macdrv_cocoa.h` | Only when Ready starts the game with `READY_WINE_HOSTED=1` and its hosted-game service and nonce: every process of the session has no Dock icon and never activates, and Wine's windows are ordered logically (never on the desktop). In the process whose image is `READY_WINE_HOSTED_PE`, Vulkan surfaces of top-level windows render into one offscreen `CAMetalLayer` whose `CAContext` goes to Ready through `READY_WINE_HOSTED_BRIDGE` (`NativeEmbedding/ReadyWineHostedBridge.m`, bundled in `ReadyEngine.app/Contents/Frameworks`); Ready shows it with `CALayerHost` and sends keyboard, mouse, focus and its view size back. The cursor is virtual (position, clipping, visibility go to Ready). On the GPU's own monitor (`READY_VULKAN_PRESENT=display`) the window keeps the monitor's size and Ready's view stays black. |
| Waits and real identity (0004) | `dlls/ntdll/unix/{sync,signal_arm64}.c`, `dlls/ntdll/unix/unix_private.h`, `dlls/win32u/{d3dkmt,sysparams}.c`, `dlls/win32u/win32u_private.h`, `dlls/amd_ags_x64/*`, `configure.ac`, `configure` | msync: a wait that SIGUSR2 abandons (SetThreadContext on a thread inside a syscall) drops its registrations, and nested waits are told by the signal stack. The registry reports the real driver version from Vulkan (NVIDIA in Windows form, AMD as RadeonSoftwareVersion = Mesa). `amd_ags_x64` from Proton (`dlls/amd_ags_x64`, branch proton_10.0, LGPL; `amd_ags.h` is AMD's, MIT) without its libdrm Unix side, reporting the real Mesa RADV version; the engine loads it instead of the copy games ship on AMD GPUs (`amd_ags_x64=b`). |

Patch `0010-ready-controller-bus.patch` connects Wine to Ready's virtual controllers, see
[Controllers](#controllers).

Patches `0011-cache-memory-queries.patch` and `0012-defer-suspend-during-thread-init.patch` are
described in [Memory calls and suspended threads](#memory-calls-and-suspended-threads).

Patch [0013](patches/0013-darwin-write-watch.patch) speeds up software `NtGetWriteWatch`
on Darwin ARM64. It scans protection bytes in groups of 16 under the virtual memory lock.
A reset only spans the first and last pages actually returned. The kernel path and the
reset path with write exceptions keep Wine's original implementation. The
[write-watch test](tests/write-watch.c) checks partial result sets, unaligned ranges,
repeated writes, decommitted memory and read-only protections. See the
[build and test commands](../../Docs/BUILD_READY_STACK.md#direct3d-12-uploads-on-external-cards).

The build also stages the shared [Wine network policy](../../Docs/WINE_NETWORK.md)
in the Darwin socket paths of wineserver and ntdll.

`build.py` clones the tag, applies the patches in order, and builds and installs Wine
from the pinned source. It needs Xcode, Homebrew
`llvm` (clang for the macOS side), `bison` and `flex` from Homebrew, the pinned llvm-mingw,
and the FreeType, GnuTLS and SDL2 installation built by `Engine/Dependencies`.

## Vulkan mappings in 32-bit Windows programs

Wine 12 reserves a low Windows address and asks the Vulkan ICD to put a
mapping there. In Ready the isolated Linux driver can replace only an address
that it reserved itself. On the RTX 2080 Ti the first 12 MiB D3D12 mapping
failed with `VK_ERROR_MEMORY_MAP_FAILED`. In the in-process backend a fixed
mapping could also collide with Wine's reservation in the Darwin MMU.

[Patch 0014](patches/0014-darwin-wow64-vulkan.patch) lets the ICD map the allocation at
its usual address. Inside the same process, Wine shares those pages with its own
low reservation using `mach_vm_remap` without copying or inheriting the view.
The address always comes from `NtAllocateVirtualMemory` with Wine's WoW64
limit. Neither the driver's fixed-address checks nor LKL's list of reservations
change. Wine releases the low view before unmapping the original, including
when the application frees mapped memory.

The whole allocation must fit below the limit, even for an offset map. For a
host-visible buffer that ends inside a page Wine asks the ICD for that entire
last page, while checking the application's range against the requested size.
Imports and allocation types with exact sizes retain their original sizes.
Wine refuses a view that would include part of a neighbouring allocation,
start between host pages or lack read/write permission. The existing external
host memory path and 64-bit mappings keep their own handling.

Use the directory containing `wine/` and `obj/` from the patched Wine build
for `WINE_BUILD`. The [CPU test](tests/wow64-vulkan.c) calls the patched map,
unmap and free functions with a simulated ICD. It translates the low address
to a private reservation in the test process and exercises the real Mach page
sharing. It covers sizes from one byte to 12 MiB, offset maps, repeated use,
range checks, failed reservations, bad source pages and release failures.

~~~sh
python3 -B Engine/Wine/tests/test_wow64_vulkan.py --wine-build "$WINE_BUILD"
~~~

The [Linux Wine bridge](../LinuxWine/README.md#32-bit-windows-vulkan-mappings)
can be tested in the same command with `--vulkan "$VULKAN"`.

## Shared audio output on Darwin

[Patch 0015](patches/0015-darwin-audio-period.patch) keeps the current device
buffer size when opening shared WASAPI output. For example, 512 frames at
44.1 kHz correspond to 557 client frames at 48 kHz. Applying 557 to the
device instead made each subsequent open request a longer period. The
client period is expressed in client frames. Its ring holds at least one full
device pull converted to the client rate, plus one client period. The
[maximum latency](https://learn.microsoft.com/en-us/windows/win32/api/audioclient/nf-audioclient-iaudioclient-getstreamlatency)
accounts for both the hardware rate and the longer of those two periods.
Capture and exclusive mode retain their previous period negotiation.

An early notification can arrive before a full period is available. The
[spatial client](https://learn.microsoft.com/en-us/windows/win32/api/spatialaudioclient/nf-spatialaudioclient-ispatialaudioobjectrenderstreambase-beginupdatingaudioobjects)
limits its update size to the free frames reported by the render endpoint.
A full endpoint accepts an empty update without reserving or releasing a buffer.

[Patch 0016](patches/0016-darwin-audio-clock.patch) looks up the optional
`ready_wine_audio_clock_v1` provider once per render stream. Successful
WASAPI releases pass the number of frames committed. The Core Audio
callback passes the Mach timestamp of the first frame when valid, the
queue depth before the pull and the complete output buffer, including
silence on underrun. A spatial mix uses float planes at the source channel
count. Regular PCM uses the interleaved layout of the client.

The host can adjust this output in place. The client's ring offsets,
padding and audio clock keep counting the original frames. Stop pauses
the adjustment, reset clears it, and disposal releases the context after
the last render callback. Core Audio converts to the output device rate
while the callback stays at the client rate. A missing provider or
unsupported format leaves Wine's output unchanged. The callback never
does symbol lookup or opens a device.

[Patch 0017](patches/0017-darwin-audio-events.patch) ties shared, event-driven
render notifications to Core Audio pulls when the requested period matches
the hardware period within one client frame. The device period must be
4–40 ms. Capture, loopback, exclusive mode, adjusted sample rates and other
periods retain Wine's existing timer. Set `READY_CA_PULL_EVENTS=0` before
launching a new process to compare with that timer.

The callback posts at most one pending wake through a Mach semaphore.
Wine's existing event thread delivers the Windows event. With a full
client period left in the ring, allowing one frame of conversion rounding,
the thread targets half a device period after the pull. A low queue or
irregular pull requests immediate delivery. Scheduling can make delivery
later than requested. The callback never waits for the event thread.

After two periods without a pull, timed events keep the client running
until the next pull. A change in pull size beyond one client frame, three
consecutive intervals outside 75–125% of the expected period or a wait
failure restores Wine's timer until the stream is reopened. Stop suppresses
delivery and leaves submitted audio intact. Close wakes and joins the
event thread before releasing the callback and its semaphore.

A silent 48 kHz stereo test on a 44.1 kHz, 512-frame output kept 1,114
client frames queued. In one comparison the independent timer left 44
pulls short by one frame each out of 1,154. The new path supplied all
643,100 requested frames. The test counted frames at the callback and
used isolated instrumentation to suppress hardware changes and sound.
Actual output latency also depends on the client and device.

The [tests](tests/test_darwin_audio.py) compile both implementation files
from the configured Wine revision. They substitute HAL properties and a
COM endpoint, so they open no output device and do not require a GPU.

~~~sh
python3 -B Engine/Wine/tests/test_darwin_audio.py --wine-build "$WINE_BUILD"
~~~

## Apple's D3DMetal

D3DMetal comes with Apple's Game Porting Toolkit (4.0 beta 4 and later have the ARM64X libraries this Wine can load).
It is not part of Ready, which downloads it during its setup, see [Renderers](../../Docs/RENDERERS.md). Wine needs four
changes for it, and the first three do nothing without it:

- [0018](patches/0018-darwin-d3dmetal-window-table.patch) exports the `macdrv_functions` table of CrossOver's Mac
  driver, all 24 entries, with its 120-byte window data. D3DMetal finds it in the process and uses it for windows,
  Metal views, blocks on the main thread, the registry and user32. What it gets as a Metal view is an `NSView` of the
  window, because D3DMetal reads its frame, and a new one for each swapchain. In a window that Ready hosts, Ready's
  bridge sees the layer first: from then on D3DMetal calls the `nextDrawable` it found. A callback that D3DMetal
  passes in, as for the list of monitors, is macOS code, so it runs on the Unix side and never through user32.
- [0019](patches/0019-darwin-suspend-in-host-code.patch) lets a thread that is suspended inside macOS code go on
  there. D3DMetal's ARM64EC code calls Metal without a syscall frame, and Wine resumed such a thread in the x86-64
  emulator, which then ran macOS code.
- [0020](patches/0020-dll-path-prepend.patch) reads `WINEDLLPATH_PREPEND`: folders searched before Wine's own.
- [0021](patches/0021-arm64ec-code-map-limit.patch) keeps `RtlIsEcCode` inside its map. An error in macOS code is
  unwound without unwind data; Wine then failed again at each step and the program hung instead of ending.

The [test](tests/test_d3dmetal.py) uses none of Apple's files. It asks the table for what D3DMetal asks, draws with a
cached `nextDrawable`, replaces the swapchain, suspends a thread in macOS code some thousand times, ends a program with
an error there, and switches a prefix to a stand-in toolkit and back. It opens a window for a moment and never starts an external GPU.

~~~sh
python3 -B Engine/Wine/tests/test_d3dmetal.py --app ReadyEngine.app --prefix PREFIX --tools LLVM_MINGW/bin
~~~

## Controllers

With `READY_INPUT_BUS` (`shm:/name` or `file:/path`) in the environment, the pads of Windows
programs are those that Ready publishes on the shared memory of
[`ready_input_protocol.h`](../../Sources/ReadyInput/include/ready_input_protocol.h). Wine carries
a verbatim copy, and `build.py` stops when the two differ. Without the variable the SDL and IOHID
backends work as before.

| Part | Change |
| --- | --- |
| `dlls/winebus.sys/bus_ready.c` | One real-time thread sleeps on the bus and turns each report, in order, into a HID report: Xbox 360 (through winexinput, as Wine's other gamepads), DualShock 4 or DualSense (the USB descriptor, input, feature and output reports of the real ones, on interface 3). Output goes back as bus feedback. A new generation or identity replugs the device. When the owner closes the bus, or dies (found within 0.5 s), the pads go neutral and are unplugged. The bus may appear later. |
| `dlls/winebus.sys/{main,bus_iohid}.c` | The SDL and udev threads do not start. IOHID starts without its device manager and opens only the registry entries in `ready_input_bus.others`: the wheels and flight sticks that Ready looked at and left alone. No bus, no list or no owner means no device. A physical pad is never opened, listed or looked up. dinput, winmm, raw input and Windows.Gaming.Input only know winebus devices. |
| PnP fixes in `ntoskrnl.exe`, `winebus.sys`, `winexinput.sys`, `hidclass.sys` | Upstream bugs that a fast replug hits, with any backend: a device that waited for its children to be enumerated was freed meanwhile (`winedevice.exe` crashed and took every HID device with it); devices unplugged before they were enumerated were never deleted and kept their name; a second unlink removed the next device of the same slot from the list. |
| `dlls/xinput1_3` (shared by `xinput1_1`, `1_2`, `1_4`, `uap`; `9_1_0` forwards) | Each module has a Unix library that reads and writes the bus on the calling thread: no wineserver, thread or lock. `dwPacketNumber` follows the gamepad (with the Guide button, which only ordinal 100 returns). User index = bus slot. Sony identities are not XInput devices. |
| `dlls/hidclass.sys` | For bus devices the report is queued by the thread that delivers it, so the driver has one thread switch and several server requests less per report. Reads complete before raw input is sent, also for other devices. |
| `server/thread.c` | With the variable set, wineserver's main thread has a fixed priority. With all cores busy a timeshare thread waited up to 0.1 s. |

Feedback stays as the game left it until it changes. A slot that Ready gives to another pad
needs a new `generation`. Every process of the session, services included, must start with the
same `READY_INPUT_BUS`: `winedevice.exe` reads it once and lives as long as wineserver does.

A game's own copy of a Microsoft XInput DLL does not work in Wine: it looks for the Xbox driver.
Wine's default load order already replaces it and keeps DLLs of other makers, which normally call
the system one. `WINEDLLOVERRIDES=xinput...=b` also skips those. `=n,b` loads the Microsoft copy
and loses the pads.

### Tests

[`tests/controllers`](tests/controllers) has a bus owner with scripted reports (`feeder.c`),
Ready's real service with a simulated pad (`service.c`), a Windows program (`probe.c`) and
`run.py`, which runs them against a prefix made for the test. Its `echo` test times a press until the rumble that answers it. Its `replug` test repeats random
plugs and identity changes (`--replugs`, `--seed`). `iohid.c` runs the IOHID backend against a
made-up IOKit, to check which devices it opens. The build commands are in the files.

Publish to the Windows program, 1 kHz, M4 with 10 cores, aarch64 probe at time critical priority,
microseconds:

| Path | Idle p50 / p99 | 10 busy threads p50 / p99 |
| --- | --- | --- |
| `XInputGetState` on the bus | 0.2 / 5.6 | 0.2 / 0.2 |
| `XInputGetState` through hidclass (as before, without the SDL part) | 48 / 60 | 8198 / 126032 |
| `ReadFile` on a DualSense, before the hidclass and wineserver changes | 274 / 349 | 132 / 110682 |
| `ReadFile` on a DualSense | 151 / 190 | 31 / 47 |
| `WM_INPUT` from a DualSense | 98 / 200 | 19 / 30 |

One stall of about 40 ms remains on the HID paths when wineserver writes a changed registry to
disk. The XInput path does not depend on it.

## Memory calls and suspended threads

Three costs and one deadlock, all outside any particular game. M4, x64 program under FEX, no GPU,
best of nine or more, nanoseconds:

| Call | Before | After |
| --- | --- | --- |
| `VirtualQuery`, region of 64 KB | 930 | 360 |
| `VirtualQuery`, 16 MB | 1150 | 370 |
| `VirtualQuery`, 256 MB | 4000 | 360 |
| `VirtualQuery`, 4 GB | 64000 | 370 |
| `VirtualProtect` | 1390 | 830 |
| `VirtualAlloc` + `VirtualFree` | 2740 | 1600 |

- **Signal mask.** Wine blocks its signals around every wineserver request and every use of its
  address space tables. The launcher binds its own `pthread_sigmask` there, to know who blocks
  SIGUSR2, and that one asked macOS for the mask twice more after every change: about six system
  calls per protected call. The new mask follows from the old one, so two are enough.
- **Memory queries (0011).** `VirtualQuery` walked one byte per 4 KiB page to the end of the
  region. The patch, written for Star Citizen by its Linux community and ported to Wine 12, keeps
  the last answer of every region until a protection changes. The Linux Wine applies the same file.
  Ready's port also asks the server again for a section that replaced a placeholder.
  A change before every query costs what it did.
- **Suspended threads (0012).** An x64 thread that was suspended while FEX set it up kept FEX's
  locks and blocked the whole process: 5 starts out of 30 of the test. It now stops when its setup
  is done.

In the Linux Wine the signal mask is a variable and costs no system call, so only the queries
change: 0.56 to 0.29 µs at 16 MB, 4.3 to 0.29 at 256 MB, 66 to 0.29 at 4 GB, and 7.6 to 0.97 per
query with four threads on 64 MB. The stress test blocks there as soon as it uses `TerminateThread`,
with and without the patch; suspended and rewritten threads pass.

In the Mac Wine what remains of a small `VirtualQuery` is the two system calls. A per-thread flag that defers the
signals could remove them; it has not been tried.

32-bit x86 programs can still block when one of their threads is suspended: FEX's WoW64 module
holds its lock around every memory call and does not tell Wine to wait. Patch 0012 does not cover it.

[`tests/memory-queries.c`](tests/memory-queries.c) measures the queries and hashes 200,000 random
operations and their answers; the hash must not depend on the patch.
[`tests/interrupted-calls.c`](tests/interrupted-calls.c) has the other costs (`cost`), a stress that
suspends, rewrites and terminates threads inside protected calls (`stress 20`), and a process that
ends while its threads are in them (`exit`, code 37). Both run in any prefix with `READY_WINE_GPU=0`.

## Easy Anti-Cheat Linux v1 compatibility review

Reviewed against Ready commit `34e36be712c3170c845574d78df7229f80df93cf` on
`engine/in-process`.

**The documented EAC Linux v1 route runs the Windows game under Wine or Proton in
a Linux environment.** It requires the publisher to enable support and use the
client module for that title. Valve's instructions for the Kamu SDK specifically
describe shipping the matching x86-64 Linux library alongside the Windows DLL.
Valve directs EOS publishers to Epic's separate instructions. Epic's macOS
support announcement covers native macOS game builds. Its Windows compatibility
route covers Wine and Proton on Linux. Psyonix confirms Rocket League support on
Linux and Steam Deck. [Valve's Proton guide](https://partner.steamgames.com/doc/steamhardware/proton) ·
[Epic's platform announcement](https://onlineservices.epicgames.com/news/epic-online-services-launches-anti-cheat-support-for-linux-mac-and-steam-deck) ·
[Rocket League publisher announcement](https://www.rocketleague.com/news/easy-anti-cheat-comes-to-rocket-league-on-pc-today/)

### Ready's execution boundary

- Ready compiles Wine's Unix side for `arm64-apple-darwin`. The launcher loads
  `aarch64-unix/ntdll.so` through macOS `dlopen` and calls `__wine_main` in the
  ReadyEngine process. FEX is built and packaged as Wine's ARM64EC and WoW64
  emulation modules. Their Unix libraries are Mach-O dynamic libraries built
  with `clang++ -dynamiclib`, despite the `.so` suffix. [Wine build](build.py#L65-L88) ·
  [Launcher](../Host/ReadyWineLauncher.m#L1897-L1931) · [FEX build](../FEX/build.py#L48-L67)
- ReadyGPU's LKL serves the Linux GPU drivers. Its user-space ELF loader requires
  `EM_AARCH64` and implements AArch64 relocations. The x86-64 Linux EAC module
  fails that architecture check. Windows x86-64 translation through FEX and
  this Linux AArch64 driver loader are separate execution paths.
  [ReadyGPU build](../Backend/build.py#L3-L7) · [ELF architecture check](../Backend/src/nvml_elf_probe.c#L3321-L3339) ·
  [LKL build](../Kernel/README.md#L1-L9)
- The documented Linux boundary contains the Wine Unix side, the Windows game
  it hosts, and the original EAC Linux client module. That environment provides
  the Linux ABI and the actual game process and thread view. The public vendor
  guides leave the internal PID layout unspecified and describe the protected
  game as part of the Linux Wine session. A module-only sidecar for a Darwin Wine
  game would require a separate publisher-supported contract.

### Evidence from Voile and MetalSharp

- Voile's published architecture places Linux x86-64 Wine, Rocket League and the
  original EAC module in the same Linux guest environment on LKD and FEX. Its
  report records activation and matchmaking, an initial disconnect while the
  online arena loaded, then a match that held after LKD performance fixes. These
  are Voile's reported results for its engine. [Architecture](https://github.com/Zagrios/voile-lkd/blob/624ffd0c4408c4718d76d899db7d699e57d6386d/docs/V1.md#L8-L32) ·
  [Reported results](https://github.com/Zagrios/voile-lkd/blob/624ffd0c4408c4718d76d899db7d699e57d6386d/docs/V1.md#L49-L68) ·
  [Online match follow-up](https://github.com/Zagrios/voile-lkd/blob/624ffd0c4408c4718d76d899db7d699e57d6386d/docs/V1.md#L119-L125)
- MetalSharp Wine 11.12 uses a second Wine built for Linux x86-64 and records
  removal of its earlier EAC module-only host. It reports ELDEN RING going
  online, Rocket League starting with EAC enabled, and Fall Guys playing. Its
  Steam client can stay on the macOS ARM64 Wine side while the protected game
  runs on Linux Wine with a separate prefix. [Release notes](https://github.com/metalsharp/MetalSharp-Wine/releases/tag/v11.12) ·
  [Pinned provenance](https://github.com/metalsharp/MetalSharp-Wine/blob/c81cfd18b69167d5c93567b1dde071a61dec694b/docs/PROVENANCE.md#L69-L100)

The reusable design is the separation of the launcher, store session, window
and input services, and host presentation from the protected game environment.
Voile and MetalSharp use their own graphics transports. An OpenPCI rendering
path for a Linux Wine guest would need a separate integration and validation.

The review stops at the documented Linux Wine boundary. A benign ELF loading or
IPC test would measure transport and lifetime only. Compatibility would require
a publisher-supported route for this configuration and an online session
admitted by EAC. A second Linux Wine or a VM changes Ready's required launch
architecture and needs a separate decision.

# OpenPCI

OpenPCI provides the macOS DriverKit extension for access to an external PCIe
device. Ready's in-process engine uses the DEXT’s user client through IOKit:
the GPU drivers run in an in-process Linux kernel library inside the game's
process ([kernel recipe](../Engine/Kernel/README.md)). The engine picks the
external GPU itself and shows the game on the GPU's monitor when one is
connected, otherwise in the Mac window. **Impostazioni → Schermo → Schermo del gioco**
can force either output.

OpenPCI is optional during first setup. Ready detects Thunderbolt PCI display
controllers independently of the DEXT. A new attachment refreshes the status
without installing anything. In **Impostazioni → Schermo → OpenPCI**, check
the registered version, install the extension or confirm its removal. An older
driver can be updated from the same controls. The engine requires OpenPCI 1.30
build 92 or later (`OpenPCIReleaseVersion.engineMinimum`).

Use the Mac window without an active external GPU session to change the driver.
The development package requires SIP to be disabled. Ready checks that status
before downloading and before installing. It never changes SIP or approves
macOS dialogs.

Ready verifies the published SHA-256 digest and the app and DEXT versions
from [OpenPCI Releases](https://github.com/Hais00/openpci/releases). It installs
the verified OpenPCI host app under Applications and asks macOS to activate
its embedded DEXT using SystemExtensions. macOS may still request approval
or a restart. Ready confirms activation only when macOS reports that exact version
enabled and the previous driver is no longer retiring. A completed request
with missing or inconsistent registration data is shown as unconfirmed.

Removal asks the verified host in Applications to submit a SystemExtensions
deactivation request. Ready confirms removal only after the driver disappears
from the system registry. A pending approval or restart is shown separately.
The host app remains available in Applications.

If `systemextensionsctl list` shows an OpenPCI entry marked
`[terminating for upgrade via delegate]`, the previous driver may still
be running even when a newer entry says `[activated enabled]`. Ready defers
further activation requests until that transition clears. Save your work,
restart the Mac, reopen Ready and accept any remaining OpenPCI update.
If both entries persist after restarting, collect the OpenPCI rows and
the corresponding `sysextd` activation error before attempting recovery.

## Which card is used

A saved card is a preference, so a Mac whose cards are swapped needs no new settings:

- **Games** save the vendor. While no card of that vendor is attached they use the other external
  GPU. With no external GPU at all they do not start: Ready does not move them to the Apple GPU.
- **Automatic** games use the card that shows the library, then NVIDIA, then the first one.
- **The library** saves the card and its port. It looks for the card at that port, then for the same
  model at another port, then takes any attached card. The saved output and mode belong to the saved
  model's monitor and are left out on another card.

`READY_LINUX_GPU_VENDOR` and `READY_LINUX_GPU_PCI_ID` in the environment win over all of this.

<a id="hdr10-on-the-shared-library-monitor"></a>

## Color and HDR on the shared library monitor

Ready negotiates channel depth, transfer and primaries with the owner of the
monitor. They are separate settings. The monitor keeps its requested timing.
These settings apply when the external library creates its monitor buffers.
The Mac window and direct scanout of SDR games keep their existing formats.

In Settings → Display the library has separate controls for HDR, color
depth, color space and dithering. Changes apply when Ready reopens.
Defaults are HDR off, automatic channel depth, automatic primaries and
automatic dithering. A previously enabled HDR setting becomes Automatic.
The active output summary identifies the actual framebuffer depth and
color space, then a link request, a driver ceiling or driver control.
A compatibility indication accompanies a reported fallback. The selected
preferences remain available for the next compatible monitor.

The following process settings take precedence for one launch. An
override disables only its corresponding preference control.

| Setting | Values and negotiation |
| --- | --- |
| `READY_DISPLAY_DEPTH` | `0` tries 12, 10 and 8 bits per channel, in order. `8`, `10` and `12` start with the requested depth. Both 10 and 12 use a framebuffer with ten bits of RGB precision per channel. A 12-bit link cannot add source precision. |
| `READY_DISPLAY_HDR` | `0` keeps SDR. `1` chooses HDR10 if supported, unless 8 bits, sRGB or P3 are explicitly requested. `2` requests HDR10 with BT.2020 PQ and at least ten bits. If unavailable, Ready falls back to SDR. |
| `READY_DISPLAY_GAMUT` | `0` selects sRGB for SDR and BT.2020 for HDR10. `1` requests sRGB, `2` Display P3 D65 and `3` BT.2020. Wide SDR color is also available on XR24. P3 requires both CTA P3 and the driver's D65 enum. Otherwise Ready uses BT.2020 if possible, then sRGB, and reports a fallback. |
| `READY_DISPLAY_DITHER` | `1` uses stable 8 × 8 ordered dithering during final quantization. `0` uses nearest-code rounding. |

The library uses the sRGB transfer for sRGB and Display P3, the BT.2020
SDR transfer for BT.2020 SDR and ST 2084 for HDR10. The [monitor owner](../Engine/Backend/SharedLKL/ScanoutOwner.c)
queries the selected connector in its own DRM session. The [EDID check](../Engine/Backend/src/ready_hdr10.h)
requires complete checksummed blocks and digital input. Ready checks HDMI
RGB deep-color flags and the advertised TMDS bandwidth at the selected pixel
clock. DisplayPort requires explicit EDID input depth for deep scanout.
Link training and bandwidth validation on DP and FRL remain with the driver.

The [KMS backend](../Engine/Backend/src/ready_kms_output.c) discovers
property IDs and enum values by name. Deep scanout requires a compatible packed 10-bit
format and modifier. HDR10 additionally needs CTA BT.2020 RGB, PQ, static metadata
type 1, `HDR_OUTPUT_METADATA` and the `BT2020_RGB` entry in `Colorspace`.

* For AMD, Ready requests a `max bpc` ceiling and selects RGB through
  `color format` when available. The driver can choose a lower depth.
* For NVIDIA HDMI, Ready requests the matching depth enum in
  `NV_CONNECTOR_OUTPUT_BPC` and `RGB` in `NV_CONNECTOR_COLOR_FORMAT`.
  NVIDIA 620 exposes these controls on HDMI only. On DisplayPort with no
  depth control, Ready leaves link depth automatic and reports zero in the
  depth field, including when the EDID allows deep scanout.
* Neither a 10-bit framebuffer nor a successful atomic commit confirms
  the physical signal depth. The AMD and NVIDIA drivers in the current
  source pins do not advertise `DCI-P3_RGB_D65`. The library can preserve
  P3 colors by converting them to the supported BT.2020 output.

HDR metadata describes PQ video with BT.2020 primaries and D65 white,
1000 cd/m² peak and MaxCLL, 0.0001 cd/m² minimum, and unknown MaxFALL.
Each negotiated framebuffer must pass DRM atomic `TEST_ONLY` at the
selected timing. Connector properties and the primary plane change in the
same real commit. An SDR game restores prior connector values and clears
HDR metadata. The owner also restores them when turning off the output.
After a failed live color commit or fence the broker invalidates the
buffers and falls back to the original SDR mode for that owner. A monitor
hotplug event with a different EDID blob also invalidates the active color
lease, even if the connector still reports the same timing.

### Library and page interfaces

The [color selector](../Engine/Host/DirectVulkan/ReadyDisplayColor.h) is
an optional export of [ReadyGPUClient](../Engine/Backend/SharedLKL/ScanoutPort.c).
After `open` and before `add`, call `ready_scanout_color_v1` with
`ReadyScanoutMode *` and `ReadyDisplayColor *`. Initialize version, size,
the three preferences and zero flags. The result gives the chosen space,
HDR mode and depth request. Flags distinguish a ceiling, an explicit enum
and a fallback. The selected storage follows `mode.fourcc`. XR24 uses
BGRA8. For ten bits per channel the broker chooses the first primary-plane
format with modifiers in the order XR30, XB30, AR30, AB30. XR30 and AR30
use Vulkan `A2R10G10B10_UNORM_PACK32`. XB30 and AB30 put red in the low bits
and use `A2B10G10R10_UNORM_PACK32`. The top two bits of a monitor pixel are
always set for full opacity. A monitor's AB30 format is a storage layout.
Only a web page stream carries a transfer tag in `ReadyPagePicture.reserved`.

If `add` fails, close and reopen the entire lease. Pass the last negotiated
color through `ready_display_color_retry` before selecting again. Its zero
return means to use plain `open` without any selector. Legacy clients
retain `ready_scanout_hdr_v1` and their original ABI.

| Page producer | Format and admission |
| --- | --- |
| `ready_page_port_v1` | AR24, BGRA8 sRGB, `ReadyPagePicture.reserved` zero. |
| `ready_page_port_hdr_v1` | AB30, BT.2020 PQ, tag `0x30334241`. Requires a tested 10-bit library buffer in SDR or HDR. |
| `ready_page_port_sdr10_v1` | AB3S, BT.2020 primaries with sRGB transfer, tag `0x53334241`. Also available on wide-gamut XR24 for final quantization by the library. |

Both high-precision page types use Vulkan `A2B10G10R10_UNORM_PACK32`.
They return -95 from `open` on legacy SDR sRGB 8-bit output. A stream
has a single encoding. The existing recorder accepts only BGRA8 sRGB
scanout and refuses 10-bit or wide-gamut XR24 with -95.

### Build and offline checks

Use the [engine build](BUILD_READY_STACK.md#the-complete-app) that produced
the installed Linux modules. `OUT` contains its `kernel`, `nvidia` and
`vulkan` directories. Choose a new `WORK` directory on the SSD. These
commands compile the components and run synthetic tests without starting
a GPU service or enumerating hardware.

```sh
mkdir -p "$WORK/tmp"
export TMPDIR="$WORK/tmp/" CLANG_MODULE_CACHE_PATH="$WORK/modules"
python3 -B Engine/Backend/SharedLKL/build.py --engine-build "$OUT" --output "$WORK/shared"
B=Engine/Backend
D=Engine/Host/DirectVulkan
for test in kms_connectors_test kms_hdr_test; do
  clang -std=gnu11 -Wall -Wextra -Werror -Wno-unused-parameter \
    -DLKL_HOST_CONFIG_POSIX -DLKL_USER_PAGE_SIZE=65536 -DREADY_DISPLAY_LIBRARY_BUILD \
    -I"$OUT/kernel/lkl/include" -I"$B/src" -I"$D" "$B/tests/$test.c" -o "$WORK/$test"
  "$WORK/$test"
done
for test in scanout_test scanout_hdr_test; do
  clang -std=gnu11 -O1 -I"$D" -I"$B/SharedLKL" -I"$OUT/vulkan/include" \
    "$B/tests/$test.c" "$B/SharedLKL/Scanout.c" "$B/SharedLKL/Pages.c" -o "$WORK/$test"
  "$WORK/$test"
done
```

[The DRM fixture](../Engine/Backend/tests/kms_hdr_test.c) checks positive
and negative EDIDs, AMD and NVIDIA properties, simulated rejection and
restoration. [The broker fixture](../Engine/Backend/tests/scanout_hdr_test.c)
checks output and page formats, lease separation, a failed HDR flip,
SDR games and recording. Neither proves physical HDR signaling or link depth.

Package the matching `Helpers/ReadyGPUOwner`, `Frameworks/ReadyGPUOwner.dylib`
and `Frameworks/ReadyGPUClient.dylib` with the rebuilt display client. Keep
the helper's generated entitlements. The separate `ReadyGPU.dylib` serves
the direct in-process path. The Linux 7.3.8 DRM UAPI declarations and the
NVIDIA 620.85.02 connector properties correspond to the [kernel](../Engine/Kernel/source.json)
and [NVIDIA module](../Engine/NVIDIA/source.json) pins already used by the engine.

## Unexpected PCIe removal

**Quit Ready and wait for OpenPCI to release the GPU before disconnecting
Thunderbolt or powering off the enclosure.** A monitor disconnect or a
DisplayPort mode change goes through normal display recovery.

Before claiming an AMD or NVIDIA card, [ReadyGPU](../Engine/Backend/src/ready_openpci.c)
subscribes to `kIOGeneralInterest` on the exact `IOPCIDevice` registry ID.
Registration failure prevents the claim. A transport error indicating a
lost user client also triggers a registry check. Ownership changes invalidate
queued callbacks from the previous claim.

On `kIOMessageServiceIsTerminated` or confirmed PCI disappearance, the owner
calls `_exit(173)` immediately. Even the normal emergency release can access
the missing card. The resident launcher, LKL, driver and game share one
process, so Ready itself also exits in that configuration. For a separate
Wine engine the launcher stays open and skips Steam/Epic post-game sync
for this exit. This does not roll back autosaves already written by a game.

This is a best-effort response to a macOS notification. A CPU access through
a direct PCI BAR mapping can race the notification and cause a bus error
before any user-space code runs. Ready cannot cancel an outstanding
transaction or revoke all aliases in time. Safe surprise removal would
require protection at the PCI/DriverKit and hardware boundaries. The OpenPCI
DEXT is maintained separately. Never test this by pulling a live cable.

Run the offline regression with synthetic IOKit calls and disposable test
children from the repository root.

```sh
out=$(mktemp -d)
clang -std=c11 -O2 -Wall -Wextra -Werror -fblocks \
  -IEngine/Backend/src -IEngine/Backend/openpci -framework IOKit -framework CoreFoundation \
  Engine/Backend/tests/openpci_removal_test.c -o "$out/removal" && "$out/removal"
```

## Supported GPUs: more than 4 GB of video memory

Ready officially supports external GPUs with **more than 4 GB** of video
memory. Cards with 4 GB or less (for example the Radeon RX 470/480/570/580
4 GB) are not supported: they start, but demanding games can stop with an
out-of-memory error. Tested and supported: Radeon RX Vega 64 (8 GB) and
GeForce RTX 2080 Ti (11 GB).

**Why.** A GPU behind Thunderbolt reaches the Mac's memory only through the
Thunderbolt IOMMU (DART). The firmware and the macOS DART driver set the
DMA aperture. Its base and size vary. A window of about 2 GiB was observed
with `vm-base` 0x80000000 and `vm-size` 0x7FF00000. On an M1 with a
zero-based aperture the first observed bus address was 0x4000.

The LKL kernel uses 64 KiB pages. The initial DMA window and the dynamic
chunks must preserve the offset within each page. On the RTX 2080 Ti with
NVIDIA 620.85.02, a 0x4000 offset caused RM to reject a 64 KiB mapping
before Vulkan device creation. Before activating the GPU, Ready checks
the actual address returned by the OpenPCI 1.30 DEXT. For a misaligned
window it tries temporary, host-page-sized increments, retiring the
temporary region before enabling dynamic DMA. If no aligned address is
available the acquisition fails. With this adjustment the same Mac
returned 0x10000 and the resident KMS presenter submitted 1080p60 frames.
The OpenPCI interface is defined in
[extgpu_driver_abi.h](../Engine/Backend/openpci/extgpu/extgpu_driver_abi.h).

Test both aperture layouts without a GPU using the following commands.

```sh
clang -std=gnu11 -Wall -Wextra -Werror -IEngine/Backend/src Engine/Backend/tests/dma_window_test.c -o "$WORK/dma-window"
"$WORK/dma-window"
```

The PCIe rates that amdgpu reports for the RX Vega 64 (`pcie_bw`, the `rx` and `tx` of
Ready's sensors) do not show what the card reads from the Mac. `rx` counts the requests the
Mac sends to the card and `tx` the card's own writes, each multiplied by the largest packet.
While the card read 1.28 GB/s from the Mac's memory, `rx` said 2.3 MiB/s.

Everything the GPU reads or writes in the Mac's memory has to fit in that
window: the in-process Linux kernel's fixed DMA window (128 MiB) and the
GPU's share of system memory (amdgpu's GTT, set to 1760 MiB with
`amdgpu.gttsize`). amdgpu maps every page of a GTT buffer while it exists,
and RADV keeps all of a game's buffers resident, so GTT is a hard ceiling,
not a cache. On Windows a GPU may use up to half of the PC's memory instead.

A read the GPU has to wait for costs between 1.2 and 4 µs from the Mac's memory
over Thunderbolt and 0.33 µs from the card's own (the test follows 64 chains of
reads at once, so its 4.2 µs per step is not the time of one read). So what
shaders read all the time belongs on the card, even though the CPU has no window
to that memory here. Direct3D 12 descriptor heaps are the clearest case: vkd3d-proton wants
them in memory that is both on the card and writable by the CPU, and falls
back to the Mac's memory without it. Ready's
[descriptor-heap-mirror.patch](../Engine/Windows/patches/descriptor-heap-mirror.patch)
keeps the heap on the card and gives the CPU a copy to write to. What changed
is sent right before each submission, and descriptors written again with the
same content are not sent. It turns itself on only for a card without memory
the CPU can write. `VKD3D_CONFIG=no_descriptor_mirror` turns it off for a
comparison. The bookkeeping has a test that needs no GPU,
[descriptor_mirror.py](../Engine/Windows/tests/descriptor_mirror.py).

Measured on 2026-12-24 on an RTX 2080 Ti, Cyberpunk 2077's benchmark on the
card's monitor, 1920×1080, no frame limit, one run each: 58.96 fps before,
66.55 fps after (1% low 38.1 and 42.2). 420 of vkd3d-proton's own tests give the
same results with the copy and without it.

DXVK (Direct3D 8 to 11) had the same problem and gets the same treatment from
[dxvk-descriptor-heap-uploads.patch](../Engine/Windows/patches/dxvk-descriptor-heap-uploads.patch).
A command list there fills its own ranges of the heap, so what it wrote is
copied at the head of its submission and nothing has to be compared.
`dxvk.enableDescriptorHeapUploads = False` in `DXVK_CONFIG` turns it off, and
DXVK's log says `Descriptor heap (with uploads)` when it is on.

Both libraries are shared with the Linux x86-64 Wine. Its Vulkan bridge passes
VK_EXT_descriptor_heap to the driver, which the copy needs there, and gives each
device of a title a native device of its own
([descriptor heaps in the bridge](../Engine/LinuxWine/README.md#descriptor-heaps)).
258 of vkd3d-proton's own tests give the same results in that Wine with the copy
and without it.

Measured on 2026-12-24 on an RTX 2080 Ti without a monitor: 6000 draws with
eight new textures and two new samplers each, recorded while the card was still
busy, so that it never waited for the CPU. Median of 40 frames, one run each.

| Card time for 6000 draws | Heap in the Mac's memory | Heap on the card |
| --- | ---: | ---: |
| Ready's own Wine | 4.62 ms | 1.51 ms |
| Linux x86-64 Wine | 4.58 ms | 2.41 ms |

The same program first compared 422,400 results of textures, samplers,
structured buffers, constants and compute shaders with the values it expects.
All four runs were right and identical to the byte.

Two later changes make that copy cheaper:

- **A queue for copies in the Linux x86-64 Wine.** There the copy stood in line in
  front of the drawing, because the bridge offered one queue. Now it also offers
  the card's queue that only copies, which DXVK already used in Ready's own Wine
  ([details](../Engine/LinuxWine/README.md#a-queue-for-copies)).
- **Tables that do not change stay on the card.** DXVK writes a new table of
  descriptors for each draw whose textures or buffers differ from the draw
  before, even when the frame before had the same table.
  [dxvk-descriptor-set-reuse.patch](../Engine/Windows/patches/dxvk-descriptor-set-reuse.patch)
  keeps the tables that hold only textures and storage buffers in a part
  of the heap of their own and finds them again by what they contain. Tables with
  constant buffers change with every draw and stay as they were. When too few
  tables come back, it stops for a while. It is on where the heap is on the card,
  and `dxvk.reuseDescriptorSets = False` in `DXVK_CONFIG` turns it off.
  [descriptor_sets.py](../Engine/Windows/tests/descriptor_sets.py) tests the
  bookkeeping without a GPU.

Measured on 2026-12-24 with the program above on the same card, extended with
draws that repeat the same 3000 tables. Two runs each, in opposite order, no more
than 0.02 ms apart, and all results right:

| Card time for 6000 draws | Tables always new | Tables that repeat |
| --- | ---: | ---: |
| Linux x86-64 Wine, neither change | 2.41 ms | 2.42 ms |
| Linux x86-64 Wine, queue for copies | 1.53 ms | 1.53 ms |
| Linux x86-64 Wine, tables kept | 2.42 ms | 1.74 ms |
| Linux x86-64 Wine, both | 1.53 ms | 1.41 ms |
| Ready's own Wine, before | 1.52 ms | 1.53 ms |
| Ready's own Wine, tables kept | 1.52 ms | 1.41 ms |

The CPU time of the draw calls did not grow. The 258 tests of vkd3d-proton give
the same results with the second queue.

One more change is about the CPU. A game that rewrites a buffer for every draw gets a new
piece of memory each time. DXVK keeps such pieces ready for each thread, but looks for them
only in memory that is on the card and writable by the CPU. Here it does not exist, so
every rewrite took the lock of the whole allocator twice.
[dxvk-system-memory-cache.patch](../Engine/Windows/patches/dxvk-system-memory-cache.patch)
keeps pieces of the Mac's memory ready instead when that is where the buffers go. Measured
on 2026-12-25 with 6000 rewrites and draws in Ready's own Wine: 5.1 ms before, 3.6 ms after.

DXVK keeps the shaders of a game in a file and writes new ones from a thread of its own. It
held the lock of that file for the whole write, and a draw that needs a shader takes the same
lock, so on a slow disk the picture stood still for up to a second.
[dxvk-shader-cache-writer.patch](../Engine/Windows/patches/dxvk-shader-cache-writer.patch) puts the
shaders together in memory, adds them to the file with one write, and lets reads go on
meanwhile. The file stays the same byte for byte. `Engine/Windows/tests/shader_cache.py` runs both
versions in Wine without a card: the longest look-up beside a writer took 676 ms before and
0.8 ms after.

How much a game gains depends on how much it copies. Rocket League's start screen in
the Linux Wine (1920×1080, lowest settings, card's monitor, same day) writes 380
tables per frame, 31 KB. All of the 102 tables without constants came back every
time, which leaves 18 KB to copy. That is too little to see: 359 fps, the limit of
the game, and 49 % card load with both changes and without.

Constants stay in the Mac's memory, and moving them would not pay. Counted on
2026-12-25 with an instrumented vkd3d-proton in Cyberpunk 2077's benchmark
(1920×1080, RTX 2080 Ti), a frame brings 1.7 MB of constants in 5000 pieces, 1.2 MB of
descriptors (the copy above), 0.6 MB written into buffers and 0.3 MB into textures.
Copying the descriptors eight times instead of once, 8.7 MB more per frame, lowered
71.7 to 67.8 fps: 0.09 ms for each MB. By volume the constants would cost 0.16 ms of a
14 ms frame, and a copy has a cost of its own. That is the price of copies: it leaves out
the time shaders wait for a first read. In Direct3D 11 that did not show either: 6000 draws
take 1.47 ms with their constants in the Mac's memory and 1.48 ms with them on the card.
Neither was measured on the RX Vega 64.

Games keep part of their data in system memory by design: Direct3D 12
upload heaps (constants, streaming staging) and readback buffers. On a card
with 8 GB or more this fits. On a 4 GB card it may not: Cyberpunk 2077 at
1920×1080 asks for more than 1.76 GB of upload memory while loading a level,
with half of the card's VRAM still free, whatever the texture quality, and
stops with "D3D12MA: Out of memory". The GTT size is honest so that the
budget games read through Vulkan and DXGI is the real one and an allocation
past it fails cleanly.

Measured on 2026-12-09 with a Radeon RX 580 4 GB (`READY_AMD_GEM_TRACE`):
nearly all of the GTT belongs to the game's own allocations; the driver's
command streams and shaders take a few MB. Settings for experiments:
`READY_AMD_GTT_MB` (GTT size), `READY_LINUX_GPU_DMA_WINDOW_MB` (fixed window;
32 MiB corrupted kernel memory on the RX 580, 128 and 256 MiB were clean),
`READY_AMD_GEM_TRACE=<seconds>` (live GPU buffers by kind, with the
driver's call sites).

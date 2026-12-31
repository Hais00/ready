# Performance counters and on-screen display

Ready shows live counters of a running game in two places:

- **On-screen display** (RivaTuner-style): a small panel in a corner of the game, inside Ready's
  window or on an external monitor using direct scanout. It never takes the pointer or the
  keyboard. Switch it on in **Impostazioni → HUD → Mostra sopra il gioco** or in the
  game overlay (Ctrl+Shift+Space, **Prestazioni → Dettagli → Sopra il gioco**).
  Ctrl+Option+M toggles the same HUD while the game window has focus.
  Ready migrates the former in-frame HUD's enabled state on first launch
  when a saved HUD configuration does not exist.
- The **Prestazioni** card shows game FPS, elapsed session time and CPU, GPU and
  RAM utilization. It uses the active renderer's GPU and never substitutes
  Apple load while an external card is waiting for its first reading. The
  session clock survives statistics resets and reopening the menu.
  **Dettagli** opens all selected counters, the frame-time graph, the HUD
  switch, **Azzera statistiche**, **Personalizza** and **Performance**.
  The compact card asks for GPU load separately from the saved HUD selection.

### Optional Rocket League measurements

The local frame analysis tool can opt this Mac in by registering its
absolute directory in the Ready preference `ready.rocketLeague.measurements.root`.
That directory contains the private `Misure` folder and the existing
`Strumenti/modello.html` report template. With that installation, the
Rocket League switch in HUD settings starts enabled. Changes to
`ready.rocketLeague.measurements.enabled` apply on the next launch.
Without a registered directory Ready does not record these measurements.
The general 1 Hz JSONL setting remains independent.

Only the resident Linux Wine launch of the Epic game `Sugar` or Steam
app 252950 can start a measurement. Ready binds a separate read-only cursor
to that session's frame ring and to its GPU owner, if any. Hidden HUDs
still request the diagnostic sensors. Frame resets do not erase a recording.
Nothing runs at login or waits for a new process. No game arguments, paths,
inputs, account details, packets, images or sound are written to the report.

The first frame creates a private, uniquely named directory. It holds
`frame.us` (little-endian 64-bit microseconds relative to the first frame),
`monitor.us` (pairs of output time and latency), and `campioni.csv`
(roughly 200 ms intervals). GPU readings follow the existing sensor cadence.
CPU percentages use one core as 100%. A missing counter is written as −1.
Cache markers report file metadata changes only, which do not time compilation.

The same measurement also records what the game was waiting for when its pictures
stopped ([stall log](../Engine/LinuxWine/README.md#what-a-game-was-waiting-for)). Each
process of the session writes a text file of at most 64 MiB to a private directory next to
the telemetry, and the end of the measurement moves them into its folder as `attese.<pid>.txt`.
With the Steam version the store's own Wine processes, `wineserver` included, have none: they
start before the measurement and appear in the others' files with their CPU time.
Unlike the report these files name the game's threads, modules and open files. They hold no
arguments, contents or network addresses. A directory that a crash left behind goes a day later.

Normal session shutdown drains the rings and writes `secondi.csv` and
`Rapporto.html` on a utility queue. The report embeds only numeric data
in place of the template's `/*DATA*/null` marker. Ready does not execute
template code or launch a browser. The standalone tool can regenerate the
report from the numeric files after an interruption or missing template.
Recording stops at eight hours, 256 MiB of sample data or when a free-space
check reports less than 512 MiB. An unavailable destination disables
collection for the launch without redirecting it to the internal drive.

The menu blurs the game behind it. On the Mac the live compositor filters
the layers under the interface when the producer does not supply its own
blur. The external library prefilters the game image, reduces its long side
to at most 384 pixels and applies a separable Gaussian on the GPU. Closing
the menu returns to direct presentation. No screen recording is needed
for the live effect.

To compare the session page in the Metal and Vulkan library renderers, set
`READY_CONTROLLER_PREVIEW` to a private directory when running
`swift test --filter GameSessionOverlayTests`. Pass the same directory as
`--session-preview` to `Scripts/test_library_pixels.py`. The offline test
checks the normalized contrast of a patterned game image to distinguish
blur from dimming and verifies the sharp image again after the menu closes.

Open a group under **Sensori** in **Personalizza** or **Impostazioni → HUD** to
toggle counters individually. The arrows move groups and the selected counters within
each group. The preview reflects the selection and appearance. Expand it for a larger
view. LT and RT switch settings tabs. Back closes an open selector first.
On a scrolled page the options open above the selector when there is too
little space below. A change to the list invalidates the previously open
menu. The dual frame-time legend fits the graph in compact previews and
the direct HUD. Both series keep their two-decimal readings.
HUD settings list the complete catalogue. An unavailable counter can be
selected for a compatible device or output mode. Its selection and order
remain saved while the current output omits it.
The HUD and detailed widget show a heading for each group
with at least one selected, available counter. The headings identify the Apple chip and the
external GPU when their names are available. Row layouts wrap fields within a group as space
runs out. Dense column layouts add lanes inside the group. The layout also controls the corner,
size, background and frame-time graph. Settings are global (`UserDefaults`, key `performanceOverlay.v1`).

## Sources

| Group | Counters | Where they come from |
|---|---|---|
| Rendering | FPS, frame time, average, min/max (per second), 1% and 0.1% low, P95/P99, frames | Darwin Wine records game presents. Resident Linux records successful owner presentations. Apple games use the visible game surface |
| Stream (PyroWave) | how frames reach the window (PyroWave, framebuffer, direct output) and its resolution; FPS, frame time, average, 1% low and P99 of the frames shown in the window; encode time on the external GPU, decode and present time on the Mac, GPU wait, latency from the game's present to the window, real and set bitrate, frame size | The engine's present layer, per frame it shows in Ready's window (see *Stream* below) |
| External GPU | load, core/memory/shader clocks and their maximum, temperature, hotspot, memory temperature, power and limit, voltage, fans (RPM or %), VRAM, GTT, BAR1, PCIe link and traffic, P-state, active clock limit | The card's own driver inside the engine: NVML on NVIDIA, amdgpu sysfs and hwmon on AMD |
| Game process | CPU (100% = one core), memory footprint, threads | The resident owner alone for in-process titles, or the supervisor subtree for separate hosts (`proc_pid_rusage`) |
| Mac | CPU (all, P and E cores), P-core frequency, CPU/GPU temperature, CPU/GPU/ANE/SoC/system power, Apple GPU load and frequency, RAM, swap, memory pressure, fan, thermal state | `ReadySystemSensors`: Mach host statistics, IOAccelerator statistics, IOReport (energy model and performance-state residencies), the power manager's DVFS tables, HID temperature sensors and the SMC. No powermetrics |

Statistics leave out intervals longer than a second (loading or pauses).
P99 is the 99th percentile of frame durations.

## Engine → Ready

Each game receives a new memory-mapped file for frames, Vulkan timestamps
and stream policy. A shared `ReadyGPUOwner` gets its own private file in
`READY_TELEMETRY_FILE` before boot. Ready reads the GPU inventory, sensor
values and tuning replies there in the library and while a title on that
service runs. The first observer enables the selected hardware queries and
the last observer clears the mask. Only titles joining that service socket
use its readings. A driver owned by one title can use the title file for
both blocks. The Darwin presenter
opens the mapping for its swapchain. The Linux owner accepts it only on the
native control channel of the matching launch, after admission. The path
does not enter the guest command line. The Metal callback retains that
session's mapping until it finishes. PyroWave and raw framebuffer return
provide two clocks. Existing selections with FPS gain OUT FPS once. Either
can be deselected independently. The graph can plot both intervals.

- GAME FPS measures successful owner presentations on Linux x64 and calls
  at present entry on Darwin. The Linux Apple path records WSD accepts.
- OUT FPS on the Mac counts positive [Metal presentation times](https://developer.apple.com/documentation/metal/mtldrawable/presentedtime)
  for each drawable on PyroWave and raw framebuffer. The callback keeps
  the timings of its own image even after swapchain retirement. SENZA TS counts
  zero-time callbacks separately. Eight or more without a working output
  clock suppress the unmeasurable rates and graph until a real timestamp
  arrives. A virtual display can report zero even for every callback on an
  unoccluded window. The callback serializes the small ring write.
  Ready sorts each batch by presentation time. A timestamp older than or
  equal to the last value already processed increments LATE and does not
  add a second interval. A late callback cannot retroactively repair a
  previous snapshot. LATE and pending images do not increment SENZA TS.
  A legacy host-surface handoff without a local drawable lacks this metric.
- A virtual or remote display gives no presentation time at all. There the
  library leaves the game's window after 30 drawn frames instead of the
  first confirmed one. A confirmation that arrives later is accepted.
- Direct KMS OUT FPS counts completed game flips only. The immediate worker
  timestamps the return of a successful blocking flip. For a regular flip,
  Ready timestamps observation of the signaled completion fence, which may
  lag scanout. Qt composition and the library chain do not add direct flips.
  Neither this nor an asynchronous submit measures physical refresh.

Design reference: [PresentMon event correlation](https://github.com/GameTechDev/PresentMon/blob/02aa0982242107ff8241bf05e814ffea397663be/PresentData/PresentMonTraceConsumer.cpp)
and its [metric definitions](https://github.com/GameTechDev/PresentMon/blob/02aa0982242107ff8241bf05e814ffea397663be/README-ConsoleApplication.md).
Ready uses native events, with no imported code, ETW or synthetic GPU-busy
estimate. No polling of NVML is needed for either frame clock.

The game and output counters require no frame logging or GPU queries.
Telemetry v4 stores 8192 game times, 4096 output records and 8192 optional
GPU intervals. The monitor drains the rings every two seconds when hidden
and collects snapshots ten times per second when visible. A missing record,
time reversal or interval of at least one second breaks the live series.
Reset discards unread samples and begins a new session distribution.

### Reading the graph

The horizontal axis covers the last second of host time. GAME FT and OUT FT
are the latest individual intervals in milliseconds. GAME FPS and OUT FPS
average recent intervals, so the reciprocal of FPS can differ from the
latest interval. The graph caption uses the exact same latest samples
as the counters, to two decimals. Combined plots align series by time and
share a vertical scale. Downsampling preserves local extrema and the final
point. A stale series disappears instead of leaving the previous plot.

- 1% 10s uses all valid intervals ending within the last ten seconds, or
  the shorter history since reset or a break. Divide 1000 by the mean of
  the longest ceil(N/100) intervals in milliseconds. A min-heap retains
  exactly those intervals. Summing them in descending order preserves
  the floating-point result of a full sort. This calculation is separate
  for the game and output clocks.
- 1% TOT and 0.1% TOT use the whole active session. Each 0.05 ms bucket
  stores the actual sum of durations. Only the partial boundary bucket is
  approximated using its mean. MIN 1s counts events in the worst complete
  non-overlapping second anchored to the first frame after a break.
- GAME STUT and OUT STUT count unusually long intervals after 30 warmup
  samples. Each must reach both twice the baseline and baseline plus 4 ms.
  The baseline is an exponential moving average with weight 1/32 and
  input capped at twice the preceding baseline. This is a heuristic.
- GPU FT is optional. Select the GPU graph or Intervallo GPU to enable
  Vulkan timestamps, or set READY_HUD_GPU_CLOCK=1 for diagnostics. A small
  command buffer adds one bottom-of-pipe marker per presentation on the
  graphics queue. Successive GPU timestamps include idle gaps. They
  measure queue cadence, distinct from shader busy time and PyroWave ENC.
  Points use the host issue time of the second marker. Ready polls only
  completed slots without WAIT_BIT and skips samples if all 16 slots are
  busy. Unsupported queues show no value. Only teardown waits on pending
  markers. The counter adds work and is disabled by default.

Use the Mac return test in Engine/LinuxWine with --hud-clocks --mixed to
exercise all three clocks and check the endpoints of the graph series.

[GPU sensor support and verification matrix](GPU_SENSOR_SUPPORT.md) describes the driver probes and UI. Both Wine backends send an exact sensor mask. The versioned block reuses the unused tail of the 64 GPU slots in telemetry v4. The resident library obtains the current card's inventory from its existing OpenPCI owner. A driver function that returns an error cannot manufacture a zero reading. A valid zero remains visible. Previous games' values expire even when the profile stays available. A temporary failure is separate from an unsupported sensor.

### When a counter shows a dash

A dash means that the card has given no reading of that counter for 6 seconds.
Shorter gaps keep the last good number on screen
([GPUReadingHold](../Sources/ReadyLauncher/Performance/GPUReadingHold.swift)).
The age of a reading is measured after the block has been copied: the engine can
publish while the 10 Hz turn is under way, and such a reading is new, not from the
future. A request for other counters wakes the engine's sampler within about 50 ms.

Every gap leaves a line in Ready's log, even when the screen kept its number:

| Line | Meaning |
|---|---|
| `READY_SENSORS gap ms= reason= blank= counters=` | A selected counter had no new value for 300 ms or more. Written when it ends. `blank=1`: dashes were on screen |
| `reason=failed` | The driver's query failed and is tried again |
| `reason=unread` | The engine has not read it yet since it was selected |
| `reason=old` | The engine published nothing for 6 seconds |
| `reason=unreadable` | The shared block could not be copied whole |
| `READY_SENSORS late ms=` | The 10 Hz turn itself stopped for a second or more: every counter on screen was frozen |

The default NVIDIA HUD distributes five query groups across approximately two seconds. Additional selections request only the necessary groups. With only frame counters selected the HUD skips recurring hardware reads. Driver discovery, thermal safety and explicitly requested diagnostics have independent costs. AMD uses the amdgpu and hwmon attributes reported by the device. `READY_HUD_GPU_SENSORS=0` skips the service telemetry file (including tuning), library discovery and Linux x64 title sampler. `READY_HUD_VERIFY=1` enables aggregate diagnostics and a check of the first visible HUD draw with at least 120 recorded frames. A Linux client can report `gpu_sampler=0` while the owner is sampling. Check `READY_GPU_INVENTORY` in the launcher and `READY_GPU_SENSORS` at NVIDIA owner shutdown.

For Linux on the Mac the GPU wait includes outstanding game work and the
encode or framebuffer transfer. Window latency starts in the native return
path and ends at Metal presentation. This excludes input and simulation.
A Vulkan timestamp pair samples the PyroWave encoding commands every 16
frames if supported. Readback follows the existing fence without WAIT_BIT.
The interval can include stalls and is not whole-frame GPU utilization.
The Linux display interval includes decoding. Direct KMS uses the native presentation painter so
enabling the HUD does not select full-frame Qt composition. Selecting
only FPS fields keeps extended hardware queries out of this path.

### Resident direct KMS on Linux x64

Enable the on-screen counters in Ready. A direct game chain uses the native
Vulkan atlas by default. Changes to the saved HUD apply in the running game. The input view and
the game menu stay on the Mac.
The input-only window omits the counter layer when the monitor owns it.
`READY_HUD_VERIFY=1` records the view choice once at first presentation. Direct
Linux KMS should report `READY_HUD monitor=1 appkit_view=0`. When a Metal
layer returns the game to the Mac, Core Graphics and Core Text draw the
counters inside the game window.

| READY_QT_HUD | Counters |
|---|---|
| unset or atlas | Native atlas |
| 0 | Core Graphics bitmap |
| 1 | Offscreen Qt Quick |

Apple graphics, Mac framebuffer return, PyroWave and the interactive Qt
menu keep their existing paths. The atlas requires the matching resident
display and presenter modules. If a producer cannot start or reports an
error the session can use the existing bitmap publisher.

The serial telemetry queue prepares the panel at the usual 10 Hz. Swift reuses
measurements for repeated strings and keeps a bounded value cache per
panel. A settings change replaces that cache. Group headings use the same
text packets as counter labels, preserving the existing presenter ABI.
The v2 function borrows UTF-8 text, rectangles, tints and graph points only
for the duration of a local call. It does not expose these pointers to Wine. Qt shapes changed
labels and caches
glyph coverage on that worker. It keeps plain geometry for unchanged
labels, without carrying a QRawFont between threads. The graph uses the
same time positions, caption and series as the other panels. A session
path identifies an in-memory channel inside the presenter. There is no
bitmap file to replace on this path. Closing the writer clears the scene,
and a new writer gets its own coverage generation even when sizes match.

A direct frame tries to take the latest immutable packet. A busy publisher
leaves the previous scene usable. Only changed packets upload instances,
and only a changed atlas uploads masks. A device-local buffer reserves
256 KiB for 8192 quads and 1 MiB for coverage. No game device or guest
shares a host Vulkan handle with another device. A single instanced draw
blends into the panel rectangle. The draw travels in the existing KMS
submission, with its export semaphore.
Per-image fences protect reuse. An unfinished fence skips the HUD for that
frame. A cached recording contains draw commands only.
The pipeline converts Qt tints to linear values for sRGB attachments.
Entering ordinary menu composition suspends the inline painter.

Look for READY_HUD_ATLAS first, inline=1 and composition=0. At teardown
the same prefix reports draws, uploads, glyph_uploads, bytes, cached,
skipped and failed. Bytes count the payload of Vulkan updates. They
exclude bus overhead. READY_HUD_PRODUCER reports average native packet
preparation time in microseconds, excluding Swift layout, GPU execution
and display latency. Neither counter implies a zero-cost HUD.

### Optional offscreen Qt Quick HUD on resident Linux x64 direct KMS

Set READY_QT_HUD=1 for one launch and enable the on-screen counters.
This retains the earlier Qt Quick renderer for comparisons.

The producer prepares the text layout, values and graph on a serial Swift
queue. One snapshot at a time crosses the generation-checked native
control channel as data in memory. An invalidated HUD selection or a late
snapshot from a closed title cannot update the next session. Qt Quick
draws ReadyPerformanceOSD.qml into two alternating, panel-sized BGRA8
textures. A private graphics queue on the resident VkDevice handles the
rendering. GUI object updates, polish and the scene graph sync rendezvous
still involve the main thread. The renderer thread runs render and endFrame.
This matters because [Qt 6.7.3's Vulkan offscreen renderer](https://github.com/qt/qtbase/blob/v6.7.3/src/gui/rhi/qrhivulkan.cpp#L2080-L2112)
waits on its own fence at the end of the frame.

A per-image timeline protects completed HUD textures. An odd value
publishes a texture and the next even value retires the native copy.
The consumer checks availability and can keep drawing the previous
version. It copies a changed texture into the existing device-local pixel
buffer and blends the panel using the native painter's restricted render
area. There is still a draw on game frames. The 4K framebuffer never
enters the Qt scene just to display counters. Opening the interactive
menu uses ordinary composition until direct scanout resumes. Setup
requires a spare graphics queue, timeline semaphores and a compatible
resident module. An unavailable producer falls back to the Core Graphics bitmap publisher.

Confirm READY_QT_HUD init=1, same_device=1, first=WxH, gpu_copy=1,
full_frame=0 and composition=0. Check the update and upload counts
separately. A producer may continue while no game frames are presented.
Unset READY_QT_HUD to restore normal operation.

#### 14 December 2026 direct display trial

M4, RTX 2080 Ti, Rocket League Epic menu, 3840 × 2160 at 119.993 Hz,
competitive settings, game cap 360. Use immediate presentation, four
images, requested render queue 1, three in flight, async on and
READY_LINUX_KMS_TIMING=flight. Run the signed resident owner from a
fresh process, with identical counter selection and GPU sampling. The
hidden control changes only showOnGame. Each row covers seconds [20,80)
from first present, one interval per configuration. Present-to-flip
measurements exclude simulation, input, scanout and panel response.

| HUD | Game FPS | 1% low | P99 ms | Intervals over 5 ms | Flip P50 / P90 ms |
|---|---:|---:|---:|---:|---:|
| AppKit | 357.02 | 108.18 | 6.774 | 604 | 3.21 / 3.59 |
| Offscreen Qt | 359.82 | 179.54 | 5.165 | 243 | 2.47 / 3.29 |
| Hidden | 359.93 | 285.71 | 3.077 | 8 | 2.49 / 2.56 |

1% low uses 1000 divided by the mean duration in milliseconds of the
longest ceil(N/100) accepted-present intervals. The Qt run used queue
index 2 and a 340 × 516 HUD, produced 920 device-side uploads, returned
to direct output after a menu exercise outside the measurement and
reported no producer error. A first experiment formatting the data on
the main thread produced a 153.47 FPS low. Even the improved version
retains a measurable 10 Hz tail. No zero-cost claim is supported.
The timed guests exited with the known status 137. All owners released
OpenPCI and exited with status zero. The measured bundle was based on
48e5500, before the independent library hover change.

The standalone DisplayLibrary/tests/qt_hud.cpp checks changing labels,
the graph, both ends of a compact dual-series caption and transparency on
an offscreen Qt surface with no game. On macOS, use the Qt installation
that built the resident module to run the test on Metal.

~~~sh
QTV=$(plutil -extract CFBundleVersion raw -o - "$QT/lib/QtCore.framework/Resources/Info.plist")
clang++ -std=c++17 -O2 -include arm_acle.h -F"$QT/lib" -Wl,-rpath,"$QT/lib" \
  -I"$QT/include" -I"$QT/include/QtGui/$QTV/QtGui" \
  -framework QtCore -framework QtGui -framework QtQml -framework QtQuick \
  Engine/Host/DisplayLibrary/tests/qt_hud.cpp -o "$T/qt-hud"
"$T/qt-hud" "$PWD/Engine/Host/DisplayLibrary/ReadyPerformanceOSD.qml"
~~~

DirectVulkan/tests/present-painter.cpp checks device copies, clipping,
blending, sRGB, reuse and switching back to host pixels with synthetic input.
On macOS, compile the additional handoff test with a Vulkan SDK in VK,
a Qt SDK in QT and a local MoltenVK installation. The handoff test uses
real Vulkan command buffers, fences and pixel readback. Its offscreen
target replaces the two WSI layout transitions. It does not open a monitor.

Run from the checkout with an existing private temporary directory as T.

~~~sh
D=Engine/Host/DirectVulkan
clang++ -O2 -std=c++17 -DREADY_HUD_HANDOFF -isystem "$VK/include" \
  "$D/tests/present-painter.cpp" "$D/ReadyPresentPainter.cpp" \
  "$D/ReadyNativePresentLayers.cpp" -L"$MVK/lib" -Wl,-rpath,"$MVK/lib" \
  -lMoltenVK -o "$T/painter"
"$T/painter"
clang++ -std=c++17 -O1 -fsanitize=thread -include arm_acle.h \
  -F"$QT/lib" -Wl,-rpath,"$QT/lib" -I"$QT/include" -I"$D" -ISources/ReadyHostedView/include \
  -framework QtCore -framework QtGui Engine/Host/DisplayLibrary/tests/hud_atlas.cpp \
  -o "$T/atlas"
QT_QPA_PLATFORM=offscreen "$T/atlas"
clang++ -std=c++17 -O1 -fsanitize=thread -isystem "$VK/include" \
  "$D/tests/kms-immediate.cpp" -o "$T/kms"
"$T/kms"
~~~

The CPU test checks isolated sessions, unchanged and resized packets,
validation, and 10,000 concurrent updates. The KMS test checks HUD
recording and the KMS signal in one submit.

#### Original JSON atlas CPU measurement

Use the signed frontend in APP to generate synthetic data. This does
not require a game or an OpenPCI lease. Rebuild the atlas test without
sanitizers and pass one of the preview files. The benchmark drops the
widget, warms the digit cache and varies just the FPS label on a fixed
graph for 1,000 packets. The timer includes Qt parsing, shaping, scene
construction, validation and publication. It excludes input generation,
Swift formatting and all GPU work.

~~~sh
mkdir -p "$T/preview" "$T/private"
"$APP/Contents/MacOS/ReadyEngine" --data-root "$T/private" \
  --performance-overlay-preview "$T/preview" --skip-permission-setup
clang++ -std=c++17 -O2 -include arm_acle.h -F"$QT/lib" -Wl,-rpath,"$QT/lib" \
  -I"$QT/include" -I"$D" -ISources/ReadyHostedView/include -framework QtCore -framework QtGui \
  Engine/Host/DisplayLibrary/tests/hud_atlas.cpp -o "$T/bench-atlas"
for layout in column row; do
  QT_QPA_PLATFORM=offscreen "$T/bench-atlas" "$T/preview/osd-$layout.json"
done
~~~

M4, Qt 6.7.3, 14 December 2026, revision 49d6beb. Median of three run
means. These values describe the original v1 JSON route. The preview
benchmark still accepts JSON through a compatibility adapter. The label
count and widths can vary with live system values in the preview.
The byte columns compare a raw four-byte panel to the changed quad
list after the coverage upload. They do not measure traffic on PCIe.

| Layout | Dimensions | Bitmap bytes | Quad bytes | Preparation µs |
|---|---:|---:|---:|---:|
| Column | 432 × 836 | 1,444,608 | 12,320 | 113.11 |
| Row | 1472 × 120 | 706,560 | 7,680 | 60.41 |

The Apple M4 offscreen handoff test rendered ten small panels with
three changed scenes and two distinct masks, including a replacement
of equal byte length. It reported three updates, four cached command
replays and zero skipped or failed draws. These are correctness checks,
separate from any physical KMS or game benchmark.

### CPU writer benchmark

Compile `Sources/ReadyTelemetry/ReadyTelemetry.c` with clang -O3, then link
it with `Engine/Host/DirectVulkan/tests/linux-counters.cpp` using clang++
-O3 -std=c++17 and the ReadyTelemetry and Vulkan include directories. Run
with the absolute path to the signed ReadyVulkanPresent.dylib and a new
file in a private temporary directory. Set DYLD_LIBRARY_PATH to the signed
app's Contents/Frameworks for the standalone test process. The test checks
ring wraparound, late samples and zero timestamps, then reports medians of
nine batches of one million calls. The two numbers cover the accepted-frame
callback and timestamp plus Metal result processing in the shared ring. They
exclude GPU sensors, drawing and the Metal callback itself.

### Counter verification on 14 December 2026

On M4 and RTX 2080 Ti, run Engine/LinuxWine/test_titles.py with
--vendor nvidia --child 11 --child 12 --resident-child --detach
and --mac-return pyrowave or --mac-return framebuffer. Each test
uses the same GPU owner throughout. The values below count game events
and positive Metal timestamps by teardown, including a menu exercise.
They are functional checks, not throughput tests.

| Transport | Linux D3D11 | Linux D3D12 |
|---|---:|---:|
| PyroWave | 120 / 119 | 120 / 116 |
| Framebuffer | 120 / 119 | 120 / 117 |

Both runs returned to the library and released OpenPCI. The CPU test on
the signed presenter measured 12.18 ns per game record and 15.42 ns per
Metal result. It supplies strictly increasing timestamps to emulate distinct
drawables even if consecutive clock reads are equal. No total HUD overhead
or improvement in game FPS is inferred from this microbenchmark.

### Validation on M4 and RTX 2080 Ti

On 14 December 2026 the resident test with PyroWave, Mailbox and
async compute reported 118 GPU intervals per 120 presentations for
D3D11 and D3D12, with zero skipped slots. The first marker
establishes a baseline and the last query can remain pending at teardown.
Both live snapshots had matching graph endpoints and counter values.
A CPU-only test with two simultaneous Metal producers retained 2,000
distinct timestamps. The writer microbenchmark measured 12.73 ns/game
record and 16.67 ns/Metal result, excluding Vulkan marker cost.

A replay of the saved Rocket League graphics, compute and previous
selector traces gave final 10-second lows of 154.18, 127.59 and 176.09
FPS respectively. The live results matched an independent full sort.
Session lows were within 0.03 FPS of the corresponding exact values.
The replay uses accepted presentations only. It cannot verify delivery
to Metal or reconstruct GPU timestamps absent from those traces.

### Driver memory residency (experimental)

Set `READY_DRIVER_MEMLOCK=1` on Ready before it acquires the GPU. The shared
64 MiB budget covers driver images, synchronization objects and Linux CPU
metadata. At least 4 MiB is reserved for host controls. The backend requests
read-ahead when macOS denies a lock on signed text. The ELF bridge keeps up to
8,192 native wait objects in a prewired pool. Each stripe can fall back to the
regular allocator when full.

The firmware worker reads LKL's `/proc/kpageflags` in small batches between
firmware requests. It selects slab and page-table memory outside the DMA
windows, checking individual Darwin pages for residency and references.
References are a hint. The worker reserves headroom for page tables and for
pages observed returning from the pager. It pauses new Linux locks under
memory pressure and releases locks when it sees a change to an ineligible use.

- `READY_DRIVER_MEMLOCK` logs lock results, image verification, the current
  split of the budget and the cumulative process-wide decompression count.
- `READY_DRIVER_LKL` reports each completed pass. `metadata_paged_out_bytes`
  covers the selected kernel metadata. `verified_previous_bytes` counts earlier
  locks observed wired on this pass. `returned_locked_bytes` counts newly locked
  pages previously seen paged out.
- `READY_DRIVER_DMA` reports Linux free/available RAM and DMA registrations
  approximately every five seconds. Each pass can retire one dynamic registration
  with zero references after 30 seconds idle (5 seconds under memory pressure).
  `trimmed_bytes` counts retired registrations. Their physical pages can still be
  resident or covered by other mappings.

## Stream

When the game is shown in Ready's window the present layer streams it: PyroWave (encoded by compute
shaders on the external GPU, decoded with Metal on the Mac) or, as a fallback, a raw framebuffer copy.
Each swapchain publishes its settings (transport, chroma, source and encoded size, the screen's
refresh, bitrate and bytes per frame) and appends one record per frame it shows to a 4096-entry ring:

- *GPU wait* spans the native submit and its fence. It includes preceding game work, the encode or copy, and host wake-up time.
- *Encode* measures the encoder commands with Vulkan timestamps, including the readback. This is part of the GPU wait. Normal Linux sampling covers one encode in sixteen. A zero value means no measurement.
- *Decode* adds preparation of the Metal buffers to the wall time of decoding and color conversion on the Mac. Waiting for a drawable is measured separately.
- *Present* includes acquiring the drawable and the interval from decode completion to Metal presentation, including a fallback blit where required.
- *Latency* starts at the native present request and ends at Metal presentation. It includes queueing and frame selection. These stage counters can overlap, so adding them does not give latency.
- *Bytes* is the useful encoded payload plus the eight-byte sequence header. Vulkan can copy more than that. The number excludes other PCIe traffic.

If Metal reports a zero presentation time, the frame is absent from the shown-frame statistics. A separate bounded estimate for audio does not populate that ring or change measured FPS. Direct KMS reuses the output timing ring without copying pixels.

The [PyroWave guide](../Engine/PyroWave/README.md) describes the two Wine paths, audio correction, live bitrate changes and per-frame diagnostic fields.

**PyroWave presets.** Select Auto or Personalizzato in *Schermo* or the
*Personalizza* panel. Auto uses the actual encoded frame size in either
orientation. The nearest reference height to the shorter side sets the
class, with midpoints going to the larger class. Multiply that reference
bitrate by the ratio of actual to reference pixel counts and round to
whole Mbps. This gives the following 16:9 references.

| Size | Mbps | Chroma |
|---|---:|---|
| 3840 × 2160 | 2000 | 4:4:4 |
| 2560 × 1440 | 900 | 4:4:4 |
| 1920 × 1080 | 500 | 4:2:0 |
| 1280 × 720 | 225 | 4:2:0 |

For example, 1920 × 1200 uses 556 Mbps at 4:2:0, 2560 × 1600 uses
1000 Mbps at 4:4:4, and 3440 × 1440 uses 1209 Mbps at 4:4:4.
Personalizzato keeps the same target rate and color at all resolutions.
Old saved bitrate values remain available under Personalizzato. Auto is
the default. Use the slider (50–8000 Mbps) or type a value (50–20000).
PyroWave supports 4:2:0 for even dimensions and 4:4:4. The packet budget
is spread over the screen refresh and clamped to 64 KiB–8 MiB per frame.
The encoded payload may be smaller. Uncompressed framebuffer return and
monitor scanout do not apply codec presets.

Both Wine paths use the same resolution policy. Darwin reads a packed
atomic policy in the former reserved telemetry word and keeps the legacy
bitrate field. The resident Linux view also forwards live edits to its
generation-bound native stream. Outside the launcher a positive
`READY_PYROWAVE_MBPS` specifies a manual rate and `READY_PYROWAVE_CHROMA`
selects 420 or 444.

The frame-time graph can draw the game's presents, the frames shown in the window, or both
(*Grafico: gioco / PyroWave / gioco + PyroWave*).

## Sensors and system controls helper

`ReadySensorsHelper` (in `Contents/MacOS`, daemon plist in `Contents/Library/LaunchDaemons`) is a
launchd daemon Ready registers with `SMAppService`; the user allows it in System Settings › General ›
Login Items. It runs `ReadySystemSensors` as root and serves the latest reading over XPC
(`app.ready.sensors`). Both sides check the other's code signature: same team, identifiers
`app.ready.launcher` or `app.ready.inprocess` for the client and `app.ready.sensors` for the daemon. Recent macOS freezes the CPU energy counters for
unprivileged processes, so CPU and SoC power need the helper. At every startup
Ready validates the bundled daemon and its signature, registers it when missing
and requires a compatible reply over XPC before opening the library. macOS
may require the user to approve the service. An enabled status alone does
not confirm that the daemon is reachable. If communication drops later,
local readings remain available for other sensors.

Build with a real identity for the helper to work: `READY_SIGN_IDENTITY="Developer ID Application: …" ./build.sh`.
`ReadySensorsHelper --dump [seconds]` prints readings as JSON.

## Audio and Wi-Fi in the persistent header

The volume, Bluetooth and Wi-Fi icons open their panel without a card, in the
place of the header's icons and clock. It is as wide as from the clock to the
last icon (`HeaderTools.span`), so the media widget, the tabs and the page stay
as they are. The other icons and the clock fade. The pressed one glides to the
middle while its name comes out at its left. For Wi-Fi and Bluetooth a thin
divider and the switch come out at its right. Name, icon and switch are one group
(`ControlFrame.bar`). Under it the elements of the panel come out one after the
other. Closing is the same backwards.

Behind all of the elements alike the page is slightly blurred and a little darker
(`ControlFrame.zone`). Neither has an edge: to the left of the elements and below
them the page is sharp again little by little. The blur grows and shrinks by its
radius, because the opacity of a layer does nothing to its background filters.
With Reduce Motion everything only fades, and with Reduce Transparency there is
an almost opaque shade instead of the blur.
The header's icons and its clock are layers of their own (`HeaderToolLayers`). An
open panel has these same layers over its blur, so that none of them is ever
blurred, there twice or missing for a frame.
`ControlStage.swift` draws this on the Mac and `ReadyControls.qml` on the
monitor, with the same shapes and times. Over a page that shows a game, the page
gives way to its own picture at once, and only then that goes out of focus: two
of them that cross would let more of the game through.

Core Graphics and Core Text draw each panel once, on a transparent background.
Both sides cut the same raster into the strips of `ControlFrame.elements`. A
strip with a new name arrives by itself, and another `ControlPopover.place`
replaces all of them. Mouse input from Qt carries a panel ID and coordinates.
Password keystrokes stay with the foreground launcher and only masked dots reach
the renderer.

With a controller, move up from the first row and then left or right. The panel
opens with the focus on its first choice, and the focus stays in it until Back,
which first returns from a list and then closes the panel. L1 and R1 turn the
pages of a list. A click outside or on the icon closes it too.
Audio settings apply to the Mac. Games that pin a device may ignore a default
device change. Volume and mute are offered only if the device allows writes.
Selecting a microphone never starts recording.

The recording button counts five seconds down before a recording begins and then
shows how long it has run. Its red reaches out to the left, holds the time beside
a square and is one button: a press stops the recording, or cancels it during the
countdown. The menu, its shortcut and the Share button of a controller begin at
once. Where the window has no room for the wide button, it holds only the time.
`RecordingTimer.swift` draws it in layers on the Mac and `ReadyHeader.qml` on the
monitor.

Helper protocol v4 checks the active console user before applying a command.
Only explicit CoreAudio operations, Wi-Fi power and association with a selected
CoreWLAN network are accepted. Ready can also use those APIs as the current
user without a registered helper. A missing reply to a write never triggers
an automatic replay. Policies requiring an administrator are left in place.

The header reads power, signal strength and link information with CoreWLAN.
The power switch uses the helper without waiting for location consent.
The setup checks, subsequent launches and bulk authorization skip Location
Services. A person can request location access explicitly from the Wi-Fi
panel or the optional row in Privacy settings. When access is denied or
disabled system-wide, the panel offers to open System Settings.

Only an open Wi-Fi panel with authorization reads the network name.
Choosing *Altre reti* or *Cerca reti* retrieves nearby networks from the
foreground app without requesting coordinates. Results stay in memory for
reuse for up to 60 seconds. Power or association changes and loss of
authorization invalidate the scan results. Ready checks permission again
before accepting an asynchronous result or submitting a join request.
Only open and supported WPA2/WPA3 Personal networks
are offered for joining. Passwords are entered in a secure field and excluded
from the display model, logs and preferences. Ready does not store a password
for future joins. An enterprise profile or captive portal can require separate
setup. Helper approval does not grant recording or other privacy permissions.

## Bluetooth in the persistent header

The Bluetooth icon stands between sound and Wi-Fi and opens the same kind of
panel: the power switch, the paired devices and the ones found nearby. It is
there to pair and connect a controller, headphones, a keyboard or a mouse with
the controller in hand. The icon is struck through while Bluetooth is off.

| Part | File in `Sources/ReadyLauncher` |
| --- | --- |
| Rules: consent, search, questions, timeouts | `Settings/ReadyBluetoothControls.swift` |
| macOS: CoreBluetooth and IOBluetooth | `Settings/MacBluetooth.swift` |
| Names, kinds, batteries, order of the list | `Settings/BluetoothDevice.swift` |
| Pages of the panel | `Interface/BluetoothPopover.swift` |

`BluetoothSystem` is the border between the rules and macOS. The tests put a
fake there. In a process that is not Ready's own app bundle the real one does
nothing, so a test or a tool never asks for the consent or touches a device.

**Consent.** The required permissions include Bluetooth. Ready checks the
stored choice during setup and requests access from the foreground launcher.
The dialog shows `NSBluetoothAlwaysUsageDescription`. After a refusal, the
permission control opens the Bluetooth pane of System Settings. Device
discovery runs only in the open panel, after approval.

**The helper is not used.** Every IOBluetooth call goes through CoreBluetooth to
`bluetoothd`, which checks the privacy consent of the calling process. A launchd
daemon is a different process without a session in which macOS could ask, while
the user's own app needs no privilege for any of this, the power switch included.
So the helper has no new command, and its protocol and version are unchanged.
Bluetooth is not reachable from web pages.

**Search.** It runs only with the panel open, for two minutes at most, in
rounds of ten seconds. It stops when the panel closes, a pairing or another
command starts, or a game starts. Over a running game it starts only with
*Cerca dispositivi*. Names of nearby devices are untrusted: Ready removes control
and direction characters, cuts them to 40 characters and draws them as plain
text. Devices without a name are not listed.

**Pairing.** A press on a nearby device pairs it and then connects it. Ready
shows the code to compare or to type on the device, or asks for the device's
code. The [on-screen keyboard](CONTROLLERS.md#on-screen-keyboard) types it. A
pairing goes on if the panel closes, and its question is there at the next
opening. No answer in a minute is a refusal. Failures stay in the row of their
device.

**Questions.** Forgetting a device always asks. Disconnecting asks for the
controller in use. The switch asks when the controller in use, a keyboard or a
mouse would disconnect, and names what goes.

The list follows macOS's notifications. `system_profiler SPBluetoothDataType`
and the I/O Registry, read when the panel opens or a device joins, give the
batteries. The power switch and *Dimentica dispositivo* use functions of
IOBluetooth that Apple does not document. Ready looks them up at run time and
leaves the control out when they are missing.

The input service finds a new controller by its HID matching notification, as
over USB. Nothing has to restart.

Run `swift test --filter BluetoothTests` for the offline checks.

Run `swift test --filter ControlsTests` and, with PySide6 Essentials 6.7.3,
`python3 Tests/ReadyControlsTests/check_header.py` for the offline UI checks.

## Checking without a game

- `ready --performance-overlay-preview DIRECTORY` writes a synthetic engine session (GPU block,
  five seconds of present times and of stream records, a bitrate request read back on the engine
  side) into a real session file, reads it back through
  `PerformanceMonitor` with the Mac's sensors, prints every counter and renders the on-screen
  display (column and row), the overlay widget and the *Personalizza* panel to PNG files.
- Set `READY_PERFORMANCE_PREVIEW_SYNTHETIC=1` to export the preview fixtures without sampling
  the Mac, and pass an isolated `--data-root`. The expanded GPU picker is available in
  `customize-gpu.png` and `customize-gpu.json`. `osd-compact` uses the RTX profile from the
  verification matrix. `osd-dense` and `osd-dense-row` use full selections, and `osd-apple`
  omits the external GPU. Set
  `READY_PERFORMANCE_PREVIEW_JSON_ONLY=1` to export the projected UI and telemetry without PNGs.
- The helper's XPC service and signature checks can be exercised as a user agent
  (`launchctl bootstrap gui/$UID` with a plist that runs `ReadySensorsHelper`): a client signed as
  `app.ready.launcher` or `app.ready.inprocess` by the same team gets readings, any other identity is refused.

## Card tuning

The overlay's **Prestazioni → Dettagli → Performance** button and the *Prestazioni* settings tab tune the
external GPU (fans, clocks and voltage, limits, LEDs) through profiles: see [GPU_TUNING.md](GPU_TUNING.md).

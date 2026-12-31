# PyroWave in Ready

[build.py](build.py) pins the Vulkan and Metal code from
[PyroWave](https://github.com/Themaister/pyrowave/tree/a32b05e03d70826b19d4d11ff74fe166ed74371b)
and the Vulkan backend from
[Granite](https://github.com/Themaister/Granite/tree/53090429539bf3404250d18fe58db971f0907c04).
The recipe applies local patches under their original MIT terms, keeps the
notices, and tracks changes to the patch files in its source cache.

## Readback during live bitrate changes

The encoder reuses its two largest bitstream allocations per frame context.
The [readback patch](pyrowave-bounded-readback.patch) limits each Vulkan copy,
host mapping and noncoherent cache invalidation to the current frame's range.
The encoder can grow its allocation again without losing that bound.

For an aligned budget of B bytes and M bytes of metadata, Vulkan reads back
M bytes of block records and B + M bytes of bitstream space, exactly as with
a new encoder. B rounds down to the nearest four bytes. M is eight bytes
per block for this resolution and chroma layout. The payload can be much
smaller. Reading its length before issuing the copy would introduce a CPU
round trip between packing and the transfer. No extra fence is required here.
Granite rounds the invalidate range out to noncoherent atom boundaries.

## Encoding scratch storage

The [quantization patch](pyrowave-quant-scratch.patch) sizes the intermediate
coefficient buffer before the bitrate limit is applied. The pinned
[quantizer](https://github.com/Themaister/pyrowave/blob/a32b05e03d70826b19d4d11ff74fe166ed74371b/shaders/wavelet_quant.comp)
reserves one byte for all eight signs and one byte per magnitude plane
within a 4 × 2 group. Its 15 rate-control entries include the all-zero
choice, so a supported group can use 14 magnitude bytes and one sign byte.
Each 8 × 8 tile contains eight such groups.

The encoder already counts every tile in its five levels, including partial
tiles. The full image is padded to a multiple of 32 with a minimum extent of
128 in each direction. Level zero skips the two chroma components in 4:2:0.
The coarsest level includes all four subbands and the others have three.
The buffer needs eight bytes of counters plus 120 bytes per tile.

| Encoded image | Tiles | Requested coefficient storage |
| --- | ---: | ---: |
| 1920 × 1080, 4:2:0 | 49,125 | 5.62 MiB |
| 1920 × 1080, 4:4:4 | 98,085 | 11.22 MiB |
| 2560 × 1440, 4:4:4 | 173,160 | 19.82 MiB |
| 3840 × 2160, 4:4:4 | 391,770 | 44.83 MiB |

This stays in Granite's device memory domain, normally VRAM on discrete
cards. No host readback slot or per-frame DMA copy grows. The Metal encoder
used by offline fixtures follows the same sizing rule. Initialization
fails cleanly if a scratch buffer cannot be allocated or the device's
Vulkan storage buffer range is insufficient.

## Preparing a Metal decode

The [Metal extension](pyrowave-prepared-metal.patch) lets the Ready wrapper
offer a pair of prepared Metal buffers to the same dequantization and inverse
wavelet passes used by the packet decoder. This entry point is local to the
Ready build. The standard PyroWave packet API remains available.

The encoder clears its payload counter at the start of each encode. The
[packing shader](https://github.com/Themaister/pyrowave/blob/a32b05e03d70826b19d4d11ff74fe166ed74371b/shaders/block_packing.comp)
reserves each coded block with a single atomic addition of its length in
words. Records identify the start and length of each such block, including
its own header. This produces a dense prefix in GPU execution order. The
decoder uses a table indexed by block number, so reordering or repacking
those blocks is unnecessary.

Ready validates the blocks, converts each nonempty record to its 32-bit
word offset and marks skipped blocks with UINT32_MAX. The prepared payload
has at least 16 zero bytes of trailing padding for dequantization. A Metal
command buffer retains both resources during execution. The caller must
wait for completion before rewriting either buffer.

The prepared path leaves the packet parser's current sequence untouched.
Only packet-based decoding consumes the internal upload slots or calls
`mark_frame_decoded()`.

## What changes during playback

The budget per frame is the requested Mbps times 125,000 divided by the
display refresh, limited to 64 KiB through 8 MiB. At 60 Hz a 500 Mbps
request allows 1,041,666 bytes and 2,000 Mbps allows 4,166,666. At 8,000
Mbps the 8 MiB cap is already active. A renderer running above refresh
can encode more frames per second than the rate-control reference.

Previously, increasing the rate without rebuilding the encoder could
exceed the first packet's CPU capacity. A two-packet result failed the
one-packet check, even for a valid frame. On Darwin this selected the
uncompressed framebuffer for the rest of the swapchain. On Linux it could
end the stream. Decreasing the rate after a large allocation had a separate
cost, since the transfer covered that allocation's full capacity.

Both presenters now query the current mapping after the same Vulkan fence.
The encoder can immediately reuse its readback storage once the dense
payload has been copied into a Metal slot. Each Linux output job owns
its own slot. Changing size or chroma cannot alter a frame still in decode.
The public packet path also grows the CPU buffer for the current mapped
length. A failed Metal allocation can use that path. Invalid block metadata
is rejected before dispatch. Ready never lowers the selected chroma or
bitrate in response to load.

A writable BGRA8 drawable of the correct size can receive the final color
pass in either Darwin scheduling mode. In synchronous mode the presenter
also follows the mode of the individual frame and consumes the complete
list of wait semaphores. The completion check protects reuse of the Metal
buffers. FIFO, Mailbox and Immediate keep their existing ordering rules.

Linux guest threads still hand off Vulkan work to one Qt owner. The first
request in a batch posts a [Qt event](https://doc.qt.io/qt-6/qcoreapplication.html#postEvent).
The event contains no request or guest data. The owner takes the batch
under the same lock used by its producers, runs the requests in order,
then publishes the results before waking the callers.

## Audio and video on one clock

The optional [clock](../../Sources/ReadyTelemetry/include/ReadyAVClock.h)
follows the v4 telemetry structure in the session file. Its original
size field and all earlier offsets stay unchanged. Older files and a
missing mapping leave audio unadjusted. Callbacks retain their own title's
mapping, and only the active frame writer supplies video observations.

The presenter measures the interval from the application's native Present
to [Metal's presentation time](https://developer.apple.com/documentation/metal/mtldrawable/presentedtime).
A zero time can mean a dropped frame. After at least eight consecutive
untimed callbacks and no recent real presentation, the callback time can
supply an **estimate** for audio. It never counts as a displayed frame.
The filter starts with four measurements, limits outliers and expires
after 500 ms without an update.

The [audio controller](../../Sources/ReadyHostedView/ReadyAVAudio.h)
converts the Core Audio [host timestamp](https://developer.apple.com/documentation/coreaudiotypes/audiotimestamp/mhosttime)
to the same uptime clock. It counts the output lead once. On
[Wine Darwin](../Wine/README.md#shared-audio-output-on-darwin), the last
successful WASAPI write supplies a timestamp and size. The older frames
ahead of that write give the remaining queue time. On
[Wine Linux](../LinuxWine/README.md#audio-timing-with-pyrowave), the WSD
ring has positions only. Its latest batch is estimated between two
observations of the producer cursor. Each output has independent history.
One active output at a time supplies the video deadline.

- If audio would play first, the output callback adds up to 96 ms in a
  preallocated delay line. At first render only, it can use the end of
  the initial queue for a conservative estimate. Playback is never
  restarted just to acquire a returning video clock.
- During continuous playback the read rate changes by up to 1% for a
  large correction and 0.4% near the target. This can temporarily change
  pitch. A change of 30 ms can take several seconds. The controller can
  move immediately across verified digital silence on all channels.
- The guest read cursor advances as usual. On a short write the callback
  removes only unheard underrun padding and shortens the delay by the same
  number of frames. A gap longer than the buffered audio still reaches
  the output. Pausing preserves the queue. Reset and close discard it.
- When audio is later, Ready can ask Metal for the refresh nearest the
  uncorrected audio deadline using [timed presentation](https://developer.apple.com/documentation/metal/mtlcommandbuffer/present%28_%3Aattime%3A%29).
  It requests at most one refresh or 16 ms ahead, whichever is shorter.
  Immediate, a single-frame queue or flight limit, low latency and
  untimed displays never request a later refresh for audio. The requested
  deadline does not add a CPU sleep. The display can still present later.

The inputs measure delays in Ready. There is no common source timestamp
for arbitrary game PCM and swapchain images. The game mixer, panel response,
remote desktop delivery, wireless headphones and acoustic travel time
can add offsets beyond these observations. The live controller does not
retime recording tracks or change system volume. It does not process
microphones, browser playback or direct-monitor output.

## Diagnostics

Set these variables on the relevant host before launch. The normal paths
require no overrides.

| Setting | Effect |
| --- | --- |
| `READY_PYROWAVE_PREPARED=0` | Use the complete packet and parser for comparison. Current-frame bounds still apply. |
| `READY_PYROWAVE_TIMING=1` | Log stage timings on a session with telemetry. Sample every Linux encode. Per-frame logging can affect performance. |
| `READY_PYROWAVE_STATS=2` | Ask the encoder to print its own GPU stage times at two-second intervals. |
| `READY_AV_SYNC=0` | Disable the title's live A/V controller. |
| `READY_CA_PULL_EVENTS=0` | Use the original Darwin WASAPI event timer for diagnosis. |

The `READY_PYROWAVE_TIMING` record uses uptime nanoseconds for `begin_ns`.
Other times use microseconds. `queue_us` ends at submission, `fence_us`
includes the encoder, `packet_us` covers preparation and `output_queue_us`
ends when the display worker begins acquisition. `drawable_us` measures the
drawable wait. `metal_us` spans decode through command completion.
`shown_us` uses a real display timestamp. `callback_us` gives the age at
notification, including any callback scheduling delay. `video_us` is the
filtered age, `estimated` marks the fallback, `audio_us` is the original
output delay, `pad_us` is the applied delay, and `removed_padding` counts
unheard filler frames removed after short writes. Zero timing values may
indicate an unavailable observation. No PCM or image data is logged.

## Offline test

The test uses the real encoder and calls the Lavapipe Vulkan ICD directly.
It verifies the driver and subgroup, records actual Vulkan buffer copies,
checks both chroma layouts against the Metal parser and verifies that the
active blocks cover exactly one contiguous prefix in arbitrary order.
It verifies the scratch buffer allocation, simulates a failed allocation
and retries, then reconstructs the payload lengths from the bit planes and
packed signs to detect truncated intermediate data.

On an Apple Silicon Mac with a local Mesa Lavapipe build, set `LVP` to the
absolute path of `libvulkan_lvp.dylib` and `WORK` to a private build directory.
From the repository root run

```sh
python3 Engine/PyroWave/build.py --work "$WORK" --output "$WORK/out" --jobs 2
codesign --force --sign - "$WORK/out/libpyrowave-shared.1.dylib"
xcrun clang++ -std=c++17 -O2 -I"$WORK/out" -I"$WORK/pyrowave/metal" \
    -I"$WORK/pyrowave/Granite/third_party/khronos/vulkan-headers/include" \
    Engine/PyroWave/tests/readback.cpp "$WORK/pyrowave/metal/pyrowave_bitstream.cpp" \
    "$WORK/out/libpyrowave-shared.1.dylib" -Wl,-rpath,"$WORK/out" -o "$WORK/readback"
LP_NUM_THREADS=2 LP_NATIVE_VECTOR_WIDTH=512 "$WORK/readback" "$LVP"
```

The small test uses 324 × 184 at budgets from 64 KiB to 8 MiB and back.
To include 1920 × 1080 and 2560 × 1440, pass a fresh empty directory as a
second argument. At both resolutions the test changes the requested rate
from 225 through 500, 2000 and 8000 Mbps, then back to 225 Mbps at 60 Hz
with the 8 MiB cap. For each synthetic input it writes the standard packet
(`.packet`), its unordered GPU payload without the sequence header or final
padding (`.raw`), and the block offset and length pairs in 32-bit words
(`.meta`). Keep these generated files outside the repository.

### Checking the two presenters

Run the clock and block checks independently. These tests use no display,
sound device or external GPU. The CPU audio checks run a synthetic WSD
peer and exercise pauses, resumes, underruns, resets and clock expiry.

~~~sh
python3 -B Engine/PyroWave/tests/check.py --work "$WORK"
python3 -B Engine/LinuxWine/test_audio.py --cpu-only --work "$WORK"
~~~

The extended suite uses the packaged module, Mesa Lavapipe for encoding,
and the Mac's Metal device for offscreen decoding. Point APP to Ready.app
or ReadyEngine.app and SDK to Ready's Vulkan build containing include/.
It never requests an OpenPCI lease. Run it in the background.

~~~sh
python3 -B Engine/PyroWave/tests/check.py --work "$WORK" \
    --app "$APP" --sdk "$SDK" --source "$WORK/pyrowave" --lvp "$LVP"
~~~

The extended test adds 3840 × 2160 to the readback run, checks every BGRA
byte of the prepared frame against the public decoder and then exercises
both presenters. It switches 4:2:0 and 4:4:4 and changes rate from 50
through 8,000 Mbps and back. The variants include automatic selection,
FIFO, Mailbox, Immediate, synchronous presentation, the packet reference
and a Darwin wait list longer than 16 semaphores. A headless display can
report zero Metal presentation times even when every decode completes.

For an isolated receiver comparison, build the test from the same
source tree and pass the initialised test files described above.

~~~sh
xcrun clang++ -O3 -std=c++17 -fobjc-arc -INativeEmbedding -I"$WORK/pyrowave/metal" \
    "$WORK/pyrowave/metal/pyrowave_bitstream.cpp" Engine/PyroWave/tests/metal-frames.mm \
    "$APP/Contents/Frameworks/ReadyPyrowave.dylib" -Wl,-rpath,"$APP/Contents/Frameworks" \
    -framework Metal -framework QuartzCore -framework Foundation -o "$WORK/metal-frames"
READY_TEST_METAL_ITERATIONS=60 "$WORK/metal-frames" "$WORK/frames/"*.packet > "$WORK/metal.csv"
~~~

Each pair alternates its starting path after eight warm-up pairs. The
packet reference packs the same recorded blocks before decoding. The
timer starts after obtaining the drawable and ends when the Metal
command buffer completes. This comparison excludes game rendering,
external GPU encoding, link transfer, drawable acquisition and screen
refresh. Never infer game FPS or panel latency from these times.

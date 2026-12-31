# Offscreen native Metal comparison

Use an Apple Silicon Mac with Xcode's Metal toolchain, Python 3 and a dedicated
scratch folder outside the Ready checkout. From the repository root, build
once and keep the executable beside both generated libraries and `sources.json`.

```sh
out=/Volumes/SSD/native-bench
python3 Tests/NativeBench/build.py "$out"
env -u READY_NATIVE_GPU_FD "$out/bench" | tee "$out/apple.log"
```

The same arm64 executable can run as an already admitted Ready renderer
client. The owner must first accept the GPU session and hand the benchmark
the connected anonymous UNIX stream as inherited descriptor 3. Set
`READY_NATIVE_GPU_FD=3` in that launch and pass `--require-ready`. The latter
rejects an absent session before creating an Apple device. An invalid or
disconnected channel fails the run. The benchmark never discovers drivers,
starts the GPU owner or launches an installed game. Compare the same
executable and library hashes on both paths.

## What the numbers cover

Each case runs twice, first without a copy and then with a GPU blit to a
mapped shared buffer. Each mode discards two warm-ups and reports the median
of 31 submissions, with one command buffer in flight. Pipeline compilation,
buffer allocation and checking the final output happen outside the timer.

- `gpu_ms` and `gpu_with_blit_ms` use the command buffer's timestamp interval
  in milliseconds. Missing timestamps appear as `nan`.
- `wall_ms` and `wall_with_readback_ms` include creating and encoding the
  command buffer, submission, synchronization and any CPU or transport work
  to make the output available. The readback mode copies the whole output.
- `wall_per_s` and `readback_per_s` are reciprocal submission times. These
  are offscreen workloads. They do not measure display refresh, on-screen
  presentation or game frame rate.
- `--compute` selects FP32 only. Each of 262,144 threads performs 4,096
  iterations of eight FMAs, counted as two operations each. The upstream
  0.5 input overflows this recurrence. Ready uses `(1 + i % 113) / 65536` and
  checks every result against a scalar reference. Non-finite results and
  relative errors above 0.0001 count as mismatches.
- `--render` selects drawing only. At 1280 × 720 and 1920 × 1080 the test
  draws a 128 × 128 grid with 32,768 nondegenerate triangles, identity
  transforms and Depth32Float. `--direct` selects independent triangles,
  `--indexed` a UInt32 strip with degenerate connectors. Both run by default.
  `--no-depth` disables depth testing for diagnosis. Every final BGRA8 pixel
  is checked against its expected gradient, allowing one code value of
  rounding per channel. Exact FNV-1a checksums may differ within tolerance.

A nonzero exit indicates a setup or execution error, invalid arguments or
a failed comparison. For automated checks capture the executable's own
exit status before piping its output.

## Inputs and licensing

The Ready CLI and `Grid.metal` are original GPL-3.0-only test code. No
third-party shader source, compiled libraries or generated executable belongs
in this checkout or the app bundle.

- The build checks the [MIT declaration](https://github.com/fangde/metal-gpu-bench/blob/3dbd0a232f5ad12c97daccf5d08f83a7a16b1828/README.md#license)
  and the SHA-256 of both the README and
  [FP32 template file](https://github.com/fangde/metal-gpu-bench/blob/3dbd0a232f5ad12c97daccf5d08f83a7a16b1828/gpu_bench/bench_flops.py)
  at the pinned revision of fangde/metal-gpu-bench. It extracts just the
  FP32 kernel in temporary storage and substitutes the iteration count. It
  does not import the Python module or install Python dependencies. Use
  `--metal-gpu-bench /path/to/checkout` to supply the pinned files offline.
- For an optional local comparison with
  [ctsilva/triangle-rendering-benchmarks](https://github.com/ctsilva/triangle-rendering-benchmarks/tree/37a702cf264bbd6764dfc5f717a5bd5bfeff4921),
  pass `--triangle-checkout /path/to/authorized/checkout`. The pinned tree
  has no explicit license declaration. Only use this option with an
  authorized local copy. The build never downloads that shader. It checks
  the SHA-256 of `Shaders.metal`, uses the original vertex and fragment
  functions unchanged and records the origin in the scratch manifest.

## Offline command checks

```sh
Tests/NativeBench/test_commands.sh "$out"
```

This separate executable links a recording transport in place of the GPU
channel. It checks command fields, callbacks, unchanged and sparse updates,
the compute write mask, texture subresource commands, BC block limits,
invalid copy bounds and transport rejection. Its deliberate negative cases
emit error messages. It reports no GPU results, downloads no source and
performs no Metal rendering.

The incremental compute check resolves a synthetic `default.metallib`,
binds one RGBA32Float image as both input and output and schedules a second
dispatch to BGRA8 from a completion handler. It checks all three uniform
buffer bindings, their submitted bytes, callback order on a queue of depth
one and both valid and absent timestamps. The recording transport supplies
a known interval for this assertion. The actual renderer reports a GPU
duration, so the two Metal timestamps use host receipt time as an anchor.
Only their difference represents measured GPU work.

## The renderer in the process of the game

`Engine/NativeGames/build.py` always builds `ReadyNativeLocal.dylib`, which the
injected library opens when `READY_NATIVE_LOCAL=1`. With `--development` it also
builds `ReadyNativeLocalDevelopment.dylib`: the same renderer on the integrated
GPU of this Mac, for tests only. None of the checks below uses a card, the GPU
owner or a game, so none of them says anything about the drivers of the cards.

- `LocalTransport.c` puts the client in front of a fake renderer of its own
  process. It checks the order of the serial numbers across six threads, that
  every lent buffer comes back exactly once, also after a refusal, that a number
  refused is used again, a lost device with work in flight, an outcome that is
  skipped, a release made inside an event, removal during a request, and that a
  library others can replace is not loaded. Link it with
  `ReadyNativeTransport.c`, `ReadyNativeShare.c` and `ReadyNativeTrack.c`. Add
  `-fsanitize=thread` to look for races in the same scenarios.
- `run_local.py` runs any client of this folder against the development library,
  from the root of a private laboratory, and prints seconds and CPU time of the
  one process there is. The same client runs against a separate renderer with
  `lab apple --client NAME`.

  ```sh
  python3 -B Tests/NativeBench/run_local.py flow -- --require-ready
  python3 -B Tests/NativeBench/run_local.py heap -- --require-ready --frame-heaps
  python3 -B Tests/NativeBench/run_local.py pins --env READY_NATIVE_TWIN=force
  ```

- `test_local_hosted.sh SCRATCH LIBRARY Ready.app` follows a hosted program from
  launch to end: injection behind the three adapters of a Steam game, the
  constructor, a device asked for from `+load` and from a static constructor, an
  environment without Ready's names (also in the array `main` receives and in a
  child), the lookup of the Steam client from `main`, a resize, 42 pictures
  compared where the window would show them, plain and through PyroWave. It ends
  the program in eight ways with work on the GPU and three threads that create
  objects: return, `exit` on the main thread, on another, and while a thread still
  draws and presents, after a `fork`, `_exit`, a kill and `abort`. The last one
  leaves a crash report of `LocalGuest` in the user's folder. A last run checks
  that every part of the library writes its trace. SCRATCH must not lie under
  `/private`, where the decoder's path check of the test host fails.

The renderer says two lines at the end. `READY_NATIVE_ROUTE v=1 phase=closed`
counts submissions, completions and errors. `READY_NATIVE_LOCAL` counts requests
answered and posted, objects made on the asking thread and in turn, bytes lent,
copied and returned, and the microseconds spent waiting for room and in the queue.

A trace of this route is in the usual files, with the same process number for all
of them. Rows 21 and 64 have mode 1 for a request that was waited for and 2 for a
posted one, and row 22 is `2, 1, 1, 0`. These rows are new:

| Row | File | Interval | Values |
| --- | --- | --- | --- |
| 93 | renderer | creation answered on the asking thread | operation, payload bytes, 1 if it had to take its turn, 1 if refused |
| 94 | renderer | a submission, from the post to the end of its encoding | serial, ns in the queue, CPU ns of the render thread, bytes lent |
| 95 | renderer | none, at each present and at the end | since the last row: bytes copied, bytes returned, bytes lent, ns waited for room |
| 96 | metal | a command buffer, from commit to its last post | CPU ns of the commit, CPU ns of posting, bytes encoded, next step |

Row 93 and the renderer's row 21 do not overlap, except where the third value of
row 93 is 1: that request is in both. Row 96 exists on both routes and compares
what a commit costs the thread of the game.

## Texture, sampler and vertex-layout checks

Build this independent fixture offline with the same Xcode toolchain. The
shader and test driver are original Ready code. Keep the executable, source
file and compiled library together.

```sh
out=/Volumes/SSD/native-sampling
Tests/NativeBench/build_sampling.sh "$out"
env -u READY_NATIVE_GPU_FD "$out/sampling"
env -u READY_NATIVE_GPU_FD "$out/sampling" --source
```

For the external GPU use the same owner-admitted descriptor 3 and
`READY_NATIVE_GPU_FD=3` as above, passing `--require-ready`. Run first with
the compiled library and then with `--source`. The latter submits UTF-8
Metal source to the renderer service, which requires Xcode's Metal toolchain
and a supported language version. The guest does not spawn compiler tools.
`--compute` and `--render` select one stage of the test.

The compute kernel samples four quadrants of a 64 × 64 RGBA8 image with
nearest filtering. It checks all 16 output channels within 0.00001.
The render pass binds two independent images at texture slot zero of the
vertex and fragment stages. The vertex shader samples with repeat addressing
and consumes two Float2 attributes at byte offsets 0 and 16 of a 24-byte
record. The fragment shader samples with clamp addressing. It blends red,
green and alpha over a clear color while preserving blue through the write
mask. Drawing twice at equal depth tests Depth32Float writes and the strict
less comparison. The check allows one code value of rounding except for
blue, which must match exactly across all 4,096 pixels.

The fixture exercises a subset of Metal. It does not cover multiple color
attachments, stencil, multisampling, argument buffers, function specialization
or indirect command buffers. The source
path accepts language version and fast math. It rejects user-provided
preprocessor macros and unsupported compile settings. Probe methods report
unavailable features conservatively. An application that unconditionally
uses an unimplemented selector can still fail.

## Texture subresources and copies

This standalone test needs only the public SDK and Clang. It exercises
texture upload, download, clears and GPU copies without shader compilation.

```sh
out=/Volumes/SSD/native-textures
Tests/NativeBench/build_textures.sh "$out"
env -u READY_NATIVE_GPU_FD "$out/textures"
```

For Ready, pass `--require-ready` in the same owner-admitted descriptor 3
environment described above. All cases run by default. To isolate one or
more workloads, combine the following flags.

| Flag | Check |
| --- | --- |
| `--formats` | Partial R8 region in a non-power-of-two 2D mip, followed by 13 uncompressed formats on slice 2 of a 2D array, using padded CPU rows and five mip levels down to one texel. |
| `--bc` | Raw BC1 through BC7 block transfers in 14 format variants, including small mip tails. This checks block copies, without invoking a texture decoder. |
| `--mips` | Generate a mip chain for two RGBA8 slices. Copy whole levels into a smaller array and verify the average of each 2 × 2 source pattern. |
| `--cube` | Transfer a 3 × 2 rectangle from cube face 5, mip 1, to cube-array face 9, mip 2. |
| `--blit` | Clear BGRA8 and Depth32Float attachments at mip 1 on different slices, copy them into a padded buffer and copy the color into another texture. |
| `--views` | Compare 3D subvolumes and views over buffers and texture subresources, including nonzero base offsets. |

The program checks each active byte for exact equality. With BC available
the complete run on macOS 26 or newer compares 40,063 bytes. If BC is unavailable the suite
reports the skip. Requesting only the unavailable BC test returns 77.

Ready accepts single-sample 1D, 2D, 3D, cube and array textures.
The 512 MiB limit includes every mip and slice. Each cube counts as six
slices toward the 2,048-slice limit. Block-compressed regions start on
4 × 4 block boundaries and can end in a partial block only at a mip edge.
Mip generation excludes block compression, Depth32Float and FP32 formats.
Copies require identical formats and disjoint subresources within one image.
The fixture does not establish support for texture format reinterpretation,
multisampling or the full set of stencil operations.

## Offline device profiles

Use the Metal toolchain, SPIRV-Tools and a local checkout of the revision
in `Engine/NativeGames/source.json`. Build the upstream metal2vulkan CLI
with its `cli` feature. Set `m2v` to that checkout and `compiler` to the CLI.
The optional FP32 argument points to the fixture built above.

```sh
python3 Tests/NativeBench/test_profiles.py --checkout "$m2v" \
  --compiler "$compiler" --output "$out/profiles" --fp32 "$out/fp32.metallib"
```

This includes the device-side page comparison kernel and the parallel
render shaders. Each generated SPIR-V module is checked with `spirv-val`. The output
contains a list of profiles, module names and hashes. The program opens
no GPU and measures no frame times.

## Indexed function constants

This offline fixture builds only the original `Constants.metal` kernels.
It does not launch a game or load the hosting shim.

```sh
out=/Volumes/SSD/native-constants
Tests/NativeBench/build_constants.sh "$out"
env -u READY_NATIVE_GPU_FD "$out/constants"
Tests/NativeBench/test_commands.sh "$out"
```

On an already admitted Ready renderer use the same descriptor 3 procedure
and pass `--require-ready`. The standalone executable calls the typed
constant adapter explicitly after each public setter. It exercises
specialization and dispatch separately from hosted-session activation.

- `--index` specializes one kernel three times at integer index 0. A derived
  constant controls whether the kernel takes an additional buffer. The
  pipeline is created after the input values are copied, reset and reused.
- `--mixed` combines signed integer, unsigned range, Boolean and float
  constants submitted out of order.
- `--unused` passes an index to a kernel that does not read it.

All three cases run by default and compare 160 integers exactly. The
recording test additionally checks sorted scalar records, overwrite
semantics, asynchronous snapshots, rejection, and lifetime of specialized
handles retained by compute and render pipelines.

In a verified external session the adapter observes the public setter,
reset and copy operations of `MTLFunctionConstantValues`. Ready accepts up to
64 distinct indexed scalar values. Named and vector constants are rejected.
Reset clears both stored values and a previous unsupported setting.

## Parallel render recording

Build `sampling` as above and run `"$out/sampling" --parallel`. The two
worker threads finish in reverse creation order. The first draw limits
its viewport and scissor. The indexed draw starts with default state and
separate inline arguments. The parent resolves its unknown store action
after both child encoders have ended. The expected 64 × 64 target contains
1,920 red, 1,024 green and 1,152 blue pixels. Add `--source` to compile the
fixture from MSL and `--require-ready` for the external renderer channel.

The recording test also covers an attachment-only clear, multiple color
targets, depth/stencil, visibility offsets, data before the parallel pass,
and a parent incorrectly ended before a child.

## Heaps, views and GPU-generated work

Build the original fixtures on the SSD. Run the native reference on Apple
before checking a translated device with the same inputs.

```sh
Tests/NativeBench/build_heap.sh "$out"
Tests/NativeBench/build_textures.sh "$out"
Tests/NativeBench/build_sampling.sh "$out"
env -u READY_NATIVE_GPU_FD "$out/heap"
env -u READY_NATIVE_GPU_FD "$out/textures" --views
env -u READY_NATIVE_GPU_FD "$out/sampling" --indirect --dynamic --passes --depth
```

For translated runs, use the admitted renderer connection described above
and add `--require-ready`. The client refuses to use Apple Metal when the
channel is absent.

- The heap fixture checks placement, alias lifetimes, sampler bindings,
  128 values and 64 texels.
- With an admitted renderer, `heap --require-ready --frame-heaps`
  exercises private automatic heaps with 1080p and half-resolution
  post-processing textures. Each of four layouts must survive three
  successive clears and return all three expected colors after commit.
  A mapped buffer test covers both shared heap and device-local backing.
  It writes ten words across a 32 MiB boundary, checks a partial final page
  and verifies that a shader can restore an earlier value after a batched
  CPU edit. The mirror must include every CPU upload before comparison.
  The alias test checks two submissions with the first waiting on an event.
- Run the socket-only readback test without an app or device using
  `xcrun clang -arch arm64 -std=gnu11 -O2 Tests/NativeBench/DirtyBufferTests.c NativeEmbedding/ReadyNativeShare.c NativeEmbedding/ReadyNativeTrack.c -o "$out/dirty" && "$out/dirty"`.
  It validates the whole bitmap and byte count before invoking any callback.
- The socket test for grouped uploads uses
  `xcrun clang -arch arm64 -std=gnu11 -O2 Tests/NativeBench/UploadBatchTests.c NativeEmbedding/ReadyNativeShare.c NativeEmbedding/ReadyNativeTrack.c -o "$out/upload" && "$out/upload"`.
  It checks disjoint ranges, alignment, validation before transfer and
  the serial fallback. Both transport fixtures are included as source only.
- `--views` checks 3D slices, partial writes, nonzero base mip and slice,
  explicit and inherited swizzles, a cube, stencil and an offset buffer
  view. On macOS 26 it also checks the descriptor overload.
- `--dynamic` binds a vertex stride at draw time. `--indirect` uses private
  buffers populated by blits, nonzero byte offsets, a compute dispatch,
  two different draw commands and deferred store actions. The indexed draw
  must be visible and the repeated draw must fail depth testing. Compare
  the resulting 4,096 pixels and the 16 compute channels.
- `--passes` verifies that a vertex shader writes all 36 words without
  color or depth attachments, then runs the compute pass with a concurrent
  dispatch descriptor. `--depth` creates three array depth formats with
  broad usage, clears a nonzero slice and round-trips a BC4 volume when
  block compression is available.
- The recording test checks event ordering and visibility, fences, range
  bounds, threadgroup memory and multi-viewport state without a device.

- `--pyrowave` requires the external PyroWave route and emits 640 packets
  from three rotating 1920 × 1080 private render targets. It verifies
  successful packet generation and does not measure a game or decode the image.
- [DepthCompare](DepthCompare/README.md) builds synthetic depth-compare
  variants for the sampler patch and verifies the rejected controls.

These fixtures exercise isolated operations. A passing fixture does not
constitute a game benchmark or a measured frame rate.

## Heap declaration cost

Run `Tests/NativeBench/test_heap_use.sh "$out" --compare-52` from the Ready
checkout to build two CPU-only fixtures with the same in-process transport.
The optional comparison reads the original Metal frontend from commit
`7a59941a641ab74181c7269ba5dc2e04be81fec3` in the local repository.
Without this flag the test needs only the current sources. The timing
includes constructing a command, declaring the heap and dropping the old
command at the chosen queue depth. No GPU or game runs.

Each output CSV records twelve batches per case with eight warmup commands
per batch. For 512 images and two views per image, the median batch mean on
the M4 was 144.30 µs for build 52 and 1.16 µs with the cache when three
commands overlapped. With one outstanding command the values were 145.29
and 50.49 µs. A heap of 256 buffers alone was essentially unchanged at
31.27 and 30.88 µs. These are isolated CPU timings. They cannot be used to
infer a game frame rate.

## Overlapping buffer declarations and dirty pages

Run `Tests/NativeBench/test_heap_use.sh "$out" --compare-53` for the CPU
comparison against commit `c1b5e4acb07bda81bb9c965cc0561ddc0fa55ef7`.
The current fixture also checks the lifetime of a retired member across
overlapping declarations, a direct binding, a new generation and a late
CPU mapping. Run `Tests/NativeBench/test_commands.sh "$out"` for indirect
and event-gated uploads, no-copy buffers and managed ranges. Compile
`Tests/MetalBench/dirty_vm.m` as indicated in the file to check page edges
against protected guard pages and measure comparison cost. These CPU
fixtures require neither an external card nor a game.

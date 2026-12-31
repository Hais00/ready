# Hidden Metal hosting test

From the repository root on Apple Silicon, choose a dedicated scratch directory on an SSD.

```sh
out=/Volumes/SSD/native-host-test
Tests/NativeHosted/build.sh "$out"
"$out/Host" --surface
"$out/Host" --remote
python3 Tests/NativeHosted/mock_display.py "$out/Host"
```

The build produces a synthetic hardened Metal guest with both required entitlements, the arm64 hosting library and a hidden host linked against ReadyHostedView. It never signs an installed game. The two Host commands run on the Apple GPU.

The Python test uses a local socket pair to simulate an external display. The first run accepts 42 presentations. The second rejects the first submission. The guest error on that second run is expected. Neither run transfers pixels, acquires a Mac surface or opens a display. The simulated mode tests the protocol only.

## Metal function constants

Run `python3 -B Tests/NativeHosted/test_constants.py "$out"` to build a fresh private fixture. The runner accepts only a scratch directory. The regular Host loads its own signed Guest and shim with a mock renderer on a socket pair. The guest uses an actual `MTLFunctionConstantValues` instance and the test kernel in `Scene.metal`. The peer verifies the compiled library bytes, function lookup, Int32 index 0 set to zero, reset to an empty snapshot, the new value one and a copy that still holds zero. All four functions and the library must be released. No shader runs and no frame is presented.

## Ready renderer

For an already admitted Ready renderer session, the owner can launch `"$out/Host" --external` after reading its startup receipt (RNG1). Pass the connected anonymous UNIX stream endpoint as inherited descriptor 3. The host forwards it only to its own guest and closes the host copy. No external renderer is started by the test. The guest checks that the renderer is the Ready Metal implementation before issuing any frames. Missing channels and renderer failures are errors.

For compressed frames, set `READY_TEST_PYROWAVE` to an absolute path to the project's built and signed `ReadyPyrowave.dylib` during the build. The build copies only this test dependency into the scratch directory. Start the owner with PyroWave transport and use `--pyrowave` in place of `--external`. The app uses its own bundled framework.

## What is verified

Each frame clears a 640 × 360 BGRA drawable, copies its center pixel to a shared buffer, presents the drawable, then compares the sample with the expected value. Blue, green and alpha are 32, 64 and 255. Red alternates between 128 and 192. The guest reports 42 completed submissions and 42 verified samples.

All direct surface modes require 42 accepted presents in the host counter, independent of the asynchronous JSONL diagnostics. A test-only probe samples the destination before each presentation. Framebuffer samples must match exactly. PyroWave allows a maximum difference of four units per RGB channel out of 255 and requires exact alpha. Remote-layer mode confirms the first-frame callback and source Metal registry ID only, since subsequent frames belong to Core Animation. In every mode the host must remain invisible.

These checks do not measure screen refresh, visible output, frame rate or game compatibility. A clear and a blit do not exercise a game's shaders.

## Optional host throughput benchmark

The build compiles the original moving pattern in `Benchmark.metal` with `xcrun metal` and `xcrun metallib`. With no benchmark variable the 42-frame tests above are unchanged. Set the height on the **Host process** for a single run.

```sh
READY_NATIVE_BENCH=720 "$out/Host" --surface
READY_NATIVE_BENCH=1080 "$out/Host" --surface
```

For each run on a Ready renderer the owner must pass a fresh admitted socket on descriptor 3 with the matching transport. If a parent process constructs its own environment, explicitly forward `READY_NATIVE_BENCH` to Host. The fixture reserves descriptor 4 in Guest for timing only.

```sh
READY_NATIVE_BENCH=720 "$out/Host" --external
READY_NATIVE_BENCH=1080 "$out/Host" --external
READY_NATIVE_BENCH=720 "$out/Host" --pyrowave
READY_NATIVE_BENCH=1080 "$out/Host" --pyrowave
```

Each run requests 1280 × 720 or 1920 × 1080 with display sync disabled. The guest keeps up to two submissions in flight and adds no sleeps. The host samples 35 points on a 7 × 5 grid in each destination. It computes a rolling FNV-1a checksum over the BGR samples, including warmup, and checks alpha exactly. For linear framebuffer output every sampled channel must match the pattern. For PyroWave the allowed RGB error per frame is at most 12/255 for any channel and a mean of at most 4/255. The summary includes the worst channel error and overall mean.

Timing uses the shared monotonic clock. For each frame the host enqueues a main-queue observation from its pre-present pixel check. The observation runs after the present handler returns and verifies that the accepted RHG counter advanced. This includes host validation and callback scheduling overhead. The 16 warmup frames precede 96 measured frames. The `RHG_BENCH` line reports these quantities.

- `hostPresentsPerSecond` divides 96 by the time between the last warmup observation and the final one.
- `frameToPresent` starts before waiting for a submission slot and acquiring the drawable.
- `drawToPresent` starts after acquisition, immediately before encoding the render pass.
- `presentInterval` measures successive host observations. Each timing series includes the median and nearest-rank p95 in milliseconds.

These are presentations accepted by a hidden host. They include the return path and any decoding and are distinct from guest submission rate, GPU-only execution time and physical monitor refresh.

## External monitor acknowledgements

Use this opt-in only for an authorized monitor run. The GPU owner must supply a fresh anonymous socket on descriptor 3 after admitting the direct display route and reading the startup receipt. It must forward the selected PCI registry ID in decimal and the requested height to the Host process.

```sh
READY_NATIVE_BENCH=1080 READY_NATIVE_BENCH_REGISTRY="$registry" "$out/Host" --display
```

Height 720 is also supported. The guest checks the Ready renderer and matches its registry ID before drawing. The host enables the display path for that same ID. The pattern moves continuously with slowly varying colour for about 2.4 seconds after the first acknowledgement. This mode does not request, copy or present a Mac drawable.

`guestAcks` counts completed submissions after the renderer and RHG acknowledged each display request. `displayPresents` is the independent RHG count and must agree. `ackPerSecond` uses the interval between the first and last acknowledgement. Only the monitor backend can report actual display flips. The test explicitly reports `physicalFlips=unmeasured`.

To verify this path without an external GPU or monitor, run `python3 Tests/NativeHosted/mock_screen.py "$out/Host"`. It uses a synthetic socket pair, checks rejection of a mismatched registry ID and tests both sizes. Its timings measure the simulated exchange only.

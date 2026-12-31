# MetalBench development build

On Apple Silicon, install Xcode with the Metal toolchain, Git, Python 3, Rust 1.98 or newer, and SPIRV-Tools (`spirv-val` on PATH). From the Ready checkout, give the script a scratch directory on an SSD. Git and Cargo need network access.

```sh
Tests/MetalBench/build.sh /Volumes/SSD/ready-tests
```

The script verifies the Git commit and tree of [MetalBench by Alia](https://github.com/Alia-Traces/MetalBench/tree/c7143a06ca1d0772bc54498295797f4f4b0278b2) and the [pinned Metal2Vulkan CLI source](../../Engine/NativeGames/source.json). Each run uses a new directory. Cargo uses [the CLI lockfile](metal2vulkan-cli.lock) with `--locked`. The app uses a separate lockfile for the runtime subset under `Engine/NativeGames`.

The ARM64 Release build keeps the original source and MIT license. It uses a test bundle ID, no App Sandbox and an ad hoc hardened runtime signature with exactly the [two development entitlements](../NativeHosted/Guest.entitlements) for DYLD variables and library validation. The app is in `derived/Build/Products/Release/MetalBench.app` under the printed build directory. Keep it outside Ready and release packages.

The script translates the app's `default.metallib` with integer constant 0 set to the scene index. Glass uses `k(0)`. Forest floor uses `k(1)` and `displayIntegrated(1)`. The NVIDIA RTX 50, NVIDIA Pascal and AMD 780M RADV profiles each produce three SPIR-V files and metadata under `spirv/`. All nine modules must pass Vulkan 1.3 validation. The script never launches MetalBench. Profile validation does not establish hardware performance or game compatibility.

## Run the translator on an integrated Apple GPU

This optional development test requires a locally built signed Ready.app containing KosmicKrisp. Set `build` to the **Build directory** printed by the first script. Keep the work directory on the SSD. A second checkout of the runtime is unnecessary.

```sh
export READY_NATIVE_GAMES_WORK=/Volumes/SSD/ready-native-work
python3 -B Tests/MetalBench/apple_test.py "$build" "$ready_app"
```

The test builds a Rust test executable with the same three patches and locked runtime dependencies used by Ready. It runs the compute and render checks, selects an integrated Apple device and connects a local socket pair. It never starts the OpenPCI owner. This test is deliberately excluded from the production binary. A production game running on the Apple GPU continues to use native Metal.

- The standalone probe runs the two original kernels on native Metal, then through Ready, metal2vulkan and the bundled Apple Vulkan ICD. This extra round trip isolates translation on one device. The result cannot predict eGPU performance.
- The hosted test starts only the freshly built development app, with its executable hash bound into a private, offscreen test host. It checks the guest's identity, accessory policy, absence of separate windows, first frame, at least 16 received frames, alpha and changing colors at 320 points per frame. The preview has no fixed end, so the host requests normal termination once enough frames have arrived. This can leave one or two requests in flight. A nonzero guest exit always fails the test.
- The app animates Glass with an adaptive ray count. The probe fixes shader time at 0.25 s and one ray per pixel, using a 1280 × 720 grid. It runs Glass in one pass and Forest in 32 strips plus the display kernel. One warm-up precedes three measured samples. Readback and clearing are timed separately from the workload. Missing GPU timestamps are reported as `nan`. Wall time includes submission and synchronization.
- The comparison reports absolute differences in 8-bit RGB values and spatial means for 16 × 16 and 80 × 80 blocks. Ray paths can differ after small changes to floating point operations. Inspect both raw and spatial errors. A matching alpha channel alone does not establish color equivalence.

## Standalone probe

```sh
Tests/MetalBench/probe.sh "$out"
app="$build/derived/Build/Products/Release/MetalBench.app"
env -u READY_NATIVE_GPU_FD "$out/Probe" "$app" "$out/apple"
python3 -B Tests/MetalBench/compare.py "$out/apple" "$out/translated"
```

For the second run, use an already admitted Ready renderer session, as in [the native bench](../NativeBench/README.md). Run the same Probe with `--require-ready` before the two paths and choose a new output directory. The private channel on descriptor 3 is mandatory for this mode. Keep the app, libraries, log files and BGRA images outside the repository.

Use `--rays 8` or `--rays 16` after the output directory on **both** probe runs to compare a heavier workload. One ray is the default. Start each run with a different output directory and keep the Metal library constant. The probe does not alter the original application.

The offscreen GlassHost built by the Apple test also accepts a renderer channel from the existing Ready owner. The guest is restricted to that exact development build. For an admitted framebuffer session use `--external`. For a PyroWave session build the test with `READY_TEST_PYROWAVE` pointing to the signed decoder, and run GlassHost with `--pyrowave`. Set `READY_TEST_METALBENCH_TIMING=1` on the test host to sample six seconds of deliveries after 16 warm-up frames. This is the interactive workload with its own adaptive ray budget. It does not measure scanout. See [measurements on the Vega 64](../../Docs/NATIVE_GAME_RESULTS.md).

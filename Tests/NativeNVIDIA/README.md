# NVIDIA transport simulation for native Mac games

This test exercises the real Swift admission channel, Ready's Metal guest, native window controller and hidden RHG host. The owner endpoint is a **test double** for a PCI `10de:1e07` card. No NVIDIA driver, OpenPCI service, installed game or external monitor is used. The result is not a hardware or performance claim.

On Apple Silicon, use the local PyroWave build and its matching pinned Metal sources from the [build recipe](../../Engine/PyroWave/build.py). The decoder must export `ReadyPyrowaveDecoderDecodeToTexture`. Set `artifacts` and `work` to the output and work directories used for that recipe. From the repository root:

```sh
export READY_TEST_PYROWAVE="$artifacts/ReadyPyrowave.dylib"
export READY_TEST_PYROWAVE_METAL="$work/pyrowave/metal"
Tests/NativeNVIDIA/run.sh /Volumes/SSD/ready-nvidia-tests
```

The script creates a fresh private subdirectory for each run. It compiles the existing [NativeHosted fixtures](../NativeHosted/README.md) and `ReadyNativeGPUChannel.swift` from source. The channel starts only its local test endpoint, using an anonymous socket pair. The two unused executable placeholders fail immediately if invoked. The endpoint checks the PCI selection, private NVIDIA cache environment and transport options. It decodes the guest's clear and one-pixel copy commands, and serves alternating constant-colour frames. Apple Metal produces the two reference packets per chroma format and runs the normal Ready PyroWave decoder in the host.

- Framebuffer mode requires 42 accepted surfaces and 42 exact host samples.
- PyroWave 4:2:0 and 4:4:4 each require 42 accepted surfaces and a maximum RGB error of 4/255 with exact alpha.
- The mock display confirms 42 accepted requests, no pixel transfers and no Mac surface presents. It measures no physical flips.
- Incorrect vendor, device and transport receipts must fail before launching the guest. The rejected display request must produce no first frame and no acknowledged presentations.

The command exits nonzero on any failed assertion. The scratch directory contains per-case JSON counts, RHG's JSONL diagnostics and generated packets. Keep the directory out of commits and app bundles.

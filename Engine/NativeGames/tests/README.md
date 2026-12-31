# Native display test

On an Apple Silicon Mac with Xcode, use Ready’s Vulkan SDK directory and a
separate arm64 SwiftShader ICD (see `Scripts/build_cpu_icd.py`). The SDK
directory must contain `include/vulkan`. Build products and temporary files
go in a new directory under the scratch folder.

```sh
Engine/NativeGames/tests/test_display.sh "$VULKAN_SDK" "$SWIFTSHADER_ICD" "$SCRATCH"
```

The test uses the real ReadyPort presentation code, the shared scanout broker,
a simulated 320×180 panel at 120 Hz, and SwiftShader. It opens no physical
display, eGPU or user account. It checks eight direct frames, eight scaled
frames at 160×90, and eight more direct frames after resizing back. It
compares the panel pixels after each run and checks that the library regains
the panel on teardown. The simulated timings do not measure hardware speed.

To exercise the Swift launcher handshake, process lifetime and guest descriptor
handoff without a card, run `swift test --filter NativeGPUChannelTests` from
the repository root.

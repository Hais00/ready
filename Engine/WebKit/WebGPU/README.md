# WebGPU on the display owner's Vulkan device

ReadyWebGPU is an ARM64 client of ReadyGPUOwner. The launcher admits this
helper to the owner of the current library display and passes its own Vulkan
loader and ReadyGPUClient. The helper creates an exclusive driver instance
and checks both PCI IDs. Only the Vulkan backend of wgpu is enabled on
macOS. Naga validates the page's WGSL and generates the device shader.
The process declines an unavailable device, bad parameters or failed work.

The WebKit patch keeps the existing device, queue and page. Eligible WebGPU
passes use WebKit's deferred command replay after native validation. The
preceding command buffer copies any required inputs on the same queue.
That ordering includes writes between `finish()` and `submit()`. On success a
blit imports the Vulkan result to the original Metal texture or storage
buffers. There is no second execution of the draw or compute dispatch.
If the owner changes, the helper declines a pass or delivery times out,
WebKit replays its original Metal commands. No driver handles, native
shaders or host paths come from the page.

A pass may contain up to 1024 direct draws or dispatches sharing a pipeline,
target and bindings. Their order is preserved within the Vulkan pass.
It handles a clear-and-store 2D color target, 32-bit float or integer
vertex attributes, uniform and storage buffers, and compute writes to
non-aliasing storage. It keeps depth/stencil,
multisampled targets, blending, textures in bind groups, dynamic offsets,
indirect commands, mixed pipelines and unsupported formats on the local
backend. CPU staging and queue synchronization have a cost.

## Color transport

In operation 17, render packets start with three little-endian 32-bit
words. They contain the magic value `0x31574752`, pass kind 1 and the
target format. The format is at offset 8 in the payload, or offset 32
with the launcher header.

| Format word | WebGPU target | Bytes per texel |
| --- | --- | --- |
| 0 | rgba8unorm | 4 |
| 1 | bgra8unorm | 4 |
| 2 | rgba8unorm-srgb | 4 |
| 3 | bgra8unorm-srgb | 4 |
| 4 | rgb10a2unorm | 4 |
| 5 | rgba16float | 8 |

The helper passes the clear color as linear floating-point components.
Uniform buffers keep the original bytes. Vulkan applies the attachment's
conversion to both the clear and fragment output. For sRGB targets only
the color channels are encoded. RGB10A2 stores R in the low ten bits and
alpha in the high two bits. RGBA16F stores four little-endian binary16
components, including negative values and values above one.

Replies contain tightly packed rows. Both ends handle their own row
alignment. WebKit validates the exact byte count before blitting into
the original Metal texture. Requests are limited to 16 MiB, render
results to 32 MiB, and dimensions to 4096 × 2560. A 3840 × 2160 RGB10A2
attachment fits. A 3840 × 2160 RGBA16F attachment exceeds the limit
and keeps the normal Metal replay. The texture's numeric encoding is
independent of the display's color space and HDR transfer function.

## Build and verification

Install stable Rust with Cargo for aarch64-apple-darwin and the Ready engine
Vulkan SDK. The lockfile pins crate versions and checksums. The build reuses
the Cargo cache and target directories under READY_WEBKIT_WORK. Use
`python3 -B notices.py` in this directory when updating the lockfile.
[notices.txt](notices.txt) lists the versions, licenses and upstream notices.

```sh
python3 -B Engine/WebKit/WebGPU/build.py --vulkan "$VKSDK" --output "$OUT"
python3 -B Engine/WebKit/WebGPU/test_webgpu.py --vulkan "$VKSDK" --program "$OUT/ReadyWebGPU" --driver "$SWIFTSHADER"
xcrun clang++ -std=c++20 -fobjc-arc Engine/WebKit/WebGPU/test_page.mm -framework AppKit -framework WebKit -o "$OUT/test-page"
xcrun clang++ -std=c++20 -dynamiclib -I "$VKSDK/include" -I Engine/Host/DirectVulkan Engine/WebKit/Raster/tests/mock_pages.cpp -o "$OUT/mock.dylib"
DYLD_FRAMEWORK_PATH="$PRODUCTS" DYLD_LIBRARY_PATH="$PRODUCTS" RASTER_TEST_ICD="$SWIFTSHADER" \
    "$OUT/test-page" "$OUT/ReadyWebGPU" "$VKSDK/lib/libvulkan.1.dylib" "$OUT/mock.dylib"
```

The offline `test_webgpu.py` test uses the supplied SwiftShader driver
exclusively. It compares clear and uniform pixels for all six formats,
including row padding and the exact 32 MiB limit, and exercises invalid
formats, non-finite clears and oversized targets.

The separate live test keeps the same device through local, external, declined,
local and external submissions. One external response is deliberately
marked after checking the raw Vulkan result. The page must read back that
marker from the target and storage buffer. The last response is unchanged.

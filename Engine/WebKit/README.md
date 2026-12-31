# Ready WebKit for macOS

Ready keeps the [Apple WebKit sources](https://github.com/WebKit/WebKit) in a
separate checkout. [source.json](source.json) pins the commit and
[ready-macos.patch](ready-macos.patch) records the changes. Both display
routes use the same framework and the same WKWebView. The package builder
checks the revision and patch receipt, stages the frameworks and XPC services
and rewrites the launcher's load commands before signing.

## Build on the SSD

Use the [Ready build prerequisites](../../Docs/BUILD_READY_STACK.md), full
Xcode with its matching Metal toolchain, and the engine's Vulkan headers.
Install stable Rust with Cargo, CMake, Ninja, glslang and SPIRV-Tools.
The build caches the pinned WebGL compiler sources and Cargo dependencies
in the external work directory. It also checks the [pinned container libraries](Remote/source.json)
and assembles the isolated remote video script without installing Node.
The current macOS 27 SDK produces binaries
targeting macOS 27. Use an empty
work directory, or the same pinned checkout with the same patch.

```sh
export READY_WEBKIT_WORK=/Volumes/SSD/Ready-WebKit
export READY_SWIFT_SCRATCH="$READY_WEBKIT_WORK/swift-release"
export READY_VULKAN_DIR="$READY_ENGINE_OUTPUT/vulkan"
export READY_HDR_ENGINE_BUILD="$READY_ENGINE_OUTPUT"
export READY_QT_DIR=/opt/homebrew/opt/qt
mkdir -p "$READY_WEBKIT_WORK/tmp"
export TMPDIR="$READY_WEBKIT_WORK/tmp/"
python3 -B Engine/WebKit/build.py --work "$READY_WEBKIT_WORK"
./build.sh --resident-engine "$READY_ENGINE_APP"
```

For HDR, `READY_HDR_ENGINE_BUILD` selects the engine output containing
kernel, NVIDIA and Vulkan build inputs matching the resident engine.
The packager compares the deployed NVIDIA module hashes before rebuilding
the owner, GPU client, Qt library client and HDR shaders. Supply Qt 6.7.3
as pinned by Ready. Leaving the variable unset preserves the display
components from the input app. Legacy clients remain on SDR.

Set `READY_ENGINE_OUTPUT` and `READY_ENGINE_APP` to the engine build output
and signed resident input before running the commands. A checkout of Ready
on the same volume keeps its Build output there too. The script uses Xcode's
`Everything up to WebKit` scheme, arm64 Release, with up to six jobs by default.
`--prepare-only` checks the source without starting Xcode. On a fresh checkout
the script fetches the pinned commit and applies the patch with Git.

A plain `swift build --product ReadyLauncher` links the SDK WebKit. It is
useful for testing the UI and the software capture fallback. To verify the
actual package, check `otool -L` on `Contents/Frameworks/libReadyLauncherUI.dylib`
(or the standalone app executable), verify the signature with
`codesign --verify --deep --strict` and run the codec checks below.

## Frame and video paths

* The Mac window uses WebKit's Core Animation view. For the OpenPCI monitor
  Ready asks the same WKWebView to record a frame. WebPage paints into a
  WebCore DisplayList recorder. The web process returns a bounded sequence of
  drawing operations in pixel coordinates. It has no access to the GPU
  owner's socket. The launcher passes commands to ReadyWebRaster, a separate
  client of that owner. The [Vulkan shader](Raster/Raster.comp) computes
  coverage, samples textures and blends the page in paint order. Ready's
  display library receives a stream identifier and a serial for the finished
  device image. Glyph masks and some complex primitives still use Core
  Graphics. DOM layout and JavaScript stay in WebKit.
* [WebGL and WebGL2](WebGL/README.md) keep their ANGLE context. Supported
  draws send GLSL, geometry, uniforms and framebuffer data to ReadyWebGL.
  The external card executes Vulkan graphics commands and the page reads
  back the result. Draws requiring unsupported state use the local path.
* [WebGPU](WebGPU/README.md) routes eligible WGSL render and compute work
  to a Vulkan-only wgpu instance on the owner's card. Metal stages inputs
  and imports results at queue submission. Unsupported command sequences,
  changed owners or rejected work use WebKit's own deferred replay.
  These operations copy data between devices. Measure costs per workload.
* The command path declines unsupported lists, separate-process subframes
  requiring remote snapshotting and pages exceeding its bounds. On refusal,
  Ready asks WebPageProxy for a shareable accelerated snapshot at the
  display resolution. If this fails it requests a software snapshot.
  Snapshots travel through host memory to the Vulkan texture and may omit
  accelerated or protected content. That fallback does not rasterize
  WebCore commands on the external card.
* The UI process sends a route generation to the WebKit GPU process.
  Only the launcher has the owner's private socket and starts a
  [ReadyWebVideo](Video/README.md) process per admitted stream. A route
  change invalidates pending replies. No process opens a card just because
  it was attached. The library must be on its monitor.
* The GPU process hooks the Cocoa video codec sessions used by
  LibWebRTCCodecsProxy. Eligible streams are single-layer H.264 High
  Annex B encode with video-range NV12 input and VP9 profile 0 video-range
  8-bit decode with no reordering. The helper uses Vulkan Video or the
  available VA encoder. A new encoder starts with an IDR. VP9 switches at a
  keyframe. The decoder retains at most 120 samples or 8 MiB from that point
  for reference reconstruction if the route fails. The launcher limits the
  video worker to four streams and 16 MiB per compressed payload.
  Decoded 8-bit NV12 and 10-bit P010 frames may be up to 32 MiB each.
* HTML video on the WebCore sample renderer offers unprotected, supported
  compressed streams to the shared external page renderer from a separate
  decoding queue. It selects a decode family by profile on the current
  AMD or NVIDIA device. Display composition does not require an encoder.
  [Supported inputs](Video/README.md) include VP9 and AV1 in WebM (direct
  and Media Source Extensions) and supported H.264 and HEVC Main 10
  in fragmented MP4 via Media Source Extensions. Original presentation times and audio stay in WebKit. Each
  session switches at a random access point and retains a bounded history for
  local reference reconstruction. On an eligible external route Ready
  records a leased frame reference in the display list. Explicit pixel
  consumers still go through WebKit's existing access checks. See [html_video.mm](tests/html_video.mm) for the test modes.
* For direct HTTP(S) MP4 and HLS on the external display, the
  [remote video adapters](Remote/README.md) can hand unprotected H.264,
  eligible hvc1 MP4 and AAC to the same Media Source Extensions path. AVPlayer starts the
  original URL. The adapter checks the source while it plays, then replaces
  only the element's media resource. Returning to the Mac restores the
  original URL. Either transition may briefly rebuffer.
* Other streams and declined operations stay on the normal WebKit path.
  VideoToolbox can select Apple hardware or an available system software
  codec. Hardware-required requests retain that restriction. Protected media,
  sources that require AVPlayer and unsupported profiles
  stay on macOS. The AV1-in-MP4 fixture did not start even with the native
  decoder. The tested AV1 container is WebM.
* A display change is distinct from live PCI removal. See
  [OpenPCI](../../Docs/OPENPCI.md) before testing hardware. Do not remove a
  cable while the card is owned.

## Desktop color precision

[Display negotiation](../../Docs/OPENPCI.md#hdr10-on-the-shared-library-monitor)
keeps the driver depth request, framebuffer precision, HDR transfer and
color primaries distinct. On a wide-gamut or deep-color Ready screen,
WebCore records solids, gradients and images using premultiplied RGBA16F
in linear extended sRGB. The page shader accepts wide SDR alongside PQ
and HLG video. The library compositor uses a float scene and quantizes
to XR24 or XR30 at the output, with optional ordered dithering. A 12-bit
connector request still carries a ten-bit framebuffer. Existing eight-bit
sources and ordinary snapshot fallbacks retain their own precision.

The browser exposes the negotiated mode via CSS color, color-gamut
and dynamic-range queries. The launcher retires the page stream whenever
any of these values changes. The [WebGL](WebGL/README.md) and
[WebGPU](WebGPU/README.md) helpers support eligible ten-bit normalized
and sixteen-bit float targets. Requests over the per-operation byte
budget stay on the native graphics path. Page content chooses its own
render target. The output preference does not change canvas semantics.

A synthetic offscreen page can check the screen transitions and pixel path.
This requires the matching WebKit build and the explicit test driver.

```sh
xcrun clang++ -fobjc-arc -std=c++20 Engine/WebKit/tests/color_display.mm \
    -framework AppKit -framework WebKit -o "$OUT/color-display"
DYLD_FRAMEWORK_PATH="$PRODUCTS" DYLD_LIBRARY_PATH="$PRODUCTS" \
    "$OUT/color-display" "$OUT/color.draw"
python3 -B Engine/WebKit/Raster/test_raster.py --commands "$OUT/color.draw" \
    --width 320 --height 192 --check-wide --vulkan "$VKSDK" \
    --program "$OUT/ReadyWebRaster" --driver "$SWIFTSHADER"
```

## Ten-bit decode and display

On an external Ready monitor, ordinary HTML video and page drawing
share one [Vulkan client](Raster/README.md). The renderer samples both
planes of the decoder image when the driver supports separate output
and compatible views. Otherwise a device-local NV12 or P010 buffer
receives a copy. Both backends use this capability check. The WebKit GPU process
returns a 128-bit identifier with the frame metadata. The web process
records the identifier and transfer function in the display list, and
the shader reads the planes on the card. The compressed input, audio,
timing and page commands still pass through the Mac. Vulkan timeline
semaphores order decode and sampling. Up to four decode submissions per
decoder and three page submissions can be outstanding. Compressed frames
with dependencies still follow their codec order. Presentation waits for
successful completion, and the final page still goes to a library image.

The launcher sends the active mode in millihertz to the view. A timer
drives WebKit display callbacks while that drawing area requests updates.
The browser and capture timers follow the mode, independently of the
refresh rate of the Mac window. Their phase can differ from physical
scanout. A move back to the Mac restores the native display link and
the previous WebKit pacing preference. Idle documents back off. The
software clock test measures JavaScript animation callbacks. For an
animated document, a duplicate following frequent changes can move
the capture phase earlier to avoid sampling the update boundary. The
correction is bounded to 40% of one period, at most once per 400 ms.

On both AMD and NVIDIA the Qt client may prepare one newer page while
the previous flip is outstanding if the third scanout image is free.
This does not change movie playback speed. Use `READY_WEB_AHEAD=0` for
a diagnostic run without that overlap. With
`READY_DISPLAY_LIBRARY_FRAME_STATS=1`, the library client logs
`READY_WEB_SCANOUT`. The counters distinguish incoming notices, sampled
page images, confirmed monitor flips and distinct page serials on those
flips. Unobserved serials may include coalesced notifications and are
excluded from confirmed flips. Measure after mode negotiation, and keep
the output rate, frame dimensions and content identical for comparisons.

A canvas read or a paint operation that needs pixels can request an
IOSurface for the current frame. The launcher checks its stream, size and
format. Releasing a decoder leaves outstanding pictures valid until their
last reference disappears. A display route change retires the client.
WebCore can reconstruct a paused frame from the bounded compressed
history before resuming the system renderer. A codec unsupported on the
current queue can fall back to macOS. In particular, a card exposing only
AVC and HEVC decode cannot accelerate a VP9 or AV1 YouTube stream.

WebCodecs and routes using `READY_WEB_RESIDENT_VIDEO=0` retain the
[shared output slots](Video/README.md) and IOSurface import path.
Only the launcher creates and names those mappings. The card
uses linear BT.2020 for blending and converts HLG or PQ to the HDR10
output, or applies tone mapping if the monitor is on SDR. Transforms
such as rotation and complex clips can take the ordinary bitmap path.
The [external display](../../Docs/OPENPCI.md#hdr10-on-the-shared-library-monitor)
negotiates the mode before WebKit advertises HDR. An HDR display, a
compatible decoder and an eligible unprotected stream are independent
requirements. The shared display recorder currently declines XR30 frames.

## Audio

HTML media continues through AVFoundation's playable MIME type and container
checks. For WebCodecs the Cocoa backend queries AudioToolbox's decode and
encode registries independently. Standard codec aliases and `macos.XXXXXXXX`
(the eight hexadecimal digits of an AudioFormatID, for example
`macos.616C6163` for ALAC) reach the same native converter checks. PCM
requires a typed `pcm-*` name. ALAC, FLAC and Vorbis need configuration
data. A registry entry alone does not ensure a usable channel layout,
sample rate, container or bitstream. No codec implementation is added.

## Checks

```sh
swift test --filter 'BrowserTests|WebApp|WebMedia|WebSpatial|WebBackdrop|ReadyWebVideo'
python3 -B Engine/WebKit/tests/test_package.py
xcrun clang++ -std=c++20 -fobjc-arc Engine/WebKit/tests/audio_codecs.mm \
    -framework AudioToolbox -framework AppKit -framework WebKit -o "$TMPDIR/audio-codecs"
"$TMPDIR/audio-codecs"
products="$READY_WEBKIT_WORK/WebKit/WebKitBuild/Release"
DYLD_FRAMEWORK_PATH="$products" DYLD_LIBRARY_PATH="$products" \
    "$TMPDIR/audio-codecs" --webkit
```

The [video tests](Video/README.md) exercise the helper with simulated
drivers. For hardware validation start with the library on the Mac and a
live tab containing an edited form, a history entry and a running script.
Switch the library to a monitor driven by the Ready owner. Confirm the form,
history, script, keyboard, controller and changing pixels. Check the owner
and helper for the requested codec before attributing work to a card.
Return the library to the Mac through the display controls, then repeat
at the same and a different viewport size. Verify that no document reload
or new sign-in takes place and no helper remains after closing the tab.

The separate display fixture exercises the native capture API, checks an
H.264 request on the GPU-to-UI connection and deliberately declines it to
verify local fallback in the same live document.

```sh
xcrun clang++ -std=c++20 -fobjc-arc Engine/WebKit/tests/display_route.mm \
    -framework AppKit -framework WebKit -o "$TMPDIR/display-route"
DYLD_FRAMEWORK_PATH="$products" DYLD_LIBRARY_PATH="$products" \
    "$TMPDIR/display-route"
```

For the live Swift integration check, first build the test bundle with
`swift test --filter ReadyWebRasterTests`. Run the following in a build
environment with SwiftShader. Use the same SwiftPM scratch path for
`--tests` as for the test build.

```sh
python3 -B Engine/WebKit/tests/simulate.py --products "$products" \
    --tests "$(swift build --show-bin-path)/ReadyControlsTests.xctest" \
    --vulkan "$READY_VULKAN_DIR" --program "$OUT/ReadyWebRaster" --driver "$SWIFTSHADER"
```

The test keeps a local page open in one Ready window, edits a field, updates
history and repeats a simulated monitor switch with different page colors.
The page port reads back from SwiftShader. The test checks the actual stream,
pixels and text, forces a failed texture import, and checks the same document
when it returns to the Mac. It fails if WebKit initially falls back to copying
a screenshot or if the test runner loads the system framework.

## Browser screen sharing

The [Ready chooser](../../Docs/WEB_APPS.md#share-only-ready) replaces the
generic macOS picker for display capture in this fork. It checks both
requesting and top-level origins and retains WebKit’s transient user gesture
and frame permissions. If the embedder does not provide a chooser, the
request fails. The application returns either a tab in the current website
data store or a private mirror window. The GPU process only accepts a
single-window selection. No system audio is requested.

Run the fixture against the patched products to check that each web request
reaches the Ready chooser, cancellation returns `NotAllowedError` and no
track remains active.

```sh
xcrun clang++ -std=c++20 -fobjc-arc Engine/WebKit/tests/display_permission.mm \
    -framework AppKit -framework WebKit -o "$TMPDIR/display-permission"
DYLD_FRAMEWORK_PATH="$products" DYLD_LIBRARY_PATH="$products" \
    "$TMPDIR/display-permission"
swift test --filter 'ReadyShare|BrowserTests.testDisplayShare'
```

For manual acceptance, use two independent sites. Share a tab and switch to
another tab, then return to the library. Verify that only the selected tab
is present in the receiver. Repeat with Ready screen and with an isolated
game window if available. Stop, change profiles and cause the selected
source to end. Each case must end the track without opening a Mac display
chooser or selecting a different source.

Where macOS has already granted capture permission to the test process,
add `--synthetic-sources` to the display-permission command. The fixture
checks the video pixels of an offscreen red panel and its own white HTML
document, verifies that each stream has one video track and zero audio
tracks even with `audio:true`, and waits for each track to end on stop.
The fixture exits with status 77 if the permission is unavailable.

## External 3D and HTML video simulation

Use the [WebGL](WebGL/README.md) and [WebGPU](WebGPU/README.md) tests
with a SwiftShader ICD and the matching Ready Vulkan SDK. On a packaged
build set `PRODUCTS` to `Ready.app/Contents/Frameworks` and `HELPERS`
to `Ready.app/Contents/MacOS`. Copy the helpers into a private work
directory before running tests that create temporary siblings.

```sh
python3 -B Engine/WebKit/tests/test_media.py --products "$PRODUCTS" --vulkan "$VKSDK" \
    --driver "$SWIFTSHADER" --video "$OUT/ReadyWebVideo" --raster "$OUT/ReadyWebRaster" \
    --png "$OUT/canvas.png"
```

This needs FFmpeg with libvpx, libaom, libx264 and libopus. The first
check records a page with two canvases and a paused video. The Vulkan
readback must show red, green and blue in the three expected areas. The
subsequent clips carry a silent audio track. Each browser test checks
frame times, track count and colors. Green comes from the simulated decoder
and blue from local decoding. The compressed requests are then replayed
through the production decoder against a mock video queue. Neither a
physical card nor access to real user media is required.

To exercise both graphics workers through the production service and
join protocol with a simulated card, use a short private SSD directory
outside `/Users` for `TMPDIR`. Provide the engine output and its matching
NVIDIA source archive for the service build. This test checks a WebGL
triangle and a WebGPU compute result, then checks service teardown.

```sh
python3 -B Engine/WebKit/tests/test_graphics_owner.py --engine-build "$READY_ENGINE_OUTPUT" \
    --nv-archive "$OPEN_GPU_ARCHIVE" --gl "$OUT/ReadyWebGL" \
    --gpu "$OUT/ReadyWebGPU" --driver "$SWIFTSHADER"
```

## HDR tests without a card

The fixtures use synthetic local video, temporary profiles and an explicit
SwiftShader ICD. Copy signed helpers to the working directory before running
tests that build temporary clients alongside them. FFmpeg needs libvpx, libaom
and libx265 for the ten-bit sources. Use `--video-only` instead of `--hdr-only`
for both eight- and ten-bit video without exercising WebGL or WebGPU.

```sh
python3 -B Engine/WebKit/tests/test_media.py --hdr-only --products "$PRODUCTS" \
    --vulkan "$VKSDK" --driver "$SWIFTSHADER" --video "$OUT/ReadyWebVideo" --raster "$OUT/ReadyWebRaster"
python3 -B Engine/Host/DisplayLibrary/tests/test_web_hdr.py --vulkan "$VKSDK" --driver "$SWIFTSHADER"
python3 -B Engine/WebKit/tests/test_transport.py --products "$PRODUCTS"
python3 -B Engine/WebKit/tests/test_transport.py --resident --products "$PRODUCTS"
# Real WKWebView and compositor at a small size on simulated Vulkan Video.
# Repeat without --sampled-planes for the device-local buffer path.
python3 -B Engine/WebKit/tests/test_transport.py --products "$PRODUCTS" --sampled-planes \
    --vulkan "$VKSDK" --driver "$SWIFTSHADER" --raster "$OUT/ReadyWebRaster"
python3 -B Engine/WebKit/tests/test_transport.py --products "$PRODUCTS" --uvd --sampled-planes \
    --vulkan "$VKSDK" --driver "$SWIFTSHADER" --raster "$OUT/ReadyWebRaster"
xcrun clang++ -fobjc-arc -std=c++20 Engine/WebKit/tests/refresh.mm \
    -framework AppKit -framework WebKit -o "$OUT/refresh"
DYLD_FRAMEWORK_PATH="$PRODUCTS" DYLD_LIBRARY_PATH="$PRODUCTS" "$OUT/refresh"
xcrun clang++ -fobjc-arc -std=c++20 Engine/WebKit/tests/hdr_display.mm \
    -framework AppKit -framework WebKit -o "$OUT/hdr-display"
DYLD_FRAMEWORK_PATH="$PRODUCTS" DYLD_LIBRARY_PATH="$PRODUCTS" "$OUT/hdr-display"
```

The media test checks original ten-bit values, color attachments, fallback,
WebCore plane export, the card-side page shader and compressed packet replay.
The Qt test checks the intermediate float values and packed XR30 channels.
The transport probe writes synthetic 3840 × 2160 frames to shared memory in
place of a real decoder. It reports both returned frames and page callbacks.
Neither counter certifies physical decoding speed or monitor presentation.

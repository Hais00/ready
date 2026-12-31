# WebKit pages on the external card

Ready starts `ReadyWebRaster` with `ReadyGPUOwner --join SOCKET game` on the owner of the library display. No monitor access is requested by the helper. WebCore supplies the drawing list for the visible viewport. The Mac window uses the same WKWebView without this helper.

The helper validates the list, builds a spatial index and uploads both to the external card. The compute shader blends only the commands touching each 16 × 16 tile. It evaluates fractional clips and rounded corners, samples premultiplied images and masks with bilinear filtering, and stops at an opaque result. A device-local copy completes a BGRA8 or RGB10A2 image in the three-image [page ring](../../Host/DirectVulkan/ReadyPagePort.h). The helper waits for its GPU submission before publishing the image. Only the stream and serial travel back to the launcher. A resize creates a new stream. The reader retains its imported image until it can switch.

## Protocol

In ordinary and `--resident` modes, send a request over stdin and read its whole reply on stdout. All fields are little-endian. The three unsigned 32-bit header words give width, height and payload bytes. The viewport is at most 4096 × 2560. Each payload has at most 65,536 commands and 80 MiB total, including pixels. Ordinary eight-bit lists retain a 32 MiB WebCore limit. Each command starts with 64 bytes.

| Offset | Type | Meaning |
| --- | --- | --- |
| 0 | 4 × float32 | Left, top, width, height in viewport pixels |
| 16 | 4 × float32 | Rectangular clip in the same coordinates |
| 32 | 2 × float32 | Corner radii. Half the respective dimensions describe an ellipse |
| 40 | uint32 | Straight ARGB fill or tint |
| 44 | 2 × uint32 | Image width and height, both zero for a solid |
| 52 | uint32 | 0 for source-over, 1 for a replacement fill or clear |
| 56 | uint32 | 0 for ordinary draws, 1 for BT.2020 PQ, 2 for BT.2020 HLG, 3 for premultiplied linear extended sRGB RGBA16F, 4–13 for resident video |
| 60 | uint32 | Reserved, zero |

Ordinary image pixels immediately follow the record in packed, premultiplied BGRA, top row first.
An HDR record requires white tint and even dimensions. Its little-endian video-range P010 samples use
the upper ten bits of each 16-bit word. Full-resolution Y is followed by interleaved CbCr at half
resolution in each axis, without row padding (three bytes per pixel in total).
The shader converts BT.2020 nonconstant luminance to RGB, linearizes PQ or HLG, and blends SDR
white at 203 cd/m². A library with a negotiated HDR monitor accepts AB30 pages up to 1000 cd/m².
The normal SDR page port receives a tone-mapped image when HDR is unavailable.

For format 3 each pixel has four little-endian half floats in RGBA order.
A single texel also represents a solid with more precision than ARGB8.
Ready converts these layers to linear BT.2020 for blending, preserving
negative components until the gamut transform. SDR pages use AB3S when
the monitor lease accepts the ten-bit page format. AB3S is an internal
tag for RGB10A2 with BT.2020 primaries and the sRGB transfer. It is
distinct from AB30 PQ pages. When no ten-bit page is possible the helper
converts to sRGB BGRA8. A change of page format opens another stream.

The entire image maps to the destination rectangle. The reply contains two unsigned 64-bit values, the page stream and serial. On refusal the helper sends two zeroes and, in ordinary mode, exits. This includes lists exceeding 4,096 commands in one tile or 1,048,576 command references across tiles. The launcher can then request a WebKit snapshot.

## Resident video

Start `ReadyWebRaster LOADER CLIENT --resident` to share a Vulkan device between decoding and painting.
Ordinary lists and their replies keep the same framing. A zero width marks a control packet.
The next two uint32 fields give the action and payload length in bytes. Control replies start with
a uint32 length, followed by that many bytes. A zero length means refusal.

| Action | Payload | Reply |
| --- | --- | --- |
| 1 Decode | Nonzero uint64 stream ID, [24-byte request](../Video/WebVideoProtocol.h) for operation 2–7, compressed data | Random 16-byte frame token |
| 2 Read | Token | Compact NV12 or P010 picture |
| 3 Release | Token | One byte with value 1 |
| 4 Close | uint64 stream ID | One byte with value 1 |

A token belongs to this helper. It keeps its device-local frame alive after decoder closure until
release or process exit. The helper limits each process to four open decoders and 32 tokens
with at most 512 MiB of retained picture bytes. This budget excludes decoder reference pictures.
A list can use eight distinct tokens, including pictures from different streams. A decoder refusal
or a stale token rejects just that request. Invalid transport framing or a failed GPU submission
can terminate the helper. The caller must handle refusals and unavailable Vulkan Video profiles
by switching to the local path.

For formats 4–13, append only the token to the 64-byte command. Use white tint, source-over and the
decoded image dimensions. All samples use video range. NV12 has one byte per sample and P010
uses the upper ten bits of each little-endian 16-bit word. Both use Y followed by interleaved CbCr
at half width and half height.

| Color encoding | NV12 | P010 |
| --- | --- | --- |
| BT.709 SDR | 4 | 8 |
| BT.601 SDR | 5 | 11 |
| BT.2020 SDR | 10 | 9 |
| BT.2020 PQ | 12 | 6 |
| BT.2020 HLG | 13 | 7 |

The helper validates every token, dimension and sample depth before dispatch. When Vulkan Video
offers a distinct sampleable decoder output with mutable views, the compute shader fetches the
luma and chroma planes of that image. Other devices use a device-local storage buffer. The same
list can include both kinds. Only an explicit read request copies a decoded frame to host memory.

## Pipelined composition

`ReadyWebRaster LOADER CLIENT --pipelined` accepts the resident commands above. Prefix **every**
request with a nonzero uint64 request ID. Keep IDs unique among outstanding requests. Each reply
starts with that ID followed by a uint32 payload size. A successful draw carries the usual
16-byte stream and serial. A refused draw has two zeroes in those 16 bytes. Control replies carry
the payload in the table above, or zero bytes on refusal. A control reply can arrive before an
earlier draw reply. Draw replies remain in submission order. A client must keep reading replies
while sending more work, especially during a large readback.

The helper builds its pipelines at the first draw or decode. Three independent sets of scene,
upload, command, descriptor and page resources allow three draws in flight. A fourth draw waits
for a free set. The GPU waits at the compute stage for the latest referenced value of each
decoder timeline. The completion thread waits for the page submission and checks decode status
before publishing. If two externally shared images are held and another has a pending copy,
compute can continue into a private work page. Its final copy runs when the previous show returns
a free image. A stream resize, page format change or orderly end of input drains pending work.

Release revokes a token immediately. Its frame still counts against the picture budget until all
submitted users finish. A decode error discovered at completion rejects the affected page and
ends the channel, so the caller can fall back without presenting invalid pixels.

Set `READY_RASTER_TIMING=1` for one stderr line per published page. `gpu_ms` measures scene upload
and compute using queue timestamps when supported, with −1 for unavailable timestamps.
`submit_show_ms` includes queue delays, final copy and publication. `active` counts submissions
in flight at enqueue, `direct` and `stored` count distinct referenced images and buffers, and
`deferred` indicates a separate final copy. The same setting enables `READY_DECODE_TIMING`
lines from the decoder. A direct frame has no intermediate transfer. These are measurements
from the selected implementation, so results under SwiftShader describe CPU simulation.

## Build and tests

The [offscreen Qt test](../../Host/DisplayLibrary/tests/test_web_hdr.py) checks the imported
AB30 texture, signed extended sRGB float target and XR30 shader on SwiftShader.
The device test below is separate.


Use `glslangValidator` and `spirv-val` on PATH. The shader is compiled and embedded in the helper at build time.

```sh
python3 -B Engine/WebKit/Raster/build.py --vulkan "$VKSDK" --output "$OUT"
python3 -B Engine/WebKit/Raster/test_raster.py --vulkan "$VKSDK" --program "$OUT/ReadyWebRaster" --driver "$SWIFTSHADER"
python3 -B Engine/WebKit/Raster/test_resident.py --program "$OUT/ReadyWebRaster" --vulkan "$VKSDK" --driver "$SWIFTSHADER"
python3 -B Engine/WebKit/Raster/test_pipeline.py --program "$OUT/ReadyWebRaster" --vulkan "$VKSDK" --driver "$SWIFTSHADER"
```

These tests use the Vulkan loader with the SwiftShader software driver and a stand-in for the page port.
The resident test uses FFmpeg to generate VP9 input and a simulated Vulkan Video driver to supply
NV12 and P010 pictures. It checks the compute output, limits and token lifetimes. The pipeline
test holds presentation until it gets a later control reply, checks three overlapping draws and
compares sampled planes and storage output with expected colors. It also checks a refused plane
view and a delayed decode error. Verifying hardware decoding requires a separate card test.

To test a WebCore command list, set `READY_DRAW_FIXTURE` to an output file when running [display_route.mm](../tests/display_route.mm) with the patched WebKit. Repeat the raster test with `--commands "$READY_DRAW_FIXTURE" --width 640 --height 360 --check-display-route --png "$OUT/page.png"`. Other fixtures may supply their own dimensions and omit `--check-display-route`.

For the optional physical test, quit Ready and wait for [OpenPCI](../../../Docs/OPENPCI.md) to release the card. Use a short path for a new private work directory and provide an app with a shared GPU owner. The test checks the adapter state, clones the app into the work directory, starts a dedicated service and uses a separate library client to import and read the images. Keep the card connected and wait for the service to exit.

```sh
python3 -B Engine/WebKit/Raster/test_card.py --vulkan "$VKSDK" --program "$OUT/ReadyWebRaster" \
    --app "$APP" --query "$QUERY" --card "$PCI_VENDOR_DEVICE" --connector "$CONNECTOR" --work "$NEW_WORK"
```

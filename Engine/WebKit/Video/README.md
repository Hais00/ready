# ReadyWebVideo

The [web compositor](../Raster/README.md) can decode on the same Vulkan device that draws a browser page. ReadyWebVideo remains a standalone helper for encoding and for callers that request decoded bytes. Both use the same OpenPCI client as [ReadyRecorder](../../../Docs/RECORDING.md). Neither decoder requests a monitor image. The owner socket, Vulkan loader and client paths are host configuration and must remain outside page content.

## Resident frames

[ReadyResidentDecoder](ReadyResidentDecoder.h) borrows the compositor's `Gpu(loader, client, true)`. Each stream has its own decoder and reference history. The device enables only decoder extensions offered by a usable queue family, checking the additional VP9 feature separately. The encoder has a separate feature profile. If the driver rejects the optional decode configuration, the compositor retries device creation without it. It can still draw the page.

On AMD, [ReadyGPUClient](../../Backend/SharedLKL/ClientBackend.c) sets the [RADV video defaults](../../Backend/src/ready_radv_video.h) before loading Mesa. Older UVD implementations such as Vega can expose H.264 and HEVC but lack a per-picture result query. The decoder accepts separate output and reference images and requests status only when the queue supports it. An explicit video opt-out, missing firmware, disabled queue or unavailable format can still cause refusal. The helper does not infer a codec from a PCI ID.

The input is one of operations 2 through 7 below. Each decoder has four submission slots. A successful submission returns a frame with a timeline semaphore and a value. The renderer waits for this value on the GPU before sampling. The CPU checks `complete()` before presentation, explicit readback or reuse of a slot. Results are cached, including failures of earlier reference pictures. The slot limit bounds work in flight. Opening another sequence and closing a decoder drain any remaining submissions.

- Where the driver supports a separate, mutable, sampleable decode destination, the renderer samples the image directly. The decode queue transitions it to shader-read layout and signals the timeline. Separate UNORM views expose Y and interleaved CbCr in 8-bit components for NV12 or 16-bit components for P010. The reference pool is private to the decoder.
- If the required format, plane views or descriptor capacity are unavailable, a semaphore orders a transfer on the compositor queue. The transfer writes an unmapped, device-local storage buffer and signals the same kind of timeline. Capacity rounds up to four bytes for shader access. Both paths describe the same packed layout for explicit readback.

A retained frame stays valid even after its decoder closes. A later decode cannot overwrite an image or buffer the caller holds. Completion can run on a presentation thread. Serialize submissions and stream closure, keep each frame through the last GPU use and release all frames before destroying the shared device. Only explicit `readback()` copies pixels to host memory. An invalid input, unavailable codec or failed submission returns an empty frame. A later decode failure makes `complete()` return false. The caller must discard that result. A timeline or fence wait in the resident helper has a two-second limit. If destruction cannot safely drain work, only the helper exits with an error so the owner can reclaim the client.

### Optional timing

Set `READY_RASTER_TIMING=1` to print `READY_DECODE_TIMING` records to stderr alongside the compositor timings. Each record describes one decoder submission. `op` identifies the codec operation, `serial` is the stream's timeline value, `direct` selects the plane-view path and `ok` reports success.

| Field | Measurement |
| --- | --- |
| `decode_ms` | GPU timestamps around the video coding commands |
| `transfer_ms` | GPU timestamps around the device-local copy, zero when sampling directly |
| `submit_ms` | CPU time to prepare and submit GPU work, including any wait for a reusable slot |
| `submit_check_ms` | Wall time from submission preparation until the result is checked, including any delay before consumption |

Each queue uses its own valid timestamp bits. Missing support, a refused timing pool or an unavailable query yields -1 for that GPU measurement. CPU timings are reported separately. No timestamps are needed for playback.

## Standalone build

```sh
python3 -B Engine/WebKit/Video/build.py --vulkan "$VKSDK" --output "$OUT"
ReadyGPUOwner --join "$SERVICE" recorder "$OUT/ReadyWebVideo" "$LOADER" "$CLIENT"
```

The Vulkan SDK is the output of Engine/Vulkan and contains `include/`. The program links for macOS 11 on arm64 because the Linux graphics drivers use x18.

## Wire format

Send one request to stdin and read its complete reply from stdout before sending another. All integers are unsigned 32-bit little-endian. Each request contains six integers in this order.

| Field | Values |
| --- | --- |
| Operation | Select one codec and output layout from the table below |
| Width, height | Even, at most 4096 × 2560 |
| Bit rate | Bits per second for encoding, 0 for automatic. Always 0 for decode |
| Flags | Bit 0 requests an IDR for encode. Decode reads the key flag from the bitstream. All other bits are zero |
| Byte count | Length of the following payload, 1 byte to 16 MiB |

| Operation | Codec | Reply |
| --- | --- | --- |
| 1 | H.264 encode | Annex B |
| 2 | VP9 profile 0 decode | NV12 |
| 3 | AV1 Main 8-bit decode | NV12 |
| 4 | H.264 decode | NV12 |
| 5 | VP9 profile 2, 10-bit decode | P010 |
| 6 | AV1 Main 10-bit decode | P010 |
| 7 | HEVC Main 10 decode | P010 |

By default, the reply is a 32-bit byte count followed by that many bytes on stdout. Encoded output is limited to 16 MiB and decoded output to 32 MiB. Zero, EOF or an incomplete reply ends the session. Close the input to finish. A change of operation, dimensions, bit rate or GPU needs a new session. The caller retains presentation timing and handles failure or device loss. A new decoder needs an independent picture before it can process inter frames.

- **Encode** sends 8-bit video-range NV12, tightly packed Y then interleaved UV. Vulkan Video or VA-API must match the requested size and codec. The reply is an Annex B H.264 access unit. The first frame, requested key frames and every 120th picture since the last key frame are IDRs with SPS and PPS.
- **VP9 decode** takes a profile 0 or 10-bit profile 2 frame, or a superframe with hidden references before its visible frame.
- **AV1 decode** takes a Main profile low-overhead temporal unit with explicit OBU sizes. Include the sequence header with the initial key frame. Hidden frames and ordinary redisplay of a stored frame are supported. Spatial layers, super-resolution, monochrome and changes in output dimensions are declined. Film grain requires a driver with the corresponding feature and a separate output picture.
- **H.264 decode** takes an Annex B access unit per picture with SPS and PPS on the first IDR. The supported path covers progressive Baseline, Main and High I/P streams in display order, up to 64 slices per picture and eight short-term references. Weighted P prediction and bottom/right cropping are supported. B pictures, long-term references, custom scaling matrices, adaptive memory management and interlacing are declined.
- **HEVC Main 10 decode** takes one Annex B access unit with a single VCL NAL. Send the VPS, SPS and PPS with the first IDR. The decoder accepts progressive 10-bit I/P streams with one temporal layer, consecutive picture order counts and up to eight consecutive negative short-term references signaled in each P slice. It declines B pictures, CRA, reordered output, multiple slices, long-term or SPS reference sets, tiles, custom scaling lists, extensions and unsupported timing models. The caller must retain a native path for these cases.

Each decode request must produce exactly one visible picture. The helper requires 4:2:0 video range with the negotiated bit depth. NV12 has one byte per sample. P010 uses little-endian 16-bit words with the ten data bits at the high end. Both formats carry the full Y plane followed by interleaved CbCr, without padding. A 3840 × 2160 P010 reply occupies 24,883,200 bytes. The Vulkan client checks for the corresponding profile, bit depth and exact two-plane format. It preserves the coded sample values. Transfer functions, color metadata and display mapping belong to the caller.

Unsupported streams or failed GPU submissions end this helper session. When the driver exposes a result-status query, the helper checks it before delivering the picture. The WebKit caller owns recovery at a suitable key frame. These operations apply to video samples explicitly forwarded by the WebKit integration.

## Shared output

For decode only, the host may append a POSIX shared memory name after `"$CLIENT"`. The private owner-only mapping has two slots of the same size, with a possible final rounding to the host page size. The name is `/rdv` followed by 24 hexadecimal digits. Each successful reply consists solely of the byte count on stdout. Read the indicated number of bytes from slot zero on the first reply, then alternate slots. The caller must release or copy a slot before reuse. An invalid mapping ends the stream.

For host readback the copy command makes device writes visible to the CPU before its fence signals. The client prefers cached host mappings, skips the optional guest color conversion pipeline and copies the result into the selected output slot. The transfer still crosses the bus. Avoiding another submission and sending only the acknowledgement over the socket reduces overhead without promising a particular frame rate.

## Offline tests

These tests use simulated Vulkan video queues and require FFmpeg. The decoder test additionally requires the Ready SwiftShader driver and FFmpeg with libvpx, libaom, libx264 and libx265. Its simulated queue validates the Vulkan calls and returns a deterministic pattern derived from the submitted bitstream. The test checks NV12, P010, shared output slots and injected failures. For P010 the mock validates the requested format and emulates each word using two adjacent bytes in SwiftShader's NV12 storage. Testing decoded picture fidelity on an actual eGPU requires a separate run.

```sh
python3 -B Engine/WebKit/Video/test_video.py --vulkan "$VKSDK" --program "$OUT/ReadyWebVideo"
python3 -B Engine/WebKit/Video/tests/test_decoder.py --vulkan "$VKSDK" --program "$OUT/ReadyWebVideo" --driver "$SWIFTSHADER"
```

Add `--resident` to the decoder test to run a second client using the compositor's build inputs. It starts two decoders on one simulated device for all six profiles and checks delayed reads after decoder closure. It exercises storage, direct sampling and rejection of the second plane view, counts CPU waits and copies, and checks timestamps with and without queue support. In the mock, SwiftShader textures hold synthetic plane samples. The AVC and HEVC tests can disable result queries and use separate output images to exercise UVD-style limits. Four refusal cases verify that the compute queue remains usable.

To include the service and its descriptor handoff, add `--engine-build "$ENGINE_BUILD" --nv-archive "$OPEN_GPU_ARCHIVE"` to the first test. Use a short private output path outside `/Users` because the service simulator uses a local socket and a restricted sandbox. The simulator runs the owner's production join code and passes one bidirectional socket as both stdin and stdout.

For the [local HTML playback fixture](../tests/html_video.mm), set `READY_HTML_PACKETS` when running the fixture in decode mode. Repeat the decoder test with `--packets "$READY_HTML_PACKETS"` to send the same sequence of compressed requests through the helper. Each file contains consecutive request headers and payloads from one decoder session, without an extra prefix. The test checks framing, a key first sample, stable dimensions and one NV12 or P010 reply per sample. It accepts up to 120 requests in a 64 MiB input file and switches to mapped replies when the expected raw output exceeds 128 MiB.

```sh
python3 -B Engine/WebKit/Video/tests/test_decoder.py --vulkan "$VKSDK" \
  --program "$OUT/ReadyWebVideo" --driver "$SWIFTSHADER" --packets "$READY_HTML_PACKETS"
```

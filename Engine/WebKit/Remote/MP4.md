# MP4 playback on the external display

[MP4.js](MP4.js) runs inside the isolated WebKit content world created by
[Route.js](Route.js). It uses the two CommonJS modules from the pinned
[MP4Box.js 2.6.0 package](source.json). The [build script](build.py)
assembles those modules ahead of time. The [license notices](notices.txt)
ship with the adapter.

## What reaches Media Source Extensions

The adapter accepts one AVC video track (Baseline, Main or High) or one
HEVC Main 10 track and optionally one AAC-LC track. A single SourceBuffer holds both tracks.
WebKit must report support for the combined MIME type. Ready keeps the
original video element and its volume, mute state and page listeners.
The adapter copies compressed samples without decoding or encoding them.
WebKit and the Ready video service choose the actual decoder separately.

HEVC requires an `hvc1` sample entry with a complete `hvcC` record. The
adapter checks the Main 10 profile, 10-bit luma and chroma, 4:2:0 sampling,
one nested temporal layer, four-byte NAL lengths and a complete VPS, SPS
and PPS. It checks all three temporal-layer bits in the original bytes.
It declines `hev1`, incomplete configurations and unsupported MIME types.
The [Vulkan decoder](../Video/README.md) applies additional bitstream
checks. HEVC streams requiring reordering can stay with native decoding.

- **Progressive MP4** uses MP4Box to parse the sample tables, generate
  an initialization segment and write one fragment per track for each
  roughly one-second interval. The adapter reads the compressed samples
  in file order and releases them after writing the fragments. It handles
  fast-start files and can skip to a trailing movie header using HTTP
  byte ranges. Seeking outside the buffered range returns to the preceding
  video sync sample and starts the audio track at the corresponding time.
- **Fragmented MP4** keeps the original initialization and media bytes.
  It accepts ordinary movie fragments with decode timestamps followed by
  one media-data box. A track fragment whose absolute base is the start of
  its movie fragment is converted to relative addressing. The substitution
  preserves box lengths and sample offsets. Playback starts from the first
  fragment. A long jump beyond buffered fragments can return the element
  to native playback.

The original source continues to play during inspection. After validating
the tracks and preparing the first media segment, the adapter asks the
controller to attach a MediaSource. It waits for the requested position
to be buffered and playable before resuming the element. A route change
reloads the media resource and may briefly interrupt playback.

## Limits and fallback

All requests use the browser's Fetch API and CORS. Credentials are
same-origin unless the element specifies `use-credentials`. Servers may
ignore an initial range request. Without range support the adapter can
only read ahead or revisit recently retained bytes. Large jumps, changed
entity validators or unexpected offsets cause fallback.

The adapter declines media keys, protected sample descriptions, encryption
metadata, external references, additional tracks and unsupported sample
tables. It inspects subsequent fragment headers before appending them.
An encrypted media event, failed fetch, invalid fragment, full source
buffer or playback error returns control to the route controller.
Cancelling the session stops fetches, pending appends and event listeners.

The movie header is limited to 4 MiB and 250,000 samples in total.
Each progressive batch accepts at most 512 samples per track and 12 MiB
of payload. Fragmented input allows a 1 MiB movie fragment header and
16 MiB of media data. Reads keep approximately 2 MiB of look-behind.
Appending pauses beyond 18 seconds ahead. The adapter trims old ranges
once there are more than 20 seconds behind, keeping about 12 seconds.
It limits the tracked media payload to 64 MiB. These limits exclude
decoder allocations, browser caches and JavaScript object overhead.
Startup, network operations and individual SourceBuffer updates each
have a 15-second deadline.

## Checks

Use the [local playback fixture](../tests/test_remote.py) with
`--cases mp4 fragmented` and the generated `ReadyRemote.js`.
Exercise attachment, disconnection, decoder refusal, CORS denial and
server failure. To check a progressive file with a trailing header,
remux the local test source without `+faststart` and check for requests
near the end of the file followed by requests for the media samples.

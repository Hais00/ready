# HLS playback on the external route

The [route controller](Route.js) starts [readyHLS](HLS.js) in the same
isolated WebKit content world as the pinned browser build of
[hls.js 1.7.5](https://github.com/video-dev/hls.js/tree/v1.7.5). The
[dependency lock](source.json) and [notices](notices.txt) accompany the
[build recipe](build.py). The light build's UMD export is `globalThis.Hls`
in that world. Ready leaves the page's global objects alone.

The adapter opens a master or media playlist and prefetches the first
fragment while the original player still owns the element. It accepts
H.264 with embedded AAC or no audio. MPEG-TS is remultiplexed into
fragmented MP4 and fMP4 uses the existing compressed samples. There is
no software codec or re-encoding step in the adapter. WebKit's Media
Source Extensions pipeline handles decoding and playback.

After the first track inspection and MediaSource capability check, the
adapter claims the same video element and attaches hls.js synchronously.
The controller can then identify the new blob URL. One buffered fragment
and playable media are required before the controller resumes playback.
On VOD the initial position guides prefetch. Live playlists use their
live window and an infinite MSE duration while the stream remains live.

## Admission and fallback

* A custom loader handles every fetch, including playlist refreshes,
  byte ranges, initialization data and subsequent variant switches.
  Browser CORS applies. Credentials are same-origin except when the
  media element explicitly requests `use-credentials`. Only HTTP(S)
  URLs without embedded credentials are accepted.
* The loader rejects playlists with `EXT-X-KEY` or `EXT-X-SESSION-KEY`
  before parsing, including declarations of `METHOD=NONE`. It never
  fetches a key, certificate or license. Scrambled TS packets,
  protection metadata in fMP4, media keys and encrypted media events
  also cause refusal. Content steering and separate audio renditions
  stay with the native player because this light build cannot reproduce
  the full presentation.
* Limits are 1 MiB per playlist, 32 MiB per segment and 15 seconds per
  request. Streaming reads enforce size limits even without a content
  length. The buffer target is 20 seconds, with a forward ceiling of
  40 seconds and a 15-second back buffer. hls.js uses a 32 MiB buffer
  target. These targets operate on whole segments and do not bound total
  process memory. Workers and low-latency partial loading are disabled.
* Refusal and fatal playback errors return control to the route
  controller. Cancellation stops network requests and the loader, detaches
  the transfer and revokes its blob. The controller restores the native
  resource only if it still owns the element. A site that already selected
  a different source keeps that selection. Transitions reload the media
  resource and can briefly interrupt playback.

## Verification

Run the [local playback fixture](../tests/test_remote.py) with
`--cases ts fmp4 master` and the generated `ReadyRemote.js`. It uses
local test media. Exercise native playback, routing, attachment,
disconnection and rejection separately. A usable network source must
also pass the site's own access rules and WebKit's format checks.

# Remote video on the Ready display

The Mac starts a direct URL with WebKit's AVPlayer. Only the owner of the
monitor currently presenting the library enables the adapters. Connecting a
card while the library stays on the Mac does not enable them.

[ReadyRemoteVideo](../../../Sources/ReadyLauncher/WebApps/ReadyRemoteVideo.swift)
registers frames reporting a playing video in an isolated WKContentWorld.
The small registration script sends a per-document identifier and a Boolean.
The launcher selects the route. No site can choose a library, driver, native
path or decoder through this interface. The WebKit patch avoids synthesizing
user activation when this world receives a route change. A document can
still require a user gesture to resume playback.

On the external route [Route.js](Route.js) checks playing HTML video
elements. The adapters fetch through WebKit and require CORS for cross-origin
reads. Cookies follow the element's credentials mode. An additional request
can occur while the original player is running. Nothing is downloaded by
a native proxy. The page's own MediaSource blobs and MediaStreams stay with
their original players.

* [MP4](MP4.md) covers progressive and fragmented H.264 files and
  supported hvc1 Main 10 files with a compatible sample description.
* [HLS](HLS.md) covers master and media playlists with MPEG-TS or fMP4
  segments and embedded audio or no audio.
* Detection uses an HTTP(S) URL ending in .mp4, .m4v, .m3u8 or .m3u,
  or an appropriate MIME type on the selected source element.
* Neither container adapter decodes pixels. The adapter feeds compressed
  media into WebKit's Media Source Extensions. AVFoundation supplies the
  samples. The GPU process forwards supported AVC or HEVC access units through
  the existing ReadyWebVideo IPC channel to the display owner's Vulkan
  Video queue. Audio stays with macOS. The [driver limits](../Video/README.md)
  still apply, including progressive I/P pictures without reordering for
  AVC and HEVC. B pictures, HEVC HLS and unsupported profiles use native playback.
* The same DOM element receives a temporary blob URL. Its src/currentSrc
  and load events can change. A switch may briefly interrupt playback.
  On return to the Mac the original URL is restored with the VOD position
  and playback rate. Live sources follow their live window. A source
  replacement by the site takes precedence. Navigation cancels outstanding
  work. The adapter limits simultaneous sessions to four per document.
* An unavailable resource, CORS refusal, incompatible container, protected
  stream or adapter failure keeps or restores native playback. A driver
  refusal inside WebKit uses local sample replay. The browser does not
  provide DRM keys to the adapters or to ReadyWebVideo.

## Build and simulated checks

Set the output, scratch space and TMPDIR on the SSD. The build downloads
the exact npm archives in [source.json](source.json), verifies checksums
and compares their license texts. No npm install scripts run. The signed
app includes ReadyRemote.js and WebKit-Licenses/Remote.txt in Resources.

```sh
python3 -B Engine/WebKit/Remote/build.py --output "$READY_WEBKIT_WORK/remote"
python3 -B Engine/WebKit/tests/test_remote.py \
    --script "$READY_WEBKIT_WORK/remote/ReadyRemote.js" --products "$PRODUCTS" \
    --vulkan "$VKSDK" --driver "$SWIFTSHADER" --video "$OUT/ReadyWebVideo"
```

For a packaged check use the script in Resources, the app's Frameworks
directory and a copy of the signed helper in a private SSD folder. The test
compiles the same Swift controller as Ready. Local HTTP servers support
byte ranges and independent origins. FFmpeg generates synthetic video and
silent audio. The fixture checks green test frames against blue native
frames, audio track presence, position and a single page load. It replays
the actual compressed requests separately through ReadyWebVideo with a
simulated Vulkan Video queue. These checks do not measure physical
decoding fidelity, throughput or hot removal of a PCI device.

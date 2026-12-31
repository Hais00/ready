# Recording

Ready records its library, games and web apps with their sound, from the button in the header, from
Libreria › Avvia registrazione (⌃⌘R) or with the Share button of a controller. The file is a
QuickTime movie in `Movies/Ready`. The picture is encoded by the hardware of the GPU that shows it:
the Mac's media engine for Ready's window, the external card for its own monitor.

The button in the header counts five seconds down first, and a press during them cancels. While a
recording runs the same red button holds its time and stops it. The menu, its shortcut and the Share
button begin and stop at once.

Statements below are marked *measured* when a run showed them, on a Mac mini with an M4, macOS 27.0.
Its only display was the 3840×2160 60 Hz virtual one of Screen Sharing, which uses the same media
engine. What nobody has seen yet is in [Not verified](#not-verified).

## Parts

`Sources/ReadyLauncher/Recording/`:

| File | Task |
| --- | --- |
| `ScreenRecorder` | State, start and stop, changes of the source, interruptions. What everything else calls |
| `RecordingPicture` | `RecordingPictureSource`, the protocol of the two sources: encoded pictures with times |
| `WindowPictureSource`, `PictureEncoder` | Ready's window: ScreenCaptureKit and VideoToolbox |
| `ExternalCardRecorder` | Starts the recorder of the external card |
| `StreamPictureSource`, `AV1Stream` | Its stream: packets of `Engine/Host/Recording/ReadyRecordingStream.h` |
| `RecordingSoundSource`, `RecordingSoundTrack` | Core Audio process tap; one 48 kHz stereo track on the pictures' clock |
| `RecordingFileSession`, `RecordingWriter` | Files: names, space, fragments, a new file when size or codec changes |
| `RecordingSettings`, `RecordingSettingsView` | Settings › Registrazione |
| `RecordingIntegration` | Menu, messages and the page, in `AppDelegate` |

Both sources deliver encoded pictures with a time of `CLOCK_UPTIME_RAW`, so sound, writer, settings
and messages exist once. A recording follows the library: `pictureSourceChanged()` closes one source
and opens the other. The last picture stays until the next arrives, and the file continues when the
new source keeps the size and the codec of the first. Otherwise a second file begins.

### Interface

```swift
appDelegate.toggleRecording()            // also the outbound action "record-toggle" of the Qt library
appDelegate.recorder.indicator           // recording, busy, enabled, since (seconds since 1970)
appDelegate.recorder.externalStream = { RecordingStreamEndpoint(socket:width:height:refresh:) }
appDelegate.recorder.pictureSourceChanged()
```

`libraryModel.recording` has the same four fields in QML. `recordingChanged()` in
`RecordingIntegration.swift` runs at each change. `externalStream` returns nil when the picture is
not on the monitor after all, and throws the reason when the card cannot encode.

## Picture on the Mac

A stream of ScreenCaptureKit captures Ready's own window at the pixels of its display. The capture
gives 4:2:0 surfaces, VideoToolbox encodes them without a copy by Ready, and AVAssetWriter stores the
result unchanged. A software encoder is refused.

- The window is recorded, not what lies above it: no notifications, no other apps, no file panels.
- Layers of other processes inside the window are recorded (*measured* with a `CALayerHost`). Games
  hosted in Ready's window use such layers.
- The size of the file is that of the display when the recording starts. A smaller window is scaled
  to fit, with black bars (*measured* across a resize).
- The window of Ready itself needs no consent (*measured* in a process without it). A game that
  runs in a window of its own belongs to another process, and needs "Schermo e audio di sistema".
- Pictures come at the display's refresh, up to the limit in the settings (30, 60, 120). A still
  picture is repeated once a second, so that a cut loses little.
- The recording is SDR. Ready's layers on the Mac never ask for extended range.

### Why not SCRecordingOutput

macOS 15 can write the file itself. Compared on the same window:

| | SCStream, VideoToolbox, AVAssetWriter | SCRecordingOutput |
| --- | --- | --- |
| Change of size | Continues | Ends the file: 2.1 of 4 s (*measured*) |
| Power cut | Playable up to the last second | Index only at the end (*measured*: no `moov` before) |
| Bit rate, frame spacing | Chosen | No control |
| Picture of the external card | Same writer | Not possible |
| Sound | Any track | Only what ScreenCaptureKit captures, below |

## Sound

ScreenCaptureKit gives the sound of the process that owns the window. It leaves out child processes,
helpers and the pages of WKWebView (*measured* with each), which are the games and the web apps. A
Core Audio process tap takes the sound of a list of processes.

| | ScreenCaptureKit audio | Process tap |
| --- | --- | --- |
| Games, Wine, web pages | No | Yes, by process |
| Consent | None for Ready's own window | "Audio di giochi e app web", asked by macOS at the first recording |
| Time | Host clock | Host clock |

The tap takes the processes that Ready started or is responsible for (`ReadyProcessFamily`), and
follows new ones. It does not mute them, and the microphone is never opened. While the consent is
missing, the file has only the sound of Ready's own process, and a message says so. A consent given
during the recording is used within three seconds.

The track is laid out on the pictures' clock. Audio devices run a little fast or slow, so the track
measures the difference and resamples by at most ±0.05 %. *Measured* with a synthetic device: 100 ppm
off, in both directions, stays within 1 ms over 30 s. Without sound the track holds silence.

## File

- `.mov`, HEVC or H.264, AAC 48 kHz stereo. AV1 of an external card is stored as it is: AVAssetWriter
  accepts it (*measured*).
- The movie is written in fragments of one second and flushed to the disk every five. *Measured*: a
  copy taken without finishing plays up to its last fragment, and so does a file cut at 60 %.
- No picture depends on a later one, so that every stored picture of a cut file can be shown.
- Names are never reused: `Ready 2026-12-22 alle 06.28.mov`, then `… (2).mov`.
- With less than 1 GB free, the recording closes the file and says why. The same happens when the disk
  is too slow, the Mac sleeps, or another user takes over the session.
- Quitting Ready finishes the file first and waits up to six seconds.
- When the encoder loses one picture in twenty or more, the closing message says how many.

The average bit rate is 0.08 bits per pixel of HEVC at 60 pictures per second: about 40 Mbps at
3840×2160, and 1.5 times that with H.264. "Alta" is 1.75 times and "Molto alta" 3 times as much.

## Limits and cost

H.264 is encoded up to 4096 pixels wide and HEVC up to 8192 (*measured*: H.264 at 4480 and 5120 is
refused, HEVC at 8192×4608 works). Larger displays are scaled down.

Synthetic 3840×2160 pictures with grain, optimized build, **while Screen Sharing used the same media
engine**. An idle engine should do better, but that was not measured:

| Encoded and written | Lost pictures | Delay, median / p99 | Ready's CPU |
| --- | --- | --- | --- |
| HEVC, 60 per second | 0 of 437 | 11.7 / 19.2 ms | 11 % of a core |
| HEVC, 120 per second | 200 of 863 | 39 / 60 ms | 12 % |
| H.264, 60 per second | 60 of 435 | 59 / 99 ms | 9 % |

Results vary with the scene: with harder grain, H.264 reached only 34 pictures per second. HEVC is
the default for this reason.

A window of 3840×2160 that draws 60 pictures per second, HEVC, six recordings:

| | Not recording | Recording |
| --- | --- | --- |
| Drawing process | 8 % of a core | 21–23 % |
| `VTEncoderXPCService`, Screen Sharing's included | 16–17 % | 23–24 % |
| WindowServer | 42–44 % | 40–41 % |
| GPU, everything | 23–25 % | 27–34 % |

The window drew all its pictures while it was recorded. The files had 466–472 pictures in 7.8–7.9 s,
with one to three gaps over 25 ms.

`PrioritizeEncodingSpeedOverQuality` and a longer queue of waiting pictures were tried. The first
changed nothing that could be repeated. The second helped the bare encoder, but not the capture.

## Direct presentation

macOS can send a full screen layer to the display without composition. Whether capturing the window
prevents that **was not measured**: a virtual display has no such path and tells no presentation
times. Ready therefore makes no promise about it. What the design does:

- It captures the window, not the display, and draws nothing above the game. No indicator, border or
  overlay is added by Ready. macOS shows its own sign in the menu bar.
- Nothing runs while no recording is active.

On a Mac with a real panel, this covers the screen for about half a minute and prints how long a
picture takes to the glass, with and without a recording. Composition adds about one refresh, and
Metal's HUD says Direct or Composited meanwhile:

```sh
MTL_HUD_ENABLED=1 READY_RECORDING_SCANOUT=1 swift test --filter RecordingPresentationTests
```

## Consent and packaging

- `Info.plist` and `Scripts/build_app.sh` have `NSAudioCaptureUsageDescription`. macOS ends a process
  that asks without it, so Ready does not ask when it is missing.
- Ready is signed without the hardened runtime, so no entitlement is needed for the sound.
- Settings › Privacy lists "Audio di giochi e app web" beside "Schermo e audio di sistema".
- macOS ties a consent to the signature. An ad hoc signature changes with every build, so a test
  build is expected to ask again.

## External card

The recorder of an external card's monitor is `ReadyRecorder`
([Engine/Host/Recording](../Engine/Host/Recording/ReadyRecorder.cpp)), one more client process of the
card's owner ([SHARED_LKL.md](SHARED_LKL.md)). It reads the picture that is on the monitor, turns it
into NV12 of the file's size and has the card encode it. **Nothing of it has run on a card yet.** What
follows was checked with simulators, as said for each part.

### Does it break direct scanout?

No. The recorder reads the buffer that is being scanned out, beside the scanout. The flip, its buffer,
its format and its moment stay those of a Ready that is not recording: no composition, no copy on the
way, no request more from the game. This holds because of how Ready presents today:

| On the monitor | Buffer on the plane | Drawn by | Buffers |
| --- | --- | --- | --- |
| Library, web page in it | The library's own | Library (`ReadyLibraryPresenter`) | 3 |
| Game, menu closed | The game's own | Game (`ReadyPortPresent`) | 4 in order or synchronous, else 6; up to 8 |
| Menu over a game | One picture of the library, which samples the game's lent one | Library | 3, and the game's |

- There is always **one image on one primary plane**. The KMS code takes only the CRTC's primary plane
  (`ready_kms_output.c`) and sets no overlay plane, cursor plane or HDR metadata. Pointer, HUD and
  notices are drawn into the picture by its program, so they are in the recording too.
- The format is 8-bit XRGB (`B8G8R8A8_UNORM`), full range, sRGB: NV12 in BT.709 loses nothing that the
  monitor shows, beyond 4:2:0.
- NVIDIA images are block linear and uncompressed, AMD's have `AMD_FMT_MOD` without DCC, or both are
  linear (`rk_scanout_fits`). Another device reads them without decompression.
- A program asks for the flip after its GPU has finished. A picture on the plane is therefore complete
  and does not change: the recorder needs no fence of the game, and the game none of the recorder.

The owner lends that buffer to the recorder (`RK_SCANOUT_WATCH`, `RK_SCANOUT_RELEASE`). The one thing
that a reader could take away is a free buffer, so the lending never does:

- While the monitor or the library uses the buffer anyway, reading costs its program nothing.
- After it left the plane, the recorder keeps it only while the program has another free one, and at
  most 8 ms. Otherwise the owner gives it back at once.
- Then the release answers `-116`, and the recorder throws its copy away: a picture is missing in the
  file, never on the monitor.

So few buffers are a matter for the recording only. A picture stays on the plane for 16.7 ms at 60 Hz
and 8.3 ms at 120 Hz, plus up to 8 ms if a buffer is free. A game without VSync at 300 pictures a second
leaves 3.3 ms and up to 8 more. The recorder takes the newest picture, at most as often as the settings say,
and skips the others.

*Checked* with the real broker, a simulated 60 Hz monitor of 640×360 and programs with Vulkan devices of
their own (SwiftShader), for each way to read. Without a recorder the game makes 1.000 requests per flip:

| Recorder | Requests per flip | In the file |
| --- | --- | --- |
| Every picture | 1.000 | 60 per second |
| Half the rate | 1.000 | 30 per second |
| An encoder that needs 70 ms | 1.000 | 14–16 per second, the gaps are marked |
| Ready does not read the stream | 1.000 | Nothing |

No picture was torn. In two complete runs the monitor missed 1 of 8640 refreshes with a recorder, 1 of 8640
before it and 3 of 8640 after it: monitor, game and encoder share the Mac's cores in this test. So it shows
that nothing waits for the recorder, not what it costs a GPU.

On a card remain to be measured the time of the read, its effect on the game's rate (the read, the
conversion and the encoder share the memory with it) and the video memory, which should be 150–200 MB at
3840×2160.

### From the picture to the stream

- On a card with a queue that only copies (NVIDIA), the lent image is copied there and given back; the
  conversion then reads the copy. RADV shows no such queue, and the conversion reads the lent image
  itself on the compute queue. When the owner takes pictures back three times in a row meanwhile, the
  recorder copies first there too. No work goes to the graphics queue.
- The conversion scales with a Catmull-Rom filter, widened when the picture gets smaller, or copies one to
  one. It keeps the shape and adds black bars. It writes limited range BT.709, and the parameter sets say so.
- The recorder runs before, during and after any game. A crash of a game, another monitor mode and a
  monitor that goes off do not end it. The last picture is repeated every 0.9 s.
- The time of a picture is that of its flip (`CLOCK_UPTIME_RAW`).

### Encoders

The card's driver decides, never the card's name. In this order; the first that works is used:

| Way | Cards | Codecs |
| --- | --- | --- |
| Vulkan Video | NVIDIA. AMD from RDNA 1 (VCN), through RADV | HEVC and H.264, whichever Ready asks for if there is one |
| VA-API, `va/` of the engine | AMD without it: Vega and Polaris (VCE) | H.264 |
| None | | ERROR with the reason of each way |

Both encode one key picture every two seconds and P pictures that refer to the one before, never B
pictures. Rate control is variable around the average that Ready asks for, 1.5 times that at most; without
a wish, 0.1 bits per pixel for H.264 and 0.065 for HEVC. If a driver has no variable rate, the constant one,
then constant quality.

From the driver come the sizes, the alignment of the coded picture, the count of references, the levels of
quality, and the parameter sets, which are read back after it has changed them. The size after cropping is
checked against the file's. What an H.264 encoder cannot do goes to HEVC, or is made smaller with the same
shape: 5120×1440 becomes 4096×1152.

Limits:

- The Radeon RX 6400 and 6500 XT have no encoder. The stream carries encoded pictures only, so Ready cannot
  record their monitor with the Mac's encoder instead: it says why.
- VCE needs firmware 40 or later, and radeonsi reports 4096×2304 at most for it. Vega and Polaris encode HEVC
  only in a second unit (UVD), which is not used: they record in H.264.
- One recorder at a time.

*Checked*:

| | How | Result |
| --- | --- | --- |
| Vulkan Video, H.264 | Strict mock driver of `test_video.py` with a lossless encoder | Decoded by ffmpeg, every sample equal, 4 sizes |
| Vulkan Video, RDNA 1–4 | RADV of this engine on nine simulated cards with VCN, five sizes | 90 sessions: parameter sets, crop and color of H.264 and HEVC |
| VA-API, Vega, Polaris (and VCN) | radeonsi of this engine on eleven simulated cards, five sizes | 55 sessions: the same, H.264 |
| VA-API structures | Compared with libva's headers | Equal |

The simulated cards finish every command and write nothing, so **no encoded picture of an AMD card has been
seen**, and none of NVIDIA from this program. The driver of the RTX 2080 Ti encoded H.264 in an earlier run
of `test_video.py`; HEVC there is only reported.

### Starting it

`ExternalCardRecorder.open(_:)` starts it and returns the socket. `makeRecorder()` in
`RecordingIntegration.swift` sets `recorder.externalStream` to it, with the `ReadyGPUService` that shows the
library. It runs

```
Contents/Helpers/ReadyGPUOwner --join SOCKET recorder Contents/MacOS/ReadyRecorder
```

with one end of a socket pair as standard input. The first line on the standard output is `ready WIDTH
HEIGHT MILLIHERTZ ENCODER`, `absent` (no monitor: nil) or `error REASON`.

| What happens | Effect |
| --- | --- |
| STOP, or Ready closes the socket | The pictures taken are encoded, END, the program ends |
| Ready quits or crashes | The socket closes: the same |
| Monitor off | The last picture is repeated until it returns |
| The owner ends or loses the card | ERROR, or the closed socket. The file is closed with what it has |
| The recorder crashes | The owner frees its memory, as for any client. Games are not concerned |

### Build and packaging

```sh
python3 Engine/Host/Recording/build.py --vulkan ENGINE_BUILD/vulkan --output DIR
./build.sh --resident-engine ENGINE.app --recorder DIR
```

`Engine/Host/build.py --shared-gpu` builds it into the engine host, and `--recorder` is for one built before
it. `build_ready.py` checks the receipt, installs the program in `Contents/MacOS` and signs it as the other
programs of the app. It needs from the engine:

| Part | Why | Built by |
| --- | --- | --- |
| `ReadyGPUOwner`, `ReadyGPUOwner.dylib`, `ReadyGPUClient.dylib` | The role `recorder` and the lending. **An older owner refuses it** | `Engine/Backend/SharedLKL/build.py` |
| Kernel with the video engines | NVENC, VCN and VCE for clients | `Engine/Kernel/build.py`, `Engine/NVIDIA/build.py` |
| The NVIDIA driver's Linux libraries | Vulkan Video. `libnvidia-encode` is not used | `Engine/NVIDIA/source.json`, no change |
| RADV with `-Dvideo-codecs=…h264enc,h265enc…` | RDNA | `Engine/RADV/build-linux.sh`, `Engine/RADV/build.py` |
| `va/` beside `libvulkan_radeon.so` | Vega, Polaris | The same |

The shaders are in `RecorderShader.h`; `shaders/build_nv12.py` makes it again.

### Tests of the external card

```sh
python3 -B Scripts/test_recording.py --work NEW --sdk ENGINE_BUILD/vulkan --software-driver libvk_swiftshader.dylib
```

It runs the encoder over the mock driver, the whole recorder beside a simulated game (every sample of every
picture is compared; plain, with Address and Undefined Behavior and with Thread Sanitizer), the measurement
of the card run and the packaging. `--amd-root`, `--sysroot` and `--linux-loader` add the simulated AMD
cards. With `--keep`, the printed variables let `ExternalCardRecorderTests` record the simulated monitor into
a movie through `StreamPictureSource`. The gate (`test_nvidia_lkl.py`) runs the encoders, and
`test_library_pixels.py` the recorder.

The run on a card, for whoever may use it. It takes half a minute, shows a moving pattern on the monitor and
ends by itself; Ready must not be running:

```sh
python3 -B Scripts/test_recording.py --work NEW --sdk ENGINE_BUILD/vulkan --card 10de:1e07 --app Ready.app \
  --connector DP-1 --query query_openpci_gpus
```

It prints one line for each condition and a verdict: the pattern flips as often as without a recorder, nine of
ten pictures are recorded, ffmpeg decodes all of them, their size and color description are right, the last one
looks like the pattern, and the card is free afterwards. For AMD the same with `1002:687f` (Vega) or
`1002:67df` (RX 580).

### The stream

Ready sends START with the size of the file. The card scales to it, so that a recording that began on
the Mac continues in the same file. A picture is stored as received, without encoding it again.

What the Mac side expects, beyond the comments in the header:

- FORMAT before the first picture, and again at each change. The first picture after it is a key one.
- No picture that depends on a later one.
- A still picture is repeated at least once a second.
- `pts_ns` never goes back.
- END within two seconds of STOP. After that Ready closes the file with what it has.
- For AV1, every OBU has its size, and FORMAT holds the sequence header.

ERROR, a closed socket or an invalid packet end the source, not the file. Ready asks for a stream
again, up to four times in a row, and then closes the file and shows the reason.

## Tests

```sh
swift test --filter 'Recording|ScreenRecorder'
```

They encode in the media engine and check that it is the hardware, decode the files picture by
picture, and send the card's protocol through a socket pair: changes of size, lost pictures, ERROR,
a lost connection and garbage. These run only when asked:

| Variable | Test |
| --- | --- |
| `READY_RECORDING_SCREEN_TEST=1` | Captures a small window of the test, with sound and a resize |
| `READY_RECORDING_TAP_TEST=1` | Takes the sound of a child process. macOS asks for consent |
| `READY_RECORDING_SCANOUT=1` | Direct presentation, above. `small` only tries the test |
| `READY_RECORDING_COST=1`, `=screen` | The tables above. Use `-c release -Xswiftc -enable-testing` |

## Not verified

- The process tap with a game, Wine or a web page, and the question for its consent. No tap was
  created during development, because it would have asked the person at the Mac.
- A recording in the packaged app: menu, shortcut and Share button during a game, a game in its own
  window, and the message at the end.
- Picture against sound on a real display. *Measured* here: the sound is within 0.4 ms of its
  scheduled time. The picture was 1–35 ms from a time that a virtual display only approximates.
- 120 Hz displays, HDR displays, and direct presentation.
- The external card's part on a card: see what was checked in [External card](#external-card).

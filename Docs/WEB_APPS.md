# Browser and web apps

Open **Browser** from its Home tile, the Library menu or with ⌘L. Enter an
HTTP or HTTPS address, a host name (defaults to HTTPS), or a search
(DuckDuckGo). The start page is local. ⌘L selects the address, ⌘R reloads
and ⌘[ and ⌘] navigate history. Escape cancels address editing or returns to
Home.

The browser and saved web apps add the installed Safari major and minor
version to WebKit's desktop user agent. If the version is unavailable,
Ready uses 27.0 for the bundled macOS 27 WebKit. Icon requests use the same
desktop identity. Switching screens does not change it. This identity
does not add support for protected playback or any new codecs.

Press Control–Shift–Space in the browser or a web app to show Home.
Press it again on Home to resume the same tab. If Share is open, the
shortcut cancels that prompt without adding a site. Other dialogs keep
focus. During a game the first press returns to the game menu and the
next resumes the game. The controller Guide and Menu buttons follow the
same route while browsing.

On a loaded page choose **Share → Add to library** (⌘D), check the site,
edit the proposed title and confirm. The site appears on Home and can
launch in its own full-window view without the browser bar. Adding the same
address again offers to open the existing entry. A site need not publish a
PWA manifest. Ready stores a launch address and name, so connectivity and
offline behavior depend on the site.

The Home button leaves a tab running. Close it with the × button to
release it, then use the trash button and confirm to remove its tile.
Removal preserves the site's data. Switching Ready profiles closes all
tabs and selects that profile's catalogue.

## Keyboard arrows and controller

The arrow keys move the focus between links, buttons and fields in the
browser and in added sites. With no control left in
that direction the page scrolls by 40 points. A page that uses the arrows
itself keeps them, and so do the caret in a text field, a slider, a number
or date field and an open list. In a text field the focus leaves once the
caret cannot move further. A closed list never changes its value while the
focus passes over it.

| Controller | On the page | On the toolbar |
| --- | --- | --- |
| D-pad, left stick | Arrow keys, repeated while held | Left and right choose, down returns to the page |
| A | Enter, or Space on a checkbox, radio button or switch. On a text field, the [on-screen keyboard](CONTROLLERS.md#on-screen-keyboard) | Runs the command, edits the address |
| B | Closes an open list or a full-screen element, then goes back in history, then Home | Returns to the page |
| L1, R1 | Back, forward | Back, forward |
| L2, R2 | L2 opens the toolbar | R2 returns to the page |
| Guide, Menu | Home, or the game menu | The same |

Up at the top of the page also reaches the toolbar, only while the
controller is in use. L2 is for pages that use every arrow themselves.
Escape on the keyboard still returns to Home.

The on-screen keyboard types with the same trusted keys as a real one. Ready
only learns the kind of the focused text field (text, address, e-mail,
password, number) and its place in the page, from an isolated WebKit script. It never reads what the field contains.
A press on a control that then focuses a field, such as a search button, also
opens the keyboard. Fields with `inputmode=none` and read-only fields do not.

A blue ring marks the focused control while the arrows or Tab are in use,
also on sites that remove their outline. It is one constructed style sheet:
no element of the page changes. On an element cut off by its container the
ring is drawn inside. Pressing a mouse button hides it.

Both displays use Ready’s WebKit navigation script
([WebSpatialScript.swift](../Sources/ReadyLauncher/WebApps/WebSpatialScript.swift)),
in a content world the page cannot see. The distance follows
[CSS Spatial Navigation](https://www.w3.org/TR/css-nav-1/). The script
reports three facts to Ready: the focus is at an edge, it leaves a frame, or
the focused control answers Space. Controller presses arrive as key events
of the view, so the page sees a gesture of the user.

WebKit hides the caret of email and number fields. In those fields focus
leaves sideways after as many presses as the field has characters.

The private catalogue is `WebApps/library.json` in the active profile.
Ready rejects addresses containing credentials and strips common login
parameters, temporary signatures and token fragments from saved links.
Review the page before saving it. A site may put private information in
arbitrary parts of an address.

At installation Ready looks for the best icon the site publishes, without
cookies, credentials or a referring page and with a desktop Safari user
agent. It reads the head of the saved page and of its origin (at most
1.5 MB), the [Web App Manifest](https://www.w3.org/TR/appmanifest/#icons-member)
(256 KB), Apple touch icons, declared PNG and SVG icons, then
`/apple-touch-icon.png` and `/favicon.ico`. Sizes of 512 and 256 pixels
come first. Monochrome icons and Safari pinned-tab masks are skipped. At
most six pictures of up to 3 MB are downloaded, stopping at the first of at
least 256 pixels. Redirects are limited to four, never downgrade HTTPS and
never lead a public site to a loopback, private or link-local address.
ImageIO keeps the picture's own pixels, transparency and color profile.
Only pictures larger than 1024 pixels are reduced. A multi-resolution
favicon gives its largest frame, and SVG is drawn once at 512 points.

Each profile stores the picture as `WebApps/<id>.png` with a small
`<id>.icon.json` record (search version, size, last check). At profile
activation the cached picture appears at once. Sites saved by an earlier
version, and records older than 30 days (7 for pictures under 192 pixels),
are searched again one at a time in the background. A failed or worse
result keeps the current picture. Opaque square icons fill the rounded
tile. Transparent icons sit on a deep shade of their own color, or on a
light tile for dark glyphs. Below 64 pixels the tile shows the initial on
the icon's color instead of an enlarged favicon. Core Animation and Qt
reduce the pictures with mipmaps on Retina and external displays.
The display client receives the app ID, name, host and artwork. The live
address bar travels as pixels on a separate surface from page content.

## Profiles

The browser is the only web tile on a fresh profile. Sites appear when the
user saves them. All tabs in a profile share a persistent WebKit data store.
Profiles remain separate. This change leaves older site storage on disk.
Data from other engines is not imported. Some sites may require a new login.

## Media widget

The header shows one media session from the browser or
any saved site: the site's icon, the title, elapsed time and the controls the
player offers. Everything sits on the toolbar's center line, with the same
38-point targets as the other tools. There is no box, border or subtitle,
only white text and glyphs over the header's own shade. The title is
centered above the time line. The widget is as wide as the title needs, up to
420 points and to the room beside the tabs; longer titles end with an
ellipsis. It grows to the left, so neither the controls nor the tabs move
from one track to the next. Select the icon or
title to return to the page. Click the time line to seek when the content
allows it. When more than one session exists, the chevron opens a short list
of sources. The most recent start wins; a picked source stays selected until
another one starts playing. Playback continues at Home, under the overlay and
in other Ready pages. Closing a web app, a new document or a crashed page
removes its session. The widget disappears without leaving a gap when nothing
plays. Muted previews and sounds shorter than five seconds are not sessions.

A saved site uses its installed icon. For the browser,
Ready searches the playing site's icon once per session and host with the
limits described above, and keeps it in memory only. Until then, or without a
usable icon, a toolbar glyph stands in.

Detection does not need the site's cooperation. In every frame a small
page-world shim records Media Session action handlers and position state,
and follows `new Audio()` elements outside the document. An observer reads
`<audio>` and `<video>` elements and Media Session metadata. With
WebKit the observer runs in a separate
[content world](https://developer.apple.com/documentation/webkit/wkcontentworld),
the only one that can reach the `readyMedia` message handler. The two parts exchange
only DOM events on a random channel. Reports follow media and session
events; no timer polls the page, and a hidden page is never redrawn.
Renderers extrapolate the elapsed time and redraw the line once per visible
pixel, as a compositor layer on the Mac.

## Between a page and Home

Leaving a page keeps its last frame in memory while the app is open. Home
shows it, blurred with a Gaussian filter and shaded for white text, whenever
that app's tile is selected. Other tiles use their artwork or the library's
shader. On the Mac WebKit draws one snapshot before the view is detached,
with a 180 ms limit. On an external display Ready copies the frame already in
shared memory. The page stays detached: nothing captures or renders it at
Home. Closing the app, or changing profile, releases the picture.

The sharp frame softens into that backdrop while the row, the texts and the
header return from a blur. Resuming plays the opposite: they dissolve almost
in place before the page fades in over its own blurred copy. Reduce Motion
switches without any of these effects.

## Presentation and input

A tab owns one WKWebView. A display change keeps its document, JavaScript,
history, media handlers and website data store. Ready updates the viewport,
zoom and input geometry. Only the frame destination changes. There is no
navigation on a route change. Disconnecting a display and reconnecting at the
same resolution creates a fresh surface. Late callbacks belong to the old one.

- On the Mac the view uses the normal compositor. On an OpenPCI monitor,
  [Ready WebKit](../Engine/WebKit/README.md) records WebCore paint commands.
  ReadyWebRaster draws them on the external GPU. The display client
  samples the resulting Vulkan image. A command list that cannot be replayed
  falls back to a WebKit snapshot up to 4096 × 2560.
- Snapshot fallback publishes BGRA cells through private shared memory.
  A matching picture bypasses the extra Core Graphics draw pass. Other
  formats are converted on a worker.
- The [interface scale](INTERFACE_SCALE.md) sets page zoom inside the Mac
  window. The external viewport uses points with a separate pixel size.
- The client maps a fallback surface read-only. It takes a stable copy of the
  updated rectangles and updates one persistent Qt texture with QRhi.
  Each cell remembers its two latest change sequences. A client that
  misses two updates to the same cell refreshes that cell. Reconnecting
  clients can reconstruct the whole page from the current surface.
- Up to three external page updates can be in flight. Ready submits and
  publishes them in order and serializes snapshot fallback. Active pages
  follow the current monitor mode, including fractional refresh rates.
  An idle page backs off until input or a new image. Repeated images do
  not publish another update.
  Leaving the page or hiding the external menu cancels pending captures
  and releases the surface. WebKit controls its own media and background
  work. Hardware-only surfaces such as video or WebGL can be missing
  from [WebKit's software snapshots](https://github.com/WebKit/WebKit/blob/main/Source/WebKit/UIProcess/API/Cocoa/WKWebView.mm).
- The external library reports viewport size and normalized pointer events.
  AppKit directs input to the live view. Page form contents stay out of the
  display model.

On the external card, supported [WebGL draws](../Engine/WebKit/WebGL/README.md)
and [WebGPU passes](../Engine/WebKit/WebGPU/README.md) run through the
owner's Vulkan driver. The GPU process can also forward supported compressed
HTML video to [Vulkan Video](../Engine/WebKit/Video/README.md). For
[remote MP4 and HLS](../Engine/WebKit/Remote/README.md), Ready starts
with AVPlayer and switches eligible H.264 streams and a subset of HEVC
Main 10 MP4 files to WebKit's Media Source Extensions on the external display. The player can briefly rebuffer when
switching. The page and video element remain open. Protected media and
unsupported operations keep their native path. Audio uses AVFoundation
and AudioToolbox. Video routes, codec limits,
reproducible builds and the boundary between Vulkan presentation and
WebKit painting are described in [Ready WebKit](../Engine/WebKit/README.md).
Follow [OpenPCI device removal](OPENPCI.md) for hardware constraints.
A display switch does not make surprise PCI removal safe.

## Share only Ready

In a packaged build, a site calling `getDisplayMedia()` after a user gesture
opens Ready’s source chooser. The prompt shows the top origin and the
requesting frame’s origin if different. Choose a source, then confirm. The
site receives only the chosen video track. Audio is excluded even when the
site asks for it. No permission is remembered. The Mac desktop, other Mac
apps and arbitrary windows are never offered by this browser.

- **Ready screen** includes the library, overlays, games and web apps visible
  in Ready. On the Mac the producer filters by the launcher's own window ID.
  On the external monitor it uses the Ready GPU owner's video stream. The
  same private mirror goes black during a route change. If the source
  disappears it closes. It cannot fall back to a desktop capture.
- **A web app or browser tab** shares that tab through WebKit's tab mirror.
  Only loaded tabs in the same profile are eligible. Closing or navigating
  either participant ends the session.
- **Current game only** appears when exactly one separate game window can be
  matched to the active launch and macOS has already granted the needed
  window permission. Embedded games have no separate choice. The capture
  stays bound to the same process, window and launch generation.

Choose **Stop sharing** in the Ready menu, on the floating button or in the
menu bar, or press Control–Command–S. The browser also ends the grant on
profile change or if the page stops the track. The launcher limits capture
to one grant at a time. A website may label the resulting surface as a tab.
The chooser does not create a system-wide virtual display.

## Offline checks

Run `swift test --filter 'WebApp|WebMedia|BrowserTests|WebSpatial|ReadyWebVideo|WebBackdrop'`.
The local browser fixture changes the destination twice in each direction
and reads JavaScript state, unsent input and navigation history from the same
document. Capture tests cover delayed frames, fallback and padded rows.
Use the Qt tests under `Engine/Host/DisplayLibrary/tests` and
`Scripts/test_library_pixels.py` for the monitor renderer. The tests simulate
display changes and do not require physically unplugging a card.


## HDR on an external monitor

Ready can carry 10-bit VP9 Profile 2, AV1 Main and HEVC Main 10 through
the [video client](../Engine/WebKit/Video/README.md) when the selected
driver offers those profiles. A device can offer a subset. See the
[monitor settings and fallback rules](OPENPCI.md#hdr10-on-the-shared-library-monitor).
The library reports framebuffer depth and gamut to WebKit separately
from HDR. A 10-bit SDR output can expose P3 or BT.2020 without advertising
high dynamic range. Display changes preserve the document. Ordinary sRGB
content is converted into the output gamut. Dithering applies at the
final reduction to 8 or 10 bits. Protected playback
and streams with unsupported sample ordering use the native player.

A 4K60 source describes the incoming video. Actual sustained presentation
depends on the card, memory bandwidth, display mode and the page. A mode
listed by a monitor or a decoder does not establish a frame rate.

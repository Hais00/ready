# Interface size

Every layout constant of Ready is in **Ready points**. How large a point is
depends on the screen (its **density**) and on the user (the **factor**):

    pixels of the monitor per point = density × factor

[InterfaceScale](../Sources/ReadyLauncher/Interface/InterfaceScale.swift) holds
the rule. Nothing else decides a scale: a view that needs one asks it.

## Density

On the Mac a Ready point is a macOS point. macOS already chose how large that
is, and its backing scale draws it with one, two or more pixels.

A monitor on the external GPU has no such choice behind it. Ready derives it
from the mode in use and from the picture's size in the monitor's EDID.

| Screen | Rule | Examples |
| --- | --- | --- |
| Desk monitor | pixels per inch ÷ 110 | 27″ 4K 1.5 · 27″ 1440p 1 · 32″ 4K 1.25 · 24″ 1080p 1 · 15.6″ 4K 2.5 |
| Television: a picture at least 52 cm tall | lines ÷ 1080 | 55″ or 65″ 4K 2 · 65″ 8K 4 |
| No usable size | lines ÷ 1080, at most 2 | 4K 2 · 1440p 1.25 · 1080p 1 |

- 110 points per inch is the density of the Mac desktop displays that the
  layout was drawn for. A television is seen from the sofa, so its page is
  always 1080 points tall, however large the panel is.
- The result is rounded to a quarter, so that thin lines keep an even width,
  and is never below 1.
- Some televisions and adapters write zeros or the aspect ratio (16 × 9 cm) as
  their size. Those, diagonals under 10 or over 200 inches, and strips longer
  than 4:1 count as no size. Ready never invents one.
- The size comes from KMS (`mm_width`, `mm_height`), or from
  `VkDisplayPropertiesKHR` when Vulkan owns the display. The engine sends it
  with the modes as `"millimeters": [w, h]`.

## Factor

**Impostazioni → Interfaccia** offers Piccola (90 %), Media (automatic, 100 %)
and Grande (125 %). The detailed control in **Schermo → Dimensione interfaccia**
still offers Automatica (100 %), 80, 90, 110, 125, 150, 175 and 200 %. Both
controls share one factor. Opening the preset page preserves any custom or
legacy size until a preset is selected. The factor multiplies the
density of whichever screen shows Ready, so one choice means the same thing in
the window and on every monitor. It applies at once.

A page needs at least 760 × 480 points for the header, a dialog and Settings.
When the screen has less room than the choice asks for, Ready uses the largest
step of 5 % that fits, and the card says so. The choice itself is kept: a larger
window gets more of it. A factor of 1 or less is never changed.

To undo a size that is too large, the same menu always fits. **Finestra →
Dimensione interfaccia automatica** (⌥⌘0) is in the menu bar, which macOS draws
at its own size.

The factor is saved in `ready.interface.scale`, with the last monitor, so that
the first picture after a start has the right size.

### Sizes chosen before

Each monitor used to have its own size (75–200 %) in its output settings. The
first start with this rule keeps it exactly for that monitor and resolution, as
**Attuale**. The Mac's window and other monitors use their automatic size. Any choice in the
new menu replaces it, and so does an automatic size with the same value. Without
saved output settings a monitor starts at its automatic size.

## Theme

**Impostazioni → Interfaccia** also offers the eight setup colors. Changing
the color updates the existing preference in the active data root and the
live shader on both displays. The library, settings and account management
use the same band width, warp and 54% black shade. Opening an account keeps
the live shader surface and animation phase. Game artwork is unaffected.

Changing a preset eases the hue along the shorter arc for 360 ms, starting
from the currently displayed tint even on rapid selections. The drift clock
continues independently. Reduced motion applies the new tint immediately.
Settings save the selection on a serial queue and finish pending writes on exit.

## How it is drawn

**In the Mac's window** the canvas keeps its frame and gets bounds in Ready
points (`InterfaceRoot`). AppKit then converts every page, click, cursor and
tracking area, and draws text and paths again at the resulting density: no
bitmap is stretched. At 100 % the bounds are never touched, and the picture is
the same pixel for pixel. Layers made by hand take `pixelScale` as their
`contentsScale`. A web page gets the window's points and the factor as
`pageZoom` (see [web applications](WEB_APPS.md)).

**During setup** the center content uses up to 1000 × 600 Ready points.
Small pages rearrange the controls. The Mac uses the canvas's pixel scale
and the external display uses its own logical viewport and effective scale.
A change of density rebuilds the output texture and drawing surface. Only the
shared setup texture has the web transport's 4096 × 2560 pixel limit.
The library's focus line stays in points and moves in its native compositor
on both screens. The Gold preset's 0.7 controls the wordmark's share of
the available width independently of the display scale.

**Over a game** the game's view has no scale and never gets one. Dialogs and
covers go in an `InterfaceStage` above it, and the counters scale themselves.
The game's picture and its direct path do not change.

**On a monitor** Ready sends `interface-scale V` to the display library, also
while it is running. Qt lays the page out in `pixels ÷ V` points and rasterizes
text at V. The size of the window is rounded to whole points as Qt itself rounds
it, so web pages and the game behind the menu stay one pixel for one. Icons are
exported at up to four pixels per point.

**The row of covers** already grows with the page. A larger interface leaves
fewer points, which would cancel the growth, so its unit is measured as at
100 % and limited by the space above the title. `LibraryGeometry` and
`ReadyHome.qml` share this rule and a table in their tests.

The recorder captures the window's frame, which does not depend on the
interface size: a file has the same size at every factor.

## Limits

- A web page's picture is at most 4096 × 2560. Beyond that it is enlarged.
- At scale 2 a page on a 4K monitor has four times the pixels it had before.
  Only changed cells are copied, but a video or a scroll copies 33 MB a frame.
- The page behind the menu uses artwork of at most 1920 × 1080, as before.
- macOS draws the menu bar, file panels and permission dialogs at its own size.
- The app, the display library and its client must come from
  the same build: the web frame and the monitor's description changed.
- `READY_DISPLAY_LIBRARY_SCALE` (0.5–8) replaces the whole rule during
  development, on the monitor only.

## Tests

`InterfaceScaleTests.swift` covers the rule, the saved settings, and layout,
clicks, menus, dialogs, web pages and counters at several sizes. `tst_home.qml`
and `tst_webapps.qml` cover the monitor's page.
`Scripts/test_library_pixels.py --scale` compares both renderers at any scale,
and changes the scale of a running display library.

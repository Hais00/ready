# Controllers

Ready opens the physical controllers itself, processes every report with the
profile in use and publishes the result on a shared-memory bus. Windows games
read that bus through Wine and see only the virtual controller. Ready's own
pages are driven by the same service.

```
pad -> ReadyInput service (launcher, real-time thread) -> bus -> winebus / xinput -> game
                                  |                        \-> socket -> Linux x86-64 Wine -> game
                                  \-> presses and directions -> Ready's interface
```

| Part | Where |
| --- | --- |
| HID, stick processing, bus, simulator | `Sources/ReadyInput` |
| Owner, profiles, calibration wizard, navigation, pages | `Sources/ReadyLauncher/Controllers` |
| Press and repeat logic | `Sources/LauncherCore/Application/ControllerNavigator.swift` |

## What the user sees

**Impostazioni › Controller** shows the connected pads and, in tabs, a live
preview, every stick option for each side, triggers, button remap, vibration and
light, calibration, measured latency and profiles. The first rows of a tab are
the ones most people need; the others are folded. Changes apply at once and save
themselves.

**Opzioni del gioco › Controller** gives one Windows game its own profile, the
default one, or no controller at all. Native Mac games read their controllers
from macOS: Ready releases the pads while one runs.

LT and RT move between Ready's top-level settings. With a keyboard, use Page Up
and Page Down. Inside **Controller**, up and down choose a row, left and right
change it, Cross/A confirms, L1/R1 change the inner tab, and Circle/B closes the
current menu, then a page inside the category, then Settings; see
[leaving Settings](SOURCE_LAYOUT.md#settings). In a game every button belongs to the game;
only the PS/Xbox button reaches Ready and opens or closes the overlay. What is
still held when the overlay closes is hidden from the game until it is released.

In **Sfoglia**, Triangle/Y moves between the row of games and the alphabet below
it. There, left and right change the letter and A/Cross or B/Circle return.

### On-screen keyboard

A/Cross on a text field opens a keyboard over the lower part of the page, or
over the upper part when that hides less of the field. It works in Ready's
search, dialogs, options and messages, for the Wi-Fi password, for the code of
a Bluetooth device and for the address and the fields of web pages. The field
keeps the focus and shows the text as it is written. A number field has only
digits. An address or e-mail field has `/` and `:`, or `@`, next to the letters.

| Controller | Keyboard |
| --- | --- |
| D-pad, left stick | Choose a key, repeated while held |
| A/Cross | Press it |
| X/Square, Y/Triangle | Delete, space |
| L1, R1 | Move the caret |
| L2, R2 | Shift (twice for caps lock), symbols |
| Menu | Return: search, send, or the main button of the dialog |
| B/Circle | Close and return to the page |
| Guide | Close, then what it does elsewhere |

The keys show the button names of the pad in use. The letters follow the
interface language (QWERTY, AZERTY or QWERTZ) and one key opens the accented
letters. A key of a real keyboard or a click elsewhere closes it, and a click
on a key presses it. A game that owns the controller never sees it: it does
not type into a running game.

[OnScreenKeyboard.swift](../Sources/LauncherCore/Application/OnScreenKeyboard.swift)
has the layouts and the movement, `KeyboardHost.swift` finds the field and
gives it the text, and `KeyboardPicture.swift` describes the picture once for
both screens: `ReadyKeyboardView.swift` draws it on the Mac and
`ReadyKeyboard.qml` on the external monitor. On the Mac the glass is a pair of
`backgroundFilters` on a direct child of the canvas (in a nested view they find
nothing to blur). A macOS material would take a tint from the desktop picture,
which the external monitor does not have. **Reduce transparency** replaces the
glass with a solid sheet. Over a live game the external monitor darkens the
glass and does not blur the game, which is on a plane of its own.

### In the game overlay

The session page places the achievements below **Chiudi gioco** and the
**Controller** and **Prestazioni** cards beside them. On narrow windows the cards
follow the list. Use the profile popup to change the active pad immediately.
Ready saves it as the default for that controller family and removes the
current game's override for the family. Assignments for other games and
other controller families are kept. Choosing a profile for a game with
controllers disabled enables controller input again.

**Modifica** opens the controller editor on the active profile. It includes
remapping and stick calibration. Back returns to the session. While a
calibration is running the wizard owns the pad. Leaving it unfinished keeps
the previous calibration. Native Mac games still use the macOS input path.

AppKit and the Qt library use the same projected menu and actions. The
compact card subscribes to device and profile changes and does not run
a separate stick preview or a calibration timer.

### Access

The page says *In esclusiva* when the kernel lists Ready as the one exclusive client of
the pad. Every other program that has it open, the event system of macOS included, then
receives nothing until Ready lets go. The first program that asks gets it: a pad that
somebody else already seized is *Non accessibile*. *Accesso riservato richiesto* means
that macOS accepted the request but does not show who has the pad.

### Shared and exclusive access

*Accesso esclusivo ai controller* (`exclusiveAccess` in controllers.json) is off by
default. Off, Ready reads the raw HID reports together with macOS
(`kIOHIDOptionsTypeNone`), also during games: Apple's driver stays, the pad's audio works
(jack, microphone, speaker, HD haptics) and the pad reports at its own rate (a DualSense
on USB: 250 reports a second, each with a new sample, measured 18 December 2026).

On, DualSense (054C:0CE6), DualSense Edge (0DF2) and DualShock 4 (05C4, 09CC) on USB are
taken whole by Ready's root helper (`app.ready.sensors`, protocol 4): it captures the USB
device, asks for a 1 ms interval (bInterval 4 high-speed, 1 full-speed; never 1 on
high-speed, where the pad only repeats its 1 kHz samples) and hands the reports to
ReadyInput through the shared rings of `Sources/ReadyPadRing` with their mach time. The
pad's audio is off while Ready holds it. Feature reports (IMU calibration, firmware,
address) are control transfers through the helper, so calibration loads the same way.
Every other pad, and Sony pads over Bluetooth, are seized through HID as before, at their
own rate. A pad switches mode through `reopen()`: the game sees no disconnection and the
pad keeps its key (its address), so profiles and calibrations stay. When the helper is
missing, of another version or fails, the pad is seized through HID without the higher
rate and the page says why. On release the helper destroys its hold: the pad resets and
returns to macOS with its HID driver and audio.

The helper keeps IOUSBHost input allocations at the endpoint packet size.
Each in-flight output uses an allocation matching the exact HID report length.
Changing the length of a kernel-backed buffer throws an exception, including
when assigning the current length. Ready replaces older helpers during setup.

The helper must be allowed once in *Impostazioni di Sistema › Generali › Elementi di login*
before exclusive USB capture works.

A game in Wine sees only Ready's virtual pads in both modes: Wine ARM's IOHID bus opens
only the devices Ready lists (wheels, sticks it does not claim) and its SDL bus does not
start while Ready's bus is there; the Linux Wine has no SDL, udev or USB at all. One gap:
a Wine ARM device service started without `READY_INPUT_BUS` (none of Ready's launches do
that) falls back to Wine's own buses and would see the pads in shared mode.

The calibrator and the stages without memory of `ready_stick.c` (dead zones, curve,
snapping, backlash, radial gain) are DualSenseMapper's, bit for bit (the golden test). The
stages with memory are Ready's own since 19 December 2026, with the mapper's purpose and
constants read as speeds and time constants of its 250 Hz:

- They work in time. Every stick gets the time since the previous sample (the pad's own
  clock for Sony pads, else the arrival of the reports) and follows the path between two
  samples in steps of at most 0.5 ms, so the same movement gives the same output at 125,
  250, 1000 or 8000 Hz and with reports unevenly apart. Against 8 kHz, on a 0-1 scale:
  250 Hz and faster differ by 0.0003 on average with bidirectional tables, 0.0002 with
  smoothing, 0.00003 with the return correction; the largest differences (0.02 at 250 Hz,
  0.002 at 1 kHz) are in the report in which a flick stops, an instant a pad knows to one
  report interval.
- Nothing walks away. The mapper took a stick's tremor (the flicker of an 8 bit value,
  sensor noise) for movement and corrected each half of it with another gain, which moved
  the radius (0.82 for a stick held at 0.90). Here a stroke turns only when the stick comes
  back by more than its own tremor, measured as it goes (40 ms windows, at least 0.6 % of
  the travel), and every correction returns to the measured position when the stick rests:
  a held stick gives its position to 0.000001, a trembling one keeps its radius to 0.0002.
- No jump. The mapper's return correction switched on and off every other sample while a
  stick returned (it compared with the value it had already lowered). Here it comes and
  goes over 6 ms with the stick's speed, and a returning stick never goes back up.
- The wizard measures the same at any rate: the centre wants 160 ms of rest; the flick
  tables are distance over time in each bin, without the 6 ms after and the 8 ms before a
  turn, where a slow pad cuts the corner; a step wants 240 ms of flick each way
  (`FLICK_MIN_SAMPLES` 60). A bin measured one way only takes the overall difference.

Without any of those stages a sample costs about 30 ns and no time; with all of them on,
about 1.2 µs at 250 Hz (eight steps) and the same work per second at any rate. Profiles
and calibrations of the mapper are still imported and exported with the same fields;
with filters on, the output differs from the mapper's as described.

### GameController and the PS or Xbox button

macOS opens its own games interface on that button. For every pad Ready therefore sets
`preferredSystemGestureState` of the Home button to disabled, which macOS honours for the
app in front once the user allows it: the first press asks, and *Impostazioni di Sistema ›
Controller di gioco › Tasto Home* lists the answer. While Ready has the pad exclusively
macOS does not see the button at all, so the wish, and the question, only matter when the
pad is released, which in shared mode is always. macOS 27 also lets the user choose, per
pad, what Home does and which apps may keep it (*Tasto Home*); an app cannot change that
choice, and Apple does not promise the wish is honoured. Seen on macOS 27 with a DualSense over USB: exclusive, nothing opens;
shared with the wish, the question; shared without it, Games.

Nothing else of GameController is used, and it stays loaded only because the wish ends
with it. Its values are no base for calibration: macOS 27 applies a radial dead zone of
12.5 % to the sticks of a DualSense and reports only changes. It drives the interface
only for a pad the service lists as not readable. A wheel or a flight stick is not listed
and does not move the menus. When a pad leaves or is reopened, a held direction stops
repeating until it is pressed again.

In a native Mac game that Ready can draw over, PS or Xbox opens the overlay as Options does.

A pad takes the lowest free player slot. With a single pad in the first slot the
page shows no player number. A Nintendo pad uses the generic profiles with its own
button names; buttons keep their position, so the lower one is A for an Xbox game.

With *Restituisci i controller quando usi altre app* (on by default, shown only with
exclusive access) the pads return to macOS while another app is in front and no game is
open.

## Profiles and calibration

Everything is in `controllers.json` in Ready's data folder (mode 0600, replaced
atomically). A file that cannot be read is kept as `controllers.unreadable.json`.

| Key | Content |
| --- | --- |
| `profiles` | named settings, each for one family (`dualSense`, `dualShock4`, `xbox`, `generic`) |
| `defaults` | family → default profile |
| `games` | Ready profile and game → `disabled` or one profile per family |
| `calibrations` | physical controller → centre, 360-degree edge, flick tables |
| `releasesInBackground` | the switch above |

A calibration belongs to the pad and a tuning to the profile. Switching profile
or game never loses a calibration. A profile that came from a file can carry one;
a pad uses it only while it has none of its own. `remap` lists only the buttons
that differ: physical bit → bus bit, 255 for none.

### Files of the Windows mapper

*Importa* reads the profiles of DualSenseMapper (`calibration_v2.json` and the
files of its `Profiles` folder) with the same rules the mapper uses to decide
what counts as measured. *Esporta* writes the same format; a `Ready` object, which
the mapper ignores, holds what it has no field for. The mapper's `settings.json`
is not a profile and is refused. An import never turns raw mode on.

Three options differ from the mapper's own descriptions, and the page says what
they do: auto-expand records a wider range without changing a calibrated stick;
axial and square dead zones behave the same; the strength of the flick tables
takes effect at the next flick calibration. The `Wide` curve equals `Linear`. Old
`Square` and `Wide` values are kept but not offered.

### Calibration

Centre (optional): six recordings with both sticks at rest. Edge (required): 70 %
of 72 sectors on each stick. Flick (optional): 90 samples each way on each stick.
Cancelling restores everything as it was before the first step. Saving a flick
step also switches its tables on and the two manual corrections off in the
profile in use.

## Launch environment

Every process of an in-process engine session receives, when the engine can read it,

```
READY_INPUT_BUS=shm:/name     (or file:/path)
```

including prefix preparation, the resident host and the Steam session, because any
of them may start the prefix's device services. The Steam session is confined: its
sandbox allows reading and writing this one shared memory object, not creating or
removing it, and no other. A game whose controller is disabled reads neutral pads.

An engine can be older than the launcher, so `runtime.json` of the engine says what
its Wine does: `"controllerBus": 1` is the protocol version of the bus.
`Scripts/build_ready.py` writes it when every installed `winebus.so` has the bus
backend. Without it there is no variable and no sandbox rule, Ready gives the pads
back to macOS for the length of the game, and the game options say so.

*Libreria XInput* in the game options: *Automatica* lets Wine replace Microsoft's
library and load a mod's own, *Di Ready* ignores every library in the game folder.
The stored values are the old ones (`automatic`, `gameInput`, `forceBuiltin`);
`gameInput` now means automatic, because Microsoft's library needs a Windows
driver and would see no controller.

### Wine Linux x64

A game set to *Wine Linux x64 · EAC v1* runs in a Linux guest that can neither map the
bus nor sleep on it. Its pinned Wine is used as it is: its winebus connects to
`/run/obelisk/input.sock`, and [`ready_socket.c`](../Sources/ReadyInput/ready_socket.c)
serves that socket in the private folder of the session from before the first Wine
process until the end. Calibration, profiles, remap, player order and the overlay work
as in the other Wine. Only this socket gives that Wine controllers, so it never sees a
physical one.

The game sees the pad the profile chooses (*Come lo vede Windows*). Xbox 360 is a HID
gamepad with XInput. DualShock 4 (054c:09cc) and DualSense (054c:0ce6) come with their
own USB report descriptor, input reports, calibration and firmware feature reports and
no XInput, as on Windows, so games that support them show PlayStation buttons; Wine's
pad bus builds them (`bus_obelisk.c` in Engine/LinuxWine/patches/wine12-linux.patch, the
layouts of Ready's bus for macOS Wine). The wire carries buttons, sticks and triggers:
touch reads as no contact, motion as at rest, the battery as full on the cable, and from
the game only the motors come back, not the light bar, player lights or trigger effects.
A profile that changes kind unplugs the pad and plugs the new one a second later. A Wine
package built before 18 December 2026 still shows every pad as an Xbox 360 controller:
rebuild it (`Engine/LinuxWine/build_wine.py --wine12-preview`). The
*Libreria XInput* choice does not apply and is not shown.

That Wine loses every HID device of the session when a pad is unplugged soon after it
was plugged in. A pad that leaves is therefore at rest at once and unplugged after
three seconds; one that comes back or takes its place before that keeps the same
Windows device.

The path is longer than the bus: socket, winebus, hidclass, wineserver, xinput. From a
press to the rumble with which a program answers it, M4 with 10 cores, x86-64 probe:

| Wine | Idle p50 / p99 | 10 busy threads p50 / p99 |
| --- | --- | --- |
| Ready's, on the bus | 1.6 / 8 µs | 1.2 / 2 µs |
| Linux x86-64, on the socket | 0.4 / 0.9 ms | 0.6 / 13 ms |

The socket itself takes about 0.02 ms of that. XInput of that Wine knows only what
changed since the program started: a stick that is held perfectly still from before
reads as centred until it moves.

**Ready's XInput (since 18 December 2026).** The socket's sender also keeps the newest
state of each pad, in XInput's terms, in a page beside the socket
([ready_input_direct.h](../Sources/ReadyInput/include/ready_input_direct.h),
`/run/obelisk/pads` in the guest, which sees that folder read-only).
[Engine/LinuxWine/xinput](../Engine/LinuxWine/xinput/ready_xinput.c) is XInput for that
Wine: `XInputGetState` maps the page and reads it, with no socket, winebus, hidclass,
wineserver or thread in between. Rumble, the keystroke queue and everything without the
page go to Wine's own XInput (`xinputuap.dll`, the same source under another name), so a
game without the page gets what it got before (minus the guide button).

The libraries (xinput1_1 to 1_4 and 9_1_0) are built with the engine's Windows libraries
and marked as Wine builtins; the Linux Wine package carries them in place of Wine's own
(Scripts/build_ready.py). A title starts with load order `b` for those names, so they win
over a copy of Microsoft's in the game's folder (Rocket League ships one; before, it
went through Wine's winexinput.sys). `READY_LINUX_XINPUT=wine` leaves the order alone.

| Press -> game -> rumble, 1500 presses, M4 | Idle p50 / p99 | 10 busy threads p50 / p99 |
| --- | --- | --- |
| Wine's XInput | 0.34 / 0.42 ms | 0.57 / 25.6 ms |
| Ready's XInput (rumble still through Wine) | 0.17 / 0.30 ms | 0.13 / 18.5 ms |
| Ready's XInput, rumble also from the page (an earlier version, for the input part alone) | 0.065 / 0.073 ms | 0.064 / 0.65 ms |

The last row is the input half of the trip plus a page written back: the input alone is
about half of it. Rumble now returns through Wine's chain, which keeps its own tail.

Only an Xbox 360 pad is on the page: a DualShock 4 or DualSense has no XInput, and the
game reads it through HID (raw input or ReadFile), through Wine's chain.

Requests a game leaves behind (rumble, trigger effects) are cleared when a game
starts and when it ends.

## Testing without hardware

The Swift simulation suite and Wine controller service fixture start an
isolated input service. The real bus, socket, report processing and rumble
path run without claiming a physical controller or counting it as a
simulated pad. Normal app launches still discover devices through IOKit.

`READY_INPUT_SIMULATE=dualsense-usb,script=navigation` connects a simulated pad
when Ready starts; `ready_input_simulator.h` lists models and scripts. The page
marks it *Simulato* and claims nothing about exclusive access. Without the
variable nothing of the simulator runs.

```sh
swift test --filter Controller
READY_CONTROLLER_PREVIEW=/some/folder swift test --filter ControllerSimulationTests
```

The second form also writes a picture of every page. `Engine/Wine/tests/controllers/run.py`
and [`Engine/LinuxWine/test_controllers.py`](../Engine/LinuxWine/test_controllers.py) run a
Windows program in each Wine with scripted and simulated pads.

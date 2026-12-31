# Wine hosted driver prototype

This adapter is separate from Ready's native Mach-O game shim. Wine creates real
`WineWindow : NSPanel` objects and retains their HWND, event queues, input
responder chains and subclass storage. For the authenticated PE target,
WineWindow ordering is logical; those windows
are not ordered onto the desktop. The owned tests verify the single Ready host.
Helpers, dialogs and additional rendering windows need their own validation.

## Environment and binding

The trusted launcher supplies `READY_WINE_HOSTED=1`, `READY_WINE_HOSTED_PE` (the
absolute DOS path of the intended PE image), and `READY_WINE_HOSTED_BRIDGE` (an
absolute path to the separately verified native bridge). Existing
`READY_HOSTED_GAME_SERVICE`, `READY_HOSTED_GAME_NONCE` and
`READY_HOSTED_GAME_TRANSPORT=remote-layer` describe the authenticated Ready host.

The PE-side driver compares `GetModuleFileNameW(NULL)` / `GetFullPathNameW` with
the expected PE path before calling the Unix plugin. Inherited environment in
services/explorer is insufficient to initialize a bridge or claim the host.
The Unix adapter uses `dlopen(..., RTLD_NOW|RTLD_LOCAL)` then the sized/versioned
`ReadyWineHostedGetBridgeV1` table in `ready_wine_hosted.h`. No plugin constructor
may connect automatically. This avoids depending on `DYLD_INSERT_LIBRARIES`,
which the existing `ready-wine` wrapper may replace for the controller overlay.

The host's expected native executable is the projected
`runtime-overlay/lib/wine/x86_64-unix/wine` Mach-O. `proc_pidpath` audit of the
actual fixture proved this identity; `bin/wine` may re-execute the Unix loader.
Neither the shell wrapper nor the PE executable is the native peer identity.
The currently selected Wine 11.20 builds have `HAVE_WINE_PRELOADER` undefined.
Other Wine builds require an explicitly verified preloader binding. Native PID
and process birth identity must still be enforced by the Ready host; the PE gate
does not replace native executable, driver and bridge attestations.

## Ownership and initial scope

The patch recipe and LGPL driver interface belong to this worktree. Ready's GPL
native bridge, typed session admission and keeper environment integration are
separate integration work. The bridge borrows the existing exported CAContext
and original CAMetalLayer; it must not detach or replace the layer, acquire
replacement drawables, copy pixels, or post system-wide input.

Initial scope is one owned top-level PE renderer in the same process as its
HWND. Multiple rendering processes, additional visible native dialogs, relative
mouse clipping and IME require explicit validation; they are not established by
an owned Vulkan fixture. DXMT/D3DMetal enter through `macdrv_functions` rather
than Vulkan's swapchain factory and use the dedicated original-context hook described below. Renderer proof
remains separate for each provider.
The Apple runtime remains proprietary and outside the source adapter's license.

No installed runtime, user prefix, Microsoft binary or Valve asset is modified
or included by this prototype.

## Isolated build and runtime projection

`build_driver.py --source <Wine source> --build <matching warm build> --runtime
<original provider wine root> --output <new directory>` copies the affected
LGPL source/header files and builds four changed objects for upstream Wine (six when the input adapter is
enabled). WineCX has a separate matching configure step and compiles its whole
winemac driver, since its original warm build is no longer available. It runs `gmake` **only with
`-n`**, rewrites the output arguments, and links against read-only warm objects
and provider import archives. No original build object is overwritten. Its
resource compiler regenerates the default English menu strings; translated
gettext catalogs and the generated version resource are not included in this
prototype. The source branches are explicit: --dxmt retains Wine11.20 legacy DXMT ABI,
while --winecx uses exact WineCX11.19 source, config and provider archives. These
are x86_64 builds; no PE32 hosting or arbitrary Wine-version compatibility is
claimed. Old PE32 helper init parameters retain their original layout and are
explicitly denied hosting, instead of reading the PE64 extension from their stack.

`build_projection.py --runtime <original provider wine root> --driver <build
output> --output <new component directory>` creates a link-based runtime
projection. Exactly three unmodified native files are copied (about 591KB in
the tested provider): bin/wine, the Unix wine loader, and ntdll.so. Wine resolves
ntdll.so with realpath and searches its own dll_dir before WINEDLLPATH, so a
wrapper that merely prepends WINEDLLPATH cannot override the installed driver.
Every other provider entry remains linked to its original canonical source;
the two winemac links point to the separately built driver stage. The stage
contains exactly x86_64-unix/winemac.so and x86_64-windows/winemac.drv.

`runtime-overlay.json` lists every projected leaf and expanded directory's
contents as copied files with source+SHA256 or canonical symlink targets with
file SHA256. Directory symlinks remain inside the pinned original runtime.
The selector must independently validate that manifest, its complete inventory,
the original provider, and every staged artifact before enabling any engine.
The generated ready-wine-hosted wrapper reproduces the pinned dependency paths
and execs the Unix loader directly: it never waits for or kills wineserver.
The session keeper owns lifetime, including when a separate Steam host remains
connected to the same prefix.

`OwnedVulkanWindow.c` is an original PE64 Vulkan window and input fixture.
`build_fixture.py` builds it from public Vulkan/Windows headers and Wine import
archives. `run_fixture.py` accepts only a marked own prefix and uses the actual
Ready remote-host harness. It records driver dladdr and proc_pidpath audit,
PE/helper gate results, actual first-presentation results and file hashes.
No game, account, screen recording, user prefix or installed provider is used.

The adapter must not invoke Wine's OnMainThread from the Cocoa main thread:
that helper always enqueues and waits. Its own wrapper checks pthread_main_np
first. Deferred context export allows the renderer to configure its original
layer before the bridge validates pixel size and device identity. A rejected
bridge or selected context terminates the producer rather than leaving a
hidden game running against a stale Ready frame.

## Direct Metal view path and display eligibility

DXMT enters through the existing `macdrv_functions` table. The adapter retains
Wine's real WineMetalView, original backing CAMetalLayer and existing AppKit
CAContext. It observes `[layer context].contextId` on the Cocoa thread and
exports that context, without detaching/reparenting the layer or rebinding the
window. The real WindowServer object is created hidden (`defer:NO` only for the
admitted PE); a deferred-only NSWindow would have no context to export. The
original view delegate, superview and WineWindow remain intact. On WineCX this
also retains the original WineMetalLayer `CLIENT_SURFACE_PRESENTED` event path.

An own real Ready fullscreen frontend run has observed a positive presentation
from the original DXMT context. Generic host runs on another Space produced
zero presentedTime; those are display-ineligible results, not proof that the
surface strategy failed. An experimental second render-layer factory was
therefore discarded. A fixture count is a correctness signal, not an FPS
benchmark or a zero-overhead claim.

`ObserveWineVisibility.m` reads window metadata only, never pixels. The fixture
runner records main/helper on-screen window counts, the actual host visibility,
and whether Wine became the foreground process. A hidden/off-Space host cannot
pass display eligibility. Actual hardware input and controller routing still
require tests beyond direct protocol-event injection.

Use `--input-module-dir <directory>` to enable the separately maintained LGPL
input adapter and strict pure source transforms. Its exact files are copied
into the build receipt, and cocoa_app/mouse/window objects are compiled in
isolation. Omitting this flag produces a renderer-only experiment, not an
input-parity component. Do not infer
input parity from renderer success: raw deltas, modifier changes, focus release,
virtual cursor warp/clip and overlay restoration each need their own evidence.
The optional window-session cursor-image extension now carries bounded RGBA8
images, logical size and hotspot to Ready. Both the driver and bridge must
support it and the host must advertise the capability. The legacy renderer-only
pointer-policy ABI still does not carry shapes. See [game cursors](../../Docs/READY_GAME_CURSORS.md) for validation and limits. Apple evaluation runtime files remain outside this source recipe and
must not be represented or redistributed as open source.

## Managed helpers and focus authority

Renderer admission and managed-session quieting are different states. Only the
PE image selected by the launcher may initialize the bridge and export a
context. Managed descendants inherit a valid local service name, 64-hex nonce,
remote-layer transport and an explicit canonical prefix owned by the current
UID with no group/world write permission. This quiet scope is derived on the
Unix side, including for original PE32 helper drivers; it does not grant them a
bridge, renderer role or host handshake. A malformed requested scope exits78.

Managed WineWindow objects use logical ordering, and Cocoa activation paths
remain prohibited. With the separately verified input adapter, helper cursor
operations remain process-local and cannot warp/associate/hide the system
pointer. After bridge admission, only authenticated host focus messages may
restore producer focus; a background game's own SetForegroundWindow request
cannot override that decision. Native OS application switching stays owned by
Ready and macOS.

Normal Wine starts its anti-App-Nap activity while becoming a foreground app.
The hosted producer preserves that same `!enable_app_nap` policy independently,
without foreground activation or a global sleep setting. Helper processes do
not receive a renderer activity token.

The input module's owned PE V8 proof used a hidden host with explicitly
controlled focus eligibility. It verified Win32 RawInput fractional deltas,
modifier-only changes, held key/button release, overlay restore, menu absolute
motion, warp and clamp. It did not certify visible rendering or physical
hardware/controller input. Normal Windows ClipCursor reset is preserved;
the application reapplies clipping after focus gain as on Windows.

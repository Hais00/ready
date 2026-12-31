# Ready source layout

Ready uses Swift Package Manager. `Sources/ReadyLauncher` is the app target and `Sources/LauncherCore` contains the shared models and policies. Each target includes the Swift files in its subdirectories.

| Area | App sources |
| --- | --- |
| Startup and app lifecycle | [ReadyLauncher](../Sources/ReadyLauncher/) |
| Canvas, input and navigation, see [interface size](INTERFACE_SCALE.md) | [Interface](../Sources/ReadyLauncher/Interface/) |
| Game cards, artwork and details | [Library](../Sources/ReadyLauncher/Library/) |
| Picture behind Home: which one, and how it changes | [LibraryBackdrop](../Sources/ReadyLauncher/Interface/LibraryBackdrop.swift), [DisplayHeroFiles](../Sources/ReadyLauncher/Play/DisplayHeroFiles.swift) for the monitor |
| Installation, [choice of the library](GAME_STORAGE.md) and download queues | [Downloads](../Sources/ReadyLauncher/Downloads/) |
| Game launch, session and presentation | [Play](../Sources/ReadyLauncher/Play/) |
| What answers while a disk is busy, see [busy disk](BUSY_DISK.md) | [ReadyHeldCode](../Sources/ReadyHeldCode/ReadyHeldCode.c), [LaunchMemory](../Sources/ReadyLauncher/Play/LaunchMemory.swift), [DisplayFiles](../Sources/ReadyLauncher/Play/DisplayFiles.swift), [AnswerWatch](../Sources/ReadyLauncher/Interface/AnswerWatch.swift) |
| Recording of picture and sound, see [recording](RECORDING.md) | [Recording](../Sources/ReadyLauncher/Recording/) |
| Controllers: service owner, profiles, calibration, navigation, pages | [Controllers](../Sources/ReadyLauncher/Controllers/) |
| Runtime, storage and privacy settings | [Settings](../Sources/ReadyLauncher/Settings/) |
| Store accounts and services | [Stores](../Sources/ReadyLauncher/Stores/), [Steam](../Sources/ReadyLauncher/Stores/Steam/), [Social](../Sources/ReadyLauncher/Stores/Social/) |

[LauncherCore](../Sources/LauncherCore/) groups application paths and input policy, library storage, runtime selection, compatibility and store policies. [ReadyInput](../Sources/ReadyInput/) is the controller service and the bus Wine reads; see [controllers](CONTROLLERS.md). [ReadyHostedView](../Sources/ReadyHostedView/) hosts native game views. [Engine](../Engine/) contains the recipes of the in-process engine that runs Windows games and drives external GPUs; see its [kernel](../Engine/Kernel/README.md) and [Wine](../Engine/Wine/README.md) guides.

[Scripts](../Scripts/) contains the build tools; `Scripts/build_engine.py` builds the engine. The OpenPCI driver installation lives in `Sources/ReadyLauncher/OpenPCI*.swift`. [StoreBridge](../StoreBridge/) contains the store protocol and download processes.

Build snapshots record source paths. Generate a fresh snapshot after moving build inputs.

## Settings

The arrow in the header leaves Settings and nothing else. `SettingsOrigin.swift`
remembers the screen that Settings covers: a tab of the library, a Social
section, a web page, a game page or Downloads. The arrow puts it back from every
page, also from one inside a category, such as shared engines or Steam Cloud. If
that screen no longer exists, the library appears. B/Circle and Escape first
close an open menu, then a page inside the category, and then do the same as the
arrow. With the pointer, the open category in the sidebar leads back from a page
inside it. The arrow has no surface: for the pointer and the focus the line of
the header moves under it, as under a tab.

### Look of the controls

`ReadyControlStyle.swift` holds the colours, radii and drawing shared by the
controls of Settings, dialogs, popups, Social and downloads.
`ReadyProjectedPage.qml` draws the same values on the monitor, from what
`DisplayPageProjection.swift` exports.

- Surfaces are translucent with a thin light border. An action is a pill, fields
  and menus have a radius of 10 points, panels 20.
- The main action, the chosen entry and a switch that is on are white.
- The focus is a white ring of 2 points. It stands off a white pill.
- A state is said in words. Progress bars and dots are white or a fainter white.
- Red is `GameLaunchFailure`: an error, or a destructive action while it is
  pointed at or focused.
- Notes are white at 84 %, at least 4.5:1 over the brightest band of the shader.

The preview of the counters shows the colours of the game overlay, and the LED
row the colour that was chosen. The logos of the stores keep theirs.

`ControlStyleTests.swift` and `tst_projected_look.qml` check these rules on real
pages. `SettingsBackTests.swift` and `tst_settings.qml` check the arrow.

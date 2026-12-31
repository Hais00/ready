# Ready on a busy disk

Ready often runs from an external SSD that other programs use too: a download, a
copy, a build. This page says why the library stopped answering then, what Ready
does about it, and how to measure it again.

## The cause

When a game needs memory, macOS first drops the pages of the app's own files,
because it can read them again. The next command runs code that is no longer in
memory, and each page of 16 KB is a separate request to the disk. Measured on
2026-12-26 on a USB SSD, with 200 pages of `libReadyLauncherUI.dylib` that had
left memory:

| Disk | Per page (median) | 200 pages |
| --- | --- | --- |
| Idle | 0.58 ms | 96 ms |
| Four threads writing to it | 106 ms | 21.6 s |
| The same, pages held in memory | below 0.01 ms | 0.1 ms |

A command needs from some hundred pages up. The main thread waits for them, and
the main thread also serves the controller, the menu over the game and Play.

The same in the real `ReadyLibraryClient`, drawing off screen on the Mac's own GPU,
from the command to its picture. Before each round all of its files leave memory:

| Disk | First command | Menu over the game |
| --- | --- | --- |
| Idle | 95 to 177 ms | 12 to 16 ms |
| Busy | 18 to 56 s | up to 2.4 s |
| Busy, code held | 1 to 3 ms | 11 to 12 ms |

Starting a game has the same cause. A small program in the Linux Wine of the app,
from the command to its end, with the app's files out of memory:

| Disk | Time |
| --- | --- |
| Idle | 8.4 s |
| Busy | 182 s |
| Busy, 55 MB read ahead | 12.5 s of reading, then 8.9 s |

These runs had no external GPU and no game, and a disk busier than usual.

## What Ready does

- **The code of the interface stays in memory.**
  [ReadyHeldCode](../Sources/ReadyHeldCode/ReadyHeldCode.c) maps the programs a
  command goes through and the libraries they link, and locks those pages. The
  pages belong to the files, so the one mapping in Ready also serves the library on
  the monitor and the owner of the card. The same goes for the module that runs a Linux
  game, with the translator of its code (4 MB): a kind of instruction that had not come up
  for long stopped a match for 394 and for 689 ms (2026-12-27). The symbols and ICU's 30 MB of tables, of
  which the interface reads some 100 KB, are left out. The bundled WebKit and
  JavaScriptCore framework trees are demand-paged, as they were when supplied
  by macOS. This preserves the 128 MB budget for the launcher and games.
  `READY_HOLD_INTERFACE=0` turns it off.
- **It is held before it is loaded.** macOS refuses to hold a file that any process
  has loaded as code, even when none of it is in memory. `ReadyEngine` links nothing
  of the app, so it holds the interface first, then loads it, then starts the rest.
  Of `ReadyEngine` itself (0.4 MB) nothing can be held. The first version did this
  two seconds after the start and kept 4 MB of 66. `ReadyEngine --held-code-probe`
  holds everything, says so and ends; `build_ready.py` runs it on each app it signs
  and stops if anything is refused.
- **What a running game writes to is not on the disk.** The tables its processes share
  ([LinuxWine](../Engine/LinuxWine/README.md#what-the-processes-share-stays-in-memory)), the
  page with its picture times and the one with the controllers are files, but their pages are
  locked in memory.
- **Play answers before the disk does.** The checks of a launch (the installation,
  the runtime, the launcher's hash) run away from the main thread. The game's tile
  shows the launch at once, and it can be cancelled meanwhile.
- **A game's start is read ahead.**
  [LaunchMemory](../Sources/ReadyLauncher/Play/LaunchMemory.swift) notes which
  pages of the app, of the prefix's Windows folder and of the game's programs are
  in memory when the first picture appears. At the next Play it asks for all of
  them together, in large pieces. The notes are in `~/Library/Caches/Ready/launch`
  and can be deleted at any time.
- **The existing NVIDIA shader cache stays resident during play.** On Darwin Wine and Linux Wine
  [NVIDIAResidentCache](../Sources/ReadyLauncher/Play/NVIDIAResidentCache.swift)
  maps existing `.bin` and `.toc` files read-only in Ready's own GLCache directories
  for the game and profile. The launch worker locks up to 128 MiB across sessions
  in 2 MiB chunks. Missing files and refused locks are skipped. The mappings are
  released when the session ends. Set `READY_NVIDIA_CACHE_RESIDENT=0` to disable
  this. AMD always skips this step.
- **The library's files are written away from the main thread**, in order:
  a picture is on disk before the model that names it
  ([DisplayFiles](../Sources/ReadyLauncher/Play/DisplayFiles.swift)).
- **The interface sounds** are read once, at the start.

What stays slow: the first start of a game with each Wine, before there is a
note, and everything the game itself reads from a busy disk.

## In the log

| Line | Meaning |
| --- | --- |
| `READY_MEMORY held files= refused= mb= of= ms=` | The interface's code is held. `refused` must be 0: otherwise another Ready, or a part of the last one, was still running from the same app |
| `READY_MAIN late ms= pages= read_kb= written_kb=` | The main thread left a question unanswered for 150 ms or more. Many `pages` mean the disk, few mean work of its own |
| `READY_NVIDIA_CACHE files= bytes= skipped=` | Number of held GLCache files, page-rounded bytes and skipped candidates |
| `READY_LAUNCH checked game= ms=` | How long the checks of a launch took |
| `READY_LAUNCH ahead game= pieces= mb= ms=` | What was read ahead |
| `READY_LAUNCH noted game= start= pieces= mb= ms=` | A new note; the first three starts with each version of Ready write one |

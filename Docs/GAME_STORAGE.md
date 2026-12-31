# Game library storage

Press **Installa** on a game in Home, in Sfoglia or on its own page. Ready asks where it goes in that same place, on the Mac and on the external GPU's monitor: the title makes room for the libraries, and no window or folder panel opens.

- Each library shows its disk, the free space and a bar of the used space. The default one, marked **Predefinita**, comes first and has the focus, so a second press installs there. The size of the game appears as soon as the store answers, and that answer serves the installation too.
- A library without enough room, disconnected, read-only or changed is dimmed with the reason, and the focus skips it.
- **Nuova libreria su …** follows for each connected disk that has no library yet. Choosing it creates `Ready Games` at the top of that disk. While Ready has no library in the home folder, `~/Ready Games` is offered in the same way; nothing is created before the choice. Network volumes, disk images, Time Machine and system volumes, FAT disks, disks that cannot be written and those with less than 1 GB free are left out.
- A game with both a Windows and a macOS edition asks for the edition first.
- **Installa qui** installs in the focused library, and a click on a library installs there. The arrow in place of **···**, Escape or B on the controller go back without installing. The choice also ends by itself when another game is selected, a page opens, a game starts or the profile changes.

When the space runs out or the disk disappears after the choice, the libraries come back with the reason. Signing in to a store that asks for it resumes the installation in the library that was chosen.

Ready keeps the library registry, installed editions and download records in the user data directory outside the app. Each managed installation can retain its store launcher, working directory and arguments for catalog recovery. The registry does not hold account credentials or session launch tokens. An isolated `--data-root` uses its own `Ready Games` folder.

Disconnecting a drive marks affected games unavailable and preserves their launch paths, queue records and library membership. Reconnect the original disk at the same path to restore play automatically. Ready checks the volume UUID when available and the directory identity before launch. A different folder mounted at the same path cannot take its place. Files already installed in custom locations stay there.

Ready checks the store manifest, reserves space and starts the queued download. At completion it verifies the executable from the store's launch metadata and registers the selected edition, including its arguments and working directory. **Gioca** then starts that edition. A title whose store metadata lacks a verified launch entry remains listed in **Download** with its files available for repair.

Use **Impostazioni → Archiviazione** to add existing library folders or change the default. Windows games require the [Wine engine](RUNTIME.md). Steam games also need the compatible shared Steam components and a connected [store account](STORES.md).

Use **Libreria → Importa gioco…** for an existing game. Select an installed game and click **Gioca**. Configure a [Wine runtime](RUNTIME.md) for Windows titles and connect the [store account](STORES.md) when a title requires one.

## Launch parameters

Open a game's **Opzioni › Avvio** to add parameters to every start of the selected executable, for the active profile:

- **Argomenti**: added after the game's own arguments, separated by spaces. Group an argument containing spaces with `"…"` or `'…'`. A backslash is an ordinary character, as in Windows paths (`"Z:\Giochi\Un gioco\game.exe"`), except before a quote.
- **Variabili d'ambiente**: one `NAME=valore` per line. Variables Ready sets itself (`WINE…`, `READY_…`, `DYLD_…`, Steam's and the Vulkan driver's) are refused when saving.
- **Override DLL** (Windows versions): Wine's syntax, `name[,name]=mode` separated by `;`, with mode `n`, `b`, `n,b`, `b,n` or empty. They join Ready's `WINEDLLOVERRIDES` for the DLLs Ready does not decide; the Direct3D, DXGI, NVAPI and AMD libraries of the engine and anything Ready already sets stay Ready's.

Parameters belong to the executable's path within the game and profile: a store refreshing the library keeps them, and another edition of the game has its own. They are saved in the library with the game's other options. At each start the session's standard error notes `READY_LAUNCH user parameters` with the number of arguments, the variable names and the DLL overrides, never the values. A program like [VODKA](https://github.com/skuza-oss/vodka), which needs the game's path, imports as its own executable and takes the path from **Argomenti**.

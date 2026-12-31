# NVIDIA driver in Ready

Ready runs NVIDIA's own Linux driver. Part of it is proprietary. This page says what an app
contains, what NVIDIA's licence asks for and what is still open. It is not legal advice.

## Contents

Paths are below `Contents/Resources/Engine`. The version and the hashes are in
[source.json](../Engine/NVIDIA/source.json).

| Part | Where | Licence | State |
| --- | --- | --- | --- |
| Vulkan, CUDA, NVENC, NVDEC libraries | `linux/nvidia/lib` | NVIDIA | As published |
| GSP firmware | `linux/nvidia/firmware` | NVIDIA | As published |
| Application profiles | `linux/nvidia/share` | NVIDIA | As published |
| DLSS core for Wine | `windows/ngx` | NVIDIA | As published |
| Open kernel modules | `linux/nvidia/modules` | MIT, dual MIT/GPL-2.0 once linked | Built by Ready with two patches |
| `libdrm.so.2` | `linux/nvidia/lib` | MIT | Built by Ready, unmodified sources |
| `libdl`, `libpthread`, `librt` | `linux/nvidia/lib` | LGPL-2.1-or-later | Debian's files |

The repository has none of the NVIDIA binaries, only the address of the official package, its hash
and Ready's patches for the open modules.

## What the licence asks for

From the `LICENSE` of the driver package, section by section:

| Section | Request | In Ready |
| --- | --- | --- |
| 1.1 d (i) | Binary files are not modified | Checked by hash at every build |
| 1.1 d (ii) | Every recipient gets the licence | In `linux/nvidia` and `windows/ngx` |
| 1.1 d | The driver is "for use with operating system kernels" under an open source licence | Ready loads it with a Linux kernel (GPL-2.0), as a library inside macOS. **The licence does not name this case** |
| 2.1 | Only for NVIDIA GPUs | The driver is loaded only for a card with NVIDIA's vendor number |
| 2.2 | No reverse engineering, decompiling or disassembling | The translator decodes the machine code by program to find the registers it uses. A diagnostic uses addresses found by disassembly. **Open** |
| 2.3 | The binary is not modified and no derivative work is made of it | NVIDIA's files are not changed. **Ready runs changed copies of them: see the next section. Open** |
| 2.5 | A modified file carries a prominent notice of the change | The translated file names `ready-elf-aot` in its signature. It has no other notice. **Open** |
| 2.9 | The driver does not become subject to an open source licence | It keeps its own, and the notices say so |

### Changed copies of the libraries

NVIDIA's files stay as published, in the app and on the disk. What runs is a copy that Ready makes on
the user's Mac. There are two kinds:

| | In memory | Translated, on the disk |
| --- | --- | --- |
| Used by | Ready's own processes, Wine games, macOS games built for the old ABI that keeps `x18` | macOS games of today, whose renderer runs in the game's process. The standard route for them |
| What changes | The instructions that read `TPIDR_EL0`, where macOS keeps the number of the CPU, read `TPIDRRO_EL0` | The same, and every instruction that uses the register `x18`, which macOS clears at any interrupt: the value moves to another register or to the thread's own data. Two reads of `CTR_EL0` give a fixed value. Neighbouring instructions can move together with the changed ones. The library becomes a Mach-O file with an ad hoc signature |
| How much | From none to 10,986 instructions for each library, 11,649 in the eight that are also translated | 29,045 of about 27 million instructions: the same 11,649, and 17,396 for `x18`. 94.7 KiB of added code (620.85.02) |
| Made | Each time a library is loaded | Once for each driver, before the game starts, by [ready-elf-aot](../Engine/NativeGames/aot) |
| Kept | Until the process ends | In `Caches/DriverTranslation/10de` of Ready's data folder, about 190 MB. A new driver or a new translator replaces it |

Eight libraries are translated: the ICD, `eglcore`, `glvkspirv`, `gpucomp`, `rtcore`, `glsi`,
`rmapi-tegra` and `libdrm`, which is not NVIDIA's. CUDA, NVENC, NVDEC, the firmware and the kernel
modules are not. [The page on macOS games](NATIVE_GAMES.md#compatibilità-arm64) says how the translation works.

No app, update or repository contains a translated copy, and Ready never sends one. The folder is the
user's own (mode 0700) and is left out of Time Machine. It can be deleted at any time and is made
again. If the user moves Ready's data folder to another disk, it goes along.

Two more changes happen only in memory. With `READY_NV_HOOKS=1`, a diagnostic that is off by default,
the loader puts a jump at the start of nine functions of `eglcore`. The DLSS core is an x86-64 Windows
library: FEX translates it while it runs, as it does with every program of a Windows game.

**Whether the licence allows these copies is not clear.** The translated one goes further than the
one in memory: it is a changed binary that stays on the disk. Sections 2.2, 2.3 and 2.5 need a
lawyer's answer before a public release. RADV, the driver for AMD cards, is open source and has no such question.

### Proprietary kernel modules

NVIDIA also publishes kernel modules made from its own object files. `Engine/NVIDIA/build.py` can
build them for local comparison. The result links those files with Ready's patches, so it is not an
unmodified binary. **An app never contains them.** Ready uses the open modules, which support every
card that this driver's firmware is for.

## Check

`Scripts/build_engine.py` and `Scripts/build_ready.py` run it. An app with a changed NVIDIA file, an
unknown one, a proprietary module or a missing licence is not built. By hand:

```sh
python3 -B Engine/NVIDIA/distribution.py Ready.app/Contents/Resources/Engine
```

For a new driver version, update `shipped` in `source.json` with the hashes of the files in the
official package.

## Before a public release

- Decide whether the app carries NVIDIA's files at all. An app without them, which downloads the
  official package on the user's Mac after they accept NVIDIA's licence, would not redistribute them.
  It is not written yet. The open points above, the kernel of section 1.1 d and the changed copies, would still concern the use.
- Ready's code is GPL-3.0-only and loads proprietary libraries. The owners of the code can add a
  permission for that under section 7 of the GPL. The GPL code of others in the same process needs
  its own check.

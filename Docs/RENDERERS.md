# Renderers

What draws a Windows game depends on the GPU, on the Wine and on the game. The player sees one setting per game,
"Renderer", and normally leaves it on Automatic. The choice is
[EngineRenderer.swift](../Sources/LauncherCore/Runtime/EngineRenderer.swift).

| | Wine ARM64 (macOS) | Wine x86-64 (Linux) |
|---|---|---|
| External GPU | DXVK and vkd3d-proton on NVIDIA's or RADV's Vulkan driver | the same |
| Apple GPU, Direct3D 8, 9, 10 | DXVK on KosmicKrisp | DXVK on KosmicKrisp, or DXMT for 10 |
| Apple GPU, Direct3D 11 | D3DMetal, or DXVK on KosmicKrisp | DXVK on KosmicKrisp, or DXMT |
| Apple GPU, Direct3D 12 | D3DMetal, or vkd3d-proton on KosmicKrisp | vkd3d-proton on KosmicKrisp |
| Apple GPU, Vulkan | KosmicKrisp | KosmicKrisp |

- **External GPU**: always its own Vulkan driver. The other renderers draw on the Mac's GPU, so the setting is not shown
  and a saved choice is ignored.
- **Automatic** takes the first renderer that this app has and that serves the APIs named in the game's executable. When
  the game ends with an error before its first frame, that renderer is noted for this game and version, and the next
  start takes the following one. If all have failed, the first is tried again.
- **In the Linux Wine** the two renderers have a prefix each, so Ready never goes over to the other one by itself:
  Automatic stays with the renderer the game used last, and after a failure Ready only suggests the other one. The first
  start with the other renderer copies the user's folder. From then on settings, local saves and the link to a cloud save
  are separate.
- A **choice** of the player wins as long as this Wine and GPU have that renderer.
- Every renderer comes with the libraries for all APIs. A game that switches API while it runs, or whose launcher uses
  another one, still finds a driver.
- The per-game GPU settings (fans, clocks, limits) belong to the external GPU and do not depend on the renderer.

DXVK, vkd3d-proton and their patches are the same builds on both GPUs, see [Engine/Windows](../Engine/Windows).
KosmicKrisp has [its own guide](../Engine/KosmicKrisp/README.md). Wine's wined3d is not offered: it needs the Mac's
OpenGL, which Ready's window cannot host, and it covers less than DXVK. `READY_GRAPHICS_LIBRARIES=0` still selects it
for comparisons.

## Apple's D3DMetal

D3DMetal is not part of Ready. Ready's setup downloads it, about 30 MB, into
`~/Library/Application Support/Ready/D3DMetal`. There is nothing to import. The download starts with the first Continue
and runs behind the other steps. The page "Apple GPU" shows how far it is and has Apple's licence. The library waits for
the rest while it moves, for two minutes at most, and a slow download goes on behind it. A Mac that was set up before, or
had no network then, gets it at the next start of Ready. A launch never downloads: until the files are there, 64-bit
Direct3D 11 and 12 use DXVK and vkd3d-proton. Settings › Apple Toolkit installs and removes it too, and after a removal
Ready does not fetch it again by itself.

- Apple's site gives the toolkit only to signed-in developers, but its licence (2A(iii) and 2C) lets anyone pass on parts
  of `redist` unchanged, with the notices, free of charge and non-commercially. Other projects publish that folder on
  GitHub. [D3DMetalToolkit.swift](../Sources/ReadyLauncher/Settings/D3DMetalToolkit.swift) lists the archives, best
  first, each with its size and SHA-256.
- Who serves the files does not matter. Ready pins one SHA-256 over all files and links that it installs, computed from
  Apple's own disk image, and accepts nothing else. The same check runs before each launch. A damaged copy is
  not used, and the next start of Ready replaces it, as it does with a copy of another version.
- Of `redist/lib` Ready takes D3DMetal, `libd3dshared.dylib` and the ARM64 libraries that are links to it. As separate
  copies they would not share their state. CrossArchitecture, Apple's x86 translator in the same folders, stays out:
  Ready's Wine has its own.
- For a new version run `python3 Scripts/package_d3dmetal.py Game_Porting_Toolkit_VERSION.dmg` on Apple's image. It checks
  Apple's signature and licence text, prints the values to pin and writes an archive that can be published as a download
  of its own.
- The launcher gets the folder in `READY_D3DMETAL_DIR`. It copies the 64-bit DLLs into the prefix, where x86-64
  programs look for them, and lists them in `ready-d3dmetal.txt`. A start with another renderer puts back what was
  there. 32-bit programs and Direct3D 8 and 9 stay on DXVK.
- The variable counts only together with `READY_WINE_GPU=0`, no external GPU. Ready sets both; a start by hand must do
  the same.
- Game options › Graphics › DLSS with MetalFX (`READY_D3DMETAL_DLSS=1`) also installs Apple's `nvngx` and `nvapi64`,
  which answer a game's DLSS with MetalFX. It is off by default, because D3DMetal then calls itself an NVIDIA card.
- Not in D3DMetal 4.0 beta 4, by its own messages and Wine's Direct3D 11 tests: stream output, command lists inside
  command lists, `ID3DDeviceContextState`, and Direct3D 10.1. DXVK has them all.

The changes in Wine are [described there](../Engine/Wine/README.md#apples-d3dmetal).

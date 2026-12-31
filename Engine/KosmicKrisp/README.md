# Vulkan on the Apple GPU

KosmicKrisp is Mesa's Vulkan driver on Metal 4. Ready builds it from the Mesa release that also gives RADV
(`source.json`) and adds what Direct3D needs (`direct3d.patch`). It is the driver behind every title that draws on
the Mac's own GPU:

| Title | Libraries | |
|---|---|---|
| Direct3D 8, 9, 10, 11 | DXVK | the same builds an external GPU uses (`Engine/Windows`) |
| Direct3D 12 | vkd3d-proton | |
| Vulkan | none | |

An external GPU never sees it: the title's first process decides, see `apple_vulkan_environment()` in
`Engine/Host/ReadyWineLauncher.m`.

## Build

```sh
python3 Engine/KosmicKrisp/build.py --work DIR --output DIR
```

It needs macOS 26 or later on Apple silicon, Xcode with the Metal toolchain, and from Homebrew `llvm`,
`spirv-llvm-translator`, `spirv-tools`, `meson`, `ninja`, `bison` and `flex`. They are build tools: the driver links
only to macOS, and `build.py` refuses one that does not. The output is the driver, its manifest and
`mesa-license.rst`: Mesa's license page, the terms and the notices of the files in the driver.
`Scripts/build_engine.py` runs this as its `kosmickrisp` step.

## The patch

Metal has none of these. The driver gives them with compute passes or shader code:

- **Geometry shaders**, with instances, adjacency, strips, primitive restart and indirect draws.
- **Transform feedback** (Direct3D stream output): several streams, pause and resume, `DrawAuto`, and its queries.
- **Primitives generated and pipeline statistics** in passes that use the two above.
- **Point fill mode**, and fill modes behind a geometry shader.
- **Texel buffers at any offset**: Metal aligns them to more than Direct3D promises.
- **Render passes that do not bind what the pipeline declares**
  (`VK_EXT_dynamic_rendering_unused_attachments`). Metal wants the same color formats in both, so the pipeline is
  compiled again for such a pass, once.

Mesa leaves `VK_EXT_custom_border_color` and `VK_EXT_image_view_min_lod` off, because they cost a check on every
sample. Ready leaves them off too. `MESA_KK_EXPERIMENTAL=custom_border,image_view_min_lod` turns them on.

It has no sparse images. Direct3D 12 therefore reports no tiled resources, but still feature level 12_0
(`Engine/Windows/patches/vkd3d-apple-gpu-levels.patch`).

`direct3d.patch` is the `git diff` of a Mesa tree with the release committed as its base.

## Tests

`Engine/Windows/tests` has two programs, built with any mingw. Neither needs an external GPU.

- `renderer_probe.exe API [FRAMES] [hidden]` opens a window with `d3d8`, `d3d9`, `d3d10`, `d3d11` or `d3d12`, draws,
  presents, and reads the picture back. `vulkan` only names the device. Build it for 64 and 32 bits.
- `renderer_cases.exe [CASE...]` compares Direct3D 11 results exactly: geometry and tessellation shaders, stream
  output, queries, buffers.

```sh
READY_WINE_GPU=0 ReadyEngine.app/Contents/MacOS/ReadyEngine --wine renderer_cases.exe
```

`MESA_KK_DEBUG=msl` prints the Metal code of every shader.

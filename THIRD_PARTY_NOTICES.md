# Third-party notices

Copyright 2026 Ready contributors. Ready code defaults to GPL-3.0-only.
Source files with SPDX identifiers carry the terms stated in those identifiers.
Ready files marked `GPL-2.0-only OR GPL-3.0-only` are available under either version.

The Steam and Epic Games marks identify their respective services. The
vector paths come from [Simple Icons 14.15.0](https://github.com/simple-icons/simple-icons/tree/14.15.0/icons)
under [CC0 1.0](https://github.com/simple-icons/simple-icons/blob/14.15.0/LICENSE.md).
Ready uses a white fill and explicit drawing dimensions. The marks belong
to Valve Corporation and Epic Games, Inc. respectively.
Original SVG SHA-256 values are `5eef8f31106b81956ed908490bcf8c73abe476aa58bb9041acdf70b0d42ebcae`
for Steam and `a19b1eb5a46edc11a7dc7f1ce6fa1701ea4e4cf451feec88441c523f4b50cde3` for Epic Games.

The Xbox mark is Apple's SF Symbol `xbox.logo`, drawn by macOS and not part of Ready. It identifies the
Xbox account and belongs to Microsoft. Ready is not affiliated with Microsoft or Xbox.

The setup wordmark uses the unmodified Geist ExtraBold face from
[Geist v1.10.0](https://github.com/vercel/geist-font/releases/tag/v1.10.0),
copyright 2026 The Geist Project Authors, [SIL Open Font License 1.1](Resources/Fonts/Geist-OFL.txt).
The TTF and its license ship together in `Contents/Resources/Fonts`.
The TTF SHA-256 is `8927ab366c09a41a759dd2bddb641cee7642bc2a673897ee20b7445021617d0f`.
The packaged launcher uses [Metallic Paint](https://github.com/DavidHDev/react-bits/blob/283ef4333d9a0d4cf8a7a22a45529cd14f266692/src/content/Animations/MetallicPaint/MetallicPaint.jsx),
copyright 2026 David Haz, under the [MIT + Commons Clause terms](https://github.com/DavidHDev/react-bits/blob/283ef4333d9a0d4cf8a7a22a45529cd14f266692/LICENSE.md).
The source and license are verified by SHA-256 in `Scripts/build_setup_paint.py`.
At build time Ready uses the original text depth solver with the Geist face
and compiles the fragment to Metal with a native uniform layout. The
[Gold preset](https://github.com/DavidHDev/react-bits/blob/283ef4333d9a0d4cf8a7a22a45529cd14f266692/src/demo/Animations/MetallicPaintDemo.jsx)
uses Ready’s lettering and the selected tint. The full notice is bundled at
`Contents/Resources/SetupPaint/LICENSE.md`. These assets are for use in the
application. Do not redistribute the React Bits component separately.

Ready's Linux Wine test stubs use the API declarations and [native Vulkan uploads](Docs/VULKAN_UPLOADS.md) use the generated texel block size and extent tables in [Khronos Vulkan-Headers v1.4.366](https://github.com/KhronosGroup/Vulkan-Headers/tree/v1.4.366) (Copyright 2015–2026 The Khronos Group Inc., Apache-2.0 OR MIT). Ready uses the [MIT terms](LICENSES/third-party/vulkan/Vulkan-Headers-MIT.txt). The [archive lock](Engine/Vulkan/source.json) and [registry hash](Engine/LinuxWine/vulkan/generate.py) identify the source. Ready generates only the explicitly selected command signatures and implements the transport and native handlers locally.
The full texts are in `LICENSES/GPL-2.0-only.txt` and `LICENSE`.

The full LGPL 2.1 text for Wine-derived patches and their LGPL-2.1-or-later notices is retained in `LICENSES/LGPL-2.1.txt`. It is copied unchanged from the pinned Wine source. Each patch/source header controls its license; ready's GPL does not replace that permission.

The native Wine runtime is built from Wine 12.0-rc1, upstream revision `42c95e676ec8d00245af5839d39ba330dc6576d0`. The [Wine source manifest](Engine/Wine/source.json) records the upstream repository and ordered modifications, including [registration of ARM64EC JIT mappings](Engine/Wine/patches/0008-ready-fex-jit.patch) in Wine's virtual memory manager, the [Darwin write-watch scan](Engine/Wine/patches/0013-darwin-write-watch.patch) and [WoW64 Vulkan mappings](Engine/Wine/patches/0014-darwin-wow64-vulkan.patch) (LGPL-2.1-or-later).

The [Wine adapter snapshot patch](Engine/Wine/patches/0009-ready-use-adapter-snapshot.patch) for this same revision reuses the interface GUIDs from IP Helper when enumerating adapters and initializing Network List Manager. It retains Wine's LGPL-2.1-or-later terms and the original credits for both modules.

Ready builds a modified [DXVK v3.2.1](https://github.com/doitsujin/dxvk/tree/83247ae03db742faee609d31619a86dcdbfe0a3e) using the [Windows source manifest](Engine/Windows/source.json). The upstream [zlib/libpng license](https://github.com/doitsujin/dxvk/blob/83247ae03db742faee609d31619a86dcdbfe0a3e/LICENSE) and credits to Philip Rebohle, Joshua Ashton, Robin Kertels and Jeffrey Ellison accompany the libraries. Ready changes descriptor uploads and reuse, host allocation caching, shader cache writes and [dynamic input buffer uploads](Engine/Windows/DXVK.md). These changes retain DXVK's license.

Ready builds [FEX](https://github.com/FEX-Emu/FEX/tree/25dc8d3a8d27dd0fc3786365c4c7db8b8f33b281) at revision `25dc8d3a8d27dd0fc3786365c4c7db8b8f33b281` (MIT, copyright 2019 Ryan Houdek). The [FEX manifest](Engine/FEX/source.json) lists the downstream patches for hardware TSO, CPU naming and ARM64EC code-buffer writes. The [shared declarations](Engine/FEX/ReadyCodeBuffer.h) and [ARM64EC bridge](Engine/FEX/ReadyFexJitBridge.inc) are MIT-licensed. Ready's separate [native Unix library](Engine/FEX/ReadyFexJitHost.cpp) is GPL-3.0-only.

Ready builds [vkd3d-proton v3.2](https://github.com/HansKristian-Work/vkd3d-proton/tree/16ff748bd71a8662ac993fdf66f79370357608c4) from revision `16ff748bd71a8662ac993fdf66f79370357608c4`. Ready's [allocator patch](Engine/Windows/patches/prefer-private-local-heap.patch) prefers a bounded share of a second private video memory heap for GPU-only resources. The [cache patch](Engine/Windows/patches/adapter-shader-archives.patch) separates shader archives by Vulkan adapter. [UPLOAD staging](Engine/Windows/patches/upload-staging.patch) and [cached staging](Engine/Windows/patches/cached-upload-staging.patch) track CPU writes and copy selected ranges into private video memory. The [explicit copy patch](Engine/Windows/patches/explicit-upload-ranges.patch) enables cached staging in both Wine runtimes and limits write tracking to known source ranges when possible. The [sparse coverage patch](Engine/Windows/patches/sparse-upload-coverage.patch) records disjoint reads within a page so repeated texture rows can reuse cached data. The [range probe](Engine/Windows/tests/upload_ranges.cpp) includes the pinned tree's `tests/shaders/descriptors/headers/update_root_descriptors.h`. Its source is `tests/shaders/descriptors/update_root_descriptors.cs_5_0.cs_6_0.hlsl` in the same revision. These changes retain the upstream file notices and LGPL-2.1-or-later terms. The [manifest](Engine/Windows/source.json) pins the source and patch checksums. Rebuild with [the Windows library build script](Engine/Windows/build.py) and the pinned repository's recursive submodules.

GameNative, copyright its contributors, GPL-3.0: https://github.com/utkarshdalal/GameNative, revision `eaa715cf38fddfea6f8d1278c7dd89c0bb50e063`, is the architectural reference for store authentication, depots and launch coordination. The public source clone remains at `../GameNative`. Closed GameNative helpers are not included or reconstructed from binaries.

Ready builds KosmicKrisp, the Vulkan driver for the Apple GPU, from [Mesa 26.3.1](https://archive.mesa3d.org/mesa-26.3.1.tar.xz) with its [Direct3D patch](Engine/KosmicKrisp/direct3d.patch). It is mostly MIT, by LunarG, Google LLC and the Mesa contributors. The terms, the copyright lines and the other notices of the files in the driver ship as `Engine/apple/mesa-license.rst`, which the build [collects from them](Engine/RADV/mesa_license.py).

Apple Game Porting Toolkit resources, Apache-2.0: https://github.com/apple/game-porting-toolkit. Its macOS window/presentation guidance informed the Metal layer configuration. Apple's proprietary D3DMetal runtime has [a different license](LICENSES/third-party/apple/game-porting-toolkit/License.rtf) and is not part of Ready, which downloads it unchanged during its setup, see [Renderers](Docs/RENDERERS.md#apples-d3dmetal). Its [acknowledgements](LICENSES/third-party/apple/game-porting-toolkit/Acknowledgements.rtf) are Apple's.

The exact versions and hashes of the other upstream components are in `Engine/*/source.json`, `Engine/RADV/source.json`, `Engine/PyroWave/build.py` and the `Scripts/*.lock.json` files. `sources.lock.json` pins SteamKit; its other entries belong to earlier builds. `Docs/LICENSES.md` documents distribution boundaries. Downloading a dependency for development does not automatically authorize bundling it in a release.

`Engine/Backend/src/ready_linux_drm.h` contains MIT-licensed DRM UAPI declarations from the Linux 7.3.8 source pinned in `Engine/Kernel/source.json`. It keeps the upstream field order, widths, and ioctl encoding and uses fixed-width C types so Ready can call this Linux ABI from its Darwin host.

The optional [shared LKL lab](Scripts/test_shared_lkl.py) uses the same [locked kernel archives](Engine/Kernel/source.json), including the exact URLs and SHA-256 digests. The Linux 6.12 LKL platform initializer for VGEM is from [HuanchuanTech/lkl at c4d0895](https://github.com/HuanchuanTech/lkl/tree/c4d0895ead9badb52f7bbffe3d529c61c8fc9485/drivers/gpu/drm/vgem). VGEM fences, its private header, the GEM shmem helper and udmabuf come from [Linux 7.3.8](https://cdn.kernel.org/pub/linux/kernel/v7.x/linux-7.3.8.tar.xz). VGEM carries permissive notices from Red Hat, Chromium OS Authors and Intel. The two helpers carry GPL-2.0 terms. All notices stay in the extracted files. The lab drops the obsolete DRM driver date and selects the local software DMA operations on its two non-PCI devices. Use the script, the archives, Ready's kernel patches and the matching build profile as corresponding build materials. No upstream object files are shipped by the lab.

The [NVIDIA LKL diagnostic](Scripts/test_nvidia_lkl.py) consumes the MIT-licensed public Linux UAPI and RM definitions from [NVIDIA open-gpu-kernel-modules 620.85.02](https://github.com/NVIDIA/open-gpu-kernel-modules/tree/620.85.02), copyright NVIDIA Corporation and affiliates. The source archive and SHA-256 are pinned in [Engine/NVIDIA/source.json](Engine/NVIDIA/source.json). The additional headers stay in local build directories with their original notices intact. NVIDIA's external Linux driver is loaded from the prepared development runtime. Its code, hardware data and firmware are not redistributed by this test. The Linux library test uses an unmodified static build of [libdrm 2.4.134](https://dri.freedesktop.org/libdrm/libdrm-2.4.134.tar.xz) under its MIT notices, with the [RADV recipe](Engine/RADV/build-linux.sh) archive digest. The generated ELF exports a Ready-authored test entry only.

The optional software Vulkan controls build [Google SwiftShader at f004bd69](https://github.com/google/swiftshader/tree/f004bd69ef474cdfebe9a61ebffab4d1d906de93), copyright the SwiftShader Authors, Apache-2.0. The private development builds retain the upstream [license](https://github.com/google/swiftshader/blob/f004bd69ef474cdfebe9a61ebffab4d1d906de93/LICENSE.txt) and per-component notices in the checkout, including LLVM 10 under Apache-2.0 with LLVM exceptions. The [Darwin recipe](Scripts/build_cpu_icd.py) uses clean source. The [Linux ARM64 recipe](Scripts/build_linux_icd.py) reserves register x18 at compile time and trims the private linker export list for disabled display protocols. The driver sources remain unmodified. These test libraries stay outside the application. No SwiftShader binaries or third-party source files are added to Ready.

WineCX 11.19, dappermint/winecx, revision `9f3f6447844add700bc0dde650e4f398fd5f69ab`, provides an LGPL-2.1-or-later compatibility engine for optional local Apple evaluation. Per-file Wine/CodeWeavers notices remain with its separately provisioned source and runtime. No Apple framework or SDK implementation is included in these sources.


Steam catalog artwork, icons, logos, screenshots/backgrounds and descriptive
store content are Valve or the respective publishers’ content. Ready obtains
public metadata and offered CDN URLs at runtime; it does not bundle these assets
or game binaries in this source repository. Any local runtime artwork cache is
excluded from the source distribution. This content is not relicensed under
Ready’s GPL and is not represented as open source. See [Steam’s library asset
documentation](https://partner.steamgames.com/doc/store/assets/libraryassets)
and [Steam’s Subscriber Agreement](https://store.steampowered.com/subscriber_agreement/).
The catalog UI’s use of Steam metadata does not establish a right to redistribute
third-party assets or imply Valve/publisher endorsement.


The optional Windows Steam worker reuses Ready's own GPL-3.0-only Windows
implementation from branch `windows-csharp-vulkan`, revision `f75720b`. Its
external Microsoft .NET runtime is distributed by Microsoft under MIT and
bundled third-party notices; those runtime notices remain with the external
installation. No Microsoft runtime binary is included in this repository.
The exact six hash-pinned Valve client DLLs remain external proprietary inputs.
Neither an ABI map nor the worker's GPL grants redistribution rights to them.
The Wine prefix registry is configuration isolation; the macOS Seatbelt policy
is a separate security boundary and is not described as Windows AppContainer.

The PCI ID database (from the PCI ID Project, GPL-2.0-or-later or BSD-3-Clause) used to name external GPUs and its accompanying license are in `Resources/OpenPCI/`.

## Direct Display binaries

The Direct Display app deploys Qt 6.7.3 (used under GPL-3.0-only terms, `Docs/LICENSES.md`) and its
transitive libraries from Homebrew. `Scripts/bundle_third_party_notices.py` records each shipped
library with its version, declared license, exact upstream source archive and SHA-256 in
`Contents/Resources/ReadySupport/THIRD_PARTY_BINARIES.md`, and copies the license texts into
`Contents/Resources/LICENSES/third-party/`. `LICENSES/LGPL-3.0-only.txt` is the FSF text used for
Qt modules offered under LGPL-3.0.

NVIDIA's Linux driver 620.85.02 (user-space libraries, GSP firmware, application profiles and the
DLSS core for Wine) is proprietary software, copyright NVIDIA Corporation, and is not covered by
Ready's GPL. It ships unmodified, for use with NVIDIA GPUs only, under NVIDIA's licence, which is in
`Contents/Resources/Engine/linux/nvidia/LICENSE` and beside the DLSS files. NVIDIA does not sponsor
or endorse Ready. See [NVIDIA driver](Docs/NVIDIA_DRIVER.md). NVIDIA's open kernel modules (MIT, dual
MIT/GPL-2.0 once linked) ship with their notice in `linux/nvidia/modules/LICENSE`.

libdrm 2.4.134 (MIT), built by `Engine/NVIDIA/build-libdrm-linux.sh` from the pinned archive in
`Engine/NVIDIA/source.json`, ships beside NVIDIA's user-space driver with its license. nvidia-drm is
built from NVIDIA's 620.85.02 kernel module sources (MIT/GPL-2.0) with the recorded patches in
`Engine/NVIDIA/patches`. FEX (MIT) ships with its license in `LICENSES/third-party/fex/`.

## Optional ARM64 Linux diagnostic host

The [ARM64 host recipe](Engine/LinuxWine/build_arm64.py) stages
[MetalSharp-Wine's LKD](https://github.com/metalsharp/MetalSharp-Wine/tree/39293bbe308cb8cde174c5da47e5c6455b60d810)
under GPL-3.0-only with the per-file terms in its NOTICE. Ready modifies
the MIT-licensed fexdarwin ELF loader and the GPL-3.0-only LKD interfaces
for Linux AArch64. The original LKD, module and FEX notices accompany
the local build. The numeric ABI and signal layouts follow
[Linux v6.12 arm64 UAPI](https://github.com/torvalds/linux/tree/v6.12/arch/arm64/include/uapi/asm)
and [asm-generic](https://github.com/torvalds/linux/tree/v6.12/include/uapi/asm-generic).

[Dynarmic](https://github.com/lioncash/dynarmic/tree/a41c380246d3d9f9874f0f792d234dc0cc17c180)
is licensed under 0BSD. The [overlay](Engine/LinuxWine/patches/dynarmic-lkd.patch)
adds a counter register, handles missing guest instructions through exceptions
and implements 64-bit vector min/max operations. The recipe retains attribution
for bundled fmt, mcl, oaknut and robin-map under their MIT terms and for
[Boost 1.88.0](https://www.boost.org/releases/1.88.0/) under BSL-1.0.
The [source lock](Engine/LinuxWine/source.json) pins the inputs and overlays.
Retain the exact source trees, local patches, notices and build materials
when conveying this GPL-3.0-only host.

The [Debian ARM64 root](Engine/LinuxWine/arm64/debian.json) is built
locally from Bookworm packages. Each package retains its own copyright
file. Debian publishes the [corresponding sources](https://sources.debian.org/).
Before distribution retain all applicable notices, corresponding sources
and relinking materials for the exact packages in the lock.

The [video decoder tests](Engine/LinuxWine/tests/test_video_decode.py)
use the pinned Vulkan-Headers revision and MIT terms above. The software
ICD for these tests is a separate local input.

## Optional Linux Wine development profile

Ready's Vulkan readback bounds refer to the public [SPIR-V unified grammar](https://github.com/KhronosGroup/SPIRV-Headers/blob/04f10f650d514df88b76d25e83db360142c7b174/include/spirv/unified1/spirv.core.grammar.json) maintained by The Khronos Group (2014–2024, MIT). Only the interface values are used. The optional module includes no copy of that grammar.

The [Linux Wine source lock](Engine/LinuxWine/source.json) pins repositories, build tools, the base test image, Vulkan loader packages and archive checksums. The [prototype guide](Engine/LinuxWine/README.md) records the local modifications and reproduction steps.

- [Voile-LKD](https://github.com/Zagrios/voile-lkd/tree/624ffd0c4408c4718d76d899db7d699e57d6386d) by Zagrios and contributors, GPL-3.0 with per-file exceptions. Its notices cover HyperLinux portions under Apache-2.0, Linux UAPI under GPL-2.0 WITH Linux-syscall-note and MIT-licensed FEX. The host recipe keeps the top-level and LKD module notices, GPL text and FEX license. The pinned [FEX fork](https://github.com/Zagrios/FEX/tree/ea5cd565957966dd12e8404cd955861b459e332f) is separate from Ready's ARM64EC build. The diagnostic script adjusts guest address translation and runner entry, thunk and exit handling in temporary copies, retaining upstream file headers.
- The [4 KiB resident module](Engine/LinuxWine/build_resident.py) uses the same pinned LKD and FEX sources. [Ready's overlays](Engine/LinuxWine/patches/) adapt FEX page geometry, guest thunk addressing, buffer lifetime, signal handling, worker shutdown, child reaping, private temporary mounts, process-family lifetime and the runner entry point. The [lock](Engine/LinuxWine/source.json) records the digests. FEX and the modified MIT fexdarwin files retain MIT terms. The LKD overlay and linked module use GPL-3.0-only. The host NOTICE includes fmt, xxHash, unordered_dense, range-v3, Cephes, tiny-json and Berkeley SoftFloat attribution. Retain the full sources, overlays, bridge files, build scripts and notices when distributing this module.
- [Voile Wine](https://github.com/Zagrios/voile-wine/tree/d532071ce42d17229c8ec09b9d71616c98bac6d5), Wine authors and contributors, LGPL-2.1-or-later with individual file terms. The recipe retains LICENSE, COPYING.LIB and AUTHORS. Ready implements the published WSD v1 interface in its hosted view.
- [Wine Mono 10.4.1](https://github.com/wine-mono/wine-mono/releases/tag/wine-mono-10.4.1) and [11.3.0](https://github.com/wine-mono/wine-mono/releases/tag/wine-mono-11.3.0), Wine Mono contributors and component authors. Ready stages the unmodified shared archives for .NET Framework launchers in Wine Linux and Wine Darwin. The [upstream notice](LICENSES/third-party/wine-mono/COPYING) describes the Mono, WinForms, WPF, FNA and other components under their respective terms. The matching sources and archive digests are in the [Linux Wine lock](Engine/LinuxWine/source.json) and the [Wine add-on lock](Scripts/wine_addons.lock.json).
- [Wine Gecko 2.47.4](https://dl.winehq.org/wine/wine-gecko/2.47.4/), Mozilla and Wine Gecko contributors, [MPL 2.0](LICENSES/third-party/wine-gecko/MPL-2.0.txt) and the notices in the upstream artifacts. Ready uses the unmodified x86 and x86-64 packages. The [Wine add-on lock](Scripts/wine_addons.lock.json) records the digests and corresponding upstream source archive.
- The [Voile archive](https://github.com/Zagrios/Voile/releases/tag/v26.3.0-27) supplies a hash-checked subset for local Apple graphics tests. The lock lists the exact Voile, Neptune and DXMT sources and per-file digests before local signing. Keep Neptune's GPL-3.0 terms, the MIT notices for Mesa, virglrenderer and libepoxy components, and DXMT's LGPL-2.1-or-later text and credits, including Feifan He for CodeWeavers.
- The [resident Apple build](Engine/LinuxWine/build_apple.py) links the [pinned Neptune renderer](https://github.com/Zagrios/neptune/tree/8dbe6c045f819fbfcd9d374f0fb88f884095b346) and [libepoxy 1.5.10](https://download.gnome.org/sources/libepoxy/1.5/) into libReadyLinuxApple.dylib. The [overlay](Engine/LinuxWine/patches/neptune-apple.patch) integrates a host-owned listener with threaded workers, limits backend loading to DXMT D3D11 and avoids changing process configuration. Neptune modifications are GPL-3.0-only. MIT material includes Turing Software LLC, Red Hat Inc., Google LLC, Collabora Ltd, Mesa, Intel Corporation and the virglrenderer and libepoxy contributors. The generated apple-NOTICE contains upstream terms and credits. Ship the corresponding sources, local overlay, adapter, build instructions and notices alongside any permitted distribution.
- The x86-64 Schannel runtime uses Debian builds of GnuTLS, libidn2, p11-kit, libtasn1, libunistring, libffi and the Mozilla CA roots from ca-certificates. [Linux Wine source lock](Engine/LinuxWine/source.json) lists the versions, Debian pool locations and SHA-256 digests. The guest includes each selected package's `usr/share/doc/<package>/copyright`, including the separate library and Mozilla certificate terms. Retain the matching Debian source packages, patches and relinking materials for redistribution. [TLS staging recipe](Engine/LinuxWine/README.md#https-and-certificate-checks).
- Debian packages retain their own copyright files and source requirements. MoltenVK is a separately provided test input. No EAC module or game assets are included. Before distribution audit the actual rootfs and binaries, supply corresponding source, local modifications, build and relinking materials and full license texts for every included component.

The Linux profile also includes the [pinned Debian client libraries](Engine/LinuxWine/client-libraries.json).
These provide libatomic, libcurl, libdbus, libelf, libunwind, X11 client libraries
and their runtime dependencies. The inventory includes per-package copyright
files under usr/share/doc in the guest. The GCC runtime library shares the
gcc-14-base notice. Preserve each notice and supply the corresponding source
and applicable build and relinking materials for the exact versions shipped.
Debian publishes [source packages](https://sources.debian.org/) and
[archived releases](https://snapshot.debian.org/). The Linux client library
set includes components with LGPL, GPL with runtime exceptions, MIT, BSD and
other individual terms. No external launcher is bundled by this step.

## Store runtime in Ready 0.31

[Store runtime inputs](Scripts/store_runtime.lock.json) record exact archives, revisions and digests for CPython, python-build-standalone, the Python wheels and corresponding source archives, and NuGet dependencies. The release includes the runtime notices under `ReadySupport/StoreTools/licenses`, individual wheel license directories, the standard library license and the .NET license and third-party notices. The Microsoft .NET SDK is a build input only. Windows runtime archives retain their own notices.

- CPython 3.15.3 from Astral python-build-standalone 20261211, PSF and individual component licenses. Ready stages the interpreter, standard library and extension modules without pip, the test suite or Tk tooling.
- Legendary 0.20.43, heroic-gogdl 1.3.1 and Nile 1.2.0 retain GPL terms and individual notices. The [store lock](StoreBridge/dependencies.lock.json) includes the xdelta source. Nile receives a package discovery setting only. The downloadable corresponding source archive includes these inputs and the Python package sources.
- ReadyEpic ports Legendary 0.20.43 to C++20 under GPL-3.0-only. The framework resources carry the Legendary authors' attribution, GPL text and MIT license for the pinned nlohmann JSON 3.11.3 headers. macOS supplies libcurl, zlib and CoreFoundation. [Framework guide](Engine/ReadyEpic/README.md) · [Source lock](Engine/ReadyEpic/source.json) · [Notices](Engine/ReadyEpic/NOTICE)
- ReadyXbox ports the Xbox Live authorization, token storage and token manager of [Xodus](https://github.com/xodus-gaming/xodus) `75c6fe755b245cfdb31086697c0d188e855c969a` to C++20 under GPL-3.0-only. Its source is the [fork commit](Engine/ReadyXbox/source.json) that Ready pins. The framework resources carry the GPL text, the attribution to the Xodus contributors and the MIT license for the pinned nlohmann JSON 3.11.3 headers. macOS supplies libcurl, Security and CoreFoundation. [Framework guide](Engine/ReadyXbox/README.md) · [Ported files](https://github.com/Hais00/ready-xbox-auth/blob/ready/xbox-auth/PROVENANCE.md)
- [ReadySteam](Engine/ReadySteam/README.md) is a separate GPL-3.0-only C++20 framework and helper. Its [source lock](Engine/ReadySteam/source.json) pins archive digests and component licenses. [Protocol provenance](Engine/ReadySteam/Tools/proto/PROVENANCE.json) covers the SteamKit reference and SteamTracking schemas, with [attribution](Engine/ReadySteam/Tools/proto/LICENSE). The macOS build uses static OpenSSL and Abseil (Apache-2.0), Protobuf, IXWebSocket and Zstandard (BSD terms), utf8_range, curl and nlohmann/json (MIT), plus system zlib. Preserve each project's terms in `ReadySupport/LICENSES/ReadySteam`, the source archives, schemas and build recipes when distributing. Keep ReadySteam outside the LKL backend and the separate DepotDownloader process.
- The optional x64 Wine build uses the same [locked sources](Engine/ReadySteam/source.json), including zlib and the [Windows protobuf v29.3 portability change](Engine/ReadySteam/Tools/patches/protobuf-29.3-mingw.patch) under BSD-3-Clause. The dependency recipe copies the upstream license and patch with the Windows notices. [Rebuilding the worker](Docs/BUILD_READY_STACK.md#optional-native-steam-engine-on-apple-silicon) requires the LLVM-MinGW toolchain. Valve client libraries and game SDKs remain separate, externally licensed inputs.
- ReadySteamBridge uses SteamKit 3.5.1-Alpha.1 under LGPL-2.1-only with the recorded WebSocket close patch. DepotDownloader 3.4.0 is a separate GPL-2.0 program built for .NET 10 with private stdin and progress patches. Its separate SteamKit 3.2.0 source and the pinned downloader source are included. Rebuild and relink with the scripts, locks and patches in the source kit. Neither process incorporates a proprietary Valve SDK.
- NuGet runtime dependencies include protobuf-net under Apache-2.0, QRCoder under MIT, ZstdSharp.Port under MIT and System.IO.Hashing under MIT. The lock also records build-only references. Microsoft SDK metadata packages are excluded from the runtime.

## Optional interface sounds

Pebble, Crest and Lantern are audio exported from David Haz’s React Bits Sound Lab.
Ready’s build recipe fetches and verifies the source at commit
`283ef4333d9a0d4cf8a7a22a45529cd14f266692` and renders the presets with the
system WebKit engine. The back cue uses Pebble at −7 semitones.
The resulting app carries the upstream MIT + Commons Clause notice beside
those WAV files. The optional sounds are distributed with Ready as part of the
application under the upstream terms. The source checkout works without the pack.
[Pinned source and license](https://github.com/DavidHDev/react-bits/blob/283ef4333d9a0d4cf8a7a22a45529cd14f266692/LICENSE.md)
· [Ready build recipe](Scripts/build_interface_sounds.py)

## Color Bends

The build can use the user-supplied Metal export or the verified
[React Bits Color Bends source by David Haz](https://github.com/DavidHDev/react-bits/blob/283ef4333d9a0d4cf8a7a22a45529cd14f266692/src/content/Backgrounds/ColorBends/ColorBends.jsx).
The build packages the result inside Ready together with the upstream
MIT + Commons Clause license. The shader export and the Sound Lab source
are external build inputs. [Build options](Docs/BUILD_READY_STACK.md#color-bends-backdrop)

## WebKit for macOS

Ready builds the [WebKit project](https://github.com/WebKit/WebKit/tree/64a69a1abcbd6b3640ceb9e1444bbcf12e462cec)
at the revision in [source.json](Engine/WebKit/source.json). The
[macOS patch](Engine/WebKit/ready-macos.patch) covers WebCore display lists, frame export, video IPC
and native audio codec discovery. It also limits browser display capture to Ready sources. The changes follow the terms of their
respective upstream files. Preserve Apple and contributor notices, the
BSD-style licenses, LGPL terms for applicable WebCore and JavaScriptCore
files and the individual third-party licenses. The build stages notices under
`Contents/Resources/WebKit-Licenses`. Distribute applicable corresponding
source and relinking materials with a binary release. See the [build recipe](Engine/WebKit/README.md).

## Graphics clients of Ready WebKit

[ReadyWebGL](Engine/WebKit/WebGL/) uses the Khronos shader compiler and
SPIR-V validator. The [source lock](Engine/WebKit/WebGL/source.json)
records revisions, checksums and licensing. Keep the upstream
[glslang](Engine/WebKit/WebGL/glslang.txt), [SPIRV-Tools](Engine/WebKit/WebGL/spirv-tools.txt)
and [SPIRV-Headers](Engine/WebKit/WebGL/spirv-headers.txt) notices.

[ReadyWebGPU](Engine/WebKit/WebGPU/) uses wgpu, Naga, ash and pollster.
The [Cargo lockfile](Engine/WebKit/WebGPU/Cargo.lock) and
[dependency notices](Engine/WebKit/WebGPU/notices.txt) identify the exact
sources, checksums and license texts. These files and the build recipes
ship with ReadySupport. SwiftShader is used for testing only.

## Native Metal games

[ReadyNativeGPU](Engine/NativeGames/) links the Rust libraries
[metal2vulkan](https://github.com/steelbrain/metal2vulkan/tree/b708b83fd279bdd1074c0431905e0cb5a9361824),
metal2vulkan-air and metal2vulkan-runtime, version 0.2.0 by Anees Iqbal.
Ready elects GPLv3 under the GPL-2.0-or-later alternative. The upstream
[revision and license files](Engine/NativeGames/source.json), local patches
for parameter storage, borrowed display images, optional BC textures,
samplers, SIMD ballots, buffer extents, early transfers, adjacent loads,
descriptor placement, copy synchronization, SPIR-V address and sampler
lowering, optional shader vertex fetch, in-place GPU timestamp queries,
reuse and serialization of compute buffer descriptors, terminal transfer
barriers, sampled counters, optional transfer-queue timestamps and
opt-in Vulkan pipeline statistics with in-memory instruction classification,
bounded byte offsets, sampler expression reuse, uniform descriptor indexing,
delayed push-constant loads, descriptor version caching, vertex and index
binding reuse, shared address checks, optional pipeline timestamps,
attachment transition coalescing, rendering counters and optional storage
views for compute constants,
[Cargo lockfile](Engine/NativeGames/Cargo.lock)
and build recipe travel with ReadySupport. The build collects license
texts for the linked dependencies in Resources/ReadyNativeGPU-Licenses.txt.
Use the exact upstream source and patches when providing corresponding source.
The hardware test inputs are separate from Ready and are not linked to the renderer.

The [optional development benchmark](Tests/MetalBench/) fetches
[MetalBench](https://github.com/Alia-Traces/MetalBench/tree/c7143a06ca1d0772bc54498295797f4f4b0278b2)
by Alia (2020, MIT). Its original source, artwork, shaders and compiled
app remain outside the Ready bundle. The local development app includes
the original license. The separate CLI test pins its own Cargo lockfile.

## Remote video containers

The [Ready remote video build](Engine/WebKit/Remote/build.py) wraps
the CommonJS modules from [MP4Box.js](https://github.com/gpac/mp4box.js)
2.6.0 (BSD-3-Clause) and the light browser bundle of
[hls.js](https://github.com/video-dev/hls.js) 1.7.5 (Apache-2.0) in an
isolated script. It omits source map directives. The hls.js bundle includes
EventEmitter3, url-toolkit and the SVTA ID3 parser. The [archive lock](Engine/WebKit/Remote/source.json)
records exact sources and digests. Preserve [all license notices](Engine/WebKit/Remote/notices.txt)
with the generated script. The installer copies them to WebKit-Licenses/Remote.txt.

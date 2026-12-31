#!/bin/bash
# SPDX-License-Identifier: MIT
# Build libdrm 2.4.134 (core library only, MIT) as libdrm.so.2 on Linux AArch64 (Debian 13).
# NVIDIA's user-space driver loads libdrm.so.2 at run time to find the DRM device nvidia-drm
# created for the GPU; without it the Vulkan driver offers no DRM node and no dma-buf export.
# Same pinned source and checksum as Engine/RADV/build-linux.sh, built as a shared library.
# usage: build-libdrm-linux.sh OUTPUT_DIR [WORK_DIR]   (needs meson, ninja, gcc, curl, xz)
set -euo pipefail
out=$(realpath -m "$1"); mkdir -p "$out"
work=$(mktemp -d "${2:-/tmp}/ready-libdrm.XXXXXX"); trap 'rm -rf "$work"' EXIT; cd "$work"
curl -fsSLo libdrm.tar.xz https://dri.freedesktop.org/libdrm/libdrm-2.4.134.tar.xz
echo "ac5e74d157830eb8bee44c6a6bf3ad49774ef0dd2a72bdad74a8f20308b52a95  libdrm.tar.xz" | sha256sum -c --quiet -
mkdir libdrm; tar -xf libdrm.tar.xz -C libdrm --strip-components=1
meson setup build libdrm --prefix="$work/prefix" -Dbuildtype=release -Ddefault_library=shared -Damdgpu=disabled \
  -Dintel=disabled -Dradeon=disabled -Dnouveau=disabled -Dvmwgfx=disabled -Detnaviv=disabled -Dfreedreno=disabled \
  -Dvc4=disabled -Domap=disabled -Dexynos=disabled -Dtegra=disabled -Dcairo-tests=disabled -Dman-pages=disabled \
  -Dvalgrind=disabled -Dtests=false -Dudev=false
ninja -C build install
cp -L "$(ls "$work"/prefix/lib/*/libdrm.so.2)" "$out/libdrm.so.2"
cp libdrm/LICENSE "$out/libdrm-LICENSE" 2>/dev/null || head -24 libdrm/xf86drm.c > "$out/libdrm-LICENSE"
echo "libdrm: $out/libdrm.so.2"

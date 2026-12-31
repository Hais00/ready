#!/bin/bash
# SPDX-License-Identifier: MIT
# Build RADV (Mesa 26.3.1) and the static libdrm 2.4.134 it links, on Linux AArch64 (Debian 13).
# Also copies the glibc stub libraries the NVIDIA user-space driver names (see the end).
# Ready loads libvulkan_radeon.so with its own ELF loader inside the macOS process, on a kernel with
# 64 KiB pages: radv-vm-pad-cpu-page-size.patch sizes RADV's VM padding by the CPU page size.
# Then VA-API for the same cards (OUTPUT_DIR/va): libva 2.24.1 and Mesa's radeonsi VA driver, the way to
# the VCE encoder of Polaris and Vega that RADV does not drive, and to UVD/VCN decode and encode.
# radv-eop-fence-in-vram.patch adds RADV_PERFTEST=eopvram and radv-gfx9-nc-l2.patch RADV_PERFTEST=ncl2: Ready turns
# them on by card (Engine/Backend/src/ready_radv_vram.h). Applied in this order, on Mesa 26.3.1.
# usage: build-linux.sh OUTPUT_DIR PATCH...   (needs: Engine/RADV/packages.txt installed)
# Offline: put the source archives (same names as below: mesa.tar.xz, libdrm.tar.xz, libva.tar.gz) in
# READY_SOURCES (default: sources/ beside this script); what is not there is downloaded. Both are checked.
set -euo pipefail
here=$(dirname "$(realpath "$0")")
out=$(realpath -m "$1"); mkdir -p "$out"; shift
[ $# -gt 0 ] || { echo "usage: build-linux.sh OUTPUT_DIR PATCH..." >&2; exit 2; }
patches=(); for patch in "$@"; do patches+=("$(realpath "$patch")"); done
sources=${READY_SOURCES:-$here/sources}
work=$(mktemp -d); trap 'rm -rf "$work"' EXIT; cd "$work"
fetch() {
  if [ -f "$sources/$2" ]; then cp "$sources/$2" "$2"; else curl -fsSLo "$2" "$1"; fi
  echo "$3  $2" | sha256sum -c --quiet -
}
fetch https://archive.mesa3d.org/mesa-26.3.1.tar.xz mesa.tar.xz 4e4e438eac7b840a9383988cbb7c08dad8041da544b9319fc26d319fa7348961
fetch https://dri.freedesktop.org/libdrm/libdrm-2.4.134.tar.xz libdrm.tar.xz ac5e74d157830eb8bee44c6a6bf3ad49774ef0dd2a72bdad74a8f20308b52a95
mkdir mesa libdrm; tar -xf mesa.tar.xz -C mesa --strip-components=1; tar -xf libdrm.tar.xz -C libdrm --strip-components=1
meson setup libdrm-build libdrm --prefix="$work/libdrm-prefix" -Dbuildtype=release -Ddefault_library=static -Damdgpu=enabled \
  -Dintel=disabled -Dradeon=disabled -Dnouveau=disabled -Dvmwgfx=disabled -Detnaviv=disabled -Dfreedreno=disabled \
  -Dvc4=disabled -Domap=disabled -Dexynos=disabled -Dtegra=disabled -Dcairo-tests=disabled -Dman-pages=disabled \
  -Dvalgrind=disabled -Dtests=false -Dc_args=-fPIC
ninja -C libdrm-build install
# elfutils' tsearch wrappers: Debian ships them in libdw, not in the static libelf RADV links.
cat > eu_search.c <<'EOC'
#define _GNU_SOURCE
#include <search.h>
typedef struct { void *root; } search_tree_prefix;
typedef int (*cmp_fn)(const void *, const void *);
void *eu_tsearch(const void *key, search_tree_prefix *tree, cmp_fn compare) { return tsearch(key, &tree->root, compare); }
void *eu_tfind(const void *key, search_tree_prefix *tree, cmp_fn compare) { return tfind(key, &tree->root, compare); }
void *eu_tdelete(const void *key, search_tree_prefix *tree, cmp_fn compare) { return tdelete(key, &tree->root, compare); }
void eu_tdestroy(search_tree_prefix *tree, void (*free_node)(void *)) { tdestroy(tree->root, free_node); tree->root = 0; }
void eu_search_tree_init(search_tree_prefix *tree) { tree->root = 0; }
void eu_search_tree_fini(search_tree_prefix *tree, void (*free_node)(void *)) { tdestroy(tree->root, free_node); tree->root = 0; }
EOC
gcc -O2 -fPIC -c eu_search.c -o eu_search.o
for patch in "${patches[@]}"; do patch -d mesa -p1 < "$patch"; done
# Vulkan Video: the codecs RADV implements on UVD and VCN (decode) and VCN (encode). Mesa's default,
# all_free, leaves out H.264 and H.265; the card itself decodes and encodes, Mesa only drives it.
codecs=h264dec,h264enc,h265dec,h265enc,av1dec,av1enc,vp9dec
export PKG_CONFIG_PATH=$(ls -d "$work"/libdrm-prefix/lib/*/pkgconfig)
meson setup mesa-build mesa -Dbuildtype=release -Db_ndebug=true -Dprefer_static=true -Dplatforms= -Dvulkan-drivers=amd \
  -Dgallium-drivers= -Dglx=disabled -Degl=disabled -Dgbm=disabled -Dopengl=false -Dgles1=disabled -Dgles2=disabled \
  -Dllvm=disabled -Dvideo-codecs="$codecs" -Dzstd=disabled -Dexpat=disabled -Dxmlconfig=disabled -Dvalgrind=disabled \
  -Dlibunwind=disabled -Dlmsensors=disabled -Dbuild-tests=false -Dvulkan-layers= -Dtools= -Dandroid-libbacktrace=disabled \
  "-Dcpp_link_args=-static-libstdc++ -static-libgcc $work/eu_search.o" "-Dc_link_args=-static-libgcc $work/eu_search.o"
ninja -C mesa-build src/amd/vulkan/libvulkan_radeon.so
cp mesa-build/src/amd/vulkan/libvulkan_radeon.so "$out/"
# glibc's compatibility stubs (libdl, libpthread, librt are empty since glibc 2.34): NVIDIA's user-space
# driver still lists them as NEEDED, and Ready's ELF loader resolves the real symbols from macOS.
mkdir -p "$out/glibc-stubs"
for stub in libdl.so.2 libpthread.so.0 librt.so.1; do cp -L "/lib/aarch64-linux-gnu/$stub" "$out/glibc-stubs/"; done
echo "RADV: $out/libvulkan_radeon.so"

# --- VA-API: libva + Mesa's radeonsi VA driver (OUTPUT_DIR/va) ---------------------------------------
# Nothing above changes: RADV keeps its own libdrm build and build directory.
# libdrm again, for the VA driver: libdrm_amdgpu's private handle_table_remove() has the name of Mesa's
# util one (another signature). RADV never links Mesa's util handle table; the VA driver links both
# statically and the link fails on the duplicate. Renamed in libdrm only; nothing exports them.
drm_rename="-Dhandle_table_insert=drm_amdgpu_handle_table_insert -Dhandle_table_remove=drm_amdgpu_handle_table_remove"
drm_rename="$drm_rename -Dhandle_table_lookup=drm_amdgpu_handle_table_lookup -Dhandle_table_fini=drm_amdgpu_handle_table_fini"
meson setup libdrm-va-build libdrm --prefix="$work/libdrm-va-prefix" --libdir=lib -Dbuildtype=release \
  -Ddefault_library=static -Damdgpu=enabled -Dintel=disabled -Dradeon=disabled -Dnouveau=disabled -Dvmwgfx=disabled \
  -Detnaviv=disabled -Dfreedreno=disabled -Dvc4=disabled -Domap=disabled -Dexynos=disabled -Dtegra=disabled \
  -Dcairo-tests=disabled -Dman-pages=disabled -Dvalgrind=disabled -Dtests=false "-Dc_args=-fPIC $drm_rename"
ninja -C libdrm-va-build install
# Debian's libelf.a is built for executables: elf_error.o keeps libelf's error number in a thread-local
# variable reached with local-exec TLS, wrong in a shared library (lld refuses it; GNU ld links code that
# writes at a fixed offset from the thread pointer). Same functions and messages, rebuilt -fPIC.
mkdir -p libelf-pic/lib/pkgconfig libelf-pic/obj
cp /usr/lib/aarch64-linux-gnu/libelf.a libelf-pic/lib/
(cd libelf-pic/obj && ar x ../lib/libelf.a elf_error.o)
python3 -I "$here/libelf-error-pic.py" libelf-pic/obj/elf_error.o > libelf-pic/obj/elf_error.c
gcc -O2 -fPIC -c libelf-pic/obj/elf_error.c -o libelf-pic/obj/elf_error.o
ar r libelf-pic/lib/libelf.a libelf-pic/obj/elf_error.o
sed "s|^libdir=.*|libdir=$work/libelf-pic/lib|" /usr/lib/aarch64-linux-gnu/pkgconfig/libelf.pc > libelf-pic/lib/pkgconfig/libelf.pc
# libva 2.24.1, the version Mesa 26.3.1's wrap pins. Shared (the driver and clients use it by soname), DRM
# only; static libdrm kept out of libva-drm's dynamic symbols. Driver directory and libva.conf as on Debian.
fetch https://github.com/intel/libva/archive/refs/tags/2.24.1.tar.gz libva.tar.gz 0b4a3649ee8d683b9cce2ef094df4fb039d276c0cef7e49337c43d3b297b9f42
mkdir libva; tar -xf libva.tar.gz -C libva --strip-components=1
PKG_CONFIG_PATH="$work/libdrm-va-prefix/lib/pkgconfig" meson setup libva-build libva --prefix="$work/libva-prefix" \
  --libdir=lib --sysconfdir=/etc -Dbuildtype=release -Db_ndebug=true -Ddefault_library=shared -Ddisable_drm=false \
  -Dwith_x11=no -Dwith_glx=no -Dwith_wayland=no -Dwith_win32=no -Denable_docs=false \
  -Ddriverdir=/usr/lib/aarch64-linux-gnu/dri "-Dc_link_args=-static-libgcc -Wl,--exclude-libs,ALL"
ninja -C libva-build install
# Mesa: radeonsi and the VA frontend only, from the same (patched) tree. Without EGL and GLX Mesa has no
# DRI target, so the VA driver is the standalone libgallium_drv_video.so (libva names it radeonsi_drv_video.so).
va_pc="$work/libelf-pic/lib/pkgconfig:$work/libdrm-va-prefix/lib/pkgconfig:$work/libva-prefix/lib/pkgconfig"
PKG_CONFIG_PATH="$va_pc" meson setup mesa-va-build mesa -Dbuildtype=release -Db_ndebug=true -Dprefer_static=true \
  -Dplatforms= -Dvulkan-drivers= -Dgallium-drivers=radeonsi -Dgallium-va=enabled -Dgallium-mediafoundation=disabled \
  -Dgallium-rusticl=false -Dglx=disabled -Degl=disabled -Dgbm=disabled -Dopengl=false -Dgles1=disabled -Dgles2=disabled \
  -Dllvm=disabled -Dvideo-codecs="$codecs" -Dzstd=disabled -Dexpat=disabled -Dxmlconfig=disabled -Dvalgrind=disabled \
  -Dlibunwind=disabled -Dlmsensors=disabled -Dbuild-tests=false -Dvulkan-layers= -Dtools= -Dandroid-libbacktrace=disabled \
  -Dva-libs-path=/usr/lib/aarch64-linux-gnu/dri \
  "-Dcpp_link_args=-static-libstdc++ -static-libgcc $work/eu_search.o" "-Dc_link_args=-static-libgcc $work/eu_search.o"
ninja -C mesa-va-build src/gallium/targets/va/libgallium_drv_video.so
mkdir -p "$out/va"
cp -L libva-build/va/libva.so.2 libva-build/va/libva-drm.so.2 mesa-va-build/src/gallium/targets/va/libgallium_drv_video.so "$out/va/"
cp libva/COPYING "$out/va/libva-license.txt"
python3 "$here/mesa_license.py" mesa "$out/mesa-license.rst" mesa-build mesa-va-build
echo "VA: $out/va (libva.so.2, libva-drm.so.2, libgallium_drv_video.so = radeonsi_drv_video.so)"

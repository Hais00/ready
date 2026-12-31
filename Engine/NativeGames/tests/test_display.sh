#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-only
set -euo pipefail

if [[ $# != 3 || ! -d "$1/include/vulkan" || ! -f "$2" || "${2##*/}" != libvk_swiftshader.dylib ]]; then
    echo "Usage: $0 VULKAN_SDK /path/to/libvk_swiftshader.dylib SCRATCH_FOLDER" >&2
    exit 64
fi
root=$(cd "$(dirname "$0")/../../.." && pwd -P)
sdk=$(cd "$1" && pwd -P)
export READY_TEST_ICD="$(cd "$(dirname "$2")" && pwd -P)/libvk_swiftshader.dylib"
mkdir -p "$3"
work=$(mktemp -d "$(cd "$3" && pwd -P)/ready-display.XXXXXX")
cd "$root"
export TMPDIR="$work/" CLANG_MODULE_CACHE_PATH="$work/modules"
direct=Engine/Host/DirectVulkan
shared=Engine/Backend/SharedLKL
telemetry=Sources/ReadyTelemetry
native=Engine/NativeGames
common=(-O1 -arch arm64 -I"$sdk/include" -I"$direct" -I"$shared" -I"$telemetry/include" -I"$native")
for source in "$shared/Scanout.c" "$shared/Pages.c" "$telemetry/ReadyTelemetry.c"; do
    xcrun clang -std=gnu11 "${common[@]}" -c "$source" -o "$work/${source##*/}.o"
done
for name in ReadyPortPresent ReadyNativePresentLayers ReadyPresentPainter ReadyKmsSwapchain; do
    xcrun clang++ -std=c++17 "${common[@]}" -c "$direct/$name.cpp" -o "$work/$name.o"
done
xcrun clang++ -std=c++20 "${common[@]}" -Wno-deprecated -Wno-macro-redefined -Wl,-export_dynamic \
    "$work"/*.o "$native/ReadyNativeDisplay.cpp" "$native/tests/Display.cpp" -o "$work/display"
HOME="$work" CFFIXED_USER_HOME="$work" "$work/display"

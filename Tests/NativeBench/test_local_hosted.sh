#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# The in-process route of a hosted game, on this Mac's GPU. No card and no game:
#   test_local_hosted.sh SCRATCH ReadyNativeLocalDevelopment.dylib Ready.app
# The library comes from build.py --development. The bundle gives the Vulkan driver
# and the PyroWave encoder and decoder; it is only read. Every run builds in a new
# directory of SCRATCH and leaves it there with its logs.
set -eu
[ "$#" = 3 ] || { echo "usage: $0 scratch library Ready.app" >&2; exit 64; }
mkdir -p "$1"
out=$(cd "$1" && pwd -P)
library=$(cd "$(dirname "$2")" && pwd -P)/$(basename "$2")
app=$(cd "$3" && pwd -P)
cd "$(dirname "$0")/../.."
[ -f Sources/ReadyHostedView/ReadyHostedView.m ] || { echo "Run from a full checkout" >&2; exit 66; }
run=$(mktemp -d "$out/hosted.XXXXXX")
mkdir "$run/tmp" "$run/home" "$run/Frameworks" "$run/modules"
export CLANG_MODULE_CACHE_PATH="$run/modules"
compile() {
  xcrun clang -arch arm64 -fobjc-arc -fblocks -O2 -Wall -Wno-deprecated-declarations \
    -I Sources/ReadyHostedView/include -framework Cocoa -framework Metal -framework QuartzCore \
    -framework IOSurface -framework CoreGraphics "$@"
}
# The current ABI, as a game built today: macOS may clear x18 in it.
compile -mmacosx-version-min=15.5 -DLOCAL_GUEST Tests/NativeBench/LocalHosted.m -o "$run/LocalGuest"
compile -mmacosx-version-min=14.0 -DRHG_NATIVE_HOST_FIXTURE=1 Tests/NativeBench/LocalHosted.m \
  Sources/ReadyHostedView/ReadyHostedView.m -lbsm -o "$run/LocalHost"
compile -mmacosx-version-min=14.0 -std=gnu11 -dynamiclib -install_name @rpath/libReadyHostedGame.dylib \
  -framework MetalPerformanceShaders NativeEmbedding/ReadyHostedGameShim.m NativeEmbedding/ReadyNativeMetal.m \
  NativeEmbedding/ReadyNativeTransport.c NativeEmbedding/ReadyNativeShare.c NativeEmbedding/ReadyNativeTrack.c \
  -o "$run/libReadyHostedGame.dylib"
# The adapters of a Steam game, which are inserted ahead of Ready's library.
adapter() {
  xcrun clang -arch arm64 -mmacosx-version-min=14.0 -O2 -Wno-deprecated-declarations -dynamiclib \
    "Scripts/steam_native_$1.c" -o "$run/$2.dylib"
  codesign --force --sign - "$run/$2.dylib"
}
adapter state_fs libSteamFiles
adapter ipc_namespace libSteamIPC
adapter discovery_redirect libSteamDiscovery
mkdir -m 700 "$run/steam" "$run/steam-private"
codesign --force --sign - "$run/libReadyHostedGame.dylib"
codesign --force --sign - --options runtime --entitlements Tests/NativeHosted/Guest.entitlements "$run/LocalGuest"
cp "$library" "$run/ReadyNativeLocal.dylib"
codesign --verify --strict "$app/Contents/Frameworks/ReadyPyrowave.dylib"
cp "$app/Contents/Frameworks/ReadyPyrowave.dylib" "$run/Frameworks/"
echo "$run"
failed=0
for output in "" --pyrowave; do
  for ending in return exit thread play fork _exit kill abort; do
    log=$run/$ending$output.log
    # shellcheck disable=SC2086 # One word or none.
    if ! READY_TEST_APPLE_APP=$app "$run/LocalHost" "$run/ReadyNativeLocal.dylib" "$ending" $output 2> "$log"; then
      failed=1
      tail -20 "$log"
    fi
    # The endings that run exit handlers stop the card and say so.
    case $ending in return|exit|thread|play|fork)
      grep -q '^READY_NATIVE_ROUTE v=1 phase=closed ' "$log" || {
        echo "$ending: the renderer did not stop"; failed=1; } ;;
    esac
  done
done
# Each part of the injected library opens its own trace. Ready names the folder in the
# environment, which the game never sees: all of them have to look before it goes.
mkdir -m 700 "$run/trace"
READY_NATIVE_PROFILE_DIR=$run/trace READY_TEST_APPLE_APP=$app \
  "$run/LocalHost" "$run/ReadyNativeLocal.dylib" return --pyrowave 2> "$run/trace.log" || failed=1
for part in metal transport drawable renderer; do
  ls "$run/trace/$part"-*.rnp > /dev/null 2>&1 || { echo "trace: nothing from $part"; failed=1; }
done
rm -r "$run/trace"
exit $failed

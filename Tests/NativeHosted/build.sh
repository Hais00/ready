#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# Build only Ready's own synthetic guest, host and the arm64 game shim.
set -eu
[ "$#" = 1 ] && [ -n "$1" ] && [ "$1" != / ] || { echo "usage: $0 scratch-directory" >&2; exit 64; }
mkdir -p "$1"
out=$(cd "$1" && pwd -P)
cd "$(dirname "$0")/../.."
work=$(mktemp -d "$out/build.XXXXXX")
mkdir -p "$out/tmp" "$out/home" "$out/modules"
export TMPDIR="$out/tmp/" HOME="$out/home" CFFIXED_USER_HOME="$out/home" CLANG_MODULE_CACHE_PATH="$out/modules"
compile() {
  xcrun clang -arch arm64 -fobjc-arc -fblocks -O2 -mmacosx-version-min=14.0 -Wno-deprecated-declarations \
    -I Sources/ReadyHostedView/include -framework Cocoa -framework Metal -framework QuartzCore \
    -framework IOSurface -framework CoreGraphics "$@"
}
for name in Benchmark Scene; do
  xcrun metal -std=metal3.0 -O2 -c "Tests/NativeHosted/$name.metal" -o "$work/$name.air"
  xcrun metallib "$work/$name.air" -o "$work/$name.metallib"
  rm "$work/$name.air"
  mv -f "$work/$name.metallib" "$out/$name.metallib"
done
compile Tests/NativeHosted/Guest.m Tests/NativeHosted/BenchmarkGuest.m -o "$work/Guest"
compile -DRHG_NATIVE_HOST_FIXTURE=1 Tests/NativeHosted/Host.m Tests/NativeHosted/BenchmarkHost.m Sources/ReadyHostedView/ReadyHostedView.m -lbsm -o "$work/Host"
compile -dynamiclib -install_name @rpath/libReadyHostedGame.dylib -framework MetalPerformanceShaders \
  NativeEmbedding/ReadyHostedGameShim.m NativeEmbedding/ReadyNativeMetal.m NativeEmbedding/ReadyNativeTransport.c \
  NativeEmbedding/ReadyNativeShare.c NativeEmbedding/ReadyNativeTrack.c \
  -o "$work/libReadyHostedGame.dylib"
# The hardened fixture is our own fresh executable. No game path is accepted.
codesign --force --sign - --options runtime --entitlements Tests/NativeHosted/Guest.entitlements "$work/Guest"
for component in Guest Host libReadyHostedGame.dylib; do
  codesign --verify --strict "$work/$component"
  mv -f "$work/$component" "$out/$component"
done
if [ -n "${READY_TEST_PYROWAVE:-}" ]; then
  mkdir -p "$out/Frameworks"
  codesign --verify --strict "$READY_TEST_PYROWAVE"
  cp "$READY_TEST_PYROWAVE" "$out/Frameworks/ReadyPyrowave.dylib"
fi
rmdir "$work"
printf 'Built %s/Host\n' "$out"

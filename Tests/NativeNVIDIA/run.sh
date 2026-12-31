#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
set -eu
umask 077
[ "$#" = 1 ] && [ -n "$1" ] && [ "$1" != / ] || { echo "usage: $0 scratch-directory" >&2; exit 64; }
: "${READY_TEST_PYROWAVE:?set to the signed ReadyPyrowave.dylib from the local build}"
: "${READY_TEST_PYROWAVE_METAL:?set to the pinned PyroWave metal source directory}"
if ! xcrun nm -gjU "$READY_TEST_PYROWAVE" | grep -Fxq _ReadyPyrowaveDecoderDecodeToTexture; then
  echo "Build the current ReadyPyrowave.dylib with DecodeToTexture before running this test" >&2
  exit 65
fi
mkdir -p "$1"
out=$(mktemp -d "$(cd "$1" && pwd -P)/sim.XXXXXX")
cd "$(dirname "$0")/../.."
echo "NVIDIA SIMULATION ONLY (no hardware renderer), scratch $out"
export TMPDIR="$out/tmp/" HOME="$out/home" CFFIXED_USER_HOME="$out/home" CLANG_MODULE_CACHE_PATH="$out/modules"
mkdir -p "$out/tmp" "$out/home" "$out/modules" "$out/Contents/Helpers" "$out/Contents/MacOS"
Tests/NativeHosted/build.sh "$out"
metal=$READY_TEST_PYROWAVE_METAL
xcrun clang++ -std=c++17 -O1 -fobjc-arc -I"$metal" Tests/NativeNVIDIA/Packets.mm \
  "$metal/pyrowave_common.mm" "$metal/pyrowave_decoder.mm" "$metal/pyrowave_encoder.mm" \
  "$metal/pyrowave_bitstream.cpp" -framework Metal -framework QuartzCore -framework Foundation \
  -framework IOSurface -o "$out/Packets"
(cd "$out" && ./Packets)
# ReadyNativeGPUChannel checks these private executable paths. This test never
# starts an actual owner or GPU helper: either placeholder being run is an error.
for file in ReadyEngine ReadyNativeGPU; do
  printf '%s\n' '#!/bin/sh' 'exit 96' > "$out/Contents/MacOS/$file"
  chmod 700 "$out/Contents/MacOS/$file"
done
cp Tests/NativeNVIDIA/owner.py "$out/Contents/Helpers/ReadyGPUOwner"
chmod 700 "$out/Contents/Helpers/ReadyGPUOwner"
xcrun swiftc -module-cache-path "$out/modules" Sources/ReadyLauncher/Play/ReadyNativeGPUChannel.swift \
  Tests/NativeNVIDIA/main.swift -o "$out/Simulation"
(cd "$out" && ./Simulation)

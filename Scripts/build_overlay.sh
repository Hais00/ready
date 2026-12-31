#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
mkdir -p "$ROOT/Build"
SDK=$(xcrun --show-sdk-path)
STAGE=$(mktemp -d "$ROOT/Build/.ready-overlay-build.XXXXXX")
trap 'rm -rf "$STAGE"' EXIT
# Compile/sign new inodes. A game may still have the previously published dylib
# mapped; never truncate or codesign that live inode in place.
xcrun clang -fobjc-arc -fblocks -O2 -g -dynamiclib -arch arm64 -arch x86_64 \
  -isysroot "$SDK" -mmacosx-version-min=14.0 -Wno-unguarded-availability-new \
  -framework Foundation -framework AppKit -framework Metal -framework QuartzCore \
  -framework CoreText -framework GameController \
  -I "$ROOT/Sources/ReadyHostedView/include" -I "$ROOT/NativeEmbedding" \
  -install_name @rpath/libReadyOverlay.dylib \
  "$ROOT/Overlay/ReadyOverlay.m" -o "$STAGE/libReadyOverlay.dylib"
codesign --force --sign - "$STAGE/libReadyOverlay.dylib"
mv -f "$STAGE/libReadyOverlay.dylib" "$ROOT/Build/libReadyOverlay.dylib"
printf '%s\n' "Built universal Ready overlay in $ROOT/Build"

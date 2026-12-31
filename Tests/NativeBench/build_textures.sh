#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
set -eu
[ "$#" = 1 ] && [ -n "$1" ] && [ "$1" != / ] || { echo "usage: $0 scratch-directory" >&2; exit 64; }
mkdir -p "$1"
out=$(cd "$1" && pwd -P)
cd "$(dirname "$0")/../.."
work=$(mktemp -d "$out/textures.XXXXXX")
trap 'rm -rf "$work"' EXIT HUP INT TERM
export TMPDIR="$work/" CLANG_MODULE_CACHE_PATH="$out/modules"
xcrun clang -arch arm64 -fobjc-arc -fblocks -std=gnu11 -O2 -mmacosx-version-min=14.0 \
  -Wno-deprecated-declarations -I Sources/ReadyHostedView/include -I NativeEmbedding \
  -framework Foundation -framework Metal -framework QuartzCore \
  Tests/NativeBench/Textures.m NativeEmbedding/ReadyNativeMetal.m NativeEmbedding/ReadyNativeTransport.c \
  NativeEmbedding/ReadyNativeShare.c NativeEmbedding/ReadyNativeTrack.c \
  -o "$work/textures"
mv -f "$work/textures" "$out/textures"

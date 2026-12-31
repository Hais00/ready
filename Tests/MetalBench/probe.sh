#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
set -eu
umask 077
[ "$#" = 1 ] && [ -n "$1" ] && [ "$1" != / ] || { echo "usage: $0 scratch-directory" >&2; exit 64; }
mkdir -p "$1"
out=$(cd "$1" && pwd -P)
cd "$(dirname "$0")/../.."
case "$out/" in "$PWD/"*) echo "Use a scratch directory outside Ready" >&2; exit 64;; esac
work=$(mktemp -d "$out/build.XXXXXX")
trap 'rm -rf "$work"' EXIT HUP INT TERM
export TMPDIR="$work/" CLANG_MODULE_CACHE_PATH="$out/modules"
xcrun clang -arch arm64 -fobjc-arc -fblocks -std=gnu11 -O2 -mmacosx-version-min=14.0 \
  -Wno-deprecated-declarations -I Sources/ReadyHostedView/include -I NativeEmbedding \
  -framework Foundation -framework Metal -framework QuartzCore \
  Tests/MetalBench/Probe.m NativeEmbedding/ReadyNativeMetal.m NativeEmbedding/ReadyNativeTransport.c \
  NativeEmbedding/ReadyNativeShare.c NativeEmbedding/ReadyNativeTrack.c \
  -o "$work/Probe"
mv -f "$work/Probe" "$out/Probe"
printf 'Built %s/Probe\n' "$out"

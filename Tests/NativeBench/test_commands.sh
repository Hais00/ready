#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
set -eu
[ "$#" = 1 ] && [ -n "$1" ] && [ "$1" != / ] || { echo "usage: $0 scratch-directory" >&2; exit 64; }
mkdir -p "$1"
out=$(cd "$1" && pwd -P)
cd "$(dirname "$0")/../.."
work=$(mktemp -d "$out/recording.XXXXXX")
trap 'rm -rf "$work"' EXIT HUP INT TERM
export TMPDIR="$work/" CLANG_MODULE_CACHE_PATH="$out/modules"
# The recording transport accepts this marker instead of a real GPU library.
printf MTLB > "$work/default.metallib"
xcrun clang -arch arm64 -fobjc-arc -fblocks -std=gnu11 -O2 -mmacosx-version-min=14.0 \
  -Wno-deprecated-declarations -I Sources/ReadyHostedView/include -I NativeEmbedding \
  -framework Foundation -framework Metal -framework QuartzCore \
  Tests/NativeBench/CommandTests.m NativeEmbedding/ReadyNativeMetal.m -o "$work/record"
"$work/record"

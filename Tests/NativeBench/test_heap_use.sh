#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
set -eu
[ "$#" -ge 1 ] && [ "$#" -le 2 ] && [ -n "$1" ] && [ "$1" != / ] || {
    echo "usage: $0 scratch-directory [--compare-52|--compare-53]" >&2
    exit 64
}
[ "$#" -eq 1 ] || [ "$2" = "--compare-52" ] || [ "$2" = "--compare-53" ] || exit 64
mkdir -p "$1"
out=$(cd "$1" && pwd -P)
cd "$(dirname "$0")/../.."
work=$(mktemp -d "$out/heap-use.XXXXXX")
trap 'rm -rf "$work"' EXIT HUP INT TERM
export TMPDIR="$work/" CLANG_MODULE_CACHE_PATH="$out/modules"
unset READY_NATIVE_GPU_FD
compile() {
    xcrun clang -arch arm64 -fobjc-arc -fblocks -std=gnu11 -O2 -mmacosx-version-min=14.0 \
        -Werror -Wno-deprecated-declarations -I Sources/ReadyHostedView/include "$@"
}
compile -I NativeEmbedding -Dmain=recording_main -c Tests/NativeBench/CommandTests.m -o "$work/stub.o"
measure_heap_use() {
    compile -I "$2" -I NativeEmbedding ${3:-} -framework Foundation -framework Metal -framework QuartzCore \
        Tests/NativeBench/HeapUse.m "$work/stub.o" -o "$work/heap-use"
    "$work/heap-use" > "$work/$1.csv"
    mv -f "$work/$1.csv" "$out/$1.csv"
}
if [ "$#" -eq 2 ]; then
    case "$2" in
        --compare-52) rev=7a59941a641ab74181c7269ba5dc2e04be81fec3 ;;
        --compare-53) rev=c1b5e4acb07bda81bb9c965cc0561ddc0fa55ef7 ;;
    esac
    git show "$rev:NativeEmbedding/ReadyNativeMetal.m" > "$work/ReadyNativeMetal.m"
    measure_heap_use "heap-use-${2##*-}" "$work"
fi
measure_heap_use heap-use-current NativeEmbedding -DRNV_GROUP_TEST=1

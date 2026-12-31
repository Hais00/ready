#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# Translates random libraries and proves each with sites_llvm.cpp. What `translate` refuses is counted, not wrong.
#   sites_random.sh ready-elf-aot [FIRST LAST [FUNCTIONS]]
set -eu
here=$(cd "$(dirname "$0")" && pwd)
tool=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
first=${2:-1} last=${3:-300} functions=${4:-30}
export LLVM="${LLVM:-/opt/homebrew/opt/llvm}"
lld=${LLD:-/opt/homebrew/bin/ld.lld}
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
export OUT="$work"
: > "$work/none"
sh "$here/sites_llvm.sh" "$work/none" # builds it
"${RUSTC:-rustc}" --edition 2021 -O -A warnings "$here/sites_random.rs" -o "$work/sites_random"
cd "$work"
proven=0 refused=0 wrong=0
for seed in $(seq "$first" "$last"); do
    ./sites_random "$seed" "$functions" > x.s
    "$LLVM/bin/clang" --target=aarch64-linux-gnu -march=armv9-a+sve2 -c x.s -o x.o
    "$lld" -m aarch64elf -shared --hash-style=gnu --eh-frame-hdr -z max-page-size=65536 -z separate-loadable-segments \
        --unresolved-symbols=ignore-all x.o -o x.so
    rm -rf cache
    if manifest=$("$tool" prepare --cache cache "$work/x.so" 2> error.txt); then
        dylib=$(tail -1 "$manifest" | cut -f3)
        if ./sites_llvm x.so "$dylib" --random > proof.txt; then
            proven=$((proven + 1))
        else
            wrong=$((wrong + 1))
            echo "seed $seed: $(grep -m 3 WRONG proof.txt | tr '\n' ' ')"
        fi
    else
        refused=$((refused + 1))
        grep -q 'not proven\|in reach\|stand in' error.txt || { cat error.txt; exit 1; }
    fi
done
echo "libraries $first-$last of $functions functions: proven=$proven refused=$refused wrong=$wrong"
[ "$wrong" = 0 ]

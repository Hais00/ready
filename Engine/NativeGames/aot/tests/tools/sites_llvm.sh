#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# Builds sites_llvm.cpp and proves every library of a manifest with it. Needs an LLVM with headers.
#   sites_llvm.sh MANIFEST [--mutate N]
set -eu
here=$(cd "$(dirname "$0")" && pwd)
llvm=${LLVM:-/opt/homebrew/opt/llvm}
out=${OUT:-$(mktemp -d)}
[ -n "${OUT:-}" ] || trap 'rm -rf "$out"' EXIT
mkdir -p "$out"
[ "$out/sites_llvm" -nt "$here/sites_llvm.cpp" ] ||
    c++ -std=c++20 -O2 -fno-rtti -w -isystem "$("$llvm/bin/llvm-config" --includedir)" "$here/sites_llvm.cpp" -o "$out/sites_llvm" \
        -L "$("$llvm/bin/llvm-config" --libdir)" -lLLVM -Wl,-rpath,"$("$llvm/bin/llvm-config" --libdir)"
manifest=$1
shift
status=0
while IFS="$(printf '\t')" read -r digest elf dylib; do
    [ -n "${elf:-}" ] || continue
    "$out/sites_llvm" "$elf" "$dylib" "$@" || status=1
done < "$manifest"
exit $status

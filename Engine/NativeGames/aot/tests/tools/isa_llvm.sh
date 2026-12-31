#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# Builds and runs the comparison of isa.rs with LLVM's tables. Needs an LLVM with headers.
#   isa_llvm.sh files LINUX_DIRECTORY | isa_llvm.sh space
set -eu
here=$(cd "$(dirname "$0")" && pwd)
llvm=${LLVM:-/opt/homebrew/opt/llvm}
out=${OUT:-$(mktemp -d)}
[ -n "${OUT:-}" ] || trap 'rm -rf "$out"' EXIT
mkdir -p "$out"
c++ -std=c++20 -O2 -fno-rtti -w -isystem "$("$llvm/bin/llvm-config" --includedir)" \
    -c "$here/isa_llvm.cpp" -o "$out/isa_llvm.o"
"${RUSTC:-rustc}" --edition 2021 -O "$here/isa_llvm.rs" -o "$out/isa_llvm" \
    -C link-arg="$out/isa_llvm.o" -L "$("$llvm/bin/llvm-config" --libdir)" -l dylib=LLVM -l dylib=c++ \
    -C link-arg=-Wl,-rpath,"$("$llvm/bin/llvm-config" --libdir)"
"$out/isa_llvm" "$@"

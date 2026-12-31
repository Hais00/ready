#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# Offline tests of the Sony pad capture (no device is opened): the shared rings of
# ready_pad_ring.h (C) and the helper's pure logic (Swift: descriptors, VID/PID, interval,
# control requests, shared memory layout and output reader).
# Usage: Tests/ReadyPadCaptureTests/run.sh [build directory, default .build/pad-capture-tests]
set -eu
root=$(cd "$(dirname "$0")/../.." && pwd)
out=${1:-"$root/.build/pad-capture-tests"}
mkdir -p "$out"
sdk=$(xcrun --show-sdk-path)

xcrun clang -std=gnu11 -O2 -Wall -Wextra -Werror -pthread \
  -I "$root/Sources/ReadyPadRing/include" \
  "$root/Tests/ReadyPadCaptureTests/ring_test.c" -o "$out/ring_test"

cat > "$out/module.modulemap" <<EOF
module ReadyPadRing {
  header "$root/Sources/ReadyPadRing/include/ready_pad_ring.h"
  export *
}
EOF
xcrun swiftc -sdk "$sdk" -target arm64-apple-macos14.0 -swift-version 5 -warnings-as-errors \
  -Xcc -fmodule-map-file="$out/module.modulemap" -module-cache-path "$out/module-cache" \
  "$root/Sources/ReadySensorsHelper/PadPolicy.swift" \
  "$root/Sources/ReadySensorsHelper/PadShared.swift" \
  "$root/Tests/ReadyPadCaptureTests/main.swift" -o "$out/pad_policy_test"

status=0
"$out/ring_test" || status=1
"$out/pad_policy_test" || status=1
exit $status

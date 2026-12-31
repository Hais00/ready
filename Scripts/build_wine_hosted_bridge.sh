#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
mkdir -p "$ROOT/Build"
STAGE=$(mktemp -d "$ROOT/Build/.ready-wine-hosted-build.XXXXXX")
trap 'rm -rf "$STAGE"' EXIT HUP INT TERM
SDKROOT=$(xcrun --sdk macosx --show-sdk-path)
fingerprint() {
  for source in "$ROOT/NativeEmbedding/ReadyWineHostedBridge.m" \
      "$ROOT/NativeEmbedding/ReadyWineWindowSession.m" \
      "$ROOT/NativeEmbedding/ReadyOverlayBlurRenderer.inc" \
      "$ROOT/NativeEmbedding/ReadyWineOverlay.inc" \
      "$ROOT/NativeEmbedding/ReadyMetrics.inc" \
      "$ROOT/Recipes/WineHosting/ready_wine_hosted.h" \
      "$ROOT/Sources/ReadyHostedView/include/RHGWineProtocol.h" \
      "$ROOT/Sources/ReadyHostedView/include/ReadyCursorImage.h" \
      "$ROOT/Sources/ReadyHostedView/include/ReadyMetrics.h" \
      "$ROOT/Sources/ReadyHostedView/include/ReadyHostedGameProtocol.h" \
      "$ROOT/Sources/ReadyTelemetry/ReadyTelemetry.c" \
      "$ROOT/Sources/ReadyTelemetry/include/ReadyTelemetry.h" \
      "$ROOT/Sources/ReadyTelemetry/include/ReadyAVClock.h" \
      "$ROOT/Scripts/build_wine_hosted_bridge.sh"; do
    [ -f "$source" ] && [ ! -L "$source" ] || return 1
    /usr/bin/shasum -a 256 "$source"
  done
}
fingerprint > "$STAGE/inputs.before"
xcrun clang -isysroot "$SDKROOT" -fobjc-arc -fblocks -std=gnu11 -O2 -dynamiclib \
  -arch arm64 -arch x86_64 -mmacosx-version-min=14.0 \
  -framework Cocoa -framework Metal -framework MetalPerformanceShaders -framework QuartzCore -framework IOSurface \
  -I "$ROOT/Sources/ReadyHostedView/include" -I "$ROOT/Sources/ReadyTelemetry/include" \
  -install_name @rpath/libReadyWineHostedBridge.dylib \
  "$ROOT/NativeEmbedding/ReadyWineHostedBridge.m" "$ROOT/NativeEmbedding/ReadyWineWindowSession.m" \
  "$ROOT/Sources/ReadyTelemetry/ReadyTelemetry.c" -o "$STAGE/libReadyWineHostedBridge.dylib"
architectures=$(xcrun lipo -archs "$STAGE/libReadyWineHostedBridge.dylib")
case "$architectures" in
  "arm64 x86_64"|"x86_64 arm64") ;;
  *) echo "Wine hosted bridge requires exactly arm64 and x86_64" >&2; exit 65 ;;
esac
codesign --force --sign - "$STAGE/libReadyWineHostedBridge.dylib"
codesign --verify --strict "$STAGE/libReadyWineHostedBridge.dylib"
fingerprint > "$STAGE/inputs.after"
/usr/bin/cmp -s "$STAGE/inputs.before" "$STAGE/inputs.after" || { echo "Source changed during Wine bridge build" >&2; exit 65; }
mv -f "$STAGE/libReadyWineHostedBridge.dylib" "$ROOT/Build/libReadyWineHostedBridge.dylib"
printf '%s\n' "Built universal explicit-load Ready Wine hosted bridge"

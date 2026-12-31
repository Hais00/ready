#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
mkdir -p "$ROOT/Build"
STAGE=$(mktemp -d "$ROOT/Build/.ready-native-windows.XXXXXX")
trap 'rm -rf "$STAGE"' EXIT HUP INT TERM
fingerprint() {
  for source in "$ROOT/NativeEmbedding/ReadyNativeWindowBridge.m" "$ROOT/NativeEmbedding/ReadyOpenGLBackdrop.inc" "$ROOT/NativeEmbedding/ReadyMetrics.inc" "$ROOT/Scripts/build_native_windows.sh" \
      "$ROOT/Sources/ReadyHostedView/include/ReadyHostedGameProtocol.h" \
      "$ROOT/Sources/ReadyHostedView/include/RHGWineProtocol.h" \
      "$ROOT/Sources/ReadyHostedView/include/ReadyCursorImage.h" \
      "$ROOT/Sources/ReadyHostedView/include/RHGWineWindows.h" \
      "$ROOT/Sources/ReadyHostedView/include/RHGScrollEvent.h" \
      "$ROOT/Sources/ReadyHostedView/include/ReadyMetrics.h" \
      "$ROOT/Sources/ReadyHostedView/include/RHGOverlayTransition.h"; do
    [ -f "$source" ] && [ ! -L "$source" ] || return 1
    /usr/bin/shasum -a 256 "$source"
  done
}
fingerprint > "$STAGE/before"
xcrun clang -fobjc-arc -fblocks -std=gnu11 -O2 -dynamiclib \
  -arch arm64 -arch x86_64 -mmacosx-version-min=14.0 -Wno-deprecated-declarations \
  -framework Cocoa -framework Carbon -framework QuartzCore -framework OpenGL -framework CoreGraphics -framework Metal \
  -I "$ROOT/Sources/ReadyHostedView/include" -install_name @rpath/libReadyNativeWindows.dylib \
  "$ROOT/NativeEmbedding/ReadyNativeWindowBridge.m" -o "$STAGE/libReadyNativeWindows.dylib"
case "$(xcrun lipo -archs "$STAGE/libReadyNativeWindows.dylib")" in
  "arm64 x86_64"|"x86_64 arm64") ;;
  *) echo "Native window bridge must contain arm64 and x86_64" >&2; exit 65 ;;
esac
codesign --force --sign - "$STAGE/libReadyNativeWindows.dylib"
codesign --verify --strict "$STAGE/libReadyNativeWindows.dylib"
fingerprint > "$STAGE/after"
cmp -s "$STAGE/before" "$STAGE/after" || { echo "Native window inputs changed during build" >&2; exit 65; }
mv -f "$STAGE/libReadyNativeWindows.dylib" "$ROOT/Build/libReadyNativeWindows.dylib"

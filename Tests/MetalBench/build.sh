#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-only
# Only build and sign this fresh development copy. Never launch the app.
set -euo pipefail
umask 077
[[ $# == 1 && -n "$1" && "$1" != / ]] || { echo "usage: $0 scratch-directory" >&2; exit 64; }
mkdir -p "$1"
out=$(mktemp -d "$(cd "$1" && pwd -P)/scratch-metalbench.XXXXXX")
root=$(cd "$(dirname "$0")/../.." && pwd -P)
echo "Build directory: $out"
if command -v rustup >/dev/null && compiler=$(rustup which --toolchain stable rustc 2>/dev/null); then
  export PATH="$(dirname "$compiler"):$PATH"
fi
command -v spirv-val >/dev/null
mkdir -p "$out"/{tmp,home,cache,spirv}
export HOME="$out/home" CFFIXED_USER_HOME="$out/home" TMPDIR="$out/tmp/"
export CLANG_MODULE_CACHE_PATH="$out/cache" SWIFT_MODULE_CACHE_PATH="$out/cache"
export CARGO_HOME="$out/cargo" CARGO_TARGET_DIR="$out/target" GIT_TERMINAL_PROMPT=0

checkout() {
  local repo=$1 url=$2 revision=$3 tree=$4
  git init -q "$repo"
  git -C "$repo" fetch --no-tags --depth=1 "$url" "$revision"
  git -C "$repo" checkout --quiet --detach FETCH_HEAD
  [[ $(git -C "$repo" rev-parse HEAD) == "$revision" ]]
  [[ $(git -C "$repo" rev-parse 'HEAD^{tree}') == "$tree" ]]
  git -C "$repo" diff --exit-code HEAD
}

src="$out/MetalBench"
checkout "$src" https://github.com/Alia-Traces/MetalBench.git \
  c7143a06ca1d0772bc54498295797f4f4b0278b2 d0ed32272aa4764c68db0c9ec4f3d5c3e289b662
entitlements="$root/Tests/NativeHosted/Guest.entitlements"
xcodebuild -project "$src/MetalBench.xcodeproj" -scheme MetalBench -configuration Release \
  -destination 'platform=macOS,arch=arm64' -derivedDataPath "$out/derived" \
  -disableAutomaticPackageResolution ARCHS=arm64 ONLY_ACTIVE_ARCH=YES \
  CODE_SIGNING_ALLOWED=NO CODE_SIGNING_REQUIRED=NO CODE_SIGN_IDENTITY= \
  ENABLE_HARDENED_RUNTIME=YES MACOSX_DEPLOYMENT_TARGET=14.0 ENABLE_APP_SANDBOX=NO \
  PRODUCT_BUNDLE_IDENTIFIER=app.ready.test.MetalBench SWIFT_VERSION=5.0 \
  CODE_SIGN_ENTITLEMENTS="$entitlements" build >"$out/xcodebuild.log"
git -C "$src" diff --exit-code HEAD
app="$out/derived/Build/Products/Release/MetalBench.app"
resources="$app/Contents/Resources"
[[ $(xcrun lipo -archs "$app/Contents/MacOS/MetalBench") == arm64 && -s "$resources/default.metallib" ]]
cp "$src/LICENSE" "$resources/LICENSE-MetalBench.txt"
codesign --force --options runtime --entitlements "$entitlements" --timestamp=none --sign - "$app"
codesign --verify --deep --strict "$app"
codesign --display --verbose=4 "$app" 2>&1 | grep -E 'flags=.*runtime'
codesign --display --entitlements - --xml "$app" 2>/dev/null | python3 -c '
import plistlib, sys
expected = {"com.apple.security.cs." + k for k in ("allow-dyld-environment-variables", "disable-library-validation")}
actual = plistlib.loads(sys.stdin.buffer.read())
if set(actual) != expected or not all(v is True for v in actual.values()):
    sys.exit("Unexpected signed entitlements")
'

pin="$root/Engine/NativeGames/source.json"
field() { /usr/bin/plutil -extract "$1" raw -o - "$pin"; }
tool="$out/metal2vulkan"
checkout "$tool" "$(field url)" "$(field revision)" "$(field tree)"
# Pin the standalone CLI workspace separately from the runtime dependency tree.
# Run as a consumer to avoid the upstream workspace's nightly-only developer flags.
cd "$out"
cp "$root/Tests/MetalBench/metal2vulkan-cli.lock" "$tool/Cargo.lock"
cargo build --manifest-path "$tool/Cargo.toml" --release --locked -p metal2vulkan --bin metal2vulkan --features cli
git -C "$tool" diff --exit-code HEAD
cd "$out/spirv"
for device in nvidia-rtx50-linux nvidia-pascal-linux amd-780m-radv; do
  for job in k-0 k-1 displayIntegrated-1; do
    name="$device-$job"
    "$CARGO_TARGET_DIR/release/metal2vulkan" "$resources/default.metallib" "$name.spv" \
      --profile "$tool/crates/metal2vulkan-validation/profiles/$device.json" \
      --function "${job%-*}" --constant "0:int:${job#*-}" --timeout-ms 120000 --emit-meta "$name.json"
    [[ -s "$name.json" && -s "$name.spv" ]]
    spirv-val --target-env vulkan1.3 "$name.spv"
    echo "PASS $name"
  done
done
printf 'Validated 9 SPIR-V modules. Development app: %s\n' "$app"

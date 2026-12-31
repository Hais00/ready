#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
set -eu
cd "$(dirname "$0")/.."
snapshot=""
fresh_build=0
python=${READY_BUILD_PYTHON:-python3}
parse_options() {
  while [ "$#" -gt 0 ]; do
    if [ "$#" -lt 2 ]; then
      echo "Missing path for $1" >&2
      exit 64
    fi
    case "$1" in
      --from-snapshot) snapshot="$2" ;;
      --wine-runtime|--wine-hosting-proof|--apple-gptk-runtime) ;;
      *) echo "usage: $0 [--from-snapshot path] [--wine-runtime path] [--apple-gptk-runtime path] [--wine-hosting-proof path]..." >&2; exit 64 ;;
    esac
    shift 2
  done
}
stage_frontend() {
  destination="$1"
  shift
  count="$#"
  while [ "$count" -gt 0 ]; do
    if [ "$1" != "--from-snapshot" ]; then set -- "$@" "$1" "$2"; fi
    shift 2
    count=$((count - 2))
  done
  "$python" Scripts/package_frontend.py "$destination" "$@"
}
parse_options "$@"
mkdir -p "$PWD/Build"
stage=$(mktemp -d "$PWD/Build/.ready-app.XXXXXX")
app="$stage/ready.app"
final="$PWD/Build/ready.app"
previous=""
refresh_registration=0
lsregister="/System/Library/Frameworks/CoreServices.framework/Frameworks/LaunchServices.framework/Support/lsregister"
if [ "${READY_NO_APP_REGISTER:-0}" = 1 ]; then lsregister=""; fi
cleanup() {
  if [ ! -e "$final" ] && [ -n "$previous" ] && [ -e "$previous" ]; then
    mv "$previous" "$final"
  fi
  # Refresh only this exact published (or restored) bundle. Never scan/reset the
  # Launch Services database or register the recoverable, non-app backup.
  if [ "$refresh_registration" = 1 ] && [ -d "$final" ] && [ -x "$lsregister" ]; then
    "$lsregister" -f "$final" >/dev/null 2>&1 || echo "Could not refresh Launch Services for $final" >&2
  fi
  rm -rf "$stage"
}
trap cleanup EXIT HUP INT TERM
if [ -n "$snapshot" ]; then
  # Strict verification only: this branch invokes no SwiftPM/clang and refuses v1.
  binary=$("$python" Scripts/frontend_snapshot.py verify "$snapshot")
else
  fresh_build=1
  "$python" Scripts/frontend_snapshot.py capture-inputs --output "$stage/build-inputs.json"
  sh Scripts/build_overlay.sh
  sh Scripts/build_session_host.sh
  "$python" Scripts/build_wine_job.py
  sh Scripts/build_hosted_game_shim.sh
  sh Scripts/build_native_windows.sh
  # Rebuild the external Wine component input too. It is published separately
  # by the verified component installer, never copied over a live selection.
  sh Scripts/build_wine_hosted_bridge.sh
  steam_wine_sdk=${READY_STEAM_WINE_SDK:-}
  if [ -z "$steam_wine_sdk" ] && command -v dotnet >/dev/null 2>&1; then
    steam_wine_sdk=$("$python" -c 'import pathlib,sys; print(pathlib.Path(sys.argv[1]).resolve().parent)' "$(command -v dotnet)")
  fi
  if [ -n "$steam_wine_sdk" ]; then
    "$python" Scripts/build_steam_wine_host.py --worker-only --sdk "$steam_wine_sdk" --build-root "$PWD/Build/ReadySteamWineHost"
  fi
  swift build -c release --product ReadyLauncher --jobs 2
  mkdir -p "$PWD/Build/AppBuildSnapshots"
  snapshot="$PWD/Build/AppBuildSnapshots/release-$(date +%Y%m%d%H%M%S)-$$"
  products=$(swift build -c release --show-bin-path)
  binary=$("$python" Scripts/frontend_snapshot.py record --inputs "$stage/build-inputs.json" \
    --products "$products" --destination "$snapshot")
fi
mkdir -p "$app/Contents/MacOS" "$app/Contents/Resources"
cp "$binary" "$app/Contents/MacOS/ready"
stage_frontend "$app/Contents/Resources/ReadySupport" "$@"
if [ "$fresh_build" = 1 ]; then
  "$python" Scripts/build_color_backdrop.py --output "$app/Contents/Resources/ReadyExternalDisplay"
  "$python" Scripts/build_interface_sounds.py "$app/Contents/Resources"
fi
cat > "$app/Contents/Info.plist" <<'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
<key>CFBundleIdentifier</key><string>app.ready.launcher</string>
<key>CFBundleName</key><string>ready</string>
<key>CFBundleExecutable</key><string>ready</string>
<key>CFBundlePackageType</key><string>APPL</string>
<key>CFBundleShortVersionString</key><string>0.1.0</string>
<key>LSMinimumSystemVersion</key><string>14.0</string>
<key>LSApplicationCategoryType</key><string>public.app-category.games</string>
<key>LSSupportsGameMode</key><false/>
<key>GCSupportsGameMode</key><false/>
<key>NSHighResolutionCapable</key><true/>
<key>NSLocationUsageDescription</key><string>Ready richiede la localizzazione per mostrare i nomi delle reti Wi-Fi vicine e della rete attiva.</string>
<key>NSLocationWhenInUseUsageDescription</key><string>Ready richiede la localizzazione per mostrare i nomi delle reti Wi-Fi vicine e della rete attiva.</string>
<key>NSLocalNetworkUsageDescription</key><string>Ready usa la rete locale per le funzionalità LAN dei giochi e la ricerca dei dispositivi supportati.</string>
<key>NSBluetoothAlwaysUsageDescription</key><string>Ready usa il Bluetooth per collegare controller, cuffie, tastiere e mouse dal suo pannello. Cerca i dispositivi vicini solo mentre il pannello è aperto.</string>
<key>NSMicrophoneUsageDescription</key><string>Ready richiede il consenso per i giochi con chat vocale o funzioni microfono. La configurazione dei permessi non apre il microfono.</string>
<key>NSAudioCaptureUsageDescription</key><string>Ready aggiunge alle registrazioni il suono dei giochi e delle app web che avvia. Il microfono e le altre app non vengono registrati.</string>
<key>NSCameraUsageDescription</key><string>Ready richiede il consenso per le funzioni fotocamera dei giochi. La configurazione dei permessi non apre la fotocamera.</string>
<key>NSDocumentsFolderUsageDescription</key><string>Ready e i giochi avviati accedono a Documenti per configurazioni e salvataggi.</string>
</dict></plist>
EOF
/usr/bin/codesign --verify --strict "$app/Contents/Resources/ReadySupport/Build/ReadySessionHost"
/usr/bin/codesign --verify --strict "$app/Contents/Resources/ReadySupport/Build/libReadyOverlay.dylib"
/usr/bin/codesign --verify --strict "$app/Contents/Resources/ReadySupport/Build/libReadyHostedGame.dylib"
/usr/bin/codesign --verify --strict "$app/Contents/Resources/ReadySupport/Build/libReadyNativeWindows.dylib"
# Recheck exact sources/support before signing/publication too. Documentation and
# packaging resources may change independently; compiled inputs may not.
"$python" Scripts/frontend_snapshot.py verify "$snapshot" >/dev/null
/usr/bin/codesign --force --sign - "$app"
/usr/bin/codesign --verify --strict "$app"
if [ -e "$final" ] && [ "${READY_KEEP_BUILD_BACKUP:-1}" = 0 ]; then
  if [ -L "$final" ] || [ ! -d "$final" ]; then
    echo "Expected a local Ready build at $final" >&2
    exit 1
  fi
  previous="$stage/previous.ready-backup"
  mv "$final" "$previous"
elif [ -e "$final" ]; then
  mkdir -p "$PWD/Build/AppBackups"
  # The user may keep backup storage on an external volume. Resolve that
  # configured directory once; the backup itself still requires a normal,
  # owned parent and a fully inventoried bundle below.
  backup_parent=$("$python" - "$PWD/Build/AppBackups" <<'PYBACKUP'
import os, stat, sys
from pathlib import Path
parent = Path(sys.argv[1]).resolve(strict=True)
info = parent.lstat()
if not stat.S_ISDIR(info.st_mode) or info.st_uid != os.getuid() or info.st_mode & 0o022:
    raise ValueError('Owned non-writable-by-others backup directory required')
if any(c in str(parent) for c in ('\n', '\r')):
    raise ValueError('Invalid backup directory path')
print(parent)
PYBACKUP
  )
  previous="$backup_parent/ready-$(date +%Y%m%d%H%M%S)-$$.ready-backup"
  # Inventory is a sibling, so changing the extension preserves every bundle byte.
  "$python" - "$final" "$previous" <<'PY'
import hashlib, os, stat, sys
from pathlib import Path
sys.dont_write_bytecode = True
sys.path.insert(0, str(Path.cwd() / 'Scripts'))
import runtime_install_layout as layout
bundle, destination = map(Path, sys.argv[1:])
if destination.exists() or destination.is_symlink(): raise ValueError('Existing backup is never overwritten')
parent_info = destination.parent.lstat()
if not stat.S_ISDIR(parent_info.st_mode) or parent_info.st_uid != os.getuid():
    raise ValueError('Owned normal backup directory required')
for path in [bundle, *bundle.rglob('*')]:
    info = path.lstat()
    if info.st_uid != os.getuid() or not (stat.S_ISREG(info.st_mode) or stat.S_ISDIR(info.st_mode) or stat.S_ISLNK(info.st_mode)):
        raise ValueError('Backup must be an owned bundle without special files')
if bundle.is_symlink(): raise ValueError('The Ready bundle cannot be an alias')
files = layout.inventory(bundle)
if not files: raise ValueError('Empty frontend backup refused')
layout.write_new(Path(str(destination) + '.manifest.json'), layout.encoded({
    'schema': 1, 'kind': 'ready-frontend-backup-v1', 'bundle': destination.name,
    'originalPath': str(bundle), 'files': files,
    'treeFingerprintSHA256': hashlib.sha256(layout.encoded(files)).hexdigest(),
}))
PY
  if [ -x "$lsregister" ]; then
    "$lsregister" -u "$final" >/dev/null 2>&1 || echo "Could not unregister previous $final" >&2
  fi
  refresh_registration=1
  mv "$final" "$previous"
fi
refresh_registration=1
mv "$app" "$final"
printf '%s\n' "$final"

#!/usr/bin/env bash
# Build ~/Library/Caches/tdongle-ble-test/TDongle BLE Test.app (see tools/ble_app/launcher.c for why it exists)
# and run the Bluetooth regression through it:  tools/make_ble_app.sh [verify_ble.py args...]
# First run: macOS asks once whether "TDongle BLE Test" may use Bluetooth. Remove the grant in System Settings >
# Privacy & Security > Bluetooth; the cache directory can be deleted at any time.
set -euo pipefail
root="$(cd "$(dirname "$0")/.." && pwd)"
# Not under the iCloud-managed project: the file provider keeps re-adding Finder metadata to bundles there, which
# codesign refuses. The identity is the bundle identifier (stable requirement below), not this location.
app="${XDG_CACHE_HOME:-$HOME/Library/Caches}/tdongle-ble-test/TDongle BLE Test.app"
mkdir -p "$app/Contents/MacOS"
cc -std=c11 -O1 -Wall -Wextra -Werror -o "$app/Contents/MacOS/launcher" "$root/tools/ble_app/launcher.c"
cat > "$app/Contents/Info.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
  <key>CFBundleIdentifier</key><string>local.tdongle.ble-test</string>
  <key>CFBundleName</key><string>TDongle BLE Test</string>
  <key>CFBundleExecutable</key><string>launcher</string>
  <key>CFBundlePackageType</key><string>APPL</string>
  <key>CFBundleVersion</key><string>1</string>
  <key>LSUIElement</key><true/>
  <key>NSBluetoothAlwaysUsageDescription</key>
  <string>Runs the T-Dongle Bluetooth regression test (tools/verify_ble.py) against the dongle on this desk.</string>
</dict></plist>
PLIST
# Finder may add this metadata to the generated bundle; codesign refuses it (leave provider/provenance alone).
if xattr -p com.apple.FinderInfo "$app" >/dev/null 2>&1; then
  xattr -d com.apple.FinderInfo "$app"
fi
# A stable designated requirement keeps the app identity across local rebuilds; plain ad-hoc signing binds
# permission records to a code hash that changes at every rebuild. macOS still asks the user for the grant.
codesign --force --sign - -r '=designated => identifier "local.tdongle.ble-test"' "$app"
codesign --verify "$app"
py="${TD_BLE_PYTHON:-$HOME/.local/bin/python3}"  # has pyserial and bleak
[ -x "$py" ] || py=python3
exec "$py" "$root/tools/ble_app/host.py" "$app" "$@"

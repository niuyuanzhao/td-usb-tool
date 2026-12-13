#!/usr/bin/env bash
# Offline-only build: does not flash, open serial, or access TF. SD access is explicit via CDC inspect/scan.
set -euo pipefail
root="$(cd "$(dirname "$0")/.." && pwd)"
source "$root/env.sh"
export IDF_COMPONENT_MANAGER=0
idf.py -C "$root" -B "$root/build.nosync/recovery-firmware" \
  -D SDKCONFIG="$root/build.nosync/recovery.sdkconfig" -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.minimal" -D TD_PROFILE_SEED=OFF -D TD_RECOVERY_ONLY=ON build

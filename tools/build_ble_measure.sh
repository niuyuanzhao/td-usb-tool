#!/usr/bin/env bash
# Offline-only build of the mode 3 heap measurement image: the normal firmware (same sources, same flash layout) with
# the NimBLE central role, observer, GATT client and 3 connections enabled by sdkconfig.ble_measure. No code uses
# them; the image exists to measure the heap they cost (tools/measure_ble_heap.py describes the procedure).
# tools/flash.sh PORT --ble-measure writes it; tools/flash.sh PORT writes the normal firmware back.
set -euo pipefail
root="$(cd "$(dirname "$0")/.." && pwd)"
source "$root/env.sh"
export IDF_COMPONENT_MANAGER=0
idf.py -C "$root" -B "$root/build.nosync/ble-measure-firmware" \
  -D SDKCONFIG="$root/build.nosync/ble-measure.sdkconfig" -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.ble_measure" -D TD_PROFILE_SEED=OFF -D TD_RECOVERY_ONLY=OFF build

#!/usr/bin/env bash
# Offline-only build of the one-time demo provisioning image. Card writes happen only on the explicit CDC
# command `seed-samples` (demo packages + v0.4 image samples), only under /tdongle. Reflash the runtime right after.
set -euo pipefail
root="$(cd "$(dirname "$0")/.." && pwd)"
source "$root/env.sh"
export IDF_COMPONENT_MANAGER=0
idf.py -C "$root" -B "$root/build.nosync/seed-firmware" \
  -D SDKCONFIG="$root/build.nosync/seed.sdkconfig" -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.minimal" -D TD_PROFILE_SEED=ON -D TD_RECOVERY_ONLY=OFF build

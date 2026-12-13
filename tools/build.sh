#!/usr/bin/env bash
set -euo pipefail
root="$(cd "$(dirname "$0")/.." && pwd)"
source "$root/env.sh"
export IDF_COMPONENT_MANAGER=0
idf.py -C "$root" -B "$root/build.nosync" -D TD_PROFILE_SEED=OFF -D TD_RECOVERY_ONLY=OFF build

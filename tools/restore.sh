#!/usr/bin/env bash
# Restore the full verified original flash backup. No eFuse operations.
set -euo pipefail
root="$(cd "$(dirname "$0")/.." && pwd)"
port="${1:?usage: tools/restore.sh PORT}"
source "$root/env.sh"
python "$root/tools/check_backup.py" --port "$port"
python -m esptool --chip esp32s3 --port "$port" --baud 921600 --before default_reset --after watchdog_reset write_flash --flash_mode keep --flash_freq keep --flash_size keep 0x0 "$root/backup/factory.bin"

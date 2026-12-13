#!/usr/bin/env bash
set -euo pipefail
root="$(cd "$(dirname "$0")/.." && pwd)"
port="${1:?usage: tools/flash.sh PORT [--recovery|--seed|--ble-measure]}"
case "${2:-}" in
  '') build="$root/build.nosync" ;;
  --recovery) build="$root/build.nosync/recovery-firmware" ;;
  --seed) build="$root/build.nosync/seed-firmware" ;;
  --ble-measure) build="$root/build.nosync/ble-measure-firmware" ;;  # mode 3 heap measurement only
  *) printf 'Unknown option: %s\n' "$2" >&2; exit 2 ;;
esac
[ "$#" -le 2 ] || { printf 'usage: tools/flash.sh PORT [--recovery|--seed|--ble-measure]\n' >&2; exit 2; }
source "$root/env.sh"
python "$root/tools/check_backup.py" --port "$port"
case "${2:-}" in
  --recovery) "$root/tools/build_recovery.sh" ;;
  --seed) "$root/tools/build_seed.sh" ;;
  --ble-measure) "$root/tools/build_ble_measure.sh" ;;
  *) "$root/tools/build.sh" ;;
esac
python -m esptool --chip esp32s3 --port "$port" --baud 921600 --before default_reset --after watchdog_reset write_flash \
  --flash_mode dio --flash_freq 80m --flash_size 16MB \
  0x0 "$build/bootloader/bootloader.bin" \
  0x8000 "$build/partition_table/partition-table.bin" \
  0x10000 "$build/td_usb_tool.bin"

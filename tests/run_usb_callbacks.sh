#!/bin/sh
# Compile production USB code with host-only mocks; no ESP-IDF or hardware.
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
if [ -n "${CLAUDE_JOB_DIR:-}" ] && [ -d "$CLAUDE_JOB_DIR/tmp" ]; then
    OUT_BASE="$CLAUDE_JOB_DIR/tmp"
else
    OUT_BASE="$ROOT/build.nosync/usb-callback-host"
    mkdir -p "$OUT_BASE"
fi
OUT=$(mktemp -d "$OUT_BASE/td-usb-callbacks.XXXXXX")
trap 'rm -rf "$OUT"' EXIT HUP INT TERM
# Bound accidental regressions without requiring GNU timeout on macOS.
ulimit -t 30
case $(uname -s) in
    Darwin) DEAD_STRIP=-Wl,-dead_strip ;;
    *) DEAD_STRIP=-Wl,--gc-sections ;;
esac
"${CC:-cc}" -std=c11 -O1 -g -Wall -Wextra -Werror \
    -fsanitize=address,undefined -fno-omit-frame-pointer \
    -ffunction-sections -fdata-sections "$DEAD_STRIP" \
    -I"$ROOT/tests/usb_stubs" \
    -I"$ROOT/components/td_usb/include" \
    -I"$ROOT/components/td_usb" \
    -I"$ROOT/components/td_hid/include" \
    -I"$ROOT/components/td_scsi/include" \
    -I"$ROOT/components/td_profile/include" \
    "$ROOT/tests/test_usb_callbacks.c" "$ROOT/components/td_usb/td_usb_guard.c" \
    "$ROOT/components/td_scsi/td_bot.c" "$ROOT/components/td_scsi/td_scsi.c" \
    "$ROOT/components/td_scsi/td_scsi_mmc.c" "$ROOT/components/td_scsi/td_disc.c" \
    "$ROOT/components/td_scsi/td_cdframe.c" "$ROOT/components/td_scsi/td_trace.c" \
    -o "$OUT/test_usb_callbacks"
ASAN_OPTIONS=halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
    "$OUT/test_usb_callbacks"

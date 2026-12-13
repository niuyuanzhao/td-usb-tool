#!/usr/bin/env bash
# Build the software dongle on the Linux machine that runs QEMU. USBREDIR points at an unpacked
# usbredir package (headers + libusbredirparser); CJSON at a directory holding cJSON.c and cJSON.h (the ESP-IDF
# json component's cJSON, the same source the firmware builds, copied to that machine). No system install.
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
root="$(cd "$here/../.." && pwd)"
usbredir="${USBREDIR:-$HOME/td-sim/root/usr}"
cjson="${CJSON:-${IDF_PATH:-$root/.idf/esp-idf}/components/json/cJSON}"
[ -d "$cjson" ] || cjson="$HOME/td-sim/cjson"
scsi="$root/components/td_scsi"
answer="$root/components/td_answer"
hid="$root/components/td_hid"   # key table, script engine, report descriptor and encodings: the firmware's source
usb="$root/components/td_usb"   # td_usb_guard.c: the HID gate and report queue, the firmware's source (no USB, no locks)
store="$root/components/td_store"  # td_extents.c, td_media.c: the card map and transfer the worker serves --reader with
out="${OUT:-$here/sim_dongle}"
cc -std=gnu11 -O2 -g -Wall -Wextra -Werror -DTD_TRACE_LIVE=65536U \
  -I"$usbredir/include" -I"$scsi/include" -I"$answer/include" -I"$hid/include" -I"$cjson" \
  -I"$usb/include" -I"$store/include" -I"$store/tests/stubs" \
  "$here/sim_dongle.c" "$scsi/td_bot.c" "$scsi/td_scsi.c" "$scsi/td_scsi_mmc.c" "$scsi/td_disc.c" \
  "$scsi/td_cdframe.c" "$scsi/td_trace.c" "$answer/td_answer.c" "$hid/td_hid.c" "$hid/td_hogp.c" "$usb/td_usb_guard.c" \
  "$store/td_extents.c" "$store/td_media.c" "$cjson/cJSON.c" \
  -L"$usbredir/lib" -Wl,-rpath,"$usbredir/lib" -lusbredirparser -o "$out"
echo "built $out"

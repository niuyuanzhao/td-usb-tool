#!/usr/bin/env bash
# The device batch on this Mac (v1.0 stage 3), unattended once the dongle is plugged in (the backed-up dongle, macOS
# unlocked, Bluetooth on, a TF card in the dongle; other Espressif boards may stay plugged in: the dongle is found by its
# chip's identity). Run it under caffeinate so a locked screen cannot eject the disks:
#   caffeinate -dimsu tools/mac_batch.sh [LOG_DIR]
# Prerequisites: none beyond the dongle, card and unlocked Mac. For the answers step, verify_answers.py runs with
# --ephemeral-secrets so any required secret of the default synthetic test set (root_password, user_password) not
# supplied by TD_ANSWER_VALUES or TD_ANSWER_VALUE_<KEY> is generated ephemerally in memory for that run (never printed,
# scrubbed from all output, cleared from NVS at the end); if TD_ANSWER_VALUES or TD_ANSWER_VALUE_<KEY> IS set, those
# values are used instead. Its non-secret value is verify_answers.DEFAULT_VALUES' disk=vda: the batch passes no
# key=value arguments, so that default is used and overrides a disk= line in the file. The card needs nothing prepared:
# the seed step writes the samples under /tdongle/ (demo packages, td-sample.iso, td-scratch.img (kept when present with
# its size), every answer set of examples/answers and tests/answers, the HID scripts of examples/scripts). It keeps a
# file identical to its sample, replaces a file equal to a known previous version (tools/seed_previous; seed-report
# names each one) and refuses any other different file, writing nothing. No HID input reaches this Mac: every HID check
# is dry (verify_hid.py).
# Steps, each logged to LOG_DIR/<step>.log; a failed step is reported and the rest still run, except as noted:
#   download        eject on the Mac, then CDC `download` into ROM download mode (tools/enter_download.py); a
#                   failure stops the batch before anything is flashed
#   seed-flash      the seed firmware (tools/flash.sh PORT --seed: backup check, build, write; NVS is not written);
#                   a failure stops the batch
#   seed            seed_samples.py: eject, CDC `seed-samples`, wait for the job's result (its counts: created,
#                   identical, kept, updated, remnants, and each updated file), every answer set and every
#                   HID script sample (with its size) listed.
#                   A failure does not stop the batch: the normal firmware always replaces the seed firmware
#   download-again  eject, CDC `download` from the seed firmware; a failure stops the batch with the seed firmware
#                   still on the dongle (then hold BOOT while plugging in and run tools/flash.sh PORT)
#   flash           the normal firmware (tools/flash.sh); a failure stops the batch
#   snapshot        the flight recorder's counters and the user's power-on image and tools setting (verify_boot.py)
#   images          verify_images.py --iso td-sample.iso --rw-image td-scratch.img
#   profiles        verify_profiles.py
#   ble             make_ble_app.sh, the Bluetooth regression                         (130)
#   answers         verify_answers.py --ephemeral-secrets --reboot --ble-heap: the answer disk, and the heap
#                   measurement with td-sample.iso on LUN 0 beside it, HID idle and the Bluetooth link held
#                   (make_ble_app.sh --heap, the bond the ble step uses; its `measurement:` line). --ephemeral-secrets
#                   generates per-run in-memory test secrets for the default synthetic set when TD_ANSWER_VALUES /
#                   TD_ANSWER_VALUE_<KEY> are unset (cleared from NVS at the end); --reboot because boot-tools reboots
#                   the dongle anyway. Runs after a failed seed too and may then fail for that reason; its log says so
#   hid             verify_hid.py, dry only: silence (state idle, nonzero=0) at the start and the end, the HID
#                   interface as keyboard and mouse with macOS's report descriptor equal to td_hid's, the gate
#                   self-test, the seeded scripts listed with their sizes, `hid dry` of each equal to the host trace,
#                   the probe `hid move 0 0` refused over USB, `hid stop`. After a failed seed too, noted as above
#   bt-receiver     verify_bt_receiver.py, dry only: BLE central+observer active scan without dropping phone
#                   advertising, peers table, zero-address forget/connect refusals, safe dry->off toggle when idle,
#                   and HID silence (state=idle, nonzero=0) at start and end; never enables `bt receiver on`
#   boot-tools      verify_boot.py run: power-on image, tools disk, no transport anomaly since the snapshot; then the
#                   user's power-on image and tools setting are put back as the snapshot found them
#   reader          verify_reader.py --ro, writes nothing: the Mac ejects the dongle's disks, `reader ro`, macOS mounts
#                   the whole card ("TF card reader") write-protected and read-only, the seeded samples byte for byte
#                   against make_seed.py/make_samples.py, then the Mac ejects it and the dongle leaves reader mode by
#                   itself, presenting the power-on image again; HID silent, no flight-recorder anomaly. After a
#                   failed seed too, noted as above
#   fm              only with TD_BATCH_FM_WRITE=1 (otherwise listed as skipped, with the reason): card writes only
#                   inside /tdongle/fm-test. verify_fm.py --write fm-test --keep --out LOG_DIR --ephemeral-secrets:
#                   uploads (0 B to 1 MiB, ASCII/space/Chinese/emoji names, a forced resume), replace, mismatch,
#                   abort, rename and move, downloads (CRC-32 per piece, fm sum), the lock refusals (td-sample.iso
#                   mounted: why=mounted; the test answer set presented, its values generated and cleared again as
#                   in the answers step: why=answer; LUN 0, power-on image and answer disk put back), throughput and
#                   the worst heap line; then verify_reader.py --ro --expect LOG_DIR/fm-uploaded.json (the uploaded
#                   files read through reader mode, the card clean afterwards); then, always, verify_fm.py --clean
#                   fm-test (/tdongle/fm-test removed, the session settled)
# TD_BATCH_SKIP: checking steps to leave out of this run, separated by spaces (e.g. TD_BATCH_SKIP=ble). They are listed
# as skipped, never as passed or failed. Never skip download, seed-flash, download-again or flash: the steps after them
# assume the dongle runs the firmware they put there.
# The serial port's name and the chip's MAC are kept out of the logs and the output.
set -uo pipefail
root="$(cd "$(dirname "$0")/.." && pwd)"
py="${TD_PYTHON:-$HOME/.local/bin/python3}"  # has pyserial and bleak
[ -x "$py" ] || py=python3
log="${1:-$root/build.nosync/batch-$(date +%Y%m%d-%H%M%S)}"
mkdir -p "$log"
cd "$root" || exit 2

redact() { sed -E 's#/dev/(cu|tty)\.[A-Za-z0-9._-]+#<port>#g; s/([0-9a-fA-F]{2}[:-]){5}[0-9a-fA-F]{2}/<mac>/g'; }

# The dongle is found by its chip's identity (tools/dongle_id.py: the USB serial number is the backed-up MAC), never by
# position: other Espressif boards may stay plugged in (an ESP32-S3 console shows the same 303A:1001 as the ROM).
if [ "$("$py" tools/dongle_id.py count)" != 1 ]; then
  echo "Need the backed-up T-Dongle on USB exactly once (firmware or download mode); nothing ran."
  exit 2
fi
# The batch talks to the dongle over its serial port: a browser tab with the control page connected holds it.
if ! busy="$("$py" tools/dongle_id.py port-free)"; then
  echo "$busy; nothing ran."
  exit 2
fi

failed=""
skipped=""
step() {
  local name="$1"
  shift
  printf '== %s\n' "$name"
  case " ${TD_BATCH_SKIP:-} " in  # a checking step left out of this run (TD_BATCH_SKIP): listed, never failed
    *" $name "*) printf '   SKIPPED (TD_BATCH_SKIP)\n'; skipped="$skipped $name"; return 0 ;;
  esac
  if "$@" 2>&1 | redact > "$log/$name.log"; then
    printf '   ok, %s checks passed\n' "$(grep -c '^PASS' "$log/$name.log")"
  else
    printf '   FAILED, %s checks passed before it (log: %s)\n' "$(grep -c '^PASS' "$log/$name.log")" "$log/$name.log"
    tail -4 "$log/$name.log" | sed 's/^/   | /'
    failed="$failed $name"
  fi
}

rom_port() {  # this dongle's ROM download port, after a download step (by identity, tools/dongle_id.py)
  "$py" tools/dongle_id.py rom-port
}

step download "$py" tools/enter_download.py  # eject on the Mac, then CDC `download` (docs/usage.md)
if [ -n "$failed" ]; then
  echo "Could not enter download mode; nothing was flashed. Log: $log"
  exit 1
fi
port="$(rom_port)"
step seed-flash bash tools/flash.sh "$port" --seed  # the seed firmware; its CDC seed-samples writes the samples
if [ -n "$failed" ]; then
  echo "Seed flashing failed; nothing else ran. The dongle may be in download mode or on its old firmware: run" \
       "tools/flash.sh PORT with the normal firmware. Log: $log"
  exit 1
fi
sleep 5  # the seed firmware boots (and may restore a remembered image) before USB comes back
step seed "$py" tools/seed_samples.py  # eject, seed-samples, wait for the job's real result
seed_failed="$failed"  # the seed firmware is on the dongle now: the normal flash follows whatever happened
failed=""
if [ -n "$seed_failed" ]; then
  echo "   seeding failed; going on to the normal firmware anyway (the seed firmware is never left on the dongle)"
fi
step download-again "$py" tools/enter_download.py
if [ -n "$failed" ]; then
  echo "Could not enter download mode from the seed firmware, which is still on the dongle: hold BOOT while" \
       "plugging in, then run tools/flash.sh PORT. Log: $log"
  exit 1
fi
port="$(rom_port)"
step flash bash tools/flash.sh "$port"  # tools/check_backup.py first: backed-up chip by USB serial and esptool, 16 MB
if [ -n "$failed" ]; then
  echo "Flashing the normal firmware failed; nothing else ran. The dongle may still run the seed firmware: run" \
       "tools/flash.sh PORT (hold BOOT while plugging in if it does not enter download mode). Log: $log"
  exit 1
fi
sleep 5  # the new firmware boots (and may restore a remembered image) before USB comes back
step snapshot "$py" tools/verify_boot.py snapshot "$log/trace-start.json"
step images "$py" tools/verify_images.py --iso td-sample.iso --rw-image td-scratch.img
step profiles "$py" tools/verify_profiles.py
step ble bash tools/make_ble_app.sh
# A step that needs the seeded samples: after a failed seed it still runs, its log first saying why it may fail.
seeded_step() {
  local name="$1"
  shift
  if [ -n "$seed_failed" ]; then
    local note="NOTE: seed-samples failed earlier in this batch, so samples this step needs may be missing from"
    step "$name" bash -c 'echo "$1"; shift; exec "$@"' _ "$note the card; a failure below may come from that." "$@"
  else
    step "$name" "$@"
  fi
}
# --ephemeral-secrets: generate in-memory test secrets for the synthetic test set when unset (cleared at end).
# --reboot: this batch reboots the dongle in boot-tools anyway. --ble-heap: the heap measured with the link held.
seeded_step answers "$py" tools/verify_answers.py --ephemeral-secrets --reboot --ble-heap
seeded_step hid "$py" tools/verify_hid.py
step bt-receiver "$py" tools/verify_bt_receiver.py
step boot-tools "$py" tools/verify_boot.py run --iso td-sample.iso --snapshot "$log/trace-start.json"
seeded_step reader "$py" tools/verify_reader.py --ro
# The fm step's three runs, in one log: the clean-up runs whatever happened before it.
fm_runs() {
  local rc=0
  if [ -n "$seed_failed" ]; then
    echo "NOTE: seed-samples failed earlier in this batch, so samples this step needs may be missing from the card;" \
         "a failure below may come from that."
  fi
  "$py" tools/verify_fm.py --write fm-test --keep --out "$log" --ephemeral-secrets || rc=1
  if [ -f "$log/fm-uploaded.json" ]; then
    "$py" tools/verify_reader.py --ro --expect "$log/fm-uploaded.json" || rc=1
  else
    echo "FAIL verify_fm.py wrote no fm-uploaded.json: the reader-mode cross-check did not run"
    rc=1
  fi
  "$py" tools/verify_fm.py --clean fm-test || rc=1
  return "$rc"
}
fm_off=""
if [ "${TD_BATCH_FM_WRITE:-0}" = 1 ]; then
  step fm fm_runs
else  # card writes are opt-in for each run: listed as skipped, never as passed or failed
  fm_off="TD_BATCH_FM_WRITE is not 1: the fm step writes on the card (only inside /tdongle/fm-test) only when it is set"
  printf '== fm\n   SKIPPED (%s)\n' "$fm_off"
  echo "SKIPPED ($fm_off)" > "$log/fm.log"
fi
failed="$seed_failed$failed"
[ -z "$skipped" ] || echo "SKIPPED (TD_BATCH_SKIP):$skipped"
[ -z "$fm_off" ] || echo "SKIPPED (TD_BATCH_FM_WRITE): fm"
if [ -z "$failed" ]; then
  echo "ALL STEPS PASSED. Logs: $log"
else
  echo "FAILED:$failed. Logs: $log"
  exit 1
fi

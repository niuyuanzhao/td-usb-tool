#!/usr/bin/env bash
# Rebuild small host tests; all generated files stay in build.nosync.
set -euo pipefail
root="$(cd "$(dirname "$0")/.." && pwd)"
out="$root/build.nosync/host-tests"
mkdir -p "$out"
python3 "$root/tests/test_profile.py"
python3 "$root/tests/test_pack_profile.py"
python3 "$root/tests/test_inspect_profiles.py"
python3 "$root/tests/test_ble_runner.py"
python3 "$root/tests/test_measure_ble_heap.py"  # mode 3 heap measurement: no secret, dry run, restore
python3 "$root/tests/test_runtime.py"
python3 "$root/tests/test_trace_decode.py"
python3 "$root/tests/test_tools_image.py"
python3 "$root/tools/make_samples.py" "$out/samples" >/dev/null  # self-check: independent readers
san="-fsanitize=address,undefined -g"
cc -std=c11 -O1 -Wall -Wextra -Werror $san -I"$root/main" \
  "$root/tests/test_commands.c" "$root/main/commands.c" -o "$out/commands"
"$out/commands" "$root/tests/echo_cases.tsv"
cc -std=c11 -O1 -Wall -Wextra -Werror $san -I"$root/main" \
  "$root/tests/test_fm_cmd.c" "$root/main/fm_cmd.c" "$root/main/commands.c" -o "$out/fm-cmd"
"$out/fm-cmd"  # the fm commands' text side: wire names, argument shapes, base64, CRC-32, listing lines
python3 "$root/tests/test_fm_reasons.py"  # why= keys: td_fm.c's table and tests/fm_reasons.tsv (the page's texts) agree
cc -std=c11 -O1 -Wall -Wextra -Werror $san -I"$root/main" -I"$root/components/td_hid/include" \
  -I"$root/components/td_usb/include" -I"$root/components/td_answer/include" \
  -I"$root/components/td_store/tests/stubs" "$root/tests/test_hid_cmd.c" "$root/main/hid_cmd.c" \
  "$root/main/commands.c" "$root/main/answer_store.c" "$root/components/td_hid/td_hid.c" -o "$out/hid-cmd"
"$out/hid-cmd"
cc -std=c11 -O1 -Wall -Wextra -Werror $san -I"$root/main" -I"$root/components/td_board/include" \
  -I"$root/components/td_store/tests/stubs" "$root/tests/test_buttons.c" "$root/main/buttons.c" -o "$out/buttons"
"$out/buttons"
cc -std=c11 -O1 -Wall -Wextra -Werror $san -I"$root/main" -I"$root/components/td_store/tests/stubs" \
  "$root/tests/test_boot_record.c" "$root/main/boot_record.c" -o "$out/boot-record"
"$out/boot-record"
cc -std=c11 -O1 -Wall -Wextra -Werror $san -I"$root/main" -I"$root/components/td_answer/include" \
  -I"$root/components/td_store/tests/stubs" \
  "$root/tests/test_answer_store.c" "$root/main/answer_store.c" -o "$out/answer-store"
"$out/answer-store"
cc -std=c11 -O1 -Wall -Wextra -Werror $san -I"$root/components/td_ble/include" \
  "$root/tests/test_ble_frame.c" "$root/components/td_ble/td_ble_frame.c" -o "$out/ble-frame"
"$out/ble-frame"
cc -std=c11 -O1 -Wall -Wextra -Werror $san -I"$root/components/td_ble/include" \
  "$root/tests/test_ble_peers.c" "$root/components/td_ble/td_ble_peers.c" -o "$out/ble-peers"
"$out/ble-peers"
cc -std=c11 -O1 -Wall -Wextra -Werror $san -I"$root/components/td_ble/include" \
  "$root/tests/test_ble_hid_policy.c" "$root/components/td_ble/td_ble_hid_policy.c" \
  "$root/components/td_ble/td_ble_peers.c" -o "$out/ble-hid-policy"
"$out/ble-hid-policy"
cc -std=c11 -O1 -Wall -Wextra -Werror $san -I"$root/main" -I"$root/components/td_ble/include" \
  -I"$root/components/td_hid/include" -I"$root/components/td_usb/include" -I"$root/components/td_answer/include" \
  -I"$root/components/td_store/tests/stubs" "$root/tests/test_bt_cmd.c" "$root/main/bt_cmd.c" \
  "$root/main/hid_cmd.c" "$root/main/commands.c" "$root/main/answer_store.c" \
  "$root/components/td_ble/td_ble_peers.c" "$root/components/td_ble/td_ble_hid_policy.c" \
  "$root/components/td_hid/td_hid.c" -o "$out/bt-cmd"
"$out/bt-cmd"
node "$root/tests/test_web.mjs"
node "$root/tests/test_web_serial.mjs"
node "$root/tests/test_echo.mjs"  # the #done rule: web_sim and every JS client on tests/echo_cases.tsv
browser_py="${TD_PYTHON:-$HOME/.local/bin/python3}"
[ -x "$browser_py" ] || browser_py="python3"
"$browser_py" "$root/tests/test_browser.py"  # real Edge browser: control.html + loader.html + control.js
cc -std=c11 -O1 -Wall -Wextra -Werror $san -fno-omit-frame-pointer \
  -I"$root/components/td_store/tests/stubs" -I"$root/components/td_store/include" \
  "$root/tests/test_extents_mmc.c" \
  "$root/components/td_store/td_extents.c" "$root/components/td_store/td_media.c" -o "$out/extents-mmc"
"$out/extents-mmc"
cc -std=c11 -O1 -Wall -Wextra -Werror $san -fno-omit-frame-pointer \
  -I"$root/components/td_scsi/include" "$root/tests/test_cdframe.c" \
  "$root/components/td_scsi/td_cdframe.c" -o "$out/cdframe"
"$out/cdframe"
scsi="$root/components/td_scsi"
cc -std=c11 -O1 -Wall -Wextra -Werror $san -fno-omit-frame-pointer -I"$scsi/include" -I"$scsi" \
  "$root/tests/test_scsi.c" "$scsi/td_scsi.c" "$scsi/td_scsi_mmc.c" "$scsi/td_disc.c" "$scsi/td_cdframe.c" \
  -o "$out/scsi"
"$out/scsi"
cc -std=c11 -O1 -Wall -Wextra -Werror $san -fno-omit-frame-pointer -I"$scsi/include" \
  "$root/tests/test_bot.c" "$scsi/td_bot.c" "$scsi/td_scsi.c" "$scsi/td_scsi_mmc.c" "$scsi/td_disc.c" \
  "$scsi/td_cdframe.c" "$scsi/td_trace.c" -o "$out/bot"
"$out/bot"
cc -std=c11 -O1 -Wall -Wextra -Werror $san -fno-omit-frame-pointer -I"$scsi/include" \
  "$root/tests/test_trace.c" "$scsi/td_trace.c" -o "$out/trace"
"$out/trace"
bash "$root/components/td_store/tests/run.sh"
python3 "$root/tests/test_make_seed.py"  # the table of previous versions (tools/seed_previous)
bash "$root/components/td_store/tests/run_seed.sh"
bash "$root/components/td_store/tests/run_fm.sh"      # td_fm + FatFs td: patches on FAT12/16/32/exFAT SFD/MBR/GPT images, fatcheck.py
bash "$root/components/td_store/tests/run_crash.sh"   # crash harness: every in-order cut must pass; fsck cross-check (TD_CRASH_FSCK=0 skips)
python3 "$root/tools/check_symbols.py" --self-test    # per-variant firmware symbol audit rule engine (no ELF needed)
bash "$root/components/td_answer/tests/run.sh"
python3 "$root/tests/test_answer_samples.py"  # after td_answer's run.sh: uses its dump binary
python3 "$root/tests/test_verify_answers.py"  # tools/verify_answers.py: ephemeral secrets, scrubbing, dry run, restore
bash "$root/components/td_hid/tests/run.sh"
python3 "$root/tests/test_echo_rule.py"  # the #done rule: the python clients on tests/echo_cases.tsv
python3 "$root/tests/test_script_samples.py"  # examples/scripts through td_hid (tools/hid_ref.py), recorded, seeded
python3 "$root/tests/test_verify_hid.py"  # tools/verify_hid.py on a simulated dongle: dry commands only
python3 "$root/tests/test_verify_bt_receiver.py"  # tools/verify_bt_receiver.py on a simulated dongle: dry/safe only
python3 "$root/tests/test_verify_fm.py"      # tools/verify_fm.py on web_sim.mjs: writes only in /tdongle/fm-test, lock probes, resume
python3 "$root/tests/test_verify_reader.py"  # tools/verify_reader.py on web_sim.mjs + fake Mac: --ro writes nothing, eject must end reader mode
python3 "$root/tests/test_dongle_id.py"      # tools/dongle_id.py: the dongle by its MAC serial among other ESP32-S3 boards, either mode
bash "$root/tests/run_usb_callbacks.sh"
board="$root/components/td_board"
for mode in plain sanitized; do
  flags=""
  [ "$mode" = plain ] || flags="$san"
  cc -std=c11 -O1 -Wall -Wextra -Werror $flags -I"$board" -I"$board/fonts" \
    "$board/tests/test_pure.c" "$board/fonts/spleen_5x8.c" \
    -o "$out/board-$mode"
  "$out/board-$mode"
done
cc -std=c11 -O1 -Wall -Wextra -Werror $san \
  -I"$root/tests/usb_stubs" -I"$root/components/td_hid/include" \
  -I"$root/components/td_usb/include" "$root/tests/test_usb_guard.c" \
  "$root/components/td_usb/td_usb_guard.c" -o "$out/usb-guard"
"$out/usb-guard"
cc -std=c11 -O1 -Wall -Wextra -Werror $san -fno-omit-frame-pointer -I"$root/components/td_store/include" \
  -I"$scsi/include" "$root/tests/test_readahead.c" "$root/components/td_store/td_readahead.c" \
  "$scsi/td_scsi.c" "$scsi/td_scsi_mmc.c" "$scsi/td_disc.c" "$scsi/td_cdframe.c" "$scsi/td_trace.c" \
  -o "$out/readahead"
"$out/readahead"

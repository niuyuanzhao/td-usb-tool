#!/usr/bin/env bash
# Emulated UEFI boots of an installer ISO from the software dongle, on a Linux machine with KVM, QEMU and OVMF.
#   tools/sim_dongle/run.sh [RUNS]          ISO=..., SECS=... (per boot at most), SIMFLAGS="--fail-ppm 50 ..."
#   TOOLS=on|off|alt                        the tools disk (TOOLS_IMG=... from tools/gen_tools.py --output), after the
#                                           answer disk when there is one; alt: odd runs with it, even runs without
#   ANSWER_SET=NAME [ANSWER_DIR=DIR] [ANSWER_VALUES=FILE]
#                                           the answer disk synthesized from DIR/NAME as the firmware does (td_answer),
#                                           right after the image; FILE: KEY=VALUE lines
#   ANSWER_IMG=FILE                         or a ready-made disk image in that place
#   GRUB_APPEND="..." MARKER=TEXT SETTLE=S  type boot parameters into GRUB; the boot passes only if the guest
#                                           writes TEXT to its serial port; the run ends S s after the handoff
#   GRUB_ENTRY=N GRUB_LINE=N                the menu entry (N below the default) and its kernel line (drive_vm.py)
#   GRUB_UP=N [GRUB_AT=S]                   without GRUB_APPEND: boot the entry N above the default, unedited, S s
#                                           after power-on (20)
#   KERNEL=PATH INITRD="PATH ..." MEM=MIB   the installer's kernel and initrds inside the ISO (check_run.py; Debian's
#                                           by default) and the guest's memory (2048 MiB)
#   HID_PLAN="AT:COMMAND;..."               type with the dongle's keyboard (no QEMU key pressed unless GRUB_APPEND
#                                           or GRUB_UP is also set): at AT s (or +S s after handoff) send COMMAND on the
#                                           simulator's operator channel: `run NAME` (a template in hid/, made into the
#                                           run dir: {{marker}} replaced, and a line {{marker_chars}} becomes one STRING
#                                           and DELAY 250 per marker character), `stop`, `status`, `shot`, or HOGP
#                                           commands (`hogp_map`, `hogp_auth`, `hogp_rx`, `hogp_disc`, `hogp_arm`,
#                                           `hogp_key`, `hogp_type`; {{marker}} is replaced in every command)
#   HID_MARKER_LEN=N                        the random marker's length after "TDH" (16): letters, digits, -_.:+@
#   HID_CHECK="..."                         check_run.py's hid/hogp options; {{marker}} is replaced here and in MARKER
#                                           (e.g. "--hid-run 1:finished --cmdline tdongle_hid={{marker}}")
# Each run varies the card's jitter and pauses (seeded). Results: ~/td-sim/runs/<stamp>/run<N>/{result.txt,
# trace.txt, sim.log, serial.log, screen-*.png}. Uses a usb-redir QEMU module unpacked under ~/td-sim/root.
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
runs="${1:-1}"
iso="${ISO:-$HOME/td-sim/iso/debian-13.7.0-amd64-netinst.iso}"
tools_img="${TOOLS_IMG:-$HOME/td-sim/tools.img}"
tools_mode="${TOOLS:-off}"
secs="${SECS:-600}"   # at most per boot; a boot ends ~25 s after the OS takes the device over
ovmf="${OVMF:-/usr/share/edk2/x64}"
base="$HOME/td-sim/runs/$(date +%Y%m%d-%H%M%S)"
export QEMU_MODULE_DIR="$HOME/td-sim/root/usr/lib/qemu" LD_LIBRARY_PATH="$HOME/td-sim/root/usr/lib"
sim_bin="${SIM:-$here/sim_dongle}"   # SIM=PATH: another build of the simulator (default: the one build.sh makes)
[ -x "$sim_bin" ] || bash "$here/build.sh"
[ -x "$sim_bin" ] || { echo "run.sh: no simulator at $sim_bin" >&2; exit 1; }
pauses=(0 2000 20000 2000 0 50000)   # card pauses per million requests
# A HID script for one run: {{marker}} is the run's marker; a line {{marker_chars}} becomes a STRING and a DELAY 250 for
# each character of the marker, so a stop can land inside the marker.
expand_script() {
  python3 -I - "$1" "$2" "$3" <<'PY'
import sys
src, dst, marker = sys.argv[1:4]
text = open(src).read().replace('{{marker}}', marker)
text = text.replace('{{marker_chars}}\n', ''.join('STRING %s\nDELAY 250\n' % c for c in marker))
open(dst, 'w').write(text)
PY
}
passed=0
for i in $(seq 1 "$runs"); do
  d="$base/run$i"
  mkdir -p "$d"
  cp "$ovmf/OVMF_VARS.4m.fd" "$d/vars.fd"
  ppm=${pauses[$(( (i - 1) % ${#pauses[@]} ))]}
  tools_on=0
  case "$tools_mode" in
    on) tools_on=1 ;;
    alt) if [ $(( i % 2 )) -eq 1 ]; then tools_on=1; fi ;;
  esac
  extra=()
  if [ "$tools_on" -eq 1 ]; then extra=(--tools-image "$tools_img"); fi
  if [ -n "${ANSWER_IMG:-}" ]; then extra+=(--answer-image "$ANSWER_IMG"); fi
  if [ -n "${ANSWER_SET:-}" ]; then
    extra+=(--answer-dir "${ANSWER_DIR:-$HOME/td-sim/answers}" --answer-set "$ANSWER_SET")
    if [ -n "${ANSWER_VALUES:-}" ]; then extra+=(--answer-values "$ANSWER_VALUES"); fi
  fi
  drive=(--settle "${SETTLE:-25}")
  judge=()
  if [ -n "${KERNEL:-}" ]; then judge+=(--kernel "$KERNEL"); fi
  for initrd in ${INITRD:-}; do judge+=(--initrd "$initrd"); done
  if [ -n "${GRUB_APPEND:-}" ]; then
    drive+=(--grub-append "$GRUB_APPEND" --grub-entry "${GRUB_ENTRY:-0}" --grub-line "${GRUB_LINE:-3}")
  elif [ -n "${GRUB_UP:-}" ]; then
    drive+=(--grub-up "$GRUB_UP")
  fi
  if [ -n "${GRUB_AT:-}" ]; then drive+=(--grub-at "$GRUB_AT"); fi
  marker=""
  if [ -n "${HID_PLAN:-}" ]; then
    marker="TDH$(python3 -c 'import secrets, string, sys
a = string.ascii_letters + string.digits + "-_.:+@"
print("".join(secrets.choice(a) for _ in range(int(sys.argv[1]))))' "${HID_MARKER_LEN:-16}")"
    echo "$marker" > "$d/marker.txt"
    extra+=(--hid-control "$d/hid.sock")
    drive+=(--hid-control "$d/hid.sock")
    IFS=';' read -ra steps <<< "$HID_PLAN"
    for step in "${steps[@]}"; do
      [ -n "$step" ] || continue
      step="${step//\{\{marker\}\}/$marker}"
      at="${step%%:*}" command="${step#*:}"
      if [ "${command%% *}" = run ]; then
        name="${command#run }"
        expand_script "$here/hid/$name" "$d/$name" "$marker"
        command="run $d/$name"
      fi
      drive+=(--hid "$at:$command")
    done
  fi
  mark="${MARKER:-}"
  mark="${mark//\{\{marker\}\}/$marker}"
  if [ -n "$mark" ]; then
    drive+=(--marker "$mark")
    judge+=(--marker "$mark")
  fi
  if [ -n "$mark" ] || [ -n "${HID_PLAN:-}" ]; then drive+=(--serial "$d/serial.log"); fi
  judge+=(--serial "$d/serial.log")   # the serial checks (markers, kernel command line, HID devices) read it
  hid_check="${HID_CHECK:-}"
  for c in ${hid_check//\{\{marker\}\}/$marker}; do judge+=("$c"); done
  "$sim_bin" --socket "$d/usb.sock" --image "$iso" --seconds $((secs + 60)) --trace "$d/trace.txt" \
    --seed "$i" --pause-ppm "$ppm" ${extra[@]+"${extra[@]}"} ${SIMFLAGS:-} > "$d/sim.log" 2>&1 &
  simpid=$!
  for _ in $(seq 1 100); do [ -S "$d/usb.sock" ] && break; sleep 0.1; done
  if ! kill -0 "$simpid" 2>/dev/null || [ ! -S "$d/usb.sock" ]; then  # a harness fault, not a device result: stop here
    echo "run $i: ABORT the simulator is not listening on $d/usb.sock; sim.log:" >&2
    tail -5 "$d/sim.log" >&2
    kill "$simpid" 2>/dev/null || true
    echo "SUMMARY aborted at run $i ($passed passed before it); runs in $base"
    exit 1
  fi
  qemu-system-x86_64 -machine q35,accel=kvm -cpu host -m "${MEM:-2048}" -smp 2 -nodefaults -vga std -display none \
    -drive if=pflash,format=raw,readonly=on,file="$ovmf/OVMF_CODE.4m.fd" \
    -drive if=pflash,format=raw,file="$d/vars.fd" \
    -device qemu-xhci,id=xhci -chardev socket,id=ud,path="$d/usb.sock" -device usb-redir,chardev=ud,bus=xhci.0 \
    -serial file:"$d/serial.log" -monitor unix:"$d/mon.sock",server=on,wait=off -no-reboot \
    > "$d/qemu.log" 2>&1 &
  qemupid=$!
  python3 "$here/drive_vm.py" --monitor "$d/mon.sock" --seconds "$secs" --screens "$d" --watch "$d/sim.log" \
    "${drive[@]}" || true
  wait "$qemupid" || true
  wait "$simpid" || true
  if python3 "$here/check_run.py" --iso "$iso" --trace "$d/trace.txt" --sim-log "$d/sim.log" \
       ${judge[@]+"${judge[@]}"} > "$d/result.txt"; then
    passed=$((passed + 1))
  fi
  answer="${ANSWER_SET:-${ANSWER_IMG:+image}}"
  echo "run $i (pauses $ppm ppm, tools disk $tools_on, answer disk ${answer:-off}${marker:+, marker $marker}): $(tail -1 "$d/result.txt")"
done
echo "SUMMARY $passed/$runs passed; runs in $base"

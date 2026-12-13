#!/usr/bin/env python3
"""Mode 3 heap measurement, unattended on an unlocked Mac.
It does not flash: flash the measurement firmware (tools/flash.sh PORT --ble-measure), run this, flash
the normal firmware back (tools/flash.sh PORT) and run this again with --firmware normal, which checks that the
normal firmware runs and gives the baseline in the same state. Nothing is written to the TF card; no HID input.

  measure_ble_heap.py --firmware measure|normal [--samples 7] [--interval 10] [--dry-run]

The worst normal state in daily use: a phone connected (bonded, encrypted; this Mac plays the phone
through tools/make_ble_app.sh, as the batch's heap step does), the optical drive with td-sample.iso on LUN 0, the
answer disk presented on LUN 1, the tools disk shown on LUN 2, HID idle. Steps:
  1. Start: `status`, `ble`; stops before changing anything unless the dongle can be put back exactly: no answer or
     tools change pending, the power-on records (`boot next`, `answer next`) are what is presented, no writable LUN,
     HID idle, no Bluetooth central connected. `answers` lists the measurement set and `answer show` matches the local
     copy; the values it already has are kept as they are.
  2. Values: the measurement set examples/answers/ubuntu-autoinstall needs two, both non-secret: disk=vda (never a
     real disk on a target) and password_hash, a placeholder that is no password hash. Only a value the set does not
     have yet is stored. A set whose required values include a secret is refused before anything is sent.
  3. tools on; answer on <set>; mount td-sample.iso (read-only, so the power-on image follows it).
  4. reboot: the dongle comes up in that state from its power-on records, as at a normal power-on, so the heap has
     no history from the switches; status must show all three disks and macOS must mount them.
  5. make_ble_app.sh --heap --samples N --interval S: connect, subscribe, then N readings of the heap lines and the
     ble line over USB while the link is held, each followed by a ping over Bluetooth; one `measurement:` line.
  6. Always, also after a failure: the answer disk, the tools setting and LUN 0 as found (so the power-on image and
     the power-on answer disk are as they were), and every value this run stored cleared (`answer set <set>
     <key>=`). The dongle is not rebooted again: the next power-on presents what it presented before step 3.
"""
import argparse
import subprocess
import sys
from pathlib import Path

import answer_render

ROOT = Path(__file__).resolve().parent.parent
SET_DIR = ROOT / 'examples' / 'answers' / 'ubuntu-autoinstall'
# The measurement set's required values: none is a secret, none is a real disk or a usable password hash.
PLACEHOLDERS = {'disk': 'vda', 'password_hash': 'measurement.only'}
ISO = 'td-sample.iso'
FIRMWARE = {'measure': 'build.nosync/ble-measure-firmware (central, observer, GATT client, 3 connections)',
            'normal': 'build.nosync (peripheral only, 1 connection)'}


def required_values(s):
    """{key: value} the set needs, from PLACEHOLDERS; refused when a required variable is a secret or has none."""
    out = {}
    for v in s['vars']:
        if v['default'] is not None:
            continue
        if v['kind'] == 'secret':
            raise SystemExit('FAIL %s needs the secret %s; this measurement sends no secret' % (SET_DIR.name, v['key']))
        if v['key'] not in PLACEHOLDERS:
            raise SystemExit('FAIL %s needs %s, which has no placeholder here' % (SET_DIR.name, v['key']))
        answer_render.check_value(v, PLACEHOLDERS[v['key']])
        out[v['key']] = PLACEHOLDERS[v['key']]
    return out


def plan(args):
    return [
        '1. status, ble: nothing pending, power-on records = what is presented, no writable LUN, HID idle, no central',
        '2. answer set %s <key>=<placeholder> for each required value the set does not have yet' % SET_DIR.name,
        '3. tools on; answer on %s; mount %s' % (SET_DIR.name, ISO),
        '4. reboot; status: LUN 0 %s restored, answer disk on LUN 1 at power-on, tools disk on LUN 2; macOS mounts all'
        % ISO,
        '5. make_ble_app.sh --heap --samples %d --interval %g: link held, readings over USB, one `measurement:` line'
        % (args.samples, args.interval),
        '6. always: answer disk, tools setting, LUN 0 and the power-on image as found; stored values cleared',
    ]


# ---- device: the other regressions' helpers, imported only for a device run ----

def load_device_helpers():
    global ask, check, pairs, va, vb, vi
    import verify_answers as va
    import verify_boot as vb
    import verify_images as vi
    va.load_device_helpers()
    from verify_usb import ask, check, pairs  # noqa: F401


def snapshot():
    """What step 6 puts back: the power-on image (`boot next`), LUN 0, the answer disk and its record, the tools
    setting."""
    s = va.state()
    b = vb.state()
    return {'boot_next': b['boot'].get('next'), 'lun0': b['lun0'].get('id'), 'answer': s['answer'], 'tools': s['tools'],
            'luns': s['luns'], 'hid': pairs(next((l for l in s['lines'] if l.startswith('hid state=')), ''))}


def start_state(values):
    print('1. Start state', flush=True)
    start = snapshot()
    a, t = start['answer'], start['tools']
    print('   power-on image %s, LUN 0 %s; answer set=%s next=%s; tools setting=%s shown=%s' % (
        start['boot_next'], start['lun0'], a.get('set'), a.get('next'), t.get('setting'), t.get('shown')), flush=True)
    check('no answer change pending', a.get('pending') == '0', str(a))
    check('the answer record is what is presented (so it can be put back)', a.get('next') == a.get('set'), str(a))
    check('no tools change pending', t.get('pending') == '0' and t.get('setting') in ('on', 'off'), str(t))
    nxt = start['boot_next']
    check('the power-on image is what LUN 0 presents (so it can be put back)', nxt not in (None, 'unknown') and
          start['lun0'] == ('builtin' if nxt == 'none' else nxt), '%s / %s' % (nxt, start['lun0']))
    check('no writable LUN', all(l.get('rw') == '0' for l in start['luns'].values()), str(start['luns']))
    check('HID idle', start['hid'].get('state') == 'idle', str(start['hid']))
    ble = pairs(next((l for l in ask('ble') if l.startswith('ble advertising=')), ''))
    check('Bluetooth advertising, no central connected', ble.get('advertising') == '1' and ble.get('connected') == '0',
          str(ble))
    listed = va.find_set(SET_DIR.name)
    check('measurement set on the card: /tdongle/answers/' + SET_DIR.name, bool(listed) and listed.get('dir') == '1',
          str(listed))
    s = answer_render.parse((SET_DIR / 'answer.json').read_bytes())
    lines = va.show(SET_DIR.name)
    diffs = va.manifest_differences(lines, s)
    check('the card\'s set matches the local answer.json', not diffs, 'differs in: ' + ', '.join(diffs))
    have = {k for k, v in va.parse_show(lines)[2].items() if v.get('set') == '1'}
    missing = [k for k in values if k not in have]
    print('   values the set has: %s (kept); to store: %s' % (', '.join(sorted(have)) or 'none',
                                                             ', '.join(missing) or 'none'), flush=True)
    return start, missing


def store(values, missing, stored):
    print('2. Values', flush=True)
    for key in missing:
        cmd = va.set_command(SET_DIR.name, key, values[key])
        vi.wait_idle()
        stored.append(key)  # cleared at the end even if the reply is lost
        lines = ask(cmd, timeout=25)
        result = [l for l in lines if l.startswith('answer set ') or l.startswith('error')]
        check('%s stored (placeholder, not a secret)' % key, result == ['answer set ESP_OK'], str(result))


def worst_state():
    print('3. tools on, answer disk, optical image', flush=True)
    vb.tools_switch(True)
    if va.state()['answer'].get('set') != SET_DIR.name:
        va.present(SET_DIR.name)
    vi.eject_all()
    err, detail = vi.mount(ISO)
    check('mounted ' + ISO, err == 'ESP_OK' and 'mounted cd-rom ro' in detail, detail)
    check('the power-on image follows it', vb.state()['boot'].get('next') == ISO)
    print('4. Reboot into that state', flush=True)
    vb.reboot()
    s, b = va.state(), vb.state()
    check('LUN 0 is the drive with %s, restored at power-on' % ISO, b['lun0'].get('type') == 'cdrom' and
          b['lun0'].get('id') == ISO and b['boot'].get('restored') == ISO, str(b))
    a = s['answer']
    check('answer disk %s on LUN 1 at power-on' % SET_DIR.name, a.get('set') == SET_DIR.name and a.get('shown') == '1'
          and a.get('lun') == '1' and a['detail'].endswith(': shown at power-on'), str(a))
    check('tools disk shown on LUN 2 of 3', s['tools'].get('shown') == '1' and
          s['luns'].get(2, {}).get('type') == 'tools' and s['count'] == '3', str(s['luns']))
    for product in ('Virtual DVD-ROM', va.PRODUCT, 'T-Dongle tools'):  # the computer reads them as at a real start
        vi.wait_media(product, 30)


def measure(args):
    print('5. Heap with the phone link held: %d readings, %g s apart' % (args.samples, args.interval), flush=True)
    run = subprocess.run(['bash', str(ROOT / 'tools' / 'make_ble_app.sh'), '--heap', '--samples', str(args.samples),
                          '--interval', str(args.interval)], capture_output=True, text=True, timeout=700)
    out = (run.stdout + run.stderr).splitlines()
    found = [l for l in out if l.startswith('measurement: ')]
    for line in out:
        if line.startswith('measurement: '):
            continue  # printed once below, with the firmware named
        print(line, flush=True)
    check('heap read %d times with the Bluetooth link held (make_ble_app.sh --heap)' % args.samples,
          run.returncode == 0 and len(found) == 1, 'exit %d' % run.returncode)
    s, b = va.state(), vb.state()
    check('the state held through the measurement', b['lun0'].get('id') == ISO and
          s['answer'].get('set') == SET_DIR.name and s['tools'].get('shown') == '1', str({'lun0': b['lun0']}))
    return 'measurement: firmware=%s, %s; %s' % (args.firmware, FIRMWARE[args.firmware], found[0][len('measurement: '):])


def restore(start, stored):
    """Step 6: the answer disk, the tools setting and LUN 0 with its power-on image as found; then no value this run
    stored left in NVS (even if putting the state back failed)."""
    try:
        print('6. Restore', flush=True)
        want = start['answer'].get('set')
        now = va.state()['answer'].get('set')
        if want == 'none' and now != 'none':
            va.remove()
        elif want != 'none' and now != want:
            va.present(want)
        vb.tools_switch(start['tools'].get('setting') == 'on')
        nxt, b = start['boot_next'], vb.state()
        if b['boot'].get('next') != nxt or b['lun0'].get('id') != start['lun0']:
            if nxt == 'none':
                va.umount_builtin()  # the power-on record follows LUN 0: none
            else:
                vi.eject_all()
                err, detail = vi.mount(nxt)  # read-only: the power-on record follows it
                check('LUN 0 put back: ' + nxt, err == 'ESP_OK', detail)
        end = snapshot()
        check('power-on image, LUN 0, answer disk and its record, tools setting as at the start',
              end['boot_next'] == nxt and end['lun0'] == start['lun0'] and
              end['answer'].get('set') == want and end['answer'].get('next') == start['answer'].get('next') and
              end['tools'].get('setting') == start['tools'].get('setting'),
              str({k: end[k] for k in ('boot_next', 'lun0', 'answer', 'tools')}))
    finally:
        va.clear_values(SET_DIR.name, stored)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--firmware', required=True, choices=sorted(FIRMWARE),
                    help='which firmware the lead flashed (named in the measurement line; not read from the dongle)')
    ap.add_argument('--samples', type=int, default=7, help='readings while the link is held (2..20)')
    ap.add_argument('--interval', type=float, default=10.0, help='seconds between readings (0..60)')
    ap.add_argument('--dry-run', action='store_true', help='print the plan; touch nothing')
    args = ap.parse_args()
    if not 2 <= args.samples <= 20 or not 0 <= args.interval <= 60:
        ap.error('samples must be 2..20 and interval 0..60')
    s = answer_render.parse((SET_DIR / 'answer.json').read_bytes())
    values = required_values(s)  # before anything is sent: no secret, a placeholder for every required value
    answer_render.render(str(SET_DIR), values)  # the set renders with them, as the dongle will
    if args.dry_run:
        print('Dry run: nothing is sent to the dongle and no disk is touched.')
        print('Firmware: %s (%s)' % (args.firmware, FIRMWARE[args.firmware]))
        print('Answer set %s: %s' % (SET_DIR.name, ', '.join('%s=%s' % kv for kv in sorted(values.items()))))
        for line in plan(args):
            print('  ' + line)
        return 0
    load_device_helpers()
    check('v0.7 console', 'pong td-usb-tool/0.7' in ask('ping'))
    vi.wait_idle()
    start, missing = start_state(values)  # stops here, before any change, if the dongle cannot be put back exactly
    stored = []
    try:
        store(values, missing, stored)
        worst_state()
        line = measure(args)
    finally:
        restore(start, stored)
    print(line, flush=True)
    return 0


if __name__ == '__main__':
    sys.exit(main())

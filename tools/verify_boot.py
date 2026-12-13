#!/usr/bin/env python3
"""Device check for the power-on image and the tools disk (v0.6), unattended on an unlocked Mac. Nothing is written
to the card; no HID input is sent. Run it after the other regressions: it ends with the built-in disk presented, the
power-on image cleared and the tools disk shown.

  verify_boot.py snapshot FILE             save the flight recorder's counters (at the start of a batch)
  verify_boot.py run [--iso ID] [--snapshot FILE]

`run` checks, in order:
  1. power-on image: `boot clear`; mount the ISO (read-only, so the record follows it); eject on the Mac and
     `reboot`: the dongle presents the ISO again before USB starts (`boot restored=`, `boot result=ESP_OK`, LUN 0
     the drive). `boot clear`, eject, `reboot`: the built-in disk again, nothing restored.
  2. tools disk (product `T-Dongle tools`; LUN 1, or LUN 2 while the answer disk is presented): the TDTOOLS volume
     holds exactly the files tools/gen_tools.py builds, byte for byte, and refuses writes; `tools off` hides it, `tools on` shows it again (each after the Mac
     ejected every disk, so the change applies at once).
  3. with --snapshot: no phase error, medium error, Mass Storage Reset or invalid CBW since the snapshot, and
     every stall cleared by the host (`trace live` counters; they survive the reboots). Bus resets are printed.
At the end the user's own power-on image and tools setting are put back: as the snapshot recorded them (taken
before the other regressions changed them), or as found at the start of `run`.
"""
import argparse
import errno
import json
import re
import time
from pathlib import Path

import gen_tools
from verify_usb import ask, check, wait_port
from verify_images import eject_all, lun0, media, mount, pairs, wait_idle, wait_media

COUNTERS = ('cmds', 'failed', 'phase', 'stalls', 'medium', 'msr', 'clears', 'resets', 'bad', 'max_ms')
LIVE = re.compile(r'^trace live ' + ' '.join(k + r'=(\d+)' for k in COUNTERS) + '$')
ANOMALIES = ('phase', 'medium', 'msr', 'bad')  # the flight recorder's own anomaly kinds (td_trace.h), as in check_run.py


def counters():
    lines = ask('trace', timeout=20)
    for line in lines:
        m = LIVE.match(line)
        if m:
            return dict(zip(COUNTERS, (int(v) for v in m.groups())))
    raise RuntimeError('no `trace live` counters in the reply: ' + repr(lines[-3:]))


def state():
    """The status lines this check reads: boot, tools, active, LUN 0."""
    lines = ask('status')
    first = lambda prefix: next((l for l in lines if l.startswith(prefix)), '')  # noqa: E731
    boot = pairs(first('boot next='))
    boot.update(pairs(first('boot result=')))
    boot['detail'] = first('boot detail=')[len('boot detail='):]
    return {'boot': boot, 'tools': pairs(first('tools ')), 'active': pairs(first('active ')).get('profile'),
            'lun0': pairs(first('lun 0 '))}


def wire(image_id):
    return image_id.replace(' ', '|')


def reboot():
    eject_all()  # the dongle restarts only while the computer holds no disk
    lines = ask('reboot', disconnect=True)  # the reset cuts the reply off
    check('reboot accepted', not any(l.startswith('error') for l in lines), repr(lines))
    time.sleep(3)  # the old port must be gone before the new one is looked for
    wait_port(40)  # USB comes back once the power-on restore is decided (the worker may take up to 15 s)
    wait_idle(30)


def boot_clear():
    lines = ask('boot clear')
    check('boot clear', 'boot clear ESP_OK' in lines, repr(lines))
    wait_idle()


def power_on_image(iso):
    print('Power-on image', flush=True)
    boot_clear()
    eject_all()
    err, detail = mount(iso)
    check('mounted ' + iso, err == 'ESP_OK', detail)
    wait_media('Virtual DVD-ROM', 30)
    s = state()
    check('the record follows the read-only mount', s['boot'].get('next') == wire(iso), repr(s['boot']))
    reboot()
    s = state()
    check('presented again at power-on', s['boot'].get('restored') == wire(iso) and
          s['boot'].get('result') == 'ESP_OK' and s['active'] == wire(iso), repr(s))
    check('LUN 0 is the drive with that disc', s['lun0'].get('type') == 'cdrom' and s['lun0'].get('id') == wire(iso),
          repr(s['lun0']))
    wait_media('Virtual DVD-ROM', 30)
    boot_clear()
    s = state()
    check('boot clear forgets the record, the disc stays', s['boot'].get('next') == 'none' and
          s['active'] == wire(iso), repr(s))
    reboot()
    s = state()
    check('built-in disk at power-on, nothing restored', s['boot'].get('next') == 'none' and
          s['boot'].get('restored') == 'none' and s['active'] == 'builtin' and s['lun0'].get('id') == 'builtin',
          repr(s))
    wait_media('Readonly profile', 30)


def tools_files():
    item = wait_media('T-Dongle tools', 30)
    root = Path(item['MountPoint'])
    check('tools volume label', item.get('VolumeName') == 'TDTOOLS', str(item.get('VolumeName')))
    want = gen_tools.files()
    have = sorted(p.name for p in root.iterdir() if not p.name.startswith('.'))
    check('tools disk holds the generated files', have == sorted(want), repr(have))
    for name, data in sorted(want.items()):
        check('tools ' + name + ' byte-exact', (root / name).read_bytes() == data)
    try:
        with (root / 'TD_WRITE_TEST.TXT').open('xb') as f:
            f.write(b'write-protection test\n')
    except OSError as e:
        check('tools disk refuses writes', e.errno in (errno.EROFS, errno.EACCES, errno.EPERM), str(e))
    else:
        raise RuntimeError('FAIL: the tools disk is writable')


def tools_switch(on):
    word = 'on' if on else 'off'
    t = state()['tools']
    if t.get('setting') == word and t.get('pending') == '0' and t.get('shown') == ('1' if on else '0'):
        # Already so: nothing re-enumerates, so nothing may be ejected either (an ejected disk stays ejected).
        check('tools ' + word + ' already', True)
        if on:
            tools_files()
        return
    eject_all()  # with no disk held the change re-enumerates USB at once
    lines = ask('tools ' + word, disconnect=True)
    check('tools ' + word + ' not refused', not any(l.startswith('tools ' + word + ' ESP_ERR') or l.startswith('error')
                                                     for l in lines), repr(lines))
    time.sleep(3)
    end = time.monotonic() + 20
    while True:
        t = state()['tools']
        if t.get('setting') == word and t.get('pending') == '0' and t.get('shown') == ('1' if on else '0'):
            break
        if time.monotonic() > end:
            check('tools ' + word + ' applied', False, repr(t))
        time.sleep(.5)
    check('tools ' + word + ' applied', True)
    if on:
        tools_files()
    else:
        end = time.monotonic() + 15
        while media('T-Dongle tools') and time.monotonic() < end:
            time.sleep(.5)
        check('the Mac no longer sees the tools disk', media('T-Dongle tools') is None)


def tools_disk():
    print('Tools disk', flush=True)
    print('  setting before:', state()['tools'].get('setting'), flush=True)
    tools_switch(True)  # the default, shown (a `tools off` left from before is undone here)
    tools_switch(False)
    tools_switch(True)


def put_back(saved):
    """The checks (and a batch's regressions before them) changed the user's power-on image and tools setting; put
    both back as the snapshot found them."""
    if saved.get('tools') == 'off':
        tools_switch(False)
    prev = saved.get('boot_next')
    if prev and prev not in ('none', 'unknown'):
        eject_all()
        err, detail = mount(prev)  # a read-only mount: the record follows it
        check('power-on image put back: ' + prev, err == 'ESP_OK' and state()['boot'].get('next') == prev, detail)


def anomalies_since(base):
    now = counters()
    if any(now[k] < base[k] for k in ('cmds', 'phase', 'stalls', 'medium', 'msr', 'bad')):
        check('flight recorder kept its counters (no power loss during the batch)', False, repr((base, now)))
    delta = {k: now[k] - base[k] for k in COUNTERS if k != 'max_ms'}
    print('  trace since the snapshot:', ' '.join('%s=%d' % kv for kv in delta.items()), 'max_ms=%d' % now['max_ms'],
          flush=True)
    check('no phase error, medium error, Mass Storage Reset or invalid CBW',
          not any(delta[k] for k in ANOMALIES), repr({k: delta[k] for k in ANOMALIES}))
    # A stall ends a failed command's data phase (Bulk-Only); the host must clear every one it sees.
    check('every stall recovered by the host (clear halt)', delta['stalls'] == delta['clears'],
          'stalls=%d clears=%d' % (delta['stalls'], delta['clears']))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest='cmd', required=True)
    snap = sub.add_parser('snapshot')
    snap.add_argument('file')
    run = sub.add_parser('run')
    run.add_argument('--iso', default='td-sample.iso', help='a .iso image id on the card')
    run.add_argument('--snapshot', help='a file written by `snapshot` at the start of the batch')
    args = ap.parse_args()
    check('v0.7 console', 'pong td-usb-tool/0.7' in ask('ping'))
    if args.cmd == 'snapshot':  # with the user's own settings, before the regressions change them
        s = state()
        Path(args.file).write_text(json.dumps({'trace': counters(), 'boot_next': s['boot'].get('next'),
                                               'tools': s['tools'].get('setting')}))
        print('snapshot saved; power-on image %s, tools %s' % (s['boot'].get('next'), s['tools'].get('setting')),
              flush=True)
        return
    if args.snapshot:
        saved = json.loads(Path(args.snapshot).read_text())
    else:
        s = state()
        saved = {'boot_next': s['boot'].get('next'), 'tools': s['tools'].get('setting')}
    try:
        power_on_image(args.iso)
        tools_disk()
        if args.snapshot:
            anomalies_since(saved['trace'])
    finally:
        put_back(saved)  # the user's settings come back even when a check failed
    l, heap = lun0()
    print('  ', heap, flush=True)
    print('All power-on image and tools disk checks passed', flush=True)


if __name__ == '__main__':
    main()

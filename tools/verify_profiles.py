#!/usr/bin/env python3
"""Device regression for TF demo profiles. Needs initialized demos and an unlocked macOS host.

No writes to TF, no real HID input. Ejects only the identified generated profile disk.
"""
import argparse
import errno
import hashlib
import json
from pathlib import Path
import subprocess
import time

from verify_usb import ask, check, check_hid_gate, dongle_disk_rows, plist, eject_tools

ROOT = Path(__file__).resolve().parent.parent


def disk():
    """The dongle's profile disk: the built-in disk (from flash), or a legacy package, which the firmware publishes
    streamed read-only from the card since v0.6 (product 'Card image disk')."""
    rows = plist('diskutil', 'list', '-plist', 'external', 'physical')
    found = []
    for row in dongle_disk_rows(rows):
        info = plist('diskutil', 'info', '-plist', row['DeviceIdentifier'])
        if (info.get('VolumeName') == 'TDPROFILE' and info.get('Size') in (65536, 131072) and
                info.get('MediaName') in ('Readonly profile', 'Card image disk') and info.get('BusProtocol') == 'USB' and
                not info.get('Internal', True)):
            found.append(info)
    if len(found) > 1:
        raise RuntimeError('Ambiguous profile media; refusing disk operations')
    return found[0] if found else None


def wait_disk():
    end = time.monotonic() + 12
    while time.monotonic() < end:
        item = disk()
        if item and item.get('MountPoint'):
            return item
        time.sleep(.2)
    raise RuntimeError('Profile did not mount; keep macOS unlocked')


def wait_prepared(name):
    end = time.monotonic() + 12
    while time.monotonic() < end:
        status = '\n'.join(ask('profile'))
        if 'busy=0' in status:
            check('selected snapshot ' + name, 'selected=' + name in status and
                  'prepared=1' in status and 'result=ESP_OK' in status, status)
            return
        time.sleep(.2)
    raise RuntimeError('Snapshot load timed out')


def verify_files(item, name):
    check('read-only media ' + name, item.get('WritableMedia') is False and item.get('WritableVolume') is False)
    package = ROOT / 'build.nosync/profile-packages' / name
    manifest = json.loads((package / 'profile.json').read_text())
    check('selected media capacity', item['Size'] == manifest['size'])
    mount = Path(item['MountPoint'])
    expected = ROOT / 'examples/profiles' / name
    check('expected config names', {p.name for p in mount.iterdir()} == {p.name for p in expected.iterdir()})
    for p in expected.iterdir():
        actual = (mount / p.name).read_bytes()
        check(name + '/' + p.name, actual == p.read_bytes(), hashlib.sha256(actual).hexdigest())
    try:
        with (mount / 'TD_WRITE_TEST.TXT').open('xb') as out:
            out.write(b'write-protection test\n')
    except OSError as e:
        check('profile write refused', e.errno in (errno.EROFS, errno.EPERM, errno.EACCES))
    else:
        raise RuntimeError('Unexpected writable profile')


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--cycles', type=int, default=3)
    args = ap.parse_args()
    check('v0.7 console', any('td-usb-tool/0.7' in line for line in ask('ping')))
    ask('scan')
    end = time.monotonic() + 10
    while time.monotonic() < end:
        catalog = '\n'.join(ask('profiles'))
        if 'busy=0' in catalog:
            break
        time.sleep(.2)
    check('both TF samples catalogued', 'id=demo-a ' in catalog and 'id=demo-b ' in catalog, catalog)
    for _ in range(args.cycles):
        for name in ('demo-a', 'demo-b'):
            check('select ' + name, 'select ESP_OK' in ask('select ' + name))
            wait_prepared(name)
            current = disk()
            if current:
                before = (Path(current['MountPoint'])/'README.TXT').read_bytes()
                check('mounted activation refused', 'activate ESP_ERR_INVALID_STATE' in ask('activate'))
                check('mounted contents unchanged', (Path(current['MountPoint'])/'README.TXT').read_bytes() == before)
                subprocess.run(['diskutil', 'eject', current['DeviceIdentifier']], check=True, capture_output=True)
                time.sleep(.2)
            eject_tools()
            check('host eject visible', any('ejected=1' in line for line in ask('status')))
            lines = ask('activate', disconnect=True)
            print('activation', name, lines, flush=True)
            item = wait_disk()
            published = 'profile:' + name  # a legacy package is published streamed from the card, under its image id
            check('active identity ' + name, any('active=' + published + ' ' in line for line in ask('profile')))
            verify_files(item, name)
            check('unknown selection rejected', 'select ESP_ERR_NOT_FOUND' in ask('select missing-profile'))
            check('active image retained after rejected selection',
                  any('active=' + published + ' ' in line for line in ask('profile')))
    check_hid_gate()
    print('PASS TF profile packages verified, streamed and switched safely; no TF writes or real HID input')


if __name__ == '__main__':
    main()

#!/usr/bin/env python3
"""macOS device checks for CDC, read-only generated MSC and the gated HID interface; never sends real keys."""
import argparse
import errno
import hashlib
import plistlib
from pathlib import Path
import runpy
import subprocess
import time
import serial
from serial.tools import list_ports

ROOT = Path(__file__).resolve().parent.parent
VID, PID = 0x303a, 0x4010


def wait_port(seconds=15):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        ports = [p.device for p in list_ports.comports() if (p.vid, p.pid) == (VID, PID)]
        if len(ports) == 1:
            return ports[0]
        if len(ports) > 1:
            raise RuntimeError('More than one tool dongle; refusing ambiguous target')
        time.sleep(.2)
    raise RuntimeError('Composite CDC did not appear')


def done_matches(cmd, line):
    """Whether line is the end line of the reply to cmd, `#done <echo>`, by the one rule every client applies
    (main/commands.h, command_done_echo; the shared cases in tests/echo_cases.tsv): the echo is the command itself, or
    P + '*' where the command starts with P. The firmware decides how much it echoes from its command table (an answer
    value, typed text and keys never come back), so a client needs no per-command knowledge. The one copy of the rule
    in tools/ (verify_ble and verify_answers import it)."""
    if not line.startswith('#done '):
        return False
    echo = line[len('#done '):]
    return echo == cmd or (echo.endswith('*') and cmd.startswith(echo[:-1]))


def ask(cmd, timeout=8, disconnect=False):
    port = wait_port()
    with serial.Serial(port, 115200, timeout=.1) as s:
        s.reset_input_buffer()
        s.write((cmd + '\n').encode())
        s.flush()
        lines, buf = [], b''
        end = time.monotonic() + timeout
        try:
            while time.monotonic() < end:
                buf += s.read(4096)
                while b'\n' in buf:
                    text, buf = buf.split(b'\n', 1)
                    text = text.decode('ascii', 'replace').rstrip('\r')
                    lines.append(text)
                    if done_matches(cmd, text):
                        return lines
        except serial.SerialException:
            if disconnect:
                return lines
            raise
    if disconnect:
        return lines
    raise RuntimeError('No completed reply for ' + cmd + ': ' + str(lines))


def plist(*cmd, timeout=30):
    """A diskutil (or similar) query parsed from its plist output. Bounded, but not tight: just after the dongle is
    plugged in, macOS is still mounting its disks and diskutil can take more than 5 s to answer."""
    try:
        result = subprocess.run(cmd, capture_output=True, check=True, timeout=timeout)
    except subprocess.TimeoutExpired as exc:
        raise RuntimeError(f'{cmd[0]} query timed out after {timeout}s') from exc
    return plistlib.loads(result.stdout)


DONGLE_MAX_BYTES = 64 << 30  # every medium the dongle presents is far smaller (a DVD image is under 9 GB)


def dongle_disk_rows(rows=None):
    """The Mac's whole external disks small enough to be the dongle's. Larger disks (backup drives) are never asked:
    a spun-down hard disk can take longer than the query timeout to answer `diskutil info`."""
    if rows is None:
        rows = plist('diskutil', 'list', '-plist', 'external', 'physical')
    return [r for r in rows.get('AllDisksAndPartitions', []) if r.get('Size', 0) <= DONGLE_MAX_BYTES]


# The dongle's disks by INQUIRY product (macOS MediaName): LUN 0's three kinds, the tools disk, the answer disk.
# The one list every check uses (verify_images imports it).
PRODUCTS = ('Readonly profile', 'Card image disk', 'Virtual DVD-ROM', 'T-Dongle tools', 'T-Dongle answers')


def eject_tools():
    """Eject every disk of the dongle's that the Mac still holds, the tools disk and the answer disk included
    (callers eject LUN 0 first): while any of them is mounted the dongle switches nothing, exactly as for LUN 0."""
    for d in dongle_disk_rows():
        info = plist('diskutil', 'info', '-plist', d['DeviceIdentifier'])
        if info.get('MediaName') in PRODUCTS and info.get('BusProtocol') == 'USB' and not info.get('Internal', True):
            subprocess.run(['diskutil', 'eject', d['DeviceIdentifier']], check=True, capture_output=True, timeout=30)
            time.sleep(.3)


def profile_disk():
    for d in dongle_disk_rows():
        info = plist('diskutil', 'info', '-plist', d['DeviceIdentifier'])
        if (info.get('VolumeName') == 'TDPROFILE' and info.get('Size') == 65536 and
                info.get('BusProtocol') == 'USB' and not info.get('Internal', True) and
                info.get('MediaName') == 'Readonly profile'):
            return info
    return None


def mounted():
    end = time.monotonic() + 10
    while time.monotonic() < end:
        disk = profile_disk()
        if disk and disk.get('MountPoint'):
            return disk
        time.sleep(.3)
    raise RuntimeError('TDPROFILE did not mount; unlock macOS if it auto-ejects USB disks')


def check(name, good, detail=''):
    print(('PASS ' if good else 'FAIL ') + name + (': ' + detail if detail else ''), flush=True)
    if not good:
        raise RuntimeError(name)


# `hidtest` with the HID gate closed (main/main.c cmd_hidtest): a report pressing a key is refused, an all-zero one
# accepted, nothing typed. The one copy in tools/ (verify_profiles, verify_images and verify_hid use check_hid_gate).
HIDTEST_GATED = 'hidtest nonzero=ESP_ERR_INVALID_STATE empty=ESP_OK real_keys=0'


def pairs(line):
    """The key=value words of a reply line."""
    return dict(word.split('=', 1) for word in line.split() if '=' in word)


# A heap measurement's view of the dongle (verify_answers; verify_ble --heap, through tools/ble_app/host.py while the
# Bluetooth link is held): each command and the reply lines kept from it.
HEAP_QUERY = (('status', ('heap ', 'lun ', 'answer set=', 'answer next=', 'tools setting=', 'hid state=')),
              ('ble', ('ble advertising=',)), ('hid', ('hid counters ',)))


def heap_lines(ask=ask):
    out = []
    for cmd, keep in HEAP_QUERY:
        out += [l for l in ask(cmd, timeout=10) if l.startswith(keep)]
    return out


def heap_measurement(lines):
    """({part: pairs}, text) of heap_lines(): the heap, LUN 0, the answer disk, the tools disk, Bluetooth and HID."""
    first = lambda prefix: pairs(next((l for l in lines if l.startswith(prefix)), ''))  # noqa: E731
    f = {'heap': first('heap '), 'lun0': first('lun 0 '), 'answer': first('answer set='),
         'answer_next': first('answer next='), 'tools': first('tools setting='), 'ble': first('ble advertising='), 'hid': first('hid state='),
         'counters': first('hid counters ')}
    g = lambda part, key: f[part].get(key, '?')  # noqa: E731
    text = ('heap free=%s largest=%s min=%s bytes (status heap line); LUN 0 %s %s; answer disk %s on LUN %s '
            '(shown=%s); tools shown=%s; Bluetooth advertising=%s connected=%s encrypted=%s authenticated=%s '
            'bonded=%s; HID state=%s nonzero=%s' % (
                g('heap', 'free'), g('heap', 'largest'), g('heap', 'min'), g('lun0', 'type'), g('lun0', 'id'),
                g('answer', 'set'), g('answer', 'lun'), g('answer', 'shown'), g('tools', 'shown'),
                g('ble', 'advertising'), g('ble', 'connected'), g('ble', 'encrypted'), g('ble', 'authenticated'),
                g('ble', 'bonded'), g('hid', 'state'), g('counters', 'nonzero')))
    return f, text


def heap_summary(samples, seconds):
    """One text for several heap_measurement() samples taken over seconds (verify_ble.py --heap --samples, for
    tools/measure_ble_heap.py): the lowest and highest free heap and largest block, the lowest low-water mark, the
    answer disk's rendered bytes (they are heap too), then the last sample's full text."""
    if not samples:
        raise ValueError('no samples')
    num = lambda f, key: int(f['heap'].get(key, -1))  # noqa: E731
    span = lambda key: (min(num(f, key) for f, _ in samples), max(num(f, key) for f, _ in samples))  # noqa: E731
    last_f, last_text = samples[-1]
    answer = last_f['answer_next']
    return ('samples=%d over %d s: free lowest=%d highest=%d, largest lowest=%d highest=%d, low-water lowest=%d bytes; '
            'answer rendered=%s bytes=%s; last sample: %s' % (
                len(samples), seconds, *span('free'), *span('largest'), span('min')[0], answer.get('rendered', '?'),
                answer.get('bytes', '?'), last_text))


def check_hid_gate(ask=ask):
    """ask: the sender (verify_hid passes its guarded one)."""
    lines = [l for l in ask('hidtest') if not l.startswith('#done ')]
    check('HID gate closed: nonzero report refused, empty accepted', HIDTEST_GATED in lines, ' | '.join(lines))


def interfaces():
    data = plist('ioreg', '-r', '-c', 'IOUSBHostInterface', '-l', '-a')
    found = {}
    def walk(x):
        if isinstance(x, list):
            for z in x:
                walk(z)
        elif isinstance(x, dict):
            if x.get('idVendor') == VID and x.get('idProduct') == PID and 'bInterfaceNumber' in x:
                found[x['bInterfaceNumber']] = (x.get('bInterfaceClass'), x.get('bInterfaceSubClass'),
                                                x.get('bInterfaceProtocol'))
            walk(x.get('IORegistryEntryChildren', []))
    walk(data)
    return found


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--cycles', type=int, default=3)
    a = ap.parse_args()
    check('CDC ping', any(line.startswith('pong td-usb-tool/') for line in ask('ping')))
    info = '\n'.join(ask('info'))
    check('application identity', 'hid=gated' in info and 'bytes=65536' in info)
    expected = {0: (2, 2, 0), 1: (10, 0, 0), 2: (8, 6, 80), 3: (3, 1, 1)}
    check('CDC + MSC + boot keyboard interfaces', interfaces() == expected, str(interfaces()))
    check_hid_gate()
    files = runpy.run_path(str(ROOT / 'tools/gen_profile.py'))['_files']()
    for cycle in range(a.cycles):
        if profile_disk() is None:
            print('Reinsert:', ask('reinsert', disconnect=True), flush=True)
            time.sleep(1)
        disk = mounted()
        check('read-only media/volume', disk.get('WritableMedia') is False and disk.get('WritableVolume') is False)
        mount = Path(disk['MountPoint'])
        check('expected files only', {x.name for x in mount.iterdir()} == {'README.TXT', 'PROFILE.JSON'})
        for name, _, data in files:
            actual = (mount / name).read_bytes()
            check(name + ' matches generator', actual == data, hashlib.sha256(actual).hexdigest())
        try:
            with (mount / 'TD_WRITE_TEST.TXT').open('xb') as f:
                f.write(b'write-protection test\n')
        except OSError as e:
            check('write refused by filesystem', e.errno in (errno.EROFS, errno.EACCES, errno.EPERM), str(e))
        else:
            raise RuntimeError('FAIL: virtual profile disk is writable')
        check('mounted reset blocked', 'error eject the disk first (or add force)' in ask('reboot'))
        subprocess.run(['diskutil', 'eject', disk['DeviceIdentifier']], check=True, capture_output=True)
        eject_tools()
        time.sleep(.3)
        check('eject reflected on device', any('ejected=1' in l for l in ask('status')))
        print('cycle', cycle + 1, 'soft reboot', ask('reboot', disconnect=True), flush=True)
        time.sleep(1)
        check('CDC returns after reset', any(line.startswith('pong td-usb-tool/') for line in ask('ping')))
    print('Final status:', '\n'.join(ask('status')))
    print('PASS; screen/LED/button physical inspection is separate; no real keystrokes sent.')


if __name__ == '__main__':
    main()

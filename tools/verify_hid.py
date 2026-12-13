#!/usr/bin/env python3
"""Device check of the HID keyboard and mouse (v1.0 stage 3) over the USB console of an unlocked Mac: dry only.

The dongle is plugged into this Mac, so nothing here may make it type, click or move. Every command goes through
send(), which refuses anything outside SAFE before it reaches the port: no `hid run`, `hid type`, `hid key`,
`hid click`, `hid wheel`, and `hid move` only as the probe `hid move 0 0`, which the firmware refuses over USB (live
input comes only from a paired phone); even accepted it would be one all-zero report. Nothing is written to the card.
The serial number and the port name never appear in the output.

Needs the seeded samples (examples/scripts, tools/make_seed.py) in /tdongle/scripts and cc for the host references
(tools/hid_ref.py builds them under build.nosync from components/td_hid). Run on a dongle with no HID activation
since power-on (the batch runs it after the answers step, which ends with a reboot).

Checks, in order:
  1. silence at the start: `hid` says state=idle result=none, counters nonzero=0; `info` says hid=gated;
  2. enumeration: USB interface 3 is HID with the boot subclass and keyboard protocol (3/1/1); macOS's HID device
     for 303A:4010 lists the keyboard (usage page 1, usage 6) and the mouse (1/2), and its ReportDescriptor (ioreg)
     equals td_hid_report_descriptor() byte for byte;
  3. `hidtest`: the gate refuses a key report and accepts an empty one (verify_usb.HIDTEST_GATED);
  4. `scripts`: every sample of examples/scripts is listed with its size in bytes;
  5. `hid dry <name>` for every listed script that has a sample: reports, ms and hash equal the host trace of the
     sample (the reports themselves never leave the dongle); a listed script without a sample is named, not run;
  6. the probe `hid move 0 0`: refused with ESP_ERR_NOT_ALLOWED;
  7. `hid stop`: ESP_OK with state=idle; its two all-zero releases reach the host (sent+held rises by 2), nonzero
     stays 0;
  8. silence at the end, as in 1.
"""
import argparse
import plistlib
import re
import sys
import time
from pathlib import Path

import hid_ref
from verify_usb import PID, VID, ask, check as check_text, check_hid_gate, interfaces, plist
from verify_images import listing

ROOT = Path(__file__).resolve().parent.parent
EXAMPLES = ROOT / 'examples' / 'scripts'
HID_INTERFACE = 3, (3, 1, 1)  # interface number: class HID, boot subclass, keyboard protocol (td_usb_desc.c)
USAGES = {(1, 6): 'keyboard', (1, 2): 'mouse'}  # Generic Desktop usages the one HID interface must carry
SHOWN = ('Product', 'Transport', 'PrimaryUsagePage', 'PrimaryUsage', 'MaxInputReportSize', 'MaxOutputReportSize')
NAME = r'(?!\.)[A-Za-z0-9_.-]{1,44}\.ds'  # a script name: 1-47 bytes, no leading dot, ending .ds (hid_cmd.h)
# The only commands this check sends, each a full match. Nothing here can make the dongle send a key, a button or
# a movement: `hid move 0 0` is refused over USB, and would be an all-zero report if it were not.
SAFE = tuple(re.compile(p) for p in (
    r'ping', r'info', r'hid', r'hidtest', r'hid stop', r'hid move 0 0',
    r'hid dry ' + NAME, r'scripts', r'scripts after=' + NAME,
))
STATUS = re.compile(r'hid state=(idle|running|live|receiver) script=(\S+) line=(\d+) result=(\S+) detail=(.*)')
COUNTERS = re.compile(r'hid counters sent=(\d+) nonzero=(\d+) held=(\d+) refused=(\d+) dropped=(\d+)')
DRY = re.compile(r'hid dry reports=(\d+) ms=(\d+) hash=([0-9a-f]{8})')
PROBE = 'hid move 0 0'
PROBE_REFUSED = 'hid move ESP_ERR_NOT_ALLOWED detail=live input only from a paired phone'

SENT = []  # every command sent, in order (the host test reads it)


def check(name, good, detail=''):
    """verify_usb.check; reply lists and parsed dicts are shown as such."""
    check_text(name, good, detail if isinstance(detail, str) else repr(detail))


def safe(cmd):
    return any(p.fullmatch(cmd) for p in SAFE)


def send(cmd, **kw):
    """ask() for a command of SAFE only; anything else stops the check before it reaches the port."""
    if not safe(cmd):
        raise RuntimeError('refused to send %r: not one of the dry commands this check may send' % cmd)
    SENT.append(cmd)
    return [l for l in ask(cmd, **kw) if not l.startswith('#done ')]


def hid_state(lines):
    """The two lines of `hid`: {'state', 'script', 'line', 'result', 'detail'} and the counters as ints."""
    status = next((STATUS.fullmatch(l) for l in lines if STATUS.fullmatch(l)), None)
    counters = next((COUNTERS.fullmatch(l) for l in lines if COUNTERS.fullmatch(l)), None)
    check('hid status and counters lines', status and counters, lines)
    s = dict(zip(('state', 'script', 'line', 'result', 'detail'), status.groups()))
    s.update(zip(('sent', 'nonzero', 'held', 'refused', 'dropped'), (int(v) for v in counters.groups())))
    return s


def check_silent(when):
    s = hid_state(send('hid'))
    check('%s: HID idle, no activation (result=none), no non-zero report sent' % when,
          s['state'] == 'idle' and s['result'] == 'none' and s['nonzero'] == 0, s)
    return s


# ---- enumeration ----

def hid_devices():
    """macOS's HID devices of the dongle: IOHIDDevice registry entries (ioreg, the class and its subclasses, e.g.
    AppleUserHIDDevice) with the dongle's VendorID and ProductID. Only SHOWN, the usages and the descriptor are ever
    read from them (an entry also carries the serial number, which holds the chip's MAC)."""
    try:
        data = plist('ioreg', '-r', '-c', 'IOHIDDevice', '-a', '-d', '1')
    except plistlib.InvalidFileException:  # no HID device at all: ioreg prints nothing
        data = []
    return [d for d in data if isinstance(d, dict) and d.get('VendorID') == VID and d.get('ProductID') == PID]


def first_difference(have, want):
    if have == want:
        return '%d bytes' % len(have)
    at = next((i for i in range(min(len(have), len(want))) if have[i] != want[i]), min(len(have), len(want)))
    return '%d bytes, want %d; first difference at byte %d: %s, want %s' % (
        len(have), len(want), at, have[at:at + 8].hex() or '-', want[at:at + 8].hex() or '-')


def check_enumeration(reference):
    number, want = HID_INTERFACE
    itf = interfaces()
    check('USB interface %d: HID, boot subclass, keyboard protocol' % number, itf.get(number) == want, itf)
    end = time.monotonic() + 10  # just after a re-enumeration macOS may match the HID driver after the serial port
    while not (devices := hid_devices()) and time.monotonic() < end:
        time.sleep(.5)
    check('macOS has one HID device for 303A:4010', len(devices) == 1, '%d found' % len(devices))
    d = devices[0]
    print('   ' + ', '.join('%s=%s' % (k, d.get(k)) for k in SHOWN), flush=True)
    usages = {(u.get('DeviceUsagePage'), u.get('DeviceUsage')) for u in d.get('DeviceUsagePairs', [])}
    check('HID device usages: ' + ' and '.join('%s (%d/%d)' % (n, p, u) for (p, u), n in USAGES.items()),
          set(USAGES) <= usages, sorted(usages))
    desc = bytes(d.get('ReportDescriptor', b''))
    check('report descriptor read by macOS equals td_hid_report_descriptor()', desc == reference,
          first_difference(desc, reference))


# ---- scripts and dry runs ----

def check_scripts():
    """The card's scripts {name: bytes}; every sample must be among them with its size."""
    card = {p['id']: p.get('bytes') for p in listing_scripts()}
    samples = {f.name: f.stat().st_size for f in sorted(EXAMPLES.iterdir()) if f.is_file() and
               not f.name.startswith('.')}
    for name, size in sorted(samples.items()):
        check('scripts lists %s with %d bytes' % (name, size), card.get(name) == str(size), card.get(name, 'missing'))
    return card


def listing_scripts():
    """verify_images.listing over `scripts`, every page through send()."""
    return listing('scripts', ask=send)


def check_dry(card):
    for name in sorted(card):
        sample = EXAMPLES / name
        if not sample.is_file():
            print('   %s (%s bytes): no sample in examples/scripts to compare with; not dry-run' % (name, card[name]),
                  flush=True)
            continue
        want = hid_ref.summary(hid_ref.trace(sample))
        reply = send('hid dry ' + name, timeout=25)
        m = next((DRY.fullmatch(l) for l in reply if DRY.fullmatch(l)), None)
        have = 'reports=%s ms=%s hash=%s' % m.groups() if m else ' | '.join(reply)
        check('hid dry %s equals the host trace (%s)' % (name, want), have == want, have)


# ---- the probe and the stop ----

def check_probe():
    reply = send(PROBE)
    check('live input over USB refused: ' + PROBE, reply == [PROBE_REFUSED], reply)


def check_stop(before):
    reply = send('hid stop')
    status = next((STATUS.fullmatch(l) for l in reply if STATUS.fullmatch(l)), None)
    check('hid stop ESP_OK, state idle', 'hid stop ESP_OK' in reply and status and status.group(1) == 'idle', reply)
    end = time.monotonic() + 3
    while True:  # the releases go out at the host's next polls of the interrupt endpoint (10 ms)
        s = hid_state(send('hid'))
        gone = s['sent'] + s['held'] - before['sent'] - before['held']
        if gone >= 2 or time.monotonic() > end:
            break
        time.sleep(.2)
    check('hid stop: the two all-zero releases reached the host, nonzero still 0', gone == 2 and s['nonzero'] == 0,
          {'sent+held since': gone, 'nonzero': s['nonzero']})


def run():
    check('v0.7 console', 'pong td-usb-tool/0.7' in send('ping'))
    print('1. Silence at the start', flush=True)
    check_silent('start')
    check('info says hid=gated', any(' hid=gated' in l for l in send('info')))
    print('2. Enumeration', flush=True)
    check_enumeration(hid_ref.descriptor())
    print('3. Gate self-test', flush=True)
    check_hid_gate(ask=send)
    print('4. Scripts', flush=True)
    card = check_scripts()
    print('5. Dry runs', flush=True)
    check_dry(card)
    print('6. Live input probe', flush=True)
    check_probe()
    print('7. Stop', flush=True)
    check_stop(hid_state(send('hid')))
    print('8. Silence at the end', flush=True)
    check_silent('end')
    print('HID checks passed; commands sent: %d, all dry; no key, button or movement reached this Mac' % len(SENT),
          flush=True)


def main():
    argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter).parse_args()
    try:
        run()
    except Exception as e:  # noqa: BLE001 - the log must end saying what stopped the check
        print('STOPPED %s: %s' % (type(e).__name__, e), flush=True)  # a failed check printed its FAIL line already
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())

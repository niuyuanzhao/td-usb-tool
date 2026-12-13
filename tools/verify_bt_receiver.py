#!/usr/bin/env python3
"""Device check of the BLE HID central receiver (mode 3) over the USB console of an unlocked Mac: dry only.

The dongle is plugged into this Mac, so nothing here may enable live HID forwarding or make the dongle type, click,
or move. Every command goes through send(), which refuses anything outside SAFE before it reaches the port: no
`bt receiver on`, no `bt pair`, no `bt disconnect`, no `hid run|type|key|move|click|wheel`, and no card/reset/flash
command. `bt forget` and `bt connect` are allowed only for the all-zero probe address `00:00:00:00:00:00` (which
the firmware refuses with ESP_ERR_NOT_FOUND so real HID peers and phone bonds cannot be touched). No raw peer MAC
addresses, chip serial numbers, or serial port names are printed.

Checks, in order:
  1. console and phone BLE: `ping` returns v0.6; `ble` shows started=1, error=ESP_OK, advertising=1;
  2. status and counters: `status` carries the `bt receiver=...` line; `bt` returns both the status line
     (`bt receiver=... scanning=... pairing=... peers=... connected=... ready=...`) and counters line
     (`bt counters decoded=... forwarded=... dry=... kbd_blocked=... parse_fail=...`);
  3. HID silence at start: `hid` shows nonzero=0 and state=idle (state=receiver is also allowed while the user's
     receiver is on or paused, which `bt` in step 2 tells);
  4. peers table: `bt peers` returns `bt peers count=<n> max=6` matching `peers=` from `bt`, and every `bt peer`
     line parses cleanly (counts and kinds only are printed);
  5. safe negative probes: `bt forget 00:00:00:00:00:00` and `bt connect 00:00:00:00:00:00` both return
     ESP_ERR_NOT_FOUND detail=not a known HID peer (zero side effects, phone bonds untouchable);
  6. safe active scan: `bt scan` returns ESP_OK; scanning=1 seen within 3 s, then scanning=0 within 12 s (proving NimBLE
     central+observer runs on hardware without crashing or stopping phone advertising); `bt found` returns
     `bt found scanning=0 count=<n>` and every `bt dev` line parses cleanly (counts/kinds only printed); `ble`
     still reports advertising=1;
  7. safe receiver dry toggle (ONLY when initial receiver is `off`): `bt receiver dry` -> ESP_OK and `bt` shows
     receiver=dry, then `bt receiver off` -> ESP_OK and `bt` shows receiver=off; in `finally`, always restore `off`
     if we switched to `dry`. If initial receiver is not `off` (e.g. `on` or `paused`), leave the user's setting
     untouched and never send `bt receiver on`;
  8. HID silence at end: as step 3, with the mode read at the start.
"""
import argparse
import re
import sys
import time

from verify_usb import ask, check as check_text, pairs

ZERO_ADDR = '00:00:00:00:00:00'
PEERS_MAX = 6
SCAN_START_WAIT_S = 3.0  # the scan must be seen running within this time
SCAN_WAIT_S = 12.0  # the user scan lasts 10 s (td_ble_hid_policy.c, duration_ms); 2 s of margin
SCAN_POLL_S = 0.5
MODE_WAIT_S = 2.0
MODE_POLL_S = 0.1

# The only commands this check may ever send, each a full match.
# Refuses `bt receiver on`, `bt pair ...`, `bt disconnect ...`, arbitrary `bt forget`/`bt connect` addresses,
# all live/script HID commands, and all card/reset/flash commands.
SAFE = tuple(re.compile(p) for p in (
    r'ping',
    r'status',
    r'ble',
    r'hid',
    r'bt',
    r'bt scan',
    r'bt found',
    r'bt peers',
    r'bt receiver dry',
    r'bt receiver off',
    r'bt forget 00:00:00:00:00:00',
    r'bt connect 00:00:00:00:00:00',
))

MAC_RE = re.compile(r'(?:[0-9a-fA-F]{2}[:-]){5}[0-9a-fA-F]{2}')
PORT_RE = re.compile(r'/dev/(?:cu|tty)\.[A-Za-z0-9._-]+')
HID_STATUS = re.compile(r'hid state=(idle|running|live|receiver) script=(\S+) line=(\d+) result=(\S+) detail=(.*)')
HID_COUNTERS = re.compile(r'hid counters sent=(\d+) nonzero=(\d+) held=(\d+) refused=(\d+) dropped=(\d+)')
BT_STATUS = re.compile(
    r'bt receiver=(off|on|dry|paused) scanning=([01]) pairing=([01]) peers=(\d+) connected=(\d+) ready=(\d+)'
)
BT_COUNTERS = re.compile(
    r'bt counters decoded=(\d+) forwarded=(\d+) dry=(\d+) kbd_blocked=(\d+) parse_fail=(\d+)'
)
BT_PEERS_HEAD = re.compile(r'bt peers count=(\d+) max=(\d+)')
BT_PEER = re.compile(
    r'bt peer addr=([0-9a-f]{2}(?::[0-9a-f]{2}){5}) type=(pub|rnd|\?) '
    r'state=(ready|discovering|securing|connecting|offline) kind=(kbd|mouse|combo|-) '
    r'auth=([01]) blocked=(\d+) name=(.*)'
)
BT_FOUND_HEAD = re.compile(r'bt found scanning=([01]) count=(\d+)')
BT_DEV = re.compile(
    r'bt dev addr=([0-9a-f]{2}(?::[0-9a-f]{2}){5}) type=(pub|rnd|\?) '
    r'rssi=(-?\d+) kind=(kbd|mouse|combo|-) bonded=([01]) name=(.*)'
)

FORGET_NOT_FOUND = 'bt forget ESP_ERR_NOT_FOUND detail=not a known HID peer'
CONNECT_NOT_FOUND = 'bt connect ESP_ERR_NOT_FOUND detail=not a known HID peer'

SENT = []  # every command sent, in order (the host test reads it)


def redact_macs(text):
    """Replace any MAC address or serial port device path so private addresses never appear in logs."""
    return PORT_RE.sub('<port>', MAC_RE.sub('<addr>', text))


def check(name, good, detail=''):
    """verify_usb.check with MAC redaction on any failure or status detail."""
    text = detail if isinstance(detail, str) else repr(detail)
    check_text(name, good, redact_macs(text))


def safe(cmd):
    return any(p.fullmatch(cmd) for p in SAFE)


def send(cmd, **kw):
    """ask() for a command of SAFE only; anything else stops the check before it reaches the port."""
    if not safe(cmd):
        raise RuntimeError('refused to send %r: not one of the safe dry commands this check may send' % cmd)
    SENT.append(cmd)
    return [l for l in ask(cmd, **kw) if not l.startswith('#done ')]


def parse_hid(lines):
    status = next((HID_STATUS.fullmatch(l) for l in lines if HID_STATUS.fullmatch(l)), None)
    counters = next((HID_COUNTERS.fullmatch(l) for l in lines if HID_COUNTERS.fullmatch(l)), None)
    check('hid status and counters lines', status is not None and counters is not None, lines)
    out = dict(zip(('state', 'script', 'line', 'result', 'detail'), status.groups()))
    out.update(zip(('sent', 'nonzero', 'held', 'refused', 'dropped'), (int(v) for v in counters.groups())))
    return out


def parse_ble(lines):
    started_line = next((l for l in lines if l.startswith('ble started=')), None)
    adv_line = next((l for l in lines if l.startswith('ble advertising=')), None)
    check('ble started and advertising lines present', started_line is not None and adv_line is not None, lines)
    info = pairs(started_line)
    info.update(pairs(adv_line))
    return info


def parse_bt(lines, need_counters=True):
    st_m = next((BT_STATUS.fullmatch(l) for l in lines if BT_STATUS.fullmatch(l)), None)
    if not need_counters:
        check('bt status line present', st_m is not None, lines)
        return {
            'receiver': st_m.group(1),
            'scanning': int(st_m.group(2)),
            'pairing': int(st_m.group(3)),
            'peers': int(st_m.group(4)),
            'connected': int(st_m.group(5)),
            'ready': int(st_m.group(6)),
        }
    cnt_m = next((BT_COUNTERS.fullmatch(l) for l in lines if BT_COUNTERS.fullmatch(l)), None)
    check('bt status and counters lines present', st_m is not None and cnt_m is not None, lines)
    out = {
        'receiver': st_m.group(1),
        'scanning': int(st_m.group(2)),
        'pairing': int(st_m.group(3)),
        'peers': int(st_m.group(4)),
        'connected': int(st_m.group(5)),
        'ready': int(st_m.group(6)),
    }
    out.update(zip(('decoded', 'forwarded', 'dry', 'kbd_blocked', 'parse_fail'), (int(v) for v in cnt_m.groups())))
    return out


def check_hid_silent(when, receiver):
    """No non-zero report ever sent. With the user's receiver off, HID must be idle. With the user's receiver on or
    paused, its own forwarding may hold the HID gate (state=receiver), so only nonzero=0 is required of that state."""
    h = parse_hid(send('hid'))
    states = ('idle',) if receiver == 'off' else ('idle', 'receiver')
    check('%s: HID %s, nonzero=0' % (when, ' or '.join(states)), h['state'] in states and h['nonzero'] == 0,
          'state=%s nonzero=%d' % (h['state'], h['nonzero']))
    return h


def check_ble_advertising(when):
    b = parse_ble(send('ble'))
    check('%s: BLE started=1 error=ESP_OK advertising=1' % when,
          b.get('started') == '1' and b.get('error') == 'ESP_OK' and b.get('advertising') == '1',
          'started=%s error=%s advertising=%s connected=%s' % (
              b.get('started'), b.get('error'), b.get('advertising'), b.get('connected')))
    return b


def summarize_kinds(kinds):
    counts = {}
    for k in kinds:
        counts[k] = counts.get(k, 0) + 1
    if not counts:
        return 'none'
    return ', '.join('%s=%d' % (k, counts[k]) for k in sorted(counts))


def check_peers(expected_count):
    lines = send('bt peers')
    head = next((BT_PEERS_HEAD.fullmatch(l) for l in lines if BT_PEERS_HEAD.fullmatch(l)), None)
    check('bt peers header count=%d max=%d' % (expected_count, PEERS_MAX),
          head is not None and int(head.group(1)) == expected_count and int(head.group(2)) == PEERS_MAX,
          'header missing' if head is None else 'count=%s max=%s' % head.groups())
    peer_lines = [l for l in lines if l.startswith('bt peer ')]
    parsed = [BT_PEER.fullmatch(l) for l in peer_lines]
    check('bt peers entries count and syntax',
          len(peer_lines) == expected_count and all(m is not None for m in parsed),
          'count=%d expected=%d bad=%d' % (len(peer_lines), expected_count, sum(m is None for m in parsed)))
    kinds = [m.group(4) for m in parsed]
    states = [m.group(3) for m in parsed]
    print('   bonded HID peers: %d (kinds: %s; states: %s)' % (
        expected_count, summarize_kinds(kinds), summarize_kinds(states)), flush=True)


def check_negative_probes():
    forget = send('bt forget ' + ZERO_ADDR)
    check('bt forget unknown zero address refused with ESP_ERR_NOT_FOUND',
          forget == [FORGET_NOT_FOUND], forget)
    connect = send('bt connect ' + ZERO_ADDR)
    check('bt connect unknown zero address refused with ESP_ERR_NOT_FOUND',
          connect == [CONNECT_NOT_FOUND], connect)


def wait_scanning(want, seconds):
    """Poll `bt` until scanning reads want or seconds pass: `bt scan` is posted to NimBLE's host task, not run here."""
    end = time.monotonic() + seconds
    st = parse_bt(send('bt'))
    while st['scanning'] != want and time.monotonic() < end:
        time.sleep(SCAN_POLL_S)
        st = parse_bt(send('bt'))
    return st


def check_scan():
    reply = send('bt scan')
    check('bt scan started with ESP_OK', reply == ['bt scan ESP_OK'], reply)
    st = wait_scanning(1, SCAN_START_WAIT_S)
    check('bt scan running (scanning=1 within %.0f s)' % SCAN_START_WAIT_S, st['scanning'] == 1,
          'scanning=%d' % st['scanning'])
    st = wait_scanning(0, SCAN_WAIT_S)
    check('bt scan finished (scanning=0 within %.0f s)' % SCAN_WAIT_S, st['scanning'] == 0,
          'scanning=%d pairing=%d' % (st['scanning'], st['pairing']))

    found_lines = send('bt found')
    head = next((BT_FOUND_HEAD.fullmatch(l) for l in found_lines if BT_FOUND_HEAD.fullmatch(l)), None)
    check('bt found header scanning=0', head is not None and head.group(1) == '0',
          'no bt found header with scanning=0')  # device lines carry names: never printed
    count = int(head.group(2))
    dev_lines = [l for l in found_lines if l.startswith('bt dev ')]
    parsed = [BT_DEV.fullmatch(l) for l in dev_lines]
    check('bt found device lines parse cleanly',
          len(dev_lines) == count and all(m is not None for m in parsed),
          'count=%d lines=%d bad=%d' % (count, len(dev_lines), sum(m is None for m in parsed)))
    kinds = [m.group(4) for m in parsed]
    bonded = sum(1 for m in parsed if m.group(5) == '1')
    print('   scan found: %d device(s) (kinds: %s; bonded=%d)' % (
        count, summarize_kinds(kinds), bonded), flush=True)
    check_ble_advertising('after scan')


def wait_receiver_mode(want):
    """Poll `bt` briefly since `bt receiver` dispatches asynchronously onto NimBLE's host task."""
    end = time.monotonic() + MODE_WAIT_S
    st = parse_bt(send('bt'))
    while st['receiver'] != want and time.monotonic() < end:
        time.sleep(MODE_POLL_S)
        st = parse_bt(send('bt'))
    return st


def restore_off():
    """Put the receiver back to off after a failed toggle. If that fails too, the step fails."""
    reply = send('bt receiver off')
    check('restore: bt receiver off ESP_OK', reply == ['bt receiver off ESP_OK'], reply)
    st = wait_receiver_mode('off')
    check('restore: bt reports receiver=off', st['receiver'] == 'off', 'receiver=%s' % st['receiver'])


def check_dry_toggle(initial_mode):
    if initial_mode != 'off':
        print('   receiver is %s at start; leaving the receiver setting untouched (never sending bt receiver on)' % initial_mode,
              flush=True)
        return
    switched = True  # set before the send: a reply lost in transit may still have switched the mode
    try:
        reply = send('bt receiver dry')
        check('bt receiver dry accepted (ESP_OK)', reply == ['bt receiver dry ESP_OK'], reply)
        st = wait_receiver_mode('dry')
        check('bt reports receiver=dry', st['receiver'] == 'dry', 'receiver=%s' % st['receiver'])
        reply = send('bt receiver off')
        check('bt receiver off accepted (ESP_OK)', reply == ['bt receiver off ESP_OK'], reply)
        st = wait_receiver_mode('off')
        check('bt reports receiver=off', st['receiver'] == 'off', 'receiver=%s' % st['receiver'])
        switched = False
    finally:
        if switched:
            restore_off()


def run():
    print('1. Console and phone BLE', flush=True)
    check('v0.7 console', 'pong td-usb-tool/0.7' in send('ping'))
    check_ble_advertising('start')

    print('2. Status and bt counters', flush=True)
    st_bt = parse_bt(send('status'), need_counters=False)
    bt = parse_bt(send('bt'), need_counters=True)
    check('status bt line agrees with bt command',
          st_bt['receiver'] == bt['receiver'] and st_bt['peers'] == bt['peers'],
          'status=%s bt=%s' % (st_bt, bt))
    initial = bt['receiver']

    print('3. HID silence at start', flush=True)
    check_hid_silent('start', initial)

    print('4. Bonded HID peers table', flush=True)
    check_peers(bt['peers'])

    print('5. Safe negative probes (zero address)', flush=True)
    check_negative_probes()

    print('6. Safe active scan and BLE coexistence', flush=True)
    check_scan()

    print('7. Safe dry-mode toggle', flush=True)
    check_dry_toggle(bt['receiver'])

    print('8. HID silence at end', flush=True)
    check_hid_silent('end', initial)
    print('BT receiver checks passed; commands sent: %d, all safe/dry; no HID input reached this Mac' % len(SENT),
          flush=True)


def main():
    argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter).parse_args()
    try:
        run()
    except Exception as e:  # noqa: BLE001 - the log must end saying what stopped the check
        print('STOPPED %s: %s' % (type(e).__name__, redact_macs(str(e))), flush=True)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())

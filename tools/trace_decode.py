#!/usr/bin/env python3
"""Turn the dongle's `trace` output into a readable timeline.

    tools/trace_decode.py trace.txt        (or pipe the CDC/Bluetooth reply in)

Each record line (`t <ms> cmd l<lun> <op> lba= n= hi= di= mv= st= s=key/asc/ascq ms= f=` or `t <ms> <event> d=`)
becomes one line with the command's name, what the host asked for (hi) against what the device meant to move (di)
and moved (mv), the result with the sense spelled out, and how long it took. Headers (`trace first|last|live ...`)
start a new section. Anything worth a look is marked with `!`.
"""
import re
import sys

OPCODES = {
    0x00: 'TEST UNIT READY', 0x03: 'REQUEST SENSE', 0x08: 'READ(6)', 0x0A: 'WRITE(6)', 0x12: 'INQUIRY',
    0x15: 'MODE SELECT(6)', 0x1A: 'MODE SENSE(6)', 0x1B: 'START STOP UNIT', 0x1D: 'SEND DIAGNOSTIC',
    0x1E: 'PREVENT ALLOW MEDIUM REMOVAL', 0x23: 'READ FORMAT CAPACITIES', 0x25: 'READ CAPACITY(10)',
    0x28: 'READ(10)', 0x2A: 'WRITE(10)', 0x2B: 'SEEK(10)', 0x2F: 'VERIFY(10)', 0x35: 'SYNCHRONIZE CACHE(10)',
    0x42: 'READ SUB-CHANNEL', 0x43: 'READ TOC/PMA/ATIP', 0x44: 'READ HEADER', 0x46: 'GET CONFIGURATION',
    0x4A: 'GET EVENT STATUS NOTIFICATION', 0x51: 'READ DISC INFORMATION', 0x52: 'READ TRACK INFORMATION',
    0x55: 'MODE SELECT(10)', 0x5A: 'MODE SENSE(10)', 0x88: 'READ(16)', 0x8A: 'WRITE(16)', 0x8F: 'VERIFY(16)',
    0x91: 'SYNCHRONIZE CACHE(16)', 0x9E: 'READ CAPACITY(16)', 0xA0: 'REPORT LUNS', 0xA4: 'REPORT KEY',
    0xA8: 'READ(12)', 0xAA: 'WRITE(12)', 0xAC: 'GET PERFORMANCE', 0xAD: 'READ DVD STRUCTURE', 0xAF: 'VERIFY(12)',
    0xB6: 'SET STREAMING', 0xB9: 'READ CD MSF', 0xBB: 'SET CD SPEED', 0xBD: 'MECHANISM STATUS', 0xBE: 'READ CD',
}
KEYS = {0: 'no sense', 1: 'recovered error', 2: 'not ready', 3: 'medium error', 4: 'hardware error',
        5: 'illegal request', 6: 'unit attention', 7: 'data protect', 0xB: 'aborted command'}
ASC = {
    (0x04, 0x01): 'becoming ready', (0x11, 0x00): 'unrecovered read error', (0x0C, 0x00): 'write error',
    (0x20, 0x00): 'invalid command operation code', (0x21, 0x00): 'LBA out of range',
    (0x24, 0x00): 'invalid field in CDB', (0x25, 0x00): 'logical unit not supported',
    (0x26, 0x00): 'invalid field in parameter list', (0x27, 0x00): 'write protected',
    (0x28, 0x00): 'medium may have changed', (0x29, 0x00): 'power on or reset',
    (0x30, 0x02): 'cannot read medium: incompatible format', (0x3A, 0x00): 'medium not present',
    (0x3A, 0x01): 'medium not present, tray closed', (0x3A, 0x02): 'medium not present, tray open',
    (0x53, 0x02): 'medium removal prevented', (0x64, 0x00): 'illegal mode for this track',
}
EVENTS = {'msr': 'Mass Storage Reset (host reset recovery)', 'clr-in': 'host cleared halt on bulk IN',
          'clr-out': 'host cleared halt on bulk OUT', 'reset': 'USB bus reset', 'badcbw': 'invalid CBW',
          'start': 'dongle started'}
REASONS = {0x01: 'phase error', 0x02: 'medium error', 0x04: 'invalid CBW', 0x08: 'host reset recovery',
           0x10: 'unit attention 28h', 0x20: 'bus reset after commands (handoff)'}
CMD = re.compile(r'^t (\d+) cmd l(\d+) ([0-9a-f]{2}) lba=(\d+) n=(\d+) hi=(\d+) di=(\d+) mv=(\d+) st=(\d) '
                 r's=([0-9a-f]+)/([0-9a-f]{2})/([0-9a-f]{2}) ms=(\d+) f=([-iSsMA]{5})$')
EVENT = re.compile(r'^t (\d+) ([a-z-]+) d=(\d+)$')
HEAD = re.compile(r'^trace (first|last|live) (.*)$')


def reasons(text):
    m = re.search(r'reasons=([0-9a-f]+)', text)
    bits = int(m.group(1), 16) if m else 0
    return ', '.join(name for bit, name in REASONS.items() if bits & bit) or 'none'


def sense_text(key, asc, ascq):
    what = ASC.get((asc, ascq)) or ASC.get((asc, 0)) or 'asc %02x/%02x' % (asc, ascq)
    return '%s: %s' % (KEYS.get(key, 'key %x' % key), what)


def decode_cmd(m, prev_t):
    t, lun, op, lba, n, hi, di, mv, st, key, asc, ascq, ms, f = m.groups()
    t, op, hi, di, mv, st, ms = int(t), int(op, 16), int(hi), int(di), int(mv), int(st), int(ms)
    name = OPCODES.get(op, 'opcode %02x' % op)
    notes, mark = [], ' '
    if int(n):
        notes.append('lba %s +%s' % (lba, n))
    direction = 'in' if f[0] == 'i' else 'out'
    length = 'hi=%d %s' % (hi, direction) if hi else 'no data'
    if hi and di != hi:
        length += ' di=%d (%s)' % (di, 'host asked more' if hi > di else 'host asked less')
    if hi and mv != hi:
        length += ' moved=%d' % mv
    result = 'ok' if st == 0 else 'PHASE ERROR' if st == 2 else sense_text(int(key, 16), int(asc, 16), int(ascq, 16))
    if f[1] == 'S':
        notes.append('stalled IN')
    if f[2] == 's':
        notes.append('stalled OUT')
    if f[3] == 'M':
        notes.append('CARD READ/WRITE FAILED')
    if f[4] == 'A':
        notes.append('ABORTED by a reset')
    if st == 2 or f[3] == 'M' or f[4] == 'A' or ms >= 1000 or (st == 1 and int(key, 16) in (3, 4)):
        mark = '!'
    gap = '' if prev_t is None else ' (+%d ms)' % (t - prev_t)
    return t, '%s %9.3f s%s  LUN%s %-30s %-40s %4d ms  %s%s' % (
        mark, t / 1000, gap, lun, name, length, ms, result, ('; ' + ', '.join(notes)) if notes else '')


def main():
    src = open(sys.argv[1], encoding='utf-8', errors='replace') if len(sys.argv) > 1 else sys.stdin
    prev_t = None
    for raw in src:
        line = raw.strip()
        m = HEAD.match(line)
        if m:
            if 'saved_ms=' in m.group(2) or 'now_ms=' in m.group(2):
                print('\n== %s snapshot: %s; anomalies: %s' % (m.group(1), m.group(2), reasons(m.group(2))))
                prev_t = None
            else:
                print('   counters (%s): %s' % (m.group(1), m.group(2)))
            continue
        m = CMD.match(line)
        if m:
            prev_t, text = decode_cmd(m, prev_t)
            print(text)
            continue
        m = EVENT.match(line)
        if m:
            t, kind, detail = int(m.group(1)), m.group(2), int(m.group(3))
            mark = '!' if kind in ('msr', 'badcbw') else ' '
            gap = '' if prev_t is None else ' (+%d ms)' % (t - prev_t)
            print('%s %9.3f s%s  -- %s (detail %d)' % (mark, t / 1000, gap, EVENTS.get(kind, kind), detail))
            prev_t = t


if __name__ == '__main__':
    main()

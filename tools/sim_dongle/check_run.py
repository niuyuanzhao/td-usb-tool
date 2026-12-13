#!/usr/bin/env python3
"""Judge one emulated boot from the device side: did the PC firmware read the installer's kernel and initrd
completely and cleanly, and did the installed OS then take the device over?

- The firmware phase ends at the first bus reset after commands (the OS resetting the device it inherits).
- PASS needs, in the firmware phase: every block of the kernel and of one initrd read by a successful READ
  (the ISO's own ISO9660 directory says where they are), no phase error, card error, aborted command, Mass Storage
  Reset or invalid CBW; afterwards the OS asking INQUIRY; and no DATA MISMATCH in the simulator's log.
- The keyboard and mouse (sim_dongle's `hid` lines; each check below is asked for by its option):
  --hid-quiet          the guest polled 0x84 and no report sent all boot was non-zero, and no run was started;
  --hid-run N:END      run N ended so (finished, stopped by command), the last report it sent was all zero, and a
                       finished run sent exactly the dry run's script reports (count and FNV-1a hash);
  --cmdline TEXT       a serial line "Kernel command line:" holds TEXT (the kernel prints it with loglevel>=6);
  --cmdline-cut MARKER the kernel command line's tdongle_hid= value is a non-empty proper prefix of MARKER: typed in
                       part, then stopped, and no key repeated after the stop;
  --hid-mouse          the kernel created the Mouse input device of this HID interface (input3 of 303A:4010);
  --hogp-emitted MIN   the HOGP receiver emitted at least MIN reports (from sim.log's `hogp:` summary line);
  --hogp-blocked MIN   the HOGP receiver blocked at least MIN unauthenticated keyboard reports (or 0 for exact 0
                       check when paired with --hogp-blocked-max);
  --hogp-blocked-max N the HOGP receiver blocked at most N keyboard reports;
  --hogp-last-zero     the last HID report sent on 0x84 was all-zero (released).
"""
import argparse
import re
import struct
import sys

CMD = re.compile(r'^t (\d+) cmd l(\d+) ([0-9a-f]{2}) lba=(\d+) n=(\d+) hi=(\d+) di=(\d+) mv=(\d+) st=(\d) '
                 r's=([0-9a-f]+)/([0-9a-f]{2})/([0-9a-f]{2}) ms=(\d+) f=([-iSsMA]{5})$')
EVENT = re.compile(r'^t (\d+) ([a-z-]+) d=(\d+)$')
READS = {0x28, 0xa8, 0x88}
HID_RUN = re.compile(r'hid run (\d+) ([a-zA-Z ]+): sent (\d+) \(non-zero (\d+)\), held (\d+), dropped by the stop (\d+), '
                     r'last sent \[([0-9a-f ]+|none)\]; script reports (\d+) of (\d+), hash ([0-9a-f]{8}) '
                     r'\(dry run ([0-9a-f]{8})\)')
HID_TOTAL = re.compile(r'hid: guest polled 0x84: (yes|never); protocol at the end (\w+); reports sent (\d+) '
                       r'\(non-zero (\d+)\), held (\d+); runs (\d+)')
HOGP_TOTAL = re.compile(r'hogp: emitted=(\d+) blocked=(\d+)(?: dropped=(\d+) last=\[([0-9a-f ]+|none)\])?')
# Terminal control in the installer's screen output, which shares lines with kernel messages: CSI sequences, character
# set designations (ESC ( B, ESC ) 0), keypad modes, and the shift-in/out bytes.
ANSI = re.compile(rb'\x1b(\[[0-9;?=]*[A-Za-z]|[()][0-9A-Za-z]|[=>78])|[\x0e\x0f]')


def serial_lines(path):
    """The guest's serial output as text lines, terminal control removed."""
    data = ANSI.sub(b'', open(path, 'rb').read()) if path else b''
    return data.decode('latin-1').replace('\r', '\n').split('\n')


def check_hid(args, log, problems):
    """The keyboard and mouse checks asked for; prints one line per check and adds to problems."""
    runs = {int(m.group(1)): m for m in HID_RUN.finditer(log)}
    total = HID_TOTAL.search(log)
    if total:
        print('hid: guest polled 0x84 %s, protocol at the end %s, reports sent %s (non-zero %s), held %s, runs %s'
              % total.groups())
    for n in sorted(runs):
        m = runs[n]
        print('hid run %d: %s; sent %s (non-zero %s), held %s, dropped %s, last [%s]; script %s of %s, hash %s/%s'
              % ((n,) + m.groups()[1:]))
    if args.hid_quiet:
        if not total or total.group(1) != 'yes' or total.group(4) != '0' or total.group(6) != '0':
            problems.append('hid not quiet (%s)' % (total.group(0) if total else 'no hid summary'))
    for want in args.hid_run:
        n, end = want.split(':', 1)
        end = end.replace('-', ' ')  # stopped-by-command: one shell word
        m = runs.get(int(n))
        if not m:
            problems.append('hid run %s: no account' % n)
            continue
        last = m.group(7)
        if m.group(2) != end:
            problems.append('hid run %s %s, not %s' % (n, m.group(2), end))
        report = last.split()
        if len(report) in (9, 5):  # report protocol: the ID first
            report = report[1:]
        if last == 'none' or any(b != '00' for b in report):
            problems.append('hid run %s: last report sent [%s] is not all released' % (n, last))
        if end == 'finished' and (m.group(8) != m.group(9) or m.group(10) != m.group(11)):
            problems.append('hid run %s: script reports %s of %s, hash %s, dry run %s'
                            % (n, m.group(8), m.group(9), m.group(10), m.group(11)))
    lines = serial_lines(args.serial) if args.serial else []
    cmdlines = [line[line.index('Kernel command line:'):] for line in lines if 'Kernel command line:' in line]
    if args.cmdline or args.cmdline_cut:
        print('kernel command line: %s' % (cmdlines[0] if cmdlines else 'not on the serial port'))
    for text in args.cmdline:
        if not any(text in line for line in cmdlines):
            problems.append('kernel command line without %s' % text)
    for marker in args.cmdline_cut:
        got = [m.group(1) for m in (re.search(r'tdongle_hid=(\S*)', line) for line in cmdlines) if m]
        cut = got[0] if got else None
        print('typed part of the marker: %s of %d characters' % (len(cut) if cut is not None else 'none', len(marker)))
        if not cut or cut == marker or not marker.startswith(cut):
            problems.append('kernel command line marker %s is not a proper prefix of the marker' % (cut,))
    if args.hid_mouse:
        devs = {m.group(1) for line in lines for m in [re.search(r'hid-generic (0003:303A:4010\.[0-9A-F]+): input.*'
                                                                 r'on usb-\S+/input3(?!\d)', line)] if m}
        mice = [line.strip() for line in lines for dev in devs if dev in line and re.search(r'input: .* Mouse as ', line)]
        print('hid mouse input device: %s' % (mice[0] if mice else 'none (HID devices on interface 3: %s)'
                                              % (', '.join(sorted(devs)) or 'none')))
        if not mice:
            problems.append('no Mouse input device of the HID interface in the kernel log')
    hogp = HOGP_TOTAL.search(log)
    if hogp and (args.hogp_emitted is not None or args.hogp_blocked is not None or
                 args.hogp_blocked_max is not None or args.hogp_last_zero or
                 int(hogp.group(1)) > 0 or int(hogp.group(2)) > 0):
        print('hogp: emitted %s, blocked %s, dropped %s, last [%s]'
              % (hogp.group(1), hogp.group(2), hogp.group(3) or '0', hogp.group(4) or 'none'))
    if args.hogp_emitted is not None:
        if not hogp or int(hogp.group(1)) < args.hogp_emitted:
            problems.append('hogp emitted %s, expected >= %d'
                            % (hogp.group(1) if hogp else 'missing', args.hogp_emitted))
    if args.hogp_blocked is not None:
        if not hogp or int(hogp.group(2)) < args.hogp_blocked:
            problems.append('hogp blocked %s, expected >= %d'
                            % (hogp.group(2) if hogp else 'missing', args.hogp_blocked))
    if args.hogp_blocked_max is not None:
        if not hogp or int(hogp.group(2)) > args.hogp_blocked_max:
            problems.append('hogp blocked %s, expected <= %d'
                            % (hogp.group(2) if hogp else 'missing', args.hogp_blocked_max))
    if args.hogp_last_zero:
        last = hogp.group(4) if hogp else None
        report = last.split() if last and last != 'none' else []
        if len(report) in (9, 5):  # report protocol: strip report ID
            report = report[1:]
        if not report or any(b != '00' for b in report):
            problems.append('hogp last report [%s] is not all released' % (last,))


def iso_lookup(f, path):
    """(first block, blocks) of a file in an ISO9660 image, names compared without case, version or a final dot."""
    f.seek(16 * 2048)
    pvd = f.read(2048)
    extent, size = struct.unpack_from('<I', pvd, 156 + 2)[0], struct.unpack_from('<I', pvd, 156 + 10)[0]
    for i, part in enumerate(path.split('/')):
        f.seek(extent * 2048)
        data, pos, found = f.read(size), 0, None
        while pos < len(data):
            n = data[pos]
            if n == 0:
                pos = (pos // 2048 + 1) * 2048
                continue
            name = data[pos + 33:pos + 33 + data[pos + 32]].decode('latin-1').split(';')[0].rstrip('.').lower()
            if name == part.lower():
                found = struct.unpack_from('<I', data, pos + 2)[0], struct.unpack_from('<I', data, pos + 10)[0]
                break
            pos += n
        if not found:
            return None
        extent, size = found
    return extent, (size + 2047) // 2048


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--iso', required=True)
    ap.add_argument('--trace', required=True)
    ap.add_argument('--sim-log', required=True)
    ap.add_argument('--kernel', default='install.amd/vmlinuz', help="the installer's kernel inside the ISO")
    ap.add_argument('--initrd', action='append', default=[],
                    help='an initrd inside the ISO, one of which must be read whole (repeatable; Debian\'s by default)')
    ap.add_argument('--serial', help="the guest's serial log, for --marker")
    ap.add_argument('--marker', action='append', default=[],
                    help='text the installed OS must write to its serial port (e.g. from an answer file); repeatable')
    ap.add_argument('--hid-quiet', action='store_true', help='no non-zero report all boot, and 0x84 was polled')
    ap.add_argument('--hid-run', action='append', default=[], metavar='N:END',
                    help='run N ended so (finished, stopped by command), all released last; repeatable')
    ap.add_argument('--cmdline', action='append', default=[], help="text in the kernel's command line (serial)")
    ap.add_argument('--cmdline-cut', action='append', default=[], metavar='MARKER',
                    help="the command line's tdongle_hid= value is a proper prefix of MARKER")
    ap.add_argument('--hid-mouse', action='store_true', help='the Mouse input device of the HID interface')
    ap.add_argument('--hogp-emitted', type=int, default=None, metavar='MIN',
                    help='minimum reports emitted by the HOGP receiver')
    ap.add_argument('--hogp-blocked', type=int, default=None, metavar='MIN',
                    help='minimum unauthenticated keyboard reports blocked by the HOGP receiver')
    ap.add_argument('--hogp-blocked-max', type=int, default=None, metavar='MAX',
                    help='maximum unauthenticated keyboard reports blocked by the HOGP receiver')
    ap.add_argument('--hogp-last-zero', action='store_true',
                    help='last HID report sent on 0x84 was all-zero (released)')
    args = ap.parse_args()
    with open(args.iso, 'rb') as f:
        kernel = iso_lookup(f, args.kernel)
        initrds = [p for p in (iso_lookup(f, path) for path in
                               (args.initrd or ['install.amd/gtk/initrd.gz', 'install.amd/initrd.gz'])) if p]
    recs = []
    for line in open(args.trace):
        line = line.strip()
        m = CMD.match(line)
        if m:
            g = m.groups()
            recs.append(dict(kind='cmd', t=int(g[0]), lun=int(g[1]), op=int(g[2], 16), lba=int(g[3]), n=int(g[4]),
                             st=int(g[8]), key=int(g[9], 16), asc=int(g[10], 16), ms=int(g[12]), f=g[13]))
            continue
        m = EVENT.match(line)
        if m:
            recs.append(dict(kind=m.group(2), t=int(m.group(1))))
    end, cmds_since = len(recs), 0
    for i, r in enumerate(recs):
        if r['kind'] == 'cmd':
            cmds_since += 1
        elif r['kind'] == 'reset':
            if cmds_since:
                end = i
                break
            cmds_since = 0
    fw = recs[:end]
    covered = set()
    for r in fw:
        if r['kind'] == 'cmd' and r['lun'] == 0 and r['op'] in READS and r['st'] == 0:  # the installer is on LUN 0
            covered.update(range(r['lba'], r['lba'] + r['n']))
    problems = []
    def whole(span):
        return span and all(b in covered for b in range(span[0], span[0] + span[1]))
    if not kernel or not whole(kernel):
        problems.append('kernel not read completely by the firmware (%s)' % (kernel,))
    if not any(whole(s) for s in initrds):
        problems.append('no initrd read completely by the firmware (%s)' % (initrds,))
    bad = [r for r in fw if r['kind'] in ('msr', 'badcbw') or
           (r['kind'] == 'cmd' and (r['st'] == 2 or r['f'][3] == 'M' or r['f'][4] == 'A'))]
    if bad:
        problems.append('%d transport anomalies in the firmware phase (first at %.3f s)' % (len(bad), bad[0]['t'] / 1000))
    os_inquiry = any(r['kind'] == 'cmd' and r['op'] == 0x12 for r in recs[end:])
    if end == len(recs) or not os_inquiry:
        problems.append('the OS never took the device over (no reset + INQUIRY after the firmware)')
    log = open(args.sim_log).read()
    m = re.search(r'DATA MISMATCHES (\d+)', log)
    mism = int(m.group(1)) if m else -1
    if mism != 0:
        problems.append('DATA MISMATCHES %s' % (mism if mism >= 0 else 'unknown (simulator did not finish)'))
    fw_cmds = [r for r in fw if r['kind'] == 'cmd']
    failed = [r for r in fw_cmds if r['st'] == 1]
    senses = {}
    for r in failed:
        k = '%02x %x/%02x' % (r['op'], r['key'], r['asc'])
        senses[k] = senses.get(k, 0) + 1
    blocks = sum(r['n'] for r in fw_cmds if r['lun'] == 0 and r['op'] in READS and r['st'] == 0)
    dur = (fw[-1]['t'] - fw[0]['t']) / 1000 if fw else 0
    print('firmware phase: %d commands, %d blocks read (%.1f MiB) in %.1f s, slowest %d ms; failed (op key/asc): %s'
          % (len(fw_cmds), blocks, blocks * 2048 / 2**20, dur, max((r['ms'] for r in fw_cmds), default=0),
             ', '.join('%s x%d' % kv for kv in sorted(senses.items())) or 'none'))
    print('LUNs used in the firmware phase: %s' % (', '.join('LUN %d: %d commands' % (lun, sum(1 for r in fw_cmds if r['lun'] == lun))
                                                     for lun in sorted({r['lun'] for r in fw_cmds})) or 'none'))
    print('kernel %s, initrds %s, OS took over: %s' % (kernel, initrds, os_inquiry))
    if args.marker:
        serial = open(args.serial, 'rb').read() if args.serial else b''
        for marker in args.marker:
            found = marker.encode() in serial
            print('serial marker %s: %s' % (marker, 'found' if found else 'absent'))
            if not found:
                problems.append('serial marker %s absent' % marker)
        later = [r for r in recs[end:] if r['kind'] == 'cmd']
        print('LUNs used after the handoff: %s' % (', '.join('LUN %d: %d commands' % (lun, sum(1 for r in later if r['lun'] == lun))
                                                     for lun in sorted({r['lun'] for r in later})) or 'none'))
    check_hid(args, log, problems)
    asked = [name for name, on in (('quiet', args.hid_quiet), ('runs', args.hid_run), ('cmdline', args.cmdline),
                                   ('cut', args.cmdline_cut), ('mouse', args.hid_mouse),
                                   ('hogp', args.hogp_emitted is not None or args.hogp_blocked is not None or
                                    args.hogp_blocked_max is not None or args.hogp_last_zero)) if on]
    print(('FAIL ' + '; '.join(problems)) if problems else 'PASS firmware read kernel and initrd cleanly, OS took over'
          + ('; hid %s' % ', '.join(asked) if asked else ''))
    return 1 if problems else 0


if __name__ == '__main__':
    sys.exit(main())

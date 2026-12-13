#!/usr/bin/env python3
"""Host references for the dongle's HID output, built from the firmware's own td_hid sources (no copied tables).

  trace(path)    the reports a DuckyScript file makes, from components/td_hid/tests/trace.c: what the firmware's
                 `hid dry <name.ds>` sums up as reports, ms and hash (both call td_hid_dry())
  descriptor()   the HID report descriptor, from tools/hid_desc.c (td_hid_report_descriptor())

Each helper is compiled with cc into build.nosync/hid-ref/ when it is missing or older than its sources. Used by
tools/verify_hid.py and the host tests (tests/test_script_samples.py, tests/test_verify_hid.py).

  hid_ref.py SCRIPT.ds ...   print each script's summary in the form of `hid dry`'s reply
"""
import os
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
HID = ROOT / 'components' / 'td_hid'
OUT = ROOT / 'build.nosync' / 'hid-ref'
HELPERS = {'trace': HID / 'tests' / 'trace.c', 'hid_desc': ROOT / 'tools' / 'hid_desc.c'}  # each links td_hid.c
FLAGS = ('-std=c11', '-O1', '-Wall', '-Wextra', '-Werror')
FNV_OFFSET, FNV_PRIME = 0x811c9dc5, 0x01000193  # FNV-1a 32-bit, as td_hid_dry() and trace.c hash the reports


class Refused(Exception):
    """td_hid refused the script: the 1-based line (0 when the reason is about no line) and trace's reason."""

    def __init__(self, line, reason):
        super().__init__('refused line %d: %s' % (line, reason))
        self.line, self.reason = line, reason


def build(name):
    """The helper's path, compiled first when missing or older than its source, td_hid.c or td_hid.h."""
    exe = OUT / name
    sources = (HELPERS[name], HID / 'td_hid.c', HID / 'include' / 'td_hid.h')
    if exe.exists() and exe.stat().st_mtime >= max(s.stat().st_mtime for s in sources):
        return exe
    OUT.mkdir(parents=True, exist_ok=True)
    tmp = exe.with_name(name + '.tmp')
    cmd = ['cc', *FLAGS, '-I', str(HID / 'include'), str(HELPERS[name]), str(HID / 'td_hid.c'), '-o', str(tmp)]
    result = subprocess.run(cmd, capture_output=True, text=True, timeout=120)
    if result.returncode:
        raise RuntimeError('building %s failed: %s' % (name, result.stderr.strip()))
    os.replace(tmp, exe)
    return exe


def fnv1a(data):
    h = FNV_OFFSET
    for b in data:
        h = ((h ^ b) * FNV_PRIME) & 0xffffffff
    return h


def trace(path):
    """{'reports': [(ms, bytes)], 'count', 'ms', 'hash'} of the script at path (report protocol, ideal clock from
    0 ms; trace.c's output format). Raises Refused when td_hid refuses it. The hash is checked again here over the
    printed bytes, so the summary and the report list are the same run."""
    result = subprocess.run([str(build('trace')), str(path)], capture_output=True, text=True, timeout=60)
    if result.returncode == 1:
        m = re.fullmatch(r'refused line (\d+): (.*)', result.stderr.strip(), re.S)
        raise Refused(int(m.group(1)) if m else 0, m.group(2) if m else result.stderr.strip())
    if result.returncode:
        raise RuntimeError('trace %s: exit %d: %s' % (Path(path).name, result.returncode, result.stderr.strip()))
    lines = result.stdout.splitlines()
    if len(lines) < 2:
        raise RuntimeError('trace %s: no summary lines' % Path(path).name)
    summary = re.fullmatch(r'reports (\d+) ms (\d+)', lines[-2])
    digest = re.fullmatch(r'hash ([0-9a-f]{8})', lines[-1])
    reports = []
    for line in lines[:-2]:
        ms, _, data = line.partition(' ')
        reports.append((int(ms), bytes.fromhex(data)))
    if not summary or not digest or int(summary.group(1)) != len(reports):
        raise RuntimeError('trace %s: summary does not match its report lines' % Path(path).name)
    if fnv1a(b''.join(data for _, data in reports)) != int(digest.group(1), 16):
        raise RuntimeError('trace %s: hash does not match the printed reports' % Path(path).name)
    return {'reports': reports, 'count': len(reports), 'ms': int(summary.group(2)), 'hash': digest.group(1)}


def descriptor():
    """td_hid_report_descriptor()'s bytes."""
    result = subprocess.run([str(build('hid_desc'))], capture_output=True, text=True, timeout=60)
    if result.returncode:
        raise RuntimeError('hid_desc: exit %d: %s' % (result.returncode, result.stderr.strip()))
    return bytes.fromhex(result.stdout.strip())


def summary(t):
    """A trace's summary in the words of the firmware's `hid dry` reply."""
    return 'reports=%d ms=%d hash=%s' % (t['count'], t['ms'], t['hash'])


def main(paths):
    if not paths:
        print(__doc__.strip().splitlines()[-1].strip())
        return 2
    status = 0
    for path in paths:
        try:
            print('%s: %s' % (Path(path).name, summary(trace(path))))
        except Refused as e:
            print('%s: %s' % (Path(path).name, e))
            status = 1
    return status


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))

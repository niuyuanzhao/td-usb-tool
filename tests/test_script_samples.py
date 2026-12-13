#!/usr/bin/env python3
"""The HID script samples (examples/scripts/*.ds) compile with td_hid and stay as recorded, host only.

Each sample: a script name by the card's rule (verify_hid.NAME), plain ASCII, at most TD_HID_SCRIPT_MAX bytes,
compiled by the trace tool (tools/hid_ref.py: components/td_hid/tests/trace.c linked with td_hid.c), ending with
every key released, and its summary (reports, ms, hash, the words of `hid dry`) equal to RECORDED, so a change of
a sample or of td_hid's timing shows here first. debian-preseed.ds must type exactly the boot parameters its answer
set's README.txt documents: the reports of `STRING  <those parameters>` are one unbroken run of its reports (the
same compiler both times, so no second key table). The seed table (tools/make_seed.py) carries every sample to
/tdongle/scripts/ byte for byte, and nothing else there.
"""
from pathlib import Path
import re
import sys
import types
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / 'tools'))
import hid_ref  # noqa: E402
import make_seed  # noqa: E402
with patch.dict(sys.modules, {'serial': types.SimpleNamespace(), 'serial.tools': types.SimpleNamespace(list_ports=None)}):
    import verify_hid  # noqa: E402

SAMPLES = ROOT / 'examples' / 'scripts'
README = ROOT / 'examples' / 'answers' / 'debian-preseed' / 'README.txt'
SCRIPT_MAX = int(re.search(r'#define TD_HID_SCRIPT_MAX (\d+)U', (hid_ref.HID / 'include' / 'td_hid.h').read_text()).group(1))
RELEASED = bytes([1, 0, 0, 0, 0, 0, 0, 0, 0])  # keyboard report ID 1, nothing pressed (report protocol)
RECORDED = {
    'debian-preseed.ds': 'reports=132 ms=2320 hash=be9eb82b',
    'hello.ds': 'reports=48 ms=980 hash=b643a85b',
}


def samples():
    return sorted(p for p in SAMPLES.iterdir() if not p.name.startswith('.'))


def contains_run(haystack, needle):
    return any(haystack[i:i + len(needle)] == needle for i in range(len(haystack) - len(needle) + 1))


class SampleTests(unittest.TestCase):
    def test_recorded_set(self):
        self.assertEqual([p.name for p in samples()], sorted(RECORDED))

    def test_each_sample(self):
        for path in samples():
            with self.subTest(sample=path.name):
                data = path.read_bytes()
                self.assertTrue(path.is_file() and re.fullmatch(verify_hid.NAME, path.name))
                self.assertTrue(0 < len(data) <= SCRIPT_MAX)
                data.decode('ascii')
                t = hid_ref.trace(path)
                self.assertEqual(t['reports'][-1][1], RELEASED)
                self.assertEqual(hid_ref.summary(t), RECORDED[path.name])

    def test_debian_types_the_documented_parameters(self):
        params = [l.strip() for l in README.read_text().split('\n') if 'preseed/file=' in l]
        self.assertEqual(len(params), 1)
        self.assertTrue(params[0].startswith('auto=true priority=critical '))
        hid_ref.OUT.mkdir(parents=True, exist_ok=True)
        ref = hid_ref.OUT / 'readme-parameters.ds'
        ref.write_text('STRING  ' + params[0] + '\n')  # after a space, as README.txt says to append it
        want = [data for _, data in hid_ref.trace(ref)['reports']]
        have = [data for _, data in hid_ref.trace(SAMPLES / 'debian-preseed.ds')['reports']]
        self.assertTrue(contains_run(have, want))

    def test_seed_carries_the_samples(self):
        seeded = {rel: data for rel, data in make_seed.tree_files() if rel.startswith('scripts/')}
        self.assertEqual(seeded, {'scripts/' + p.name: p.read_bytes() for p in samples()})


if __name__ == '__main__':
    result = unittest.main(verbosity=1, exit=False).result
    if not result.wasSuccessful():
        sys.exit(1)
    print('PASS HID script samples: %s compile with td_hid as recorded; debian-preseed.ds types its README '
          'parameters; seeded to /tdongle/scripts' % ', '.join('%s %s' % kv for kv in sorted(RECORDED.items())))

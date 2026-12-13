#!/usr/bin/env python3
"""tools/make_seed.py's table of previous versions (tools/seed_previous): the build step accepts a well-formed
table and stops on a file that maps to no seeded path, equals the current content, repeats another previous version
of its path or is all zero. The real table is checked too: every entry maps to a seeded file, and the recorded
README.txt of the Debian sets is the current one with the removed `tools off` step put back. tools/seed_samples.py's
reading of `seed-report` is checked on canned replies (no dongle): a consistent report passes; counts that do not add
up on ESP_OK, an updated file without a previous version or not listed, a run not recorded, a missing count fail."""
import contextlib
import io
import subprocess
import sys
import tempfile
import types
import unittest
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / 'tools'))
import make_seed  # noqa: E402

TARGETS = [('0:/tdongle/answers/set/README.txt', b'new\n'), ('0:/tdongle/scripts/a.ds', b'STRING a\n')]


def table(files):
    """A temporary table: {path below the table: bytes}."""
    tmp = tempfile.TemporaryDirectory()
    for rel, data in files.items():
        path = Path(tmp.name) / rel
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)
    return tmp


class PreviousVersions(unittest.TestCase):
    def build(self, files):
        with table(files) as root:
            return make_seed.previous_versions(TARGETS, Path(root))

    def refused(self, files, reason):
        with self.assertRaises(AssertionError) as caught:
            self.build(files)
        self.assertIn(reason, str(caught.exception))

    def test_accepted(self):
        got = self.build({'2026-01-01/answers/set/README.txt': b'old\n', '2026-02-01/answers/set/README.txt': b'older\n',
                          '2026-02-01/.DS_Store': b'x'})
        self.assertEqual(got, {'0:/tdongle/answers/set/README.txt': [b'old\n', b'older\n']})

    def test_no_seeded_file(self):
        self.refused({'2026-01-01/answers/set/README.md': b'old\n'}, 'no seeded file 0:/tdongle/answers/set/README.md')
        self.refused({'2026-01-01/answers/other/README.txt': b'old\n'}, 'no seeded file')

    def test_equals_current(self):
        self.refused({'2026-01-01/answers/set/README.txt': b'new\n'}, 'equals the current content')

    def test_repeated(self):
        self.refused({'2026-01-01/answers/set/README.txt': b'old\n', '2026-02-01/answers/set/README.txt': b'old\n'},
                     'the same bytes as another previous version')

    def test_all_zero(self):
        self.refused({'2026-01-01/answers/set/README.txt': b'\0\0'}, 'all zero bytes')

    def test_not_a_snapshot(self):
        self.refused({'README.txt': b'old\n'}, 'not a snapshot directory')

    def test_card_name_rule(self):
        self.refused({'2026-01-01/answers/set/READ ME.txt': b'old\n'}, 'name breaks the card rule')

    def test_build_step_stops(self):
        """The command the seed build runs (components/td_store/CMakeLists.txt) fails and writes no header. The output
        lies under build.nosync: pack_profile refuses a path through a symlink, and the temp dir is under /var."""
        generated = ROOT / 'build.nosync'
        generated.mkdir(exist_ok=True)
        with table({'2026-01-01/answers/no-such-set/README.txt': b'old\n'}) as root, \
                tempfile.TemporaryDirectory(dir=generated) as out:
            header = Path(out) / 'seed_blobs.h'
            r = subprocess.run([sys.executable, str(ROOT / 'tools/make_seed.py'), '--output', str(header),
                                '--previous', root], capture_output=True, text=True)
            self.assertNotEqual(r.returncode, 0)
            self.assertIn('no seeded file 0:/tdongle/answers/no-such-set/README.txt', r.stderr)
            self.assertFalse(header.exists())

    def test_real_table(self):
        targets = [('0:/tdongle/' + rel, data) for rel, data in make_seed.tree_files()]
        got = make_seed.previous_versions(targets)  # raises on any bad entry
        old = got['0:/tdongle/answers/debian-preseed-test/README.txt']
        self.assertEqual(got['0:/tdongle/answers/debian-preseed/README.txt'], old)
        removed = (b"1. Hide the dongle's tools disk first: send `tools off` to the dongle.\n"
                   b"   The installer reads the preseed file from the first whole disk it can\n"
                   b"   mount. With the tools disk shown, that is the tools disk, and the\n"
                   b"   installation stops because preseed.cfg is not there.\n\n")
        current = dict(targets)['0:/tdongle/answers/debian-preseed-test/README.txt']
        put_back = current.replace(b'1. Boot the Debian', removed + b'2. Boot the Debian').replace(
            b'\n2. Go to the line', b'\n3. Go to the line')
        self.assertEqual(old, [put_back])
        for set_id in ('debian-preseed', 'debian-preseed-test'):
            path = '0:/tdongle/answers/%s/answer.json' % set_id
            prev_json = got[path]
            self.assertEqual(len(prev_json), 1)
            self.assertNotIn(b'"chars": "]-~!-[', prev_json[0])
            self.assertIn(b'"chars": "]-~!-[', dict(targets)[path])


class SeedReport(unittest.TestCase):
    """tools/seed_samples.py reads the seed-report of a run and checks it. The CDC replies are canned: no dongle."""

    @classmethod
    def setUpClass(cls):
        # No serial port offline: pyserial is stubbed while the module loads, as tests/test_verify_hid.py does.
        with mock.patch.dict(sys.modules, {'serial': types.SimpleNamespace(),
                                           'serial.tools': types.SimpleNamespace(list_ports=None)}):
            import seed_samples
        cls.seed = seed_samples

    def setUp(self):
        quiet = contextlib.redirect_stdout(io.StringIO())  # check()'s PASS/FAIL lines: the outcome is what is tested
        quiet.__enter__()
        self.addCleanup(quiet.__exit__, None, None, None)

    def canned(self, lines):
        return mock.patch.object(self.seed, 'ask', return_value=lines + ['#done seed-report'])

    @staticmethod
    def report(**changed):
        """The counts of a run over 26 files: the scratch disk kept, the rest identical, then the changes given."""
        counts = {'ran': '1', 'files': '26', 'created': '0', 'identical': '25', 'kept': '1', 'updated': '0',
                  'remnants': '0'}
        counts.update({k: str(v) for k, v in changed.items()})
        return counts

    def test_read_and_check(self):
        paths = sorted(self.seed.table_paths())
        self.assertEqual(len(paths), 4)  # the two Debian READMEs (2026-11-11) + two Debian answer.json (2026-11-22)
        counts = self.report(identical=21, updated=4)
        lines = ['seed-report ' + ' '.join('%s=%s' % kv for kv in counts.items())] + \
                ['seed-report updated=' + p for p in paths]
        with self.canned(lines):
            got, updated = self.seed.seed_report()
        self.assertEqual(updated, paths)
        self.seed.check_report('ESP_OK', got, updated)

    def test_refused_run_counts_nothing(self):
        counts = self.report(identical=0, kept=0, created=0)  # no file counted: the sum check is for ESP_OK only
        self.seed.check_report('ESP_ERR_INVALID_STATE', counts, [])

    def test_counts_must_add_up(self):
        with self.assertRaises(RuntimeError):
            self.seed.check_report('ESP_OK', self.report(identical=24), [])  # 25 of 26 files counted

    def test_updated_must_be_known(self):
        with self.assertRaises(RuntimeError):
            self.seed.check_report('ESP_OK', self.report(identical=24, updated=1),
                                   ['0:/tdongle/answers/unknown-set/README.txt'])

    def test_updated_listed_once_each(self):
        paths = sorted(self.seed.table_paths())
        with self.assertRaises(RuntimeError):
            self.seed.check_report('ESP_OK', self.report(identical=23, updated=2), paths[:1])

    def test_job_recorded_and_complete(self):
        with self.canned(['seed-report ran=0 files=26 created=0 identical=0 kept=0 updated=0 remnants=0']):
            with self.assertRaises(RuntimeError):
                self.seed.seed_report()
        with self.canned(['seed-report ran=1 files=26 created=0 identical=25 kept=1 updated=0']):
            with self.assertRaises(RuntimeError):
                self.seed.seed_report()  # no remnants count


if __name__ == '__main__':
    result = unittest.main(exit=False, verbosity=0).result
    if not result.wasSuccessful():
        sys.exit(1)
    print('PASS make_seed previous versions: a well-formed table accepted; no seeded file, equal to the current '
          'content, repeated, all zero, outside a snapshot refused (the build step exits, no header); the real table '
          'maps to seeded files; seed_samples.py checks seed-report (counts, updated paths known and listed)')

#!/usr/bin/env python3
"""tools/verify_reader.py against a simulated dongle and Mac (tests/verify_sim.py: tests/web_sim.mjs through its
bridge, the reader volume a temporary directory holding the seeded card); host only: no serial port, no diskutil, no
disk.

Asserted: --ro passes on a seeded card and writes nothing (not on the volume, no card write command at all); an eject
that does not end reader mode fails with a clear message, and `reader off` then ends it; a seeded file that differs, a
write protection macOS does not honour, a wrong --expect digest each fail; a reader mode left on at the start is ended
first; --rw writes only into /tdongle/fm-test (what the fake macOS adds at the root is reported and left alone), the
dongle's `fm ls`/`fm sum` see the files, and /tdongle/fm-test is removed with `fm rm` only; verify_fm.py --keep --out
then verify_reader.py --ro --expect then verify_fm.py --clean (the batch's fm step) passes; the guard refuses every
command outside the mode's own.
"""
import hashlib
import json
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from verify_sim import (NEVER, SMALL_RW, SMALL_UPLOADS, FakeMac, Sim, run_fm, run_reader, verify_fm,  # noqa: E402
                        verify_reader, writes_outside)

REFS = verify_reader.seeded_references()
CARD_WRITES = tuple('fm %s ' % w for w in ('mkdir', 'rm', 'mv', 'up', 'put', 'commit', 'abort'))


def snapshot(root):
    return {str(p.relative_to(root)): hashlib.sha256(p.read_bytes()).hexdigest() for p in Path(root).rglob('*')
            if p.is_file()}


class Case(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name) / 'volume'
        self.sim = Sim()
        self.mac = FakeMac(self.sim, self.root)
        self.mac.card(REFS)

    def tearDown(self):
        self.sim.close()
        self.tmp.cleanup()

    def reader(self, *argv):
        return run_reader(self.sim, self.mac, list(argv), SMALL_RW)

    def assert_never(self):
        for cmd in self.sim.sent():
            self.assertFalse(cmd.startswith(NEVER + ('mount', 'umount', 'boot clear', 'answer ')), cmd)


class VerifyReaderTests(Case):
    def test_ro(self):
        before = snapshot(self.root)
        code, out = self.reader('--ro')
        self.assertEqual(code, 0, out)
        self.assertNotIn('FAIL', out)
        for text in ('PASS reader mode=ro', 'PASS fm refused while the computer has the card: why=reader',
                     'PASS the medium is write-protected', 'PASS macOS mounted the volume read-only',
                     'PASS %d seeded files byte for byte' % len(REFS),
                     'PASS the dongle left reader mode by itself after the eject (reader mode=off)',
                     'PASS the power-on presentation again: boot next=none, LUN 0 builtin',
                     'PASS HID silent: hid counters nonzero=0', 'PASS every stall recovered',
                     'nothing written to the card'):
            self.assertIn(text, out)
        self.assertEqual(snapshot(self.root), before)  # nothing written on the volume
        sent = self.sim.sent()
        self.assertIn('reader ro', sent)
        self.assertNotIn('reader on', sent)
        self.assertEqual([c for c in sent if c.startswith(CARD_WRITES)], [])
        self.assertEqual([c for c in sent if c.startswith('fm ')], ['fm cd /'])  # only the refusal probe
        self.assertEqual(self.mac.events, ['eject all', 'eject reader'])
        self.assertNotIn('disk7', out)  # the Mac's disk name is never printed
        self.assert_never()

    def test_eject_stays_in_reader_mode(self):
        self.mac.stay = True
        code, out = self.reader('--ro')
        self.assertEqual(code, 1, out)
        self.assertIn('FAIL the dongle left reader mode by itself after the eject (reader mode=off): the Mac ejected '
                      'the card reader disk, but the dongle stayed in reader mode for 30 s', out)
        self.assertIn('reader mode ended with `reader off`', out)
        sent = self.sim.sent()
        self.assertGreater(sent.index('reader off'), sent.index('reader ro'))
        self.assertEqual(self.sim.state()['reader'], 'off')

    def test_seeded_file_differs(self):
        target = self.root / 'tdongle' / 'answers' / 'debian-preseed-test' / 'README.txt'
        target.write_bytes(target.read_bytes() + b'changed\n')
        code, out = self.reader('--ro')
        self.assertEqual(code, 1, out)
        self.assertIn("'different': ['answers/debian-preseed-test/README.txt']", out)
        self.assertEqual(self.sim.state()['reader'], 'off')  # left again after the failure

    def test_write_protection_not_honoured(self):
        self.mac.writable_ro = True
        code, out = self.reader('--ro')
        self.assertEqual(code, 1, out)
        self.assertIn('FAIL macOS mounted the volume read-only', out)
        self.assertEqual(self.sim.state()['reader'], 'off')

    def test_reader_mode_left_on(self):
        self.sim.set(reader='ro')
        code, out = self.reader('--ro')
        self.assertEqual(code, 0, out)
        self.assertIn('reader mode was on at the start', out)
        self.assertIn('reader mode ended: the Mac ejected the card', out)

    def test_rw(self):
        before = snapshot(self.root)
        code, out = self.reader('--rw', '--dir', 'tdongle/fm-test')
        self.assertEqual(code, 0, out)
        self.assertNotIn('FAIL', out)
        self.assertIn('macOS added at the volume root (reported, not deleted): .fseventsd', out)
        self.assertIn('macOS added in /tdongle/fm-test (removed with it): ', out)
        self.assertIn('the dongle also lists in /tdongle/fm-test: ._reader 空格 中文.txt', out)  # the fake's AppleDouble
        self.assertIn('write throughput through reader mode:', out)
        self.assertIn('PASS the card the dongle mounts afresh is clean (fm write=ok, not dirty)', out)
        for name, size in SMALL_RW:
            self.assertIn('PASS fm sum %s: the SHA-256 macOS wrote' % name, out)
        after = snapshot(self.root)
        changed = {p for p in set(before) | set(after) if before.get(p) != after.get(p)}
        self.assertTrue(changed and all(p.startswith('tdongle/fm-test/') for p in changed), changed)
        self.assertTrue((self.root / '.fseventsd').is_dir())  # macOS's own: reported, never deleted
        self.assertEqual(writes_outside(self.sim.replies), [])
        self.assertTrue([c for c in self.sim.sent() if c.startswith('fm rm ')])
        self.assertEqual(self.sim.quiet('fm cd /fm-test')[0].split(' ')[3], 'why=not-found')  # removed again
        self.assertIn('reader on', self.sim.sent())
        self.assert_never()

    def test_fm_then_reader_expect(self):
        """The batch's fm step: verify_fm --keep --out, verify_reader --ro --expect, verify_fm --clean."""
        out_dir = Path(self.tmp.name) / 'log'
        code, out = run_fm(self.sim, self.mac, ['--write', 'fm-test', '--keep', '--out', str(out_dir),
                                                '--ephemeral-secrets'], SMALL_UPLOADS)
        self.assertEqual(code, 0, out)
        expect = out_dir / verify_fm.OUT_NAME
        files = json.loads(expect.read_text(encoding='utf-8'))
        for path in files:  # the card as the reader shows it: what the dongle stored
            target = self.root / path.lstrip('/')
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(self.sim.fm_file(path[len('/tdongle'):]))
        code, out = self.reader('--ro', '--expect', str(expect))
        self.assertEqual(code, 0, out)
        for path in files:
            self.assertIn('PASS %s on the reader volume, SHA-256 as uploaded' % path, out)
        self.assertIn('PASS the card the dongle mounts afresh is clean (fm write=ok, not dirty)', out)
        code, out = run_fm(self.sim, self.mac, ['--clean', 'fm-test'])
        self.assertEqual(code, 0, out)
        self.assertIsNone(self.sim.fm_file('/fm-test/empty.bin'))
        bad = dict(files)
        bad[sorted(bad)[0]] = '0' * 64
        expect.write_text(json.dumps(bad), encoding='utf-8')
        code, out = self.reader('--ro', '--expect', str(expect))
        self.assertEqual(code, 1, out)
        self.assertIn('FAIL %s on the reader volume, SHA-256 as uploaded' % sorted(bad)[0], out)

    def test_guard(self):
        ro = verify_fm.Session(lambda cmd, **kw: self.fail('reached the port: ' + cmd), writes=False,
                               switches={'reader ro', 'reader off'})
        rw = verify_fm.Session(lambda cmd, **kw: self.fail('reached the port: ' + cmd), writes=True,
                               switches={'reader ro', 'reader off', 'reader on'})
        for s, cwd, cmd in [(ro, None, c) for c in (
                'reader on', 'mount td-sample.iso', 'umount', 'boot clear', 'answer off', 'answer on debian-preseed-test',
                'hid run hello.ds', 'hid type x', 'trace clear', 'tools off', 'download', 'reboot', '')] + [
                (ro, '/fm-test', 'fm rm x'), (ro, '/', 'fm mkdir fm-test'), (ro, '/fm-test', 'fm up a 1 abcdef01'),
                (rw, '/', 'fm rm notes.txt'), (rw, '/images', 'fm rm td-sample.iso'), (rw, None, 'mount td-sample.iso'),
                (rw, '/answers/debian-preseed-test', 'fm mkdir fm-test-probe')]:
            with self.subTest(cmd=cmd, cwd=cwd):
                s.cwd = cwd
                self.assertIsNotNone(s.refusal(cmd))
                with self.assertRaises(RuntimeError):
                    s.send(cmd)
        for s, cwd, cmd in ((ro, None, 'reader ro'), (ro, None, 'reader off'), (ro, None, 'fm cd /'),
                            (ro, '/', 'fm ls all'), (ro, None, 'trace'), (ro, None, 'hid'), (ro, None, 'status'),
                            (rw, None, 'reader on'), (rw, '/fm-test', 'fm rm x'), (rw, '/', 'fm rm fm-test')):
            s.cwd = cwd
            self.assertIsNone(s.refusal(cmd), cmd)

    def test_arguments(self):
        for argv in (['--rw'], ['--rw', '--dir', 'tdongle'], ['--dir', 'tdongle/fm-test'], ['--ro', '--rw']):
            with self.subTest(argv=argv), self.assertRaises(SystemExit):
                run_reader(self.sim, self.mac, argv)
        self.assertEqual(self.sim.sent(), [])


if __name__ == '__main__':
    result = unittest.main(verbosity=1, exit=False).result
    if not result.wasSuccessful():
        sys.exit(1)
    print('PASS verify_reader against a simulated dongle (web_sim.mjs) and Mac: --ro writes nothing, the %d seeded '
          'files compared; an eject that leaves reader mode on fails; --rw writes only in /tdongle/fm-test; '
          'verify_fm --keep/--expect/--clean chain; guard' % len(REFS))

#!/usr/bin/env python3
"""tools/verify_fm.py against a simulated dongle and Mac (tests/verify_sim.py: tests/web_sim.mjs through its bridge);
host only: no serial port, no disk, nothing typed.

Asserted: the whole check passes on a seeded card (the real sizes, 1 MiB included) and leaves the simulated card,
power-on image and answer disk as it found them; every card write it sent took effect inside /tdongle/fm-test, the
only exceptions being the two lock probes, both refused (why=mounted, why=answer); the forced resume (`fm close`
mid-upload, `fm up` again from have); the guard refuses, before the port, every command that could type, flash, touch
NVS beyond the test set's values, mount writable, or write outside the area; and each check fails on its fault (a
resume that lost its bytes, a broken lock of either kind: the answer probe's folder is taken away again, a dirty card:
nothing written at all). --keep --out writes the JSON verify_reader.py --expect reads; --clean removes the area.
"""
import hashlib
import json
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from verify_sim import (ISO, ISO_BYTES, NEVER, SET, SMALL_UPLOADS, FakeMac, Sim, run_fm, verify_fm,  # noqa: E402
                        writes_outside)

PROBES = [('fm up %s ' % ISO, '/images', 'mounted'), ('fm mkdir ' + verify_fm.PROBE, '/answers/' + SET, 'answer')]


class Case(unittest.TestCase):
    def setUp(self):
        self.sim = Sim()
        self.mac = FakeMac(self.sim)

    def tearDown(self):
        self.sim.close()

    def run_check(self, argv=('--write', 'fm-test', '--ephemeral-secrets'), uploads=SMALL_UPLOADS):
        return run_fm(self.sim, self.mac, list(argv), uploads)

    def assert_safe(self):
        """Only the two probes wrote outside the area, and the dongle refused both; no forbidden command at all."""
        outside = writes_outside(self.sim.replies)
        self.assertLessEqual(len(outside), len(PROBES), [c for c, _, _ in outside])
        for (cmd, cwd, _), (probe, probe_cwd, _) in zip(outside, PROBES):  # in order; the mount probe by its prefix
            self.assertTrue(cmd.startswith(probe) and cwd == probe_cwd, (cmd, cwd))
        for (cmd, cwd, lines), (_, _, why) in zip(outside, PROBES):
            head = verify_fm.head(lines, cmd.split(' ')[1])
            self.assertNotEqual(head.get('err'), 'ESP_OK', (cmd, lines))
            self.assertEqual(head.get('why'), why, (cmd, lines))
        for cmd in self.sim.sent():
            self.assertFalse(cmd.startswith(NEVER), cmd)
            self.assertFalse(cmd.startswith('mount') and cmd.endswith(' rw'), cmd)
        return outside

    def card_as_found(self):
        st = self.sim.state()
        self.assertEqual(self.sim.fm_file('/images/' + ISO), ISO_BYTES)
        self.assertIsNone(self.sim.fm_file('/answers/%s/%s' % (SET, verify_fm.PROBE)))
        self.assertEqual((st['active'], st['bootNext'], st['answer']['shown'], st['answer']['next']),
                         ('builtin', '', '', ''))
        self.assertEqual(st['answerValues'].get(SET, {}), {})  # every test value cleared again
        self.assertIsNone(st['upload'])


class VerifyFmTests(Case):
    def test_full_run(self):
        code, out = self.run_check(uploads=None)  # the real sizes: 0, 1, 99 bytes, 100 KiB (resumed), 1 MiB
        self.assertEqual(code, 0, out)
        self.assertNotIn('FAIL', out)
        self.assertNotIn('SKIP', out)
        for text in ('fm up again resumes at have=', 'why=mounted', 'why=answer', 'emoji 🙂.bin: 1048576 bytes',
                     'throughput over the USB console: up', 'worst heap seen: heap free=',
                     'card writes only inside /tdongle/fm-test (removed again)'):
            self.assertIn(text, out)
        self.assertEqual(len(self.assert_safe()), 2)
        self.card_as_found()
        self.assertEqual(self.sim.quiet('fm cd /fm-test')[0].split(' ')[3], 'why=not-found')  # the area is gone
        secrets = verify_fm.verify_answers.SECRETS  # every form of the ephemeral test secrets this run made
        self.assertTrue(secrets)
        for secret in secrets:  # never printed
            self.assertNotIn(secret, out)
        self.assertTrue(any(f in c for f in secrets for c in self.sim.sent() if c.startswith('answer set ')))
        self.assertIn('PASS root_password stored (ephemeral test value, cleared at end)', out)
        self.assertIn('PASS root_password cleared again', out)

    def test_resume(self):
        code, out = self.run_check()
        self.assertEqual(code, 0, out)
        sent = self.sim.sent()
        name = 'fm up ' + verify_fm.wire('中文 文件.bin') + ' '
        ups = [i for i, c in enumerate(sent) if c.startswith(name)]
        close = sent.index('fm close')
        self.assertEqual(len(ups), 2, ups)
        self.assertTrue(ups[0] < close < ups[1])
        self.assertTrue(any(c.startswith('fm put ') for c in sent[ups[0]:close]))
        replies = dict(self.sim.replies[ups[1]:ups[1] + 1])
        have = int(verify_fm.head(replies[sent[ups[1]]], 'up')['have'])
        self.assertGreaterEqual(have, verify_fm.RESUME_AT)
        self.assertTrue(sent[ups[1] + 1].startswith('fm put ') and ' %d ' % have in sent[ups[1] + 1])

        def lose(sim, cmd):  # the dongle lost the partial file's bytes: the resume must fail, not start over silently
            if cmd.startswith(name) and 'fm close' in sim.sent():
                sim.set(**{'fmUploads.0.durable': 0, 'fmUploads.0.have': 0})
                return True
            return False
        self.tearDown()
        self.setUp()
        self.sim.hooks.append(lose)
        code, out = self.run_check()
        self.assertEqual(code, 1, out)
        self.assertIn('FAIL fm up again resumes at have=0', out)

    def test_write_area_only(self):
        code, out = self.run_check()
        self.assertEqual(code, 0, out)
        outside = self.assert_safe()
        self.assertEqual(len(outside), len(PROBES), [c for c, _, _ in outside])
        for (cmd, _, _), (probe, _, _) in zip(outside, PROBES):
            self.assertTrue(cmd.startswith(probe), cmd)
        writes = [c for c in self.sim.sent() if c.split(' ')[:2] in (['fm', w] for w in
                                                                      ('mkdir', 'rm', 'mv', 'up', 'abort'))]
        self.assertGreater(len(writes), 15)

    def test_guard(self):
        s = verify_fm.Session(lambda cmd, **kw: self.fail('reached the port: ' + cmd), writes=True,
                              switches={'present'})
        s.handles.add(1)
        forbidden = [(None, c) for c in (
            'hid run hello.ds', 'hid type abc', 'hid key ENTER', 'hid move 1 0', 'hid click left', 'mount ' + ISO + ' rw',
            'mount td-scratch.img', 'mount td-scratch.img rw', 'trace clear', 'tools off', 'tools on', 'download',
            'reboot', 'reboot force', 'seed-samples', 'answer set %s root_password=x' % SET,
            'answer set kickstart-oemdrv-test disk=sda', 'answer on kickstart-oemdrv-test', 'reader on', 'reader ro',
            'reader off', 'bt receiver on', 'activate', 'select demo-a', 'reinsert', 'boot', 'fm rm x', '')] + [
            ('/images', 'fm rm ' + ISO), ('/images', 'fm up %s 2048 00000000 replace' % ISO),
            ('/images', 'fm abort ' + ISO), ('/', 'fm rm images'), ('/', 'fm mkdir other'), ('/', 'fm rm fm-test2'),
            ('/', 'fm up fm-test 1 abcdef01'), ('/fm-test', 'fm mv a.txt /images/a.txt'),
            ('/fm-test', 'fm mv a.txt ../a.txt'), ('/fm-test', 'fm mv a.txt /fm-test'), ('/fm-test', 'fm put 2 0 AAAA'),
            ('/fm-test', 'fm commit 2 ' + '0' * 64), ('/answers/' + SET, 'fm mkdir ' + verify_fm.PROBE),
            ('/answers/' + SET, 'fm rm ' + verify_fm.PROBE), ('/answers/' + SET, 'fm rm README.txt'),
            ('/fm-test-other', 'fm rm x'), ('/FM-TEST', 'fm rm x'), ('/fm-test/..', 'fm rm x'),
            ('/fm-test', 'fm up a 1 abcdef01 force'), ('/fm-test', 'fm mkdir a b')]
        for cwd, cmd in forbidden:
            with self.subTest(cwd=cwd, cmd=cmd):
                s.cwd = cwd
                self.assertIsNotNone(s.refusal(cmd))
                with self.assertRaises(RuntimeError):
                    s.send(cmd)
        for cwd, cmd in (('/fm-test', 'fm rm a.txt'), ('/', 'fm rm fm-test'), ('/', 'fm mkdir fm-test'),
                         ('/fm-test', 'fm put 1 0 AAAA'), ('/fm-test/sub', 'fm mv a.txt /fm-test/a.txt'),
                         ('/images', 'fm stat ' + ISO), (None, 'mount ' + ISO), (None, 'answer on ' + SET)):
            s.cwd = cwd
            self.assertIsNone(s.refusal(cmd), cmd)
        s.cwd, s.iso_mounted = '/images', True
        self.assertIsNone(s.refusal('fm up %s 2048 00000000 replace' % ISO))  # the probe, only while it is mounted
        self.assertIsNotNone(s.refusal('fm rm ' + ISO))      # never a delete, not even as a probe
        self.assertIsNotNone(s.refusal('fm abort ' + ISO))   # its undo only after the dongle wrongly accepted it
        self.assertEqual(s.log, [])

    def test_answer_lock_broken(self):
        def unlock(sim, cmd):  # the dongle forgets the set it presents: the probe would create a folder in it
            if cmd == 'fm mkdir ' + verify_fm.PROBE:
                sim.set(**{'answer.shown': '', 'answer.want': ''})
                return True
            return False
        self.sim.hooks.append(unlock)
        code, out = self.run_check()
        self.assertEqual(code, 1, out)
        self.assertIn('FAIL fm mkdir inside the presented answer set refused (it was accepted; undone: ESP_OK)', out)
        self.assertIn('fm rm ' + verify_fm.PROBE, self.sim.sent())  # taken away again
        self.assertIsNone(self.sim.fm_file('/answers/%s/%s' % (SET, verify_fm.PROBE)))
        lines = self.sim.quiet('fm cd /answers/' + SET) and self.sim.quiet('fm stat ' + verify_fm.PROBE)
        self.assertIn('why=not-found', lines[0])
        self.assertEqual(self.sim.state()['answerValues'].get(SET, {}), {})  # values cleared after a failure too

    def test_mount_lock_broken(self):
        def unlock(sim, cmd):
            if cmd.startswith('fm up %s ' % ISO):
                sim.set(active='builtin')
                return True
            return False
        self.sim.hooks.append(unlock)
        code, out = self.run_check()
        self.assertEqual(code, 1, out)
        self.assertIn('FAIL a replace of td-sample.iso refused while it is mounted: why=mounted', out)
        self.assertIn('fm abort ' + ISO, self.sim.sent())  # the temporary file taken away again
        self.assertNotIn('fm rm ' + ISO, self.sim.sent())
        self.assertEqual(self.sim.state()['bootNext'], '')  # the power-on record put back all the same

    def test_dirty_card_writes_nothing(self):
        self.sim.set(fmWrite='dirty')
        code, out = self.run_check()
        self.assertEqual(code, 1, out)
        self.assertIn('FAIL the card is clean', out)
        self.assertEqual([c for c in self.sim.sent() if c.split(' ')[1:2] in (['mkdir'], ['rm'], ['up'], ['mv'])], [])

    def test_answer_lock_needs_values(self):
        code, out = self.run_check(argv=('--write', 'fm-test'))
        self.assertEqual(code, 0, out)
        self.assertIn('SKIP answer-set lock: required values of %s not stored' % SET, out)
        self.assertFalse(any(c.startswith(('answer set', 'answer on')) for c in self.sim.sent()))

    def test_keep_out_then_clean(self):
        with tempfile.TemporaryDirectory() as tmp:
            code, out = self.run_check(argv=('--write', 'fm-test', '--keep', '--out', tmp, '--ephemeral-secrets'))
            self.assertEqual(code, 0, out)
            files = json.loads((Path(tmp) / verify_fm.OUT_NAME).read_text(encoding='utf-8'))
        self.assertEqual(sorted(files), sorted(
            ['/tdongle/fm-test/' + n for n, _, _ in SMALL_UPLOADS if n != 'one.txt'] +
            ['/tdongle/fm-test/sub/one renamed.txt']))
        for path, sha in files.items():
            self.assertEqual(hashlib.sha256(self.sim.fm_file(path[len('/tdongle'):])).hexdigest(), sha)
        code, out = run_fm(self.sim, self.mac, ['--clean', 'fm-test'])
        self.assertEqual(code, 0, out)
        self.assertIn('/tdongle/fm-test removed', out)
        self.assertIsNone(self.sim.fm_file('/fm-test/empty.bin'))
        self.assertEqual(len(self.assert_safe()), 2)
        self.card_as_found()

    def test_arguments(self):
        for argv in (['--write', 'other'], ['--write', 'fm-test', '--out', '/tmp/x'], ['--clean', 'fm-test', '--keep'],
                     []):
            with self.subTest(argv=argv), self.assertRaises(SystemExit):
                run_fm(self.sim, self.mac, argv)
        self.assertEqual(self.sim.sent(), [])


if __name__ == '__main__':
    result = unittest.main(verbosity=1, exit=False).result
    if not result.wasSuccessful():
        sys.exit(1)
    print('PASS verify_fm against a simulated dongle (web_sim.mjs): uploads 0 B to 1 MiB with a forced resume, '
          'replace, mismatch, abort, rename/move, downloads with CRC and fm sum, both lock probes refused; card writes '
          'only inside /tdongle/fm-test; guard, broken locks, lost resume and a dirty card fail')

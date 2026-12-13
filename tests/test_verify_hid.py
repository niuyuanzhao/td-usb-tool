#!/usr/bin/env python3
"""tools/verify_hid.py against a simulated dongle, host only: no serial port, no ioreg, nothing typed anywhere.

The whole check runs against FakeDongle (the replies of main/main.c, `hid dry` answered with the host trace of the
card's file) and a fake macOS HID entry carrying the descriptor of tools/hid_ref.py. Asserted: the exact command
list, that each command passes the guard, that the guard refuses every command that could type, click or move
(before anything reaches the port), that the serial number never appears in the output, and that each check fails
when the dongle misbehaves (a non-zero report, another descriptor, an accepted probe, a wrong hash or size, releases
that never reach the host, a running script).
"""
import contextlib
import io
from pathlib import Path
import sys
import types
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / 'tools'))
import hid_ref  # noqa: E402
with patch.dict(sys.modules, {'serial': types.SimpleNamespace(), 'serial.tools': types.SimpleNamespace(list_ports=None)}):
    import verify_hid  # noqa: E402
    import verify_usb  # noqa: E402

SAMPLES = sorted(p for p in (ROOT / 'examples' / 'scripts').iterdir() if not p.name.startswith('.'))
SERIAL = 'F0E1D2C3B4A5'  # stands for the serial number (the chip's MAC); must never be printed
EXPECTED = ['ping', 'hid', 'info', 'hidtest', 'scripts'] + ['hid dry ' + p.name for p in SAMPLES] + \
           ['hid move 0 0', 'hid', 'hid stop', 'hid', 'hid']
FORBIDDEN = ['hid run hello.ds', 'hid type abc', 'hid type |', 'hid key ENTER', 'hid key CTRL ALT DELETE',
             'hid click left', 'hid wheel 1', 'hid wheel 0', 'hid move 1 0', 'hid move 0 -1', 'hid move 0 0 left',
             'hid move 00 0', 'hid move  0 0', 'hid move 0 0 ', 'hid dry ../x.ds', 'hid dry .x.ds', 'hid dry x.txt',
             'hid dry ' + 'a' * 45 + '.ds', 'hid stop now', 'hid  stop', 'scripts after=x', 'answer set s k=v',
             'download', 'reboot', 'seed-samples', 'mount td-sample.iso', 'hid run', 'hidtest x', '']


class FakeDongle:
    """The firmware's replies to the commands verify_hid may send; any other command fails the test."""

    def __init__(self):
        self.card = {p.name: p for p in SAMPLES}
        self.counters = dict(sent=2, nonzero=0, held=0, refused=0, dropped=0)  # the two releases of the mount
        self.state, self.result = 'idle', 'none'
        self.probe = [verify_hid.PROBE_REFUSED]
        self.dry = {}  # name: reply overriding the computed one
        self.stop_sends = 2

    def status(self):
        return 'hid state=%s script=- line=0 result=%s detail=-' % (self.state, self.result)

    def reply(self, cmd):
        c = self.counters
        if cmd == 'ping':
            return ['pong td-usb-tool/0.7']
        if cmd == 'info':
            return ['info board=T-Dongle-S3 cpu=ESP32-S3 cores=2 flash=16MiB psram=disabled idf=v5',
                    'profile id=builtin bytes=65536 readonly=1 hid=gated']
        if cmd == 'hid':
            return [self.status(), 'hid counters ' + ' '.join('%s=%d' % kv for kv in c.items())]
        if cmd == 'hidtest':
            c['refused'] += 1
            c['sent'] += 1
            return [verify_usb.HIDTEST_GATED]
        if cmd == 'scripts' or cmd.startswith('scripts after='):
            names = sorted(self.card)
            after = cmd[len('scripts after='):] if '=' in cmd else ''
            rest = [n for n in names if n > after]
            page = rest[:16]
            lines = ['scripts result=ESP_OK count=%d total=%d invalid=0 more=%d' % (len(page), len(names),
                                                                                 len(rest) > 16)]
            lines += ['scripts id=%s bytes=%d' % (n, self.card[n].stat().st_size) for n in page]
            return lines + (['scripts next=' + page[-1]] if len(rest) > 16 else [])
        if cmd.startswith('hid dry '):
            name = cmd[len('hid dry '):]
            return self.dry.get(name) or ['hid dry ' + hid_ref.summary(hid_ref.trace(self.card[name]))]
        if cmd == 'hid move 0 0':
            return self.probe
        if cmd == 'hid stop':
            c['sent'] += self.stop_sends
            return ['hid stop ESP_OK', self.status()]
        raise AssertionError('the fake dongle got a command verify_hid must not send: %r' % cmd)

    def ask(self, cmd, timeout=8, disconnect=False):
        return self.reply(cmd) + ['#done ' + cmd]


def entry(descriptor=None):
    return {'VendorID': 0x303a, 'ProductID': 0x4010, 'Transport': 'USB', 'Product': 'T-Dongle USB Tool',
            'PrimaryUsagePage': 1, 'PrimaryUsage': 6, 'SerialNumber': SERIAL, 'kUSBSerialNumberString': SERIAL,
            'DeviceUsagePairs': [{'DeviceUsagePage': 1, 'DeviceUsage': 6}, {'DeviceUsagePage': 1, 'DeviceUsage': 2}],
            'ReportDescriptor': hid_ref.descriptor() if descriptor is None else descriptor}


def run(dongle, devices=None, itf=None):
    """verify_hid.run() against the fakes: (passed, output, commands sent)."""
    verify_hid.SENT.clear()
    out = io.StringIO()
    clock = [0.0]  # a fake clock: waits pass at once
    fake_time = types.SimpleNamespace(monotonic=lambda: clock[0], sleep=lambda s: clock.__setitem__(0, clock[0] + s))
    with patch.object(verify_hid, 'ask', dongle.ask), \
            patch.object(verify_hid, 'hid_devices', lambda: [entry()] if devices is None else devices), \
            patch.object(verify_hid, 'interfaces', lambda: itf or {0: (2, 2, 0), 1: (10, 0, 0), 2: (8, 6, 80),
                                                                   3: (3, 1, 1)}), \
            patch.object(verify_hid, 'time', fake_time), contextlib.redirect_stdout(out):
        try:
            verify_hid.run()
            passed = True
        except RuntimeError:
            passed = False
    return passed, out.getvalue(), list(verify_hid.SENT)


class VerifyHidTests(unittest.TestCase):
    def test_full_run(self):
        passed, out, sent = run(FakeDongle())
        self.assertTrue(passed, out)
        self.assertEqual(sent, EXPECTED)
        self.assertTrue(all(verify_hid.safe(c) for c in sent))
        self.assertNotIn('FAIL', out)
        self.assertNotIn(SERIAL, out)
        self.assertIn('PASS report descriptor read by macOS equals td_hid_report_descriptor()', out)

    def test_guard(self):
        asked = []
        with patch.object(verify_hid, 'ask', lambda cmd, **kw: asked.append(cmd) or []):
            for cmd in FORBIDDEN:
                with self.subTest(cmd=cmd):
                    self.assertFalse(verify_hid.safe(cmd))
                    with self.assertRaises(RuntimeError):
                        verify_hid.send(cmd)
        self.assertEqual(asked, [])

    def test_more_than_one_page(self):
        dongle = FakeDongle()
        for i in range(20):  # the user's own scripts: listed, not dry-run (no sample to compare with)
            dongle.card['own-%02d.ds' % i] = SAMPLES[0]
        passed, out, sent = run(dongle)
        self.assertTrue(passed, out)
        self.assertIn('scripts after=' + sorted(dongle.card)[15], sent)
        self.assertFalse(any(c.startswith('hid dry own-') for c in sent))
        self.assertIn('own-00.ds (%d bytes): no sample' % SAMPLES[0].stat().st_size, out)

    def test_failures(self):
        def nonzero(d):
            d.counters['nonzero'] = 1

        def running(d):
            d.state, d.result = 'running', '-'

        def probe_accepted(d):
            d.probe = ['hid move ESP_OK']

        def wrong_hash(d):
            d.dry[SAMPLES[0].name] = ['hid dry reports=1 ms=10 hash=00000000']

        def missing_sample(d):
            del d.card[SAMPLES[-1].name]

        def wrong_size(d):
            d.card[SAMPLES[0].name] = SAMPLES[-1]

        def no_releases(d):
            d.stop_sends = 0

        for name, spoil in (('nonzero', nonzero), ('running', running), ('probe accepted', probe_accepted),
                            ('wrong hash', wrong_hash), ('missing sample', missing_sample),
                            ('wrong size', wrong_size), ('no releases', no_releases)):
            dongle = FakeDongle()
            spoil(dongle)
            with self.subTest(case=name):
                self.assertFalse(run(dongle)[0])
        bad = bytearray(hid_ref.descriptor())
        bad[-3] ^= 1
        for name, devices, itf in (('descriptor', [entry(bytes(bad))], None), ('no HID device', [], None),
                                   ('two HID devices', [entry(), entry()], None),
                                   ('no mouse', [dict(entry(), DeviceUsagePairs=[{'DeviceUsagePage': 1,
                                                                                  'DeviceUsage': 6}])], None),
                                   ('interface', None, {3: (3, 0, 0)})):
            with self.subTest(case=name):
                passed, out, _ = run(FakeDongle(), devices, itf)
                self.assertFalse(passed)
                self.assertNotIn(SERIAL, out)


if __name__ == '__main__':
    result = unittest.main(verbosity=1, exit=False).result
    if not result.wasSuccessful():
        sys.exit(1)
    print('PASS verify_hid against a simulated dongle: %d commands (%s), every one dry; %d other commands '
          '(typing, clicking, moving, card or reset) refused before the port; each check fails on its fault' % (len(EXPECTED), ', '.join(EXPECTED), len(FORBIDDEN)))

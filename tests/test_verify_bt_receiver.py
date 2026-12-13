#!/usr/bin/env python3
"""tools/verify_bt_receiver.py against a simulated dongle, host only: no serial port, nothing typed anywhere.

Asserts: the exact safe command whitelist, that every forbidden command (bt receiver on, bt pair, bt disconnect,
non-zero forget/connect, live/script HID, card/reset commands) is refused BEFORE touching the port, that raw peer
MAC addresses never leak into stdout, that dry->off is restored even on failure, that pre-existing non-off owner
settings are left untouched (never sending bt receiver on), and that each check fails on its fault.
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
with patch.dict(sys.modules, {'serial': types.SimpleNamespace(), 'serial.tools': types.SimpleNamespace(list_ports=None)}):
    import verify_bt_receiver as vbr  # noqa: E402

SECRET_PEER_MAC = 'aa:bb:cc:dd:ee:f1'
SCAN_DEV_MAC = '11:22:33:44:55:66'
FORBIDDEN = [
    'bt receiver on', 'bt receiver ON', 'bt receiver paused', 'bt receiver',
    'bt pair 11:22:33:44:55:66 rnd', 'bt pair 00:00:00:00:00:00',
    'bt disconnect all', 'bt disconnect 11:22:33:44:55:66',
    'bt forget aa:bb:cc:dd:ee:f1', 'bt connect aa:bb:cc:dd:ee:f1',
    'bt scan extra', 'bt  scan', 'bt found 1', 'bt peers 1',
    'hid run hello.ds', 'hid type abc', 'hid key ENTER', 'hid click left',
    'hid move 1 0', 'hid wheel 1', 'hid dry hello.ds', 'hid stop', 'hidtest', 'reboot', 'download', 'seed-samples',
    'reinsert', 'boot clear', 'eject', 'mount td-sample.iso', 'flash', 'bt receiver dry extra', 'bt scan now', '',
]


class FakeDongle:
    """Firmware replies matching main/bt_cmd.c and main/main.c; any unexpected command fails the test."""

    def __init__(self, receiver='off', peers=None):
        self.receiver = receiver
        self.peers = list(peers or [])
        self.scanning = 0
        self.scan_ticks = 0
        self.advertising = 1
        self.ble_started = 1
        self.ble_error = 'ESP_OK'
        self.hid_state = 'idle'
        self.hid_nonzero = 0
        self.forget_reply = [vbr.FORGET_NOT_FOUND]
        self.connect_reply = [vbr.CONNECT_NOT_FOUND]
        self.dry_reply = None
        self.fail_after_dry = False
        self.stuck_dry = False  # `bt receiver off` replies ESP_OK but the mode stays dry
        self.scan_never_starts = False  # `bt scan` replies ESP_OK but scanning never reads 1
        self.found = [
            ('bt dev addr=%s type=rnd rssi=-52 kind=kbd bonded=0 name=Fake Keyboard' % SCAN_DEV_MAC),
            ('bt dev addr=22:33:44:55:66:77 type=pub rssi=-64 kind=mouse bonded=0 name=Fake Mouse'),
        ]
        self.seen = []

    def bt_line(self):
        return 'bt receiver=%s scanning=%d pairing=0 peers=%d connected=0 ready=0' % (
            self.receiver, self.scanning, len(self.peers))

    def reply(self, cmd, **kw):
        self.seen.append(cmd)
        if cmd == 'ping':
            return ['pong td-usb-tool/0.7']
        if cmd == 'ble':
            return [
                'ble started=%d error=%s name=TDongle-test persistent=1 bonds=1' % (self.ble_started, self.ble_error),
                'ble advertising=%d connected=0 subscribed=0 encrypted=0 authenticated=0 bonded=0 pairing=0 mtu=0'
                % self.advertising,
            ]
        if cmd == 'hid':
            return [
                'hid state=%s script=- line=0 result=none detail=-' % self.hid_state,
                'hid counters sent=2 nonzero=%d held=0 refused=0 dropped=0' % self.hid_nonzero,
            ]
        if cmd == 'status':
            return ['status usb=1 suspended=0 cdc=1 media=1 ejected=0 sessions=1', self.bt_line()]
        if cmd == 'bt':
            if self.scanning:
                self.scan_ticks += 1
                if self.scan_ticks >= 2:
                    self.scanning = 0
            return [self.bt_line(), 'bt counters decoded=0 forwarded=0 dry=0 kbd_blocked=0 parse_fail=0']
        if cmd == 'bt peers':
            lines = ['bt peers count=%d max=6' % len(self.peers)]
            for addr, kind, name in self.peers:
                lines.append('bt peer addr=%s type=rnd state=offline kind=%s auth=1 blocked=0 name=%s'
                             % (addr, kind, name))
            return lines
        if cmd == 'bt forget ' + vbr.ZERO_ADDR:
            return list(self.forget_reply)
        if cmd == 'bt connect ' + vbr.ZERO_ADDR:
            return list(self.connect_reply)
        if cmd == 'bt scan':
            self.scanning = 0 if self.scan_never_starts else 1
            self.scan_ticks = 0
            return ['bt scan ESP_OK']
        if cmd == 'bt found':
            return ['bt found scanning=%d count=%d' % (self.scanning, len(self.found))] + list(self.found)
        if cmd == 'bt receiver dry':
            self.receiver = 'dry'
            if self.fail_after_dry:
                self.receiver = 'off'  # causes check('bt reports receiver=dry') to fail while changed_to_dry is True
            return list(self.dry_reply) if self.dry_reply is not None else ['bt receiver dry ESP_OK']
        if cmd == 'bt receiver off':
            self.receiver = 'dry' if self.stuck_dry else 'off'
            return ['bt receiver off ESP_OK']
        raise AssertionError('unexpected command sent to dongle: %r' % cmd)


def run_sim(dongle):
    vbr.SENT.clear()
    buf = io.StringIO()
    clock = [0.0]  # a fake clock: waits pass at once, in fake seconds
    fake_time = types.SimpleNamespace(monotonic=lambda: clock[0],
                                      sleep=lambda s: clock.__setitem__(0, clock[0] + s))
    with patch.object(vbr, 'ask', side_effect=dongle.reply), \
         patch.object(vbr, 'time', fake_time), \
         contextlib.redirect_stdout(buf):
        rc = vbr.main()
    return rc, buf.getvalue(), list(vbr.SENT)


class VerifyBtReceiverTests(unittest.TestCase):
    def test_happy_path_and_redaction(self):
        d = FakeDongle(receiver='off', peers=[(SECRET_PEER_MAC, 'kbd', 'My Key')])
        rc, out, sent = run_sim(d)
        self.assertEqual(rc, 0, out)
        self.assertIn('BT receiver checks passed', out)
        self.assertNotIn(SECRET_PEER_MAC, out)
        self.assertNotIn(SCAN_DEV_MAC, out)
        self.assertNotIn('Fake Keyboard', out)  # scanned device names are never printed either
        self.assertNotIn('My Key', out)
        self.assertNotIn('bt receiver on', sent)
        for cmd in sent:
            self.assertTrue(vbr.safe(cmd), cmd)
        self.assertEqual(d.receiver, 'off')

    def test_whitelist_refuses_before_port(self):
        for bad in FORBIDDEN:
            called = []
            with patch.object(vbr, 'ask', side_effect=lambda c, **kw: called.append(c)):
                with self.assertRaises(RuntimeError, msg='should refuse %r' % bad):
                    vbr.send(bad)
            self.assertEqual(called, [], 'touched port for %r' % bad)

    def test_non_off_owner_setting_left_untouched(self):
        for initial in ('on', 'paused'):
            for hid_state in ('idle', 'receiver'):  # the user's own forwarding may hold the HID gate
                d = FakeDongle(receiver=initial)
                d.hid_state = hid_state
                rc, out, sent = run_sim(d)
                self.assertEqual(rc, 0, out)
                self.assertNotIn('bt receiver dry', sent)
                self.assertNotIn('bt receiver off', sent)
                self.assertNotIn('bt receiver on', sent)
                self.assertEqual(d.receiver, initial)

    def test_dry_failure_restores_off(self):
        d = FakeDongle(receiver='off')
        d.fail_after_dry = True
        orig_wait = vbr.MODE_WAIT_S
        try:
            vbr.MODE_WAIT_S = 0.0
            rc, out, sent = run_sim(d)
        finally:
            vbr.MODE_WAIT_S = orig_wait
        self.assertEqual(rc, 1)
        self.assertIn('bt receiver off', sent)
        self.assertEqual(d.receiver, 'off')

    def test_restore_failure_fails_the_step(self):
        d = FakeDongle(receiver='off')
        d.stuck_dry = True  # `bt receiver off` replies ESP_OK but the mode stays dry
        rc, out, _ = run_sim(d)
        self.assertEqual(rc, 1)
        self.assertIn('FAIL bt reports receiver=off', out)
        self.assertIn('FAIL restore: bt reports receiver=off', out)

    def test_scan_must_start(self):
        d = FakeDongle()
        d.scan_never_starts = True  # `bt scan` replies ESP_OK but scanning never reads 1
        rc, out, _ = run_sim(d)
        self.assertEqual(rc, 1)
        self.assertIn('FAIL bt scan running', out)

    def test_faults_fail_loudly(self):
        # 1. non-zero HID report
        d = FakeDongle()
        d.hid_nonzero = 1
        rc, out, _ = run_sim(d)
        self.assertEqual(rc, 1)
        self.assertIn('FAIL start: HID idle, nonzero=0', out)

        # 2. BLE stopped advertising after scan
        d = FakeDongle()
        orig_reply = d.reply

        def drop_adv(cmd, **kw):
            res = orig_reply(cmd, **kw)
            if cmd == 'bt scan':
                d.advertising = 0
            return res

        d.reply = drop_adv
        rc, out, _ = run_sim(d)
        self.assertEqual(rc, 1)
        self.assertIn('FAIL after scan: BLE started=1 error=ESP_OK advertising=1', out)

        # 3. bt forget zero addr not returning NOT_FOUND
        d = FakeDongle()
        d.forget_reply = ['bt forget ESP_OK']
        rc, out, _ = run_sim(d)
        self.assertEqual(rc, 1)
        self.assertIn('FAIL bt forget unknown zero address refused', out)

        # 4. bt connect zero addr not returning NOT_FOUND
        d = FakeDongle()
        d.connect_reply = ['bt connect ESP_OK']
        rc, out, _ = run_sim(d)
        self.assertEqual(rc, 1)
        self.assertIn('FAIL bt connect unknown zero address refused', out)

        # 5. HID not idle while the user's receiver is off
        d = FakeDongle(receiver='off')
        d.hid_state = 'receiver'
        rc, out, _ = run_sim(d)
        self.assertEqual(rc, 1)
        self.assertIn('FAIL start: HID idle, nonzero=0', out)

        # 6. non-zero report while the user's receiver is on
        d = FakeDongle(receiver='on')
        d.hid_nonzero = 1
        rc, out, _ = run_sim(d)
        self.assertEqual(rc, 1)
        self.assertIn('FAIL start: HID idle or receiver, nonzero=0', out)


if __name__ == '__main__':
    res = unittest.main(exit=False, verbosity=0).result
    if not res.wasSuccessful():
        sys.exit(1)
    print('PASS verify_bt_receiver against a simulated dongle: %d safe commands, %d forbidden refused before port, '
          'MACs redacted, owner setting preserved, dry->off restored on failure' % (len(vbr.SAFE), len(FORBIDDEN)))

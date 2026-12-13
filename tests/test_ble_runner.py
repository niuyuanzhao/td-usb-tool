#!/usr/bin/env python3
"""Host-only regression for the BLE test runner. No Bluetooth, disk devices or package installs."""
import asyncio
import base64
import contextlib
import gzip
import importlib.util
import io
from pathlib import Path
import subprocess
import sys
import types
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / 'tools'))

# Dependency-free: importing the runner must not scan or connect.
with patch.dict(sys.modules, {'bleak': types.SimpleNamespace(BleakClient=None, BleakScanner=None),
                             'serial': types.SimpleNamespace(),
                             'serial.tools': types.SimpleNamespace(list_ports=None)}):
    import verify_usb
    spec = importlib.util.spec_from_file_location('ble_runner', ROOT / 'tools/verify_ble.py')
    runner = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(runner)


class Client:
    def __init__(self):
        self.link = runner.Link(self)
        self.log = []
        self.reply = True
        self.stall_write = False

    async def write_gatt_char(self, uuid, data, response):
        assert uuid == runner.RX and response
        cmd = data.decode().strip()
        self.log.append(cmd)
        if self.stall_write:
            await asyncio.sleep(60)
        if self.reply:
            # A notification may arrive before write_gatt_char returns (bleak awaits its write ACK).
            self.link.on_notify(None, ('reply ' + cmd + '\n#done ' + cmd + '\n').encode())


class LinkTests(unittest.IsolatedAsyncioTestCase):
    async def test_reply_during_write(self):
        client = Client()
        self.assertEqual(await client.link.send('ping', timeout=.1), ['reply ping'])
        self.assertIsNone(client.link.done)

    async def test_requests_are_serialized(self):
        client = Client()
        replies = await asyncio.gather(client.link.send('ping'), client.link.send('status'))
        self.assertEqual(replies, [['reply ping'], ['reply status']])
        self.assertEqual(client.log, ['ping', 'status'])

    async def test_timeout_covers_write_and_cleans_state(self):
        client = Client()
        client.stall_write = True
        with self.assertRaises(TimeoutError):
            await client.link.send('page', timeout=.01)
        self.assertIsNone(client.link.done)
        client.stall_write = False
        self.assertEqual(await client.link.send('ping', timeout=.1), ['reply ping'])

    async def test_late_notification_after_timeout(self):
        client = Client()
        client.reply = False
        with self.assertRaises(TimeoutError):
            await client.link.send('status', timeout=.01)
        client.link.on_notify(None, b'late status\n#done status\n')
        client.reply = True
        self.assertEqual(await client.link.send('ping', timeout=.1), ['reply ping'])


HEAP_LINES = [  # what tools/ble_app/host.py returns for {'heap': True} (verify_usb.heap_lines), as the firmware prints it
    'heap free=150000 largest=100000 min=140000',
    'lun 0 id=td-sample.iso type=cdrom blocks=151 block=2048 rw=0 disc=cd tray=closed locked=1',
    'answer set=debian-preseed-test shown=1 lun=1 pending=0 result=ESP_OK',
    'answer next=debian-preseed-test rendered=3581 bytes=1053696',
    'tools setting=on shown=1 session=0',
    'hid state=idle script=- line=0 result=none detail=-',
    'ble advertising=0 connected=1 subscribed=1 encrypted=1 authenticated=1 bonded=1 pairing=0 mtu=256',
    'hid counters sent=2 nonzero=0 held=0 refused=0 dropped=0',
]


class HeapTests(unittest.IsolatedAsyncioTestCase):
    """verify_ble.py --heap: the heap is read through the host while the link is held, and only so."""

    async def measure(self, lines, samples=1):
        """lines: one reading for every request, or (a tuple) one reading per request in turn."""
        events = []
        readings = iter(lines) if isinstance(lines, tuple) else None

        class Ble:
            def __init__(self, device, timeout):
                self.notify = None

            async def __aenter__(self):
                events.append('connect')
                return self

            async def __aexit__(self, *exc):
                events.append('disconnect')

            async def start_notify(self, uuid, callback):
                self.notify = callback

            async def write_gatt_char(self, uuid, data, response):
                cmd = data.decode().strip()
                events.append(cmd)
                self.notify(None, ('pong td-usb-tool/0.7\n#done ' + cmd + '\n').encode())

        async def host(path, request, failure):
            events.append(request)
            return next(readings) if readings else lines

        async def found(seconds):
            return object()

        out = io.StringIO()
        with patch.object(runner, 'BleakClient', Ble), patch.object(runner, 'find_dongle', found), \
                patch.object(runner, 'ask_host', host), contextlib.redirect_stdout(out):
            await runner.heap('host.sock', samples, 0)
        return events, out.getvalue()

    async def test_measured_while_connected(self):
        events, out = await self.measure(HEAP_LINES)
        self.assertEqual(events, ['connect', 'ping', {'heap': True}, 'ping', 'disconnect'])
        self.assertIn('measurement: heap free=150000 largest=100000 min=140000 bytes (status heap line); LUN 0 cdrom '
                      'td-sample.iso; answer disk debian-preseed-test on LUN 1 (shown=1); tools shown=1; Bluetooth '
                      'advertising=0 connected=1 encrypted=1 authenticated=1 bonded=1; HID state=idle nonzero=0', out)

    async def test_samples_over_the_held_link(self):
        """--samples (tools/measure_ble_heap.py): every reading over the same link, a ping after each, one summary."""
        heaps = ('heap free=150000 largest=100000 min=140000', 'heap free=149000 largest=98304 min=139000',
                 'heap free=151000 largest=102400 min=139000')
        events, out = await self.measure(tuple([h] + HEAP_LINES[1:] for h in heaps), samples=3)
        self.assertEqual(events, ['connect', 'ping'] + [{'heap': True}, 'ping'] * 3 + ['disconnect'])
        self.assertEqual(sum(l.startswith('sample ') for l in out.splitlines()), 3)
        self.assertEqual(sum(l.startswith('measurement: ') for l in out.splitlines()), 1)
        self.assertIn('measurement: samples=3 over 0 s: free lowest=149000 highest=151000, largest lowest=98304 '
                      'highest=102400, low-water lowest=139000 bytes; answer rendered=3581 bytes=1053696; last sample: '
                      'heap free=151000 largest=102400 min=139000 bytes', out)
        with self.assertRaises(RuntimeError):  # one reading without the bonded link fails the whole measurement
            await self.measure(tuple([h] + [l.replace('bonded=1', 'bonded=0') if h == heaps[1] else l
                                            for l in HEAP_LINES[1:]] for h in heaps), samples=3)

    async def test_refused_without_a_bonded_link_or_with_hid_output(self):
        for old, new in (('bonded=1', 'bonded=0'), ('connected=1', 'connected=0'), ('nonzero=0', 'nonzero=4'),
                         ('state=idle', 'state=running')):
            with self.subTest(change=new):
                with self.assertRaises(RuntimeError):
                    await self.measure([l.replace(old, new) for l in HEAP_LINES])


class LinkParamsTests(unittest.IsolatedAsyncioTestCase):
    """verify_ble.py --link: the held link's `ble tx` parameters, read over USB while connected; no disk, no HID."""

    async def run_link(self, replies, wait=0):
        events = []
        remaining = iter(replies)

        class Ble:
            def __init__(self, device, timeout):
                self.notify = None

            async def __aenter__(self):
                events.append('connect')
                return self

            async def __aexit__(self, *exc):
                events.append('disconnect')

            async def start_notify(self, uuid, callback):
                self.notify = callback

            async def write_gatt_char(self, uuid, data, response):
                cmd = data.decode().strip()
                events.append(cmd)
                self.notify(None, ('pong td-usb-tool/0.7\n#done ' + cmd + '\n').encode())

        async def host(path, request, failure):
            events.append(request)
            return next(remaining)

        async def found(seconds):
            return object()

        out = io.StringIO()
        with patch.object(runner, 'BleakClient', Ble), patch.object(runner, 'find_dongle', found), \
                patch.object(runner, 'ask_host', host), contextlib.redirect_stdout(out):
            await runner.link_params('host.sock', wait)
        return events, out.getvalue()

    async def test_reads_the_accepted_timeout_while_held(self):
        first = ['ble advertising=0 connected=1 subscribed=1 encrypted=1 authenticated=1 bonded=1 pairing=0 mtu=256',
                 'ble tx waits=0 max_wait=0 giveups=0 timeouts=0 errors=0 last_rc=0 itvl=24 lat=0 tmo=600']
        events, out = await self.run_link([first])
        self.assertEqual(events, ['connect', 'ping', {'ble': True}, 'ping', 'disconnect'])
        self.assertIn('PASS central accepted the 6.0 s supervision timeout (tmo=600): itvl=24 lat=0 tmo=600', out)
        self.assertIn('measurement: link itvl=24 lat=0 tmo=600', out)

    async def test_polls_until_the_central_accepts(self):
        held = 'ble advertising=0 connected=1 subscribed=1 encrypted=1 authenticated=1 bonded=1 pairing=0 mtu=256'
        before = 'ble tx waits=0 max_wait=0 giveups=0 timeouts=0 errors=0 last_rc=0 itvl=24 lat=0 tmo=72'
        after = before.replace('tmo=72', 'tmo=600')
        real_sleep = asyncio.sleep

        async def no_wait(seconds):
            await real_sleep(0)

        with patch.object(asyncio, 'sleep', no_wait):
            events, out = await self.run_link([[held, before], [held, after]], wait=20)
        self.assertEqual(events.count({'ble': True}), 2)
        self.assertIn('tmo=600', out)

    async def test_fails_when_the_timeout_stays_at_the_centrals_value(self):
        held = 'ble advertising=0 connected=1 subscribed=1 encrypted=1 authenticated=1 bonded=1 pairing=0 mtu=256'
        stale = 'ble tx waits=0 max_wait=0 giveups=0 timeouts=0 errors=0 last_rc=0 itvl=24 lat=0 tmo=72'
        with self.assertRaises(RuntimeError):
            await self.run_link([[held, stale]], wait=0)

    async def test_needs_the_host_app(self):
        with self.assertRaises(RuntimeError):
            await runner.link_params(None, 0)


class HostTests(unittest.TestCase):
    def test_disk_query_has_deadline(self):
        # Bounded, but long enough for macOS still mounting the dongle's disks just after plug-in.
        with patch.object(verify_usb.subprocess, 'run', side_effect=subprocess.TimeoutExpired('diskutil', 30)) as run:
            with self.assertRaisesRegex(RuntimeError, 'diskutil query timed out after 30s'):
                verify_usb.plist('diskutil', 'info', '-plist', 'fixture')
            self.assertEqual(run.call_args.kwargs['timeout'], 30)

    def test_page_problem(self):
        raw = (ROOT / 'web/control.js').read_bytes()
        gz = gzip.compress(raw)
        b64 = base64.b64encode(gz).decode('ascii')
        lines = [f'page gzip={len(gz)} b64={len(b64)}'] + [f'p {b64[i:i + 150]}' for i in range(0, len(b64), 150)]
        self.assertIsNone(runner.page_problem(lines))
        self.assertEqual(runner.page_problem([]), 'no page header')
        self.assertIn('b64', runner.page_problem(lines[:-1]))
        wrong_gz = gzip.compress(b'not control.js')
        wrong_b64 = base64.b64encode(wrong_gz).decode('ascii')
        self.assertEqual(runner.page_problem([f'page gzip={len(wrong_gz)} b64={len(wrong_b64)}', 'p ' + wrong_b64]),
                         'not web/control.js')

    def test_dongle_view_keeps_tx_conn_params(self):
        sample = [
            'ble started=1 error=ESP_OK name=TDongle-0000 persistent=1 bonds=1',
            'ble advertising=0 connected=1 subscribed=1 encrypted=1 authenticated=1 bonded=1 pairing=0 mtu=256',
            'ble commands=2 rx_overflow=0 tx_dropped=0',
            'ble links connects=1 disconnects=0 last_disconnect=0 enc_changes=1 last_enc=0',
            'ble subscribe_events=1 last_reason=1 last_cur=1 drops stale=0 link=0 unsubscribed=0',
            'ble tx waits=0 max_wait=0 giveups=0 timeouts=0 errors=0 last_rc=0 itvl=24 lat=0 tmo=600',
        ]
        kept = runner.dongle_view_lines(sample)
        self.assertEqual(kept, [sample[1], sample[3], sample[4], sample[5]])

    def test_drop_check_uses_run_delta(self):
        # Prior-step drops in boot-wide counters must not poison a clean subsequent BLE run; any new drop must fail.
        spec = importlib.util.spec_from_file_location('ble_host', ROOT / 'tools/ble_app/host.py')
        host = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(host)
        with patch.dict(sys.modules, {'verify_usb': verify_usb}):
            before = host.ble_counters(['ble commands=3 rx_overflow=0 tx_dropped=175'])
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                host.check_no_new_drops(before, ['ble commands=5 rx_overflow=0 tx_dropped=175'])
            self.assertIn('PASS no Bluetooth overflow or drops: delta rx_overflow=0 tx_dropped=0', out.getvalue())
            with contextlib.redirect_stdout(io.StringIO()):
                with self.assertRaises(RuntimeError):
                    host.check_no_new_drops(before, ['ble commands=5 rx_overflow=0 tx_dropped=176'])
                with self.assertRaises(RuntimeError):
                    host.check_no_new_drops(before, ['ble commands=5 rx_overflow=1 tx_dropped=175'])
                with self.assertRaises(RuntimeError):
                    host.check_no_new_drops(before, ['ble commands=2 rx_overflow=0 tx_dropped=1'])
                with self.assertRaises(RuntimeError):
                    host.check_no_new_drops(None, ['ble commands=2 rx_overflow=0 tx_dropped=1'])


if __name__ == '__main__':
    unittest.main(verbosity=2)

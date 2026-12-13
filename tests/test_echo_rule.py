#!/usr/bin/env python3
"""The python clients' `#done` rule over the shared cases (tests/echo_cases.tsv), host only: no serial port, no
Bluetooth. verify_usb.done_matches must accept every case's echo for its command, verify_usb.ask must end its
reply there (a fake port), and verify_ble's Link (the phone protocol) must end there too."""
import asyncio
from pathlib import Path
import sys
import types
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / 'tools'))
with patch.dict(sys.modules, {'bleak': types.SimpleNamespace(BleakClient=None, BleakScanner=None),
                             'serial': types.SimpleNamespace(),
                             'serial.tools': types.SimpleNamespace(list_ports=None)}):
    import verify_usb
    import verify_ble


def cases():
    """(command, echo) rows of the fixture; '#' lines are comments."""
    rows = []
    for line in (ROOT / 'tests' / 'echo_cases.tsv').read_text().split('\n'):
        if line and not line.startswith('#'):
            command, echo = line.split('\t')
            rows.append((command, echo))
    return rows


class FakePort:
    """A serial port that answers one command with a body line, an unrelated `#done` line and then the echo."""

    def __init__(self, echo):
        self.out, self.echo = b'', echo

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        return False

    def reset_input_buffer(self):
        pass

    def write(self, data):
        self.out += b'body line\n#done some other command\n#done ' + self.echo.encode() + b'\nafter the end\n'

    def flush(self):
        pass

    def read(self, n):
        data, self.out = self.out[:n], self.out[n:]
        return data


class EchoRuleTests(unittest.TestCase):
    def test_fixture_has_cases(self):
        self.assertGreaterEqual(len(cases()), 50)

    def test_every_case_accepted(self):
        for command, echo in cases():
            with self.subTest(command=command):
                self.assertTrue(verify_usb.done_matches(command, '#done ' + echo))

    def test_other_lines_refused(self):
        refused = [('ping', '#done status'), ('status', '#done statu'), ('hid type ab', '#done hid key *'),
                   ('answer set s k=v', '#done answer set s k=w'), ('hid', 'hid'), ('ping', 'ping'),
                   ('hid stop', '#done hid stop now'), ('answer set s k=v', '#done answer set s k=v*x')]
        for command, line in refused:
            with self.subTest(command=command, line=line):
                self.assertFalse(verify_usb.done_matches(command, line))

    def test_ask_ends_at_the_echo(self):
        fake_serial = types.SimpleNamespace(Serial=lambda *a, **k: port, SerialException=OSError)
        for command, echo in cases():
            port = FakePort(echo)
            with self.subTest(command=command), patch.object(verify_usb, 'wait_port', return_value='<port>'), \
                    patch.object(verify_usb, 'serial', fake_serial):
                self.assertEqual(verify_usb.ask(command, timeout=1),
                                 ['body line', '#done some other command', '#done ' + echo])

    def test_ble_link_ends_at_the_echo(self):
        async def one(command, echo):
            class Client:
                async def write_gatt_char(self, uuid, data, response):
                    link.on_notify(None, ('body line\n#done ' + echo + '\n').encode())
            link = verify_ble.Link(Client())
            return await link.send(command, timeout=1)
        for command, echo in cases():
            with self.subTest(command=command):
                self.assertEqual(asyncio.run(one(command, echo)), ['body line'])


if __name__ == '__main__':
    result = unittest.main(verbosity=1, exit=False).result
    if not result.wasSuccessful():
        sys.exit(1)
    print('PASS #done rule in the python clients: %d shared cases (verify_usb.done_matches, ask, verify_ble Link)' %
          len(cases()))

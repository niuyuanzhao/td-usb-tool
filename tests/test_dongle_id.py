#!/usr/bin/env python3
"""tools/dongle_id.py: the dongle found by its chip's identity among other Espressif boards, on fake port lists (no
port is opened, no device needed). The MAC below is a placeholder, not any real chip's."""
import sys
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / 'tools'))
import dongle_id  # noqa: E402

MAC = '0a1b2c3d4e5f'          # the backed-up dongle (placeholder)
OTHER = 'AA:BB:CC:DD:EE:01'   # another ESP32-S3 board's console (placeholder)


def port(dev, pid, serial):
    return SimpleNamespace(device=dev, vid=0x303A, pid=pid, serial_number=serial)


FIRMWARE = port('dongle-fw', 0x4010, MAC.upper())                    # td_usb_desc.c: 12 hex digits
ROM = port('dongle-rom', 0x1001, ':'.join(MAC[i:i + 2] for i in range(0, 12, 2)).upper())  # ROM: XX:XX:...
BOARD = port('board-console', 0x1001, OTHER)                          # e.g. a Cardputer's USB Serial/JTAG


class DongleId(unittest.TestCase):
    def test_other_board_beside_firmware(self):
        ports = [BOARD, FIRMWARE]
        self.assertEqual(dongle_id.present(ports, MAC), 1)
        self.assertIsNone(dongle_id.rom_port(ports, MAC))   # the board's 1001 is never taken for the dongle

    def test_other_board_beside_download_mode(self):
        for ports in ([BOARD, ROM], [ROM, BOARD]):        # whatever order the system lists them in
            self.assertEqual(dongle_id.present(ports, MAC), 1)
            self.assertEqual(dongle_id.rom_port(ports, MAC), 'dongle-rom')

    def test_absent_or_unknown(self):
        self.assertEqual(dongle_id.present([BOARD], MAC), 0)
        self.assertIsNone(dongle_id.rom_port([BOARD], MAC))
        self.assertEqual(dongle_id.present([FIRMWARE, ROM], None), 0)    # no backup identity: nothing matches
        no_serial = port('x', 0x1001, None)
        self.assertFalse(dongle_id.is_dongle(no_serial, MAC))
        partial = port('y', 0x1001, MAC[:10])
        self.assertFalse(dongle_id.is_dongle(partial, MAC))
        foreign = SimpleNamespace(device='z', vid=0x10C4, pid=0xEA60, serial_number=MAC)  # another vendor's bridge
        self.assertEqual(dongle_id.present([foreign], MAC), 0)

    def test_twice_refused(self):
        with self.assertRaises(RuntimeError):
            dongle_id.rom_port([ROM, port('dongle-rom-2', 0x1001, ROM.serial_number)], MAC)

    def test_backed_up_mac(self):
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            self.assertIsNone(dongle_id.backed_up_mac(root))
            (root / 'backup').mkdir()
            (root / 'backup/identify-private.txt').write_text('Chip is ESP32-S3\nMAC: 0A:1B:2C:3D:4E:5F\n')
            self.assertEqual(dongle_id.backed_up_mac(root), MAC)


if __name__ == '__main__':
    result = unittest.main(exit=False, verbosity=0).result
    if not result.wasSuccessful():
        sys.exit(1)
    print('PASS dongle identity: found by its MAC serial among other ESP32-S3 boards in either mode, never by position')

#!/usr/bin/env python3
"""Which USB port is this dongle: by its chip's identity, never by position, so other Espressif boards may stay plugged
in (a board running its USB Serial/JTAG console shows the same 303A:1001 as the ROM's download port).

Both of the dongle's USB faces carry the chip's MAC as their USB serial number: the firmware's composite device
(303A:4010) as 12 hex digits (components/td_usb/td_usb_desc.c), the ESP32-S3 ROM's USB Serial/JTAG download port
(303A:1001) as XX:XX:XX:XX:XX:XX. The MAC of the backed-up dongle is in backup/identify-private.txt. They are compared
without opening any port, and neither the MAC nor a serial number nor a port name is ever printed (except the port
name `rom-port` prints for a shell variable, which the batch keeps out of its logs).

  dongle_id.py count      how many times this dongle is on USB (firmware or download mode): 1 when it can be used
  dongle_id.py rom-port   the device name of its download port; exit 1 when it is not in download mode
  dongle_id.py port-free  exit 1, naming the programs (by process name), when another program has the dongle's
                          serial port open (a browser tab with the control page connected, a serial monitor)
"""
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
FIRMWARE = (0x303A, 0x4010)  # the dongle firmware's composite device
ROM = (0x303A, 0x1001)       # the ESP32-S3 ROM's USB Serial/JTAG (also any S3 board's console)


def _hex(text):
    return re.sub(r'[^0-9a-f]', '', (text or '').lower())


def backed_up_mac(root=ROOT):
    """The backed-up chip's MAC as 12 lowercase hex digits, or None when there is no backup identity."""
    try:
        text = (root / 'backup/identify-private.txt').read_text()
    except OSError:
        return None
    m = re.search(r'MAC:\s*([0-9a-fA-F]{2}(?::[0-9a-fA-F]{2}){5})', text)
    return _hex(m.group(1)) if m else None


def is_dongle(port, mac):
    """Whether a listed port belongs to the chip with this MAC (its USB serial number is that MAC)."""
    serial = _hex(getattr(port, 'serial_number', None))
    return bool(mac) and len(serial) == 12 and serial == mac


def find(ids, ports=None, mac=None):
    """This dongle's ports with a VID:PID in ids, among ports (default: the system's)."""
    if mac is None:
        mac = backed_up_mac()
    if ports is None:
        from serial.tools import list_ports
        ports = list_ports.comports()
    return [p for p in ports if (p.vid, p.pid) in ids and is_dongle(p, mac)]


def present(ports=None, mac=None):
    """How many times this dongle is on USB, in firmware or download mode."""
    return len(find({FIRMWARE, ROM}, ports, mac))


def rom_port(ports=None, mac=None):
    """The device name of this dongle's ROM download port, or None. A dongle seen twice is refused (RuntimeError)."""
    found = find({ROM}, ports, mac)
    if len(found) > 1:
        raise RuntimeError('this dongle appears twice in download mode')
    return found[0].device if found else None


def port_holders():
    """Process names holding this dongle's firmware serial port, by lsof; empty when it is free or not in firmware mode."""
    import subprocess
    names = []
    for port in find({FIRMWARE}):
        r = subprocess.run(['lsof', '-Fc', port.device], capture_output=True, text=True)
        names += [l[1:] for l in r.stdout.splitlines() if l.startswith('c')]
    return sorted(set(names))


def main(argv):
    if argv == ['count']:
        print(present())
        return 0
    if argv == ['rom-port']:
        try:
            port = rom_port()
        except RuntimeError as e:
            print(e, file=sys.stderr)
            return 1
        if not port:
            return 1
        print(port)
        return 0
    if argv == ['port-free']:
        holders = port_holders()
        if holders:
            print("the dongle's serial port is open in: " + ', '.join(holders) +
                  " (disconnect the control page there, or close the serial monitor)")
            return 1
        return 0
    print('usage: dongle_id.py count|rom-port|port-free', file=sys.stderr)
    return 2


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))

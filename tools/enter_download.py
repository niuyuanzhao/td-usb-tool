#!/usr/bin/env python3
"""Put the dongle into ESP32-S3 ROM download mode the documented way (docs/usage.md): the Mac ejects the dongle's
disks, then CDC `download` (never `force`). Waits until this dongle's USB Serial/JTAG download port is present, found
by the chip's identity (tools/dongle_id.py), so other Espressif boards may stay plugged in; no port name is printed.
tools/flash.sh then flashes that port after tools/check_backup.py has verified it."""
import time

import dongle_id
from verify_usb import ask, check
from verify_images import eject_all


def rom_port():
    try:
        return dongle_id.rom_port()
    except RuntimeError as e:  # the same chip twice: refuse rather than guess
        raise SystemExit('FAIL %s' % e)


def main():
    if not dongle_id.backed_up_mac():
        raise SystemExit('FAIL backup/identify-private.txt has no chip MAC: the dongle cannot be identified')
    if rom_port():
        print('PASS already in ROM download mode', flush=True)
        return
    eject_all()  # the dongle restarts only while the computer holds no disk
    lines = ask('download', disconnect=True)  # the restart cuts the reply off
    check('download accepted', not any(l.startswith('error') for l in lines), repr(lines))
    end = time.monotonic() + 20
    while time.monotonic() < end:
        if rom_port():
            check('ROM download mode', True)
            return
        time.sleep(.3)
    check('ROM download mode', False, "this dongle's USB Serial/JTAG port did not appear within 20 s")


if __name__ == '__main__':
    main()

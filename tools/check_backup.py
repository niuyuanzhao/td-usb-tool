#!/usr/bin/env python3
"""Verify private backup and the explicitly selected USB download target."""
import argparse
import hashlib
import json
import re
import subprocess
import sys
from pathlib import Path
from serial.tools import list_ports

import dongle_id

ROOT = Path(__file__).resolve().parent.parent


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--port', required=True)
    a = ap.parse_args()
    meta = json.loads((ROOT/'backup/factory.json').read_text())
    image = ROOT/'backup/factory.bin'
    if image.stat().st_size != 16*1024*1024 or hashlib.sha256(image.read_bytes()).hexdigest() != meta['sha256']:
        raise SystemExit('Factory backup checksum mismatch: stopped')
    candidates = [p for p in list_ports.comports() if p.device == a.port]
    if len(candidates) != 1 or (candidates[0].vid, candidates[0].pid) != (0x303a, 0x1001):
        raise SystemExit('Not the expected ESP32-S3 USB Serial/JTAG download port')
    # Before anything talks to the port: its USB serial number is the backed-up chip's MAC (tools/dongle_id.py). The
    # port's name is no identity (it follows the USB socket), and any other ESP32-S3 shows the same VID:PID.
    if not dongle_id.backed_up_mac(ROOT):
        raise SystemExit('backup/identify-private.txt has no chip MAC: the target cannot be identified; stopped')
    if not dongle_id.is_dongle(candidates[0], dongle_id.backed_up_mac(ROOT)):
        raise SystemExit("Not the backed-up dongle: this download port is another chip's; nothing was written")
    private_identity = (ROOT/'backup/identify-private.txt').read_text()
    def mac(text):
        match = re.search(r'MAC:\s*([0-9a-fA-F:]{17})', text)
        return match.group(1).lower() if match else None
    expected = mac(private_identity)
    result = subprocess.run([sys.executable, '-m', 'esptool', '--chip', 'esp32s3',
                             '--port', a.port, '--before', 'default_reset', '--after', 'no_reset',
                             'flash_id'], capture_output=True, text=True)
    if result.returncode:
        raise SystemExit(result.stdout + result.stderr)
    actual = result.stdout + result.stderr
    if not expected or mac(actual) != expected or '16MB' not in actual:
        raise SystemExit('Chip identity or flash capacity differs from the original backed-up device')
    print('Factory backup and original chip identity verified; flash capacity is 16MB.')


if __name__ == '__main__':
    main()

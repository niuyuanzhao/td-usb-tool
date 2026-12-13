#!/usr/bin/env python3
"""Read a complete factory flash backup. Local only; may contain private NVS data."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parent.parent
SIZE = 16 * 1024 * 1024


def run(port, *args):
    cmd = [sys.executable, '-m', 'esptool', '--chip', 'esp32s3', '--port', port,
           '--baud', '921600', '--before', 'default_reset', '--after', 'no_reset', *args]
    result = subprocess.run(cmd, capture_output=True, text=True)
    if result.returncode:
        raise RuntimeError(result.stdout + result.stderr)
    return result.stdout


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--port', required=True)
    a = ap.parse_args()
    os.umask(0o077)
    from serial.tools import list_ports
    ports = [p for p in list_ports.comports() if p.device == a.port]
    if len(ports) != 1 or (ports[0].vid, ports[0].pid) != (0x303a, 0x1001):
        raise SystemExit('Explicit target is not ESP32-S3 USB Serial/JTAG')
    out = ROOT / 'backup'
    out.mkdir(exist_ok=True)
    image = out / 'factory.bin'
    meta = out / 'factory.json'
    if image.exists() or meta.exists():
        raise SystemExit('Refusing to overwrite an existing factory backup.')
    identify = run(a.port, 'flash_id')
    if '16MB' not in identify:
        raise SystemExit('Flash is not the expected 16MB; stopped before any flash write.\n' + identify)
    print('ESP32-S3 with 16MB flash identified; reading complete backup...', flush=True)
    (out / 'identify-private.txt').write_text(identify)
    run(a.port, 'read_flash', '0', str(SIZE), str(image))
    if image.stat().st_size != SIZE:
        raise RuntimeError('Wrong backup length')
    digest = hashlib.sha256(image.read_bytes()).hexdigest()
    verify = out / 'verify-blocks.bin'
    for address in [0, 0x8000, 0x9000, 0x10000, SIZE - 4096]:
        run(a.port, 'read_flash', hex(address), '4096', str(verify))
        with image.open('rb') as f:
            f.seek(address)
            expected = f.read(4096)
        if verify.read_bytes() != expected:
            raise RuntimeError(f'Backup readback mismatch at {address:#x}')
    verify.unlink()
    meta.write_text(json.dumps({'size': SIZE, 'sha256': digest, 'port': a.port,
                                'verified_blocks': [0, 0x8000, 0x9000, 0x10000, SIZE - 4096]}, indent=2) + '\n')
    image.chmod(0o600)
    meta.chmod(0o600)
    result = subprocess.run([sys.executable, '-m', 'esptool', '--chip', 'esp32s3', '--port', a.port,
                             '--before', 'default_reset', '--after', 'watchdog_reset', 'flash_id'],
                            capture_output=True, text=True)
    if result.returncode:
        print('Backup verified; factory restart was not confirmed. Replug normally.', flush=True)
    print(f'Factory backup verified: {SIZE} bytes, SHA-256 {digest}', flush=True)
    print('Backup stays private under backup/; never commit or upload it.')


if __name__ == '__main__':
    main()

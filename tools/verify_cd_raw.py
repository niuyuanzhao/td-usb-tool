#!/usr/bin/env python3
"""Check the raw CD frames the dongle's virtual drive returns, as macOS reads them.

On macOS the whole-media node of a CD (IOCDMedia) has 2352-byte blocks and is read with READ CD, so reading
/dev/rdiskN returns every sector as the drive synthesizes it: sync, BCD header, user data, EDC, zero, P and
Q parity. Each sector is checked here with code independent of the firmware's: EDC by a bitwise CRC built
from its generator's exponents, the RSPC parity by syndromes over GF(2^8) log/antilog tables, the header
against the block number, and the user data against the ISO itself (default: the provisioned sample, rebuilt
by tools/make_samples.py). Read-only. Needs read access to the raw device (root on macOS); it does not
escalate privileges itself.
"""
import argparse
import os
import plistlib
import subprocess
import sys

FRAME = 2352
SYNC = b'\x00' + b'\xff' * 10 + b'\x00'


def plist(*args):
    return plistlib.loads(subprocess.run(args, check=True, capture_output=True, timeout=25).stdout)


def find_disc(product):
    rows = plist('diskutil', 'list', '-plist', 'external', 'physical')
    hits = []
    for row in [r for r in rows.get('AllDisksAndPartitions', []) if r.get('Size', 0) <= 64 << 30]:  # never backup drives
        info = plist('diskutil', 'info', '-plist', row['DeviceIdentifier'])
        if info.get('MediaName') == product and info.get('BusProtocol') == 'USB' and not info.get('Internal', True):
            hits.append(info)
    if len(hits) != 1:
        raise SystemExit('expected exactly one %r disc, found %d' % (product, len(hits)))
    return hits[0]


# GF(2^8), field polynomial 0x11D, by log/antilog tables (the firmware multiplies by shifting instead).
EXP = [0] * 512
LOG = [0] * 256
x = 1
for i in range(255):
    EXP[i] = x
    LOG[x] = i
    x <<= 1
    if x & 0x100:
        x ^= 0x11D
for i in range(255, 512):
    EXP[i] = EXP[i - 255]


def gmul(a, b):
    return 0 if a == 0 or b == 0 else EXP[LOG[a] + LOG[b]]


def edc(data):
    poly = 0
    for e in (31, 16, 15, 4, 3, 1, 0):
        poly |= 1 << (31 - e)  # reflected generator
    c = 0
    for byte in data:
        c ^= byte
        for _ in range(8):
            c = (c >> 1) ^ poly if c & 1 else c >> 1
    return c


def rspc_ok(sector):
    w = sector[12:]
    for plane in (0, 1):
        for col in range(43):
            s0 = s1 = 0
            for i in range(26):
                v = w[2 * (43 * i + col) + plane]
                s0 ^= v
                s1 ^= gmul(EXP[25 - i], v)
            if s0 or s1:
                return False
        for diag in range(26):
            s0 = s1 = 0
            for i in range(45):
                word = (44 * i + 43 * diag) % 1118 if i < 43 else (1118 if i == 43 else 1144) + diag
                v = w[2 * word + plane]
                s0 ^= v
                s1 ^= gmul(EXP[44 - i], v)
            if s0 or s1:
                return False
    return True


def bcd(v):
    return (v // 10) << 4 | v % 10


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--iso', help='the ISO the disc holds (default: the generated td-sample.iso)')
    ap.add_argument('--product', default='Virtual DVD-ROM')
    ap.add_argument('--frames', help='check this file of raw frames instead of the device (host self-test)')
    args = ap.parse_args()
    if args.iso:
        with open(args.iso, 'rb') as f:
            iso = f.read()
    else:
        sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
        import make_samples
        iso = dict(make_samples.samples())['td-sample.iso']
    blocks = len(iso) // 2048
    if args.frames:
        node = args.frames
        if os.path.getsize(node) != blocks * FRAME:
            raise SystemExit('%s is not %d raw frames' % (node, blocks))
    else:
        info = find_disc(args.product)
        size, block = info.get('TotalSize') or info.get('Size'), info.get('DeviceBlockSize')
        print('disc %s: %s bytes, %s-byte blocks' % (info['DeviceIdentifier'], size, block))
        if block != FRAME:
            raise SystemExit('the whole-media node is not a CD of raw frames (block %s): is a CD in the drive?' % block)
        if size != blocks * FRAME:
            raise SystemExit('disc has %d frames, the ISO %d blocks' % (size // FRAME, blocks))
        node = '/dev/r' + info['DeviceIdentifier']
    try:
        fd = os.open(node, os.O_RDONLY)
    except PermissionError:
        raise SystemExit('no read access to %s (raw devices need root): run it with sudo to check the frames' % node)
    bad = []
    try:
        for lba in range(blocks):
            sector = os.pread(fd, FRAME, lba * FRAME)
            a = lba + 150
            header = bytes((bcd(a // 4500), bcd(a // 75 % 60), bcd(a % 75), 1))
            checks = (
                ('sync', sector[:12] == SYNC),
                ('header', sector[12:16] == header),
                ('user data', sector[16:2064] == iso[lba * 2048:(lba + 1) * 2048]),
                ('EDC', edc(sector[:2068]) == 0),
                ('zero', sector[2068:2076] == b'\x00' * 8),
                ('P/Q parity', rspc_ok(sector)),
            )
            failed = [name for name, good in checks if not good]
            if failed:
                bad.append((lba, failed))
    finally:
        os.close(fd)
    if bad:
        for lba, failed in bad[:10]:
            print('FAIL block %d: %s' % (lba, ', '.join(failed)))
        raise SystemExit('%d of %d raw frames wrong' % (len(bad), blocks))
    print('PASS %d raw frames: sync, BCD header, user data = ISO, EDC, zero field, every P and Q syndrome zero'
          % blocks)


if __name__ == '__main__':
    main()
